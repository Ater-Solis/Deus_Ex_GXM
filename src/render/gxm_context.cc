#ifdef DX_VITA_GXM

#include "render/gxm_context.h"
#include "render/vita_shaders_gxp.h"

#include <psp2/common_dialog.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace dx::gxm {
    namespace {
        constexpr size_t alignUp(size_t v, size_t a)
        {
            return (v + a - 1) & ~(a - 1);
        }

        struct DisplayCallbackData {
            void* address = nullptr;
        };

        void displayCallback(const void* callbackData)
        {
            const auto* data = static_cast<const DisplayCallbackData*>(callbackData);
            SceDisplayFrameBuf framebuf {};
            framebuf.size = sizeof(SceDisplayFrameBuf);
            framebuf.base = data->address;
            framebuf.pitch = DisplayStride;
            framebuf.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
            framebuf.width = DisplayWidth;
            framebuf.height = DisplayHeight;
            sceDisplaySetFrameBuf(&framebuf, SCE_DISPLAY_SETBUF_NEXTFRAME);
            // Non-blocking / 0 vblank wait for uncapped benchmarking like vitaGL vglWaitVblankStart(GL_FALSE)
        }

        // Simple coalescing free-list GPU memory pool on top of a single SceUID memblock.
        class GxmPool {
        public:
            bool init(const char* name, SceKernelMemBlockType type, size_t bytes, size_t align)
            {
                bytes = alignUp(bytes, align);
                uid = sceKernelAllocMemBlock(name, type, static_cast<int>(bytes), nullptr);
                if (uid < 0) {
                    return false;
                }
                if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
                    sceKernelFreeMemBlock(uid);
                    uid = -1;
                    return false;
                }
                if (sceGxmMapMemory(base, bytes, static_cast<SceGxmMemoryAttribFlags>(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0) {
                    sceKernelFreeMemBlock(uid);
                    uid = -1;
                    base = nullptr;
                    return false;
                }
                totalSize = bytes;
                freeList.push_back({ 0, bytes });
                return true;
            }

            void destroy()
            {
                if (base) {
                    sceGxmUnmapMemory(base);
                    base = nullptr;
                }
                if (uid >= 0) {
                    sceKernelFreeMemBlock(uid);
                    uid = -1;
                }
                freeList.clear();
                allocs.clear();
                totalSize = 0;
            }

            bool owns(const void* ptr) const
            {
                if (!base || !ptr) {
                    return false;
                }
                auto p = reinterpret_cast<uintptr_t>(ptr);
                auto b = reinterpret_cast<uintptr_t>(base);
                return p >= b && p < b + totalSize;
            }

            void* alloc(size_t size, size_t alignment)
            {
                if (size == 0 || !base) {
                    return nullptr;
                }
                alignment = std::max<size_t>(alignment, 16);
                size = alignUp(size, 16);
                for (size_t i = 0; i < freeList.size(); i++) {
                    size_t blkOff = freeList[i].offset;
                    size_t blkSize = freeList[i].size;
                    size_t alignedOff = alignUp(blkOff, alignment);
                    size_t pad = alignedOff - blkOff;
                    if (blkSize >= pad + size) {
                        size_t tailOff = alignedOff + size;
                        size_t tailSize = (blkOff + blkSize) - tailOff;
                        if (pad > 0 && tailSize > 0) {
                            freeList[i] = { blkOff, pad };
                            freeList.insert(freeList.begin() + static_cast<ptrdiff_t>(i + 1), { tailOff, tailSize });
                        } else if (pad > 0) {
                            freeList[i] = { blkOff, pad };
                        } else if (tailSize > 0) {
                            freeList[i] = { tailOff, tailSize };
                        } else {
                            freeList.erase(freeList.begin() + static_cast<ptrdiff_t>(i));
                        }
                        allocs.push_back({ alignedOff, size });
                        return static_cast<uint8_t*>(base) + alignedOff;
                    }
                }
                return nullptr;
            }

            void free(void* ptr)
            {
                if (!base || !ptr) {
                    return;
                }
                size_t off = static_cast<size_t>(static_cast<uint8_t*>(ptr) - static_cast<uint8_t*>(base));
                size_t size = 0;
                for (size_t i = 0; i < allocs.size(); i++) {
                    if (allocs[i].offset == off) {
                        size = allocs[i].size;
                        allocs[i] = allocs.back();
                        allocs.pop_back();
                        break;
                    }
                }
                if (size == 0) {
                    return;
                }
                // Insert sorted and coalesce.
                auto it = std::lower_bound(freeList.begin(), freeList.end(), off,
                    [](const Block& b, size_t o) { return b.offset < o; });
                it = freeList.insert(it, { off, size });
                if (it + 1 != freeList.end() && it->offset + it->size == (it + 1)->offset) {
                    it->size += (it + 1)->size;
                    freeList.erase(it + 1);
                }
                if (it != freeList.begin() && (it - 1)->offset + (it - 1)->size == it->offset) {
                    (it - 1)->size += it->size;
                    freeList.erase(it);
                }
            }

        private:
            struct Block {
                size_t offset = 0;
                size_t size = 0;
            };
            SceUID uid = -1;
            void* base = nullptr;
            size_t totalSize = 0;
            std::vector<Block> freeList;
            std::vector<Block> allocs;
        };

        struct DeferredFree {
            void* ptr = nullptr;
            uint64_t frame = 0;
        };

        struct RawMemBlock {
            SceUID uid = -1;
            void* base = nullptr;
            size_t size = 0;
            bool mappedGxm = false;
            bool mappedVertexUsse = false;
            bool mappedFragmentUsse = false;
            unsigned int usseOffset = 0;

            bool alloc(const char* name, SceKernelMemBlockType type, size_t bytes, size_t align, int mapMode)
            {
                size = alignUp(bytes, align);
                uid = sceKernelAllocMemBlock(name, type, static_cast<int>(size), nullptr);
                if (uid < 0) {
                    return false;
                }
                if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
                    sceKernelFreeMemBlock(uid);
                    uid = -1;
                    return false;
                }
                if (mapMode == 1) {
                    if (sceGxmMapMemory(base, size, static_cast<SceGxmMemoryAttribFlags>(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0) {
                        free();
                        return false;
                    }
                    mappedGxm = true;
                } else if (mapMode == 2) {
                    if (sceGxmMapVertexUsseMemory(base, size, &usseOffset) < 0) {
                        free();
                        return false;
                    }
                    mappedVertexUsse = true;
                } else if (mapMode == 3) {
                    if (sceGxmMapFragmentUsseMemory(base, size, &usseOffset) < 0) {
                        free();
                        return false;
                    }
                    mappedFragmentUsse = true;
                }
                return true;
            }

            void free()
            {
                if (base) {
                    if (mappedGxm) {
                        sceGxmUnmapMemory(base);
                    } else if (mappedVertexUsse) {
                        sceGxmUnmapVertexUsseMemory(base);
                    } else if (mappedFragmentUsse) {
                        sceGxmUnmapFragmentUsseMemory(base);
                    }
                    base = nullptr;
                }
                if (uid >= 0) {
                    sceKernelFreeMemBlock(uid);
                    uid = -1;
                }
                mappedGxm = mappedVertexUsse = mappedFragmentUsse = false;
            }
        };

        void* patcherHostAlloc(void*, unsigned int size)
        {
            return std::malloc(size);
        }

        void patcherHostFree(void*, void* mem)
        {
            std::free(mem);
        }

        bool initialized = false;
        uint64_t currentFrame = 0;
        std::mutex poolMutex;
        GxmPool cdramPool;
        GxmPool lpddrPool;
        std::vector<DeferredFree> deferredFrees;

        // Core GXM objects
        void* contextHostMem = nullptr;
        RawMemBlock vdmRingMem;
        RawMemBlock vertexRingMem;
        RawMemBlock fragmentRingMem;
        RawMemBlock fragmentUsseRingMem;
        SceGxmContext* gxmCtx = nullptr;

        RawMemBlock patcherBufferMem;
        RawMemBlock patcherVertexUsseMem;
        RawMemBlock patcherFragmentUsseMem;
        SceGxmShaderPatcher* gxmPatcher = nullptr;

        // Display swapchain (960x544 x3)
        SceGxmRenderTarget* displayRT = nullptr;
        RawMemBlock displayColorMem[DisplayBufferCount];
        SceGxmColorSurface displayColorSurface[DisplayBufferCount];
        SceGxmSyncObject* displaySync[DisplayBufferCount] = {};
        RawMemBlock displayDepthMem;
        SceGxmDepthStencilSurface displayDepthSurface;
        int frontBufferIndex = 0;
        int backBufferIndex = 0;

        // Offscreen 3D scene RT (dynamic 640x368 / 720x408 over pre-allocated 720x408 CDRAM, or DirectToDisplay at 960x544)
        int curSceneWidth = 720;
        int curSceneHeight = 408;
        int curSceneStride = 720;
        bool curDirectToDisplay = false;
        SceGxmRenderTarget* offscreenRT = nullptr;
        RawMemBlock offscreenColorMem[DisplayBufferCount];
        SceGxmColorSurface offscreenColorSurface[DisplayBufferCount];
        SceGxmTexture offscreenColorTex[DisplayBufferCount];
        RawMemBlock offscreenDepthMem;
        SceGxmDepthStencilSurface offscreenDepthSurface;

        bool configureOffscreenTarget(int w, int h)
        {
            if (offscreenRT) {
                sceGxmDestroyRenderTarget(offscreenRT);
                offscreenRT = nullptr;
            }
            SceGxmRenderTargetParams offRtParams {};
            offRtParams.flags = 0;
            offRtParams.width = static_cast<uint16_t>(w);
            offRtParams.height = static_cast<uint16_t>(h);
            offRtParams.scenesPerFrame = 1;
            offRtParams.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
            offRtParams.multisampleLocations = 0;
            offRtParams.driverMemBlock = -1;
            if (sceGxmCreateRenderTarget(&offRtParams, &offscreenRT) < 0) {
                std::fprintf(stderr, "[GXM] offscreenRT %dx%d failed\n", w, h);
                return false;
            }
            const int stride = w;
            for (int i = 0; i < DisplayBufferCount; i++) {
                sceGxmColorSurfaceInit(&offscreenColorSurface[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8,
                    SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                    SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, w, h, stride,
                    offscreenColorMem[i].base);
                sceGxmTextureInitLinear(&offscreenColorTex[i], offscreenColorMem[i].base,
                    SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, w, h, 0);
                sceGxmTextureSetMinFilter(&offscreenColorTex[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
                sceGxmTextureSetMagFilter(&offscreenColorTex[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
                sceGxmTextureSetUAddrMode(&offscreenColorTex[i], SCE_GXM_TEXTURE_ADDR_CLAMP);
                sceGxmTextureSetVAddrMode(&offscreenColorTex[i], SCE_GXM_TEXTURE_ADDR_CLAMP);
            }
            const unsigned int offDepthW = static_cast<unsigned int>(alignUp(w, SCE_GXM_TILE_SIZEX));
            sceGxmDepthStencilSurfaceInit(&offscreenDepthSurface, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, offDepthW, offscreenDepthMem.base, nullptr);
            sceGxmDepthStencilSurfaceSetBackgroundDepth(&offscreenDepthSurface, 1.0f);
            sceGxmDepthStencilSurfaceSetForceLoadMode(&offscreenDepthSurface, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
            sceGxmDepthStencilSurfaceSetForceStoreMode(&offscreenDepthSurface, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
            return true;
        }

        // Dynamic vertex & index rings (triple-buffered)
        constexpr size_t FrameVertexRingSize = 6 * 1024 * 1024;
        RawMemBlock frameVertexRing[DisplayBufferCount];
        std::atomic<size_t> frameVertexOffset { 0 };

        constexpr size_t FrameIndexRingSize = 1024 * 1024; // 262,144 uint32_t indices/frame
        RawMemBlock frameIndexRing[DisplayBufferCount];
        size_t frameIndexOffset = 0;

        // Shared sequential identity index buffer (131,072 * uint32_t = 512 KB)
        RawMemBlock identityIndexMem;

        // Static fullscreen quad/triangle vertices for clear & blit
        struct BlitVertex {
            float x, y, u, v;
        };
        RawMemBlock utilVertexMem;
        BlitVertex* blitQuadVerts = nullptr;

        // Scene state
        enum class ActiveScene : uint8_t { None, Offscreen, Display };
        ActiveScene activeScene = ActiveScene::None;
        bool displaySceneUsedThisFrame = false;

        // Tracked pipeline state for restoring after clear/blit
        bool stDepthTest = true;
        bool stDepthWrite = true;
        DepthFunc stDepthFunc = DepthFunc::LessEqual;
        bool stCullEnabled = false;
        bool stFrontClockwise = false;
        int stVpX = 0, stVpY = 0, stVpW = DisplayWidth, stVpH = DisplayHeight;
        float stVpNear = 0.0f, stVpFar = 1.0f;
        bool stScissorEnabled = false;
        int stScX = 0, stScY = 0, stScW = DisplayWidth, stScH = DisplayHeight;

        // Registered shader patcher IDs
        // Vertex shaders: 0=common, 1=detail, 2=mesh
        SceGxmShaderPatcherId vertPatcherId[3] = {};
        SceGxmVertexProgram* vertPrograms[3] = {};
        VertexUniformParams vertParams[3] = {};

        // Fragment shaders: 0..6 (variants 7,8 reuse frag 2,3)
        SceGxmShaderPatcherId fragPatcherId[ProgramVariantCount] = {};
        SceGxmFragmentProgram* fragPrograms[ProgramVariantCount][BlendModeCount][2] = {};
        FragmentUniformParams fragParams[ProgramVariantCount] = {};

        // Clear & Blit shaders
        SceGxmShaderPatcherId clearVertId = nullptr;
        SceGxmShaderPatcherId clearFragId = nullptr;
        SceGxmVertexProgram* clearVertProg = nullptr;
        SceGxmFragmentProgram* clearFragColorProg = nullptr;
        SceGxmFragmentProgram* clearFragDepthOnlyProg = nullptr;
        const SceGxmProgramParameter* clearColorParam = nullptr;

        SceGxmShaderPatcherId blitVertId = nullptr;
        SceGxmShaderPatcherId blitFragId = nullptr;
        SceGxmVertexProgram* blitVertProg = nullptr;
        SceGxmFragmentProgram* blitFragProg = nullptr;
        const SceGxmProgramParameter* blitGammaParam = nullptr;
        float blitGammaExponent = 0.8f;

        int vertIndexForVariant(int32_t variant)
        {
            if (variant == 5) {
                return 1;
            }
            if (variant == 7 || variant == 8) {
                return 2;
            }
            return 0;
        }

        const SceGxmProgram* vertGxpForIndex(int idx)
        {
            if (idx == 1) {
                return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaDetailVert_gxp);
            }
            if (idx == 2) {
                return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaMeshVert_gxp);
            }
            return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaCommonVert_gxp);
        }

        const SceGxmProgram* fragGxpForVariant(int32_t variant)
        {
            switch (variant) {
            case 0: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaLightmapFrag_gxp);
            case 1: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaLightmapAlphaFrag_gxp);
            case 2: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaBasicFrag_gxp);
            case 3: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaBasicAlphaFrag_gxp);
            case 4: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaDynamicOpaqueFrag_gxp);
            case 5: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaDetailFogFrag_gxp);
            case 6: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaDynamicAlphaFrag_gxp);
            case 7: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaBasicFrag_gxp);
            case 8: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaBasicAlphaFrag_gxp);
            default: return reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaBasicFrag_gxp);
            }
        }

        SceGxmBlendInfo makeBlendInfo(BlendMode mode, bool colorWrite)
        {
            SceGxmBlendInfo bi {};
            bi.colorMask = colorWrite ? SCE_GXM_COLOR_MASK_ALL : SCE_GXM_COLOR_MASK_NONE;
            bi.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
            bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
            bi.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
            bi.colorDst = SCE_GXM_BLEND_FACTOR_ZERO;
            bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
            bi.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;

            switch (mode) {
            case BlendMode::Opaque:
            case BlendMode::Masked:
                break;
            case BlendMode::Translucent:
                bi.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
                bi.colorDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
                bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
                bi.alphaDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
                break;
            case BlendMode::Modulated:
                bi.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.colorSrc = SCE_GXM_BLEND_FACTOR_DST_COLOR;
                bi.colorDst = SCE_GXM_BLEND_FACTOR_SRC_COLOR;
                bi.alphaSrc = SCE_GXM_BLEND_FACTOR_DST_COLOR;
                bi.alphaDst = SCE_GXM_BLEND_FACTOR_SRC_COLOR;
                break;
            case BlendMode::Alpha:
                bi.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.colorSrc = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
                bi.colorDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                bi.alphaSrc = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
                bi.alphaDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                break;
            case BlendMode::Highlight:
                bi.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
                bi.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
                bi.colorDst = SCE_GXM_BLEND_FACTOR_ONE;
                bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
                bi.alphaDst = SCE_GXM_BLEND_FACTOR_ONE;
                break;
            }
            return bi;
        }

        void flushDeferredFrees()
        {
            std::lock_guard<std::mutex> lock(poolMutex);
            size_t write = 0;
            for (size_t i = 0; i < deferredFrees.size(); i++) {
                if (currentFrame >= deferredFrees[i].frame + DisplayBufferCount) {
                    void* ptr = deferredFrees[i].ptr;
                    if (cdramPool.owns(ptr)) {
                        cdramPool.free(ptr);
                    } else if (lpddrPool.owns(ptr)) {
                        lpddrPool.free(ptr);
                    }
                } else {
                    deferredFrees[write++] = deferredFrees[i];
                }
            }
            deferredFrees.resize(write);
        }

        bool initUberVertexProgram(int idx)
        {
            const SceGxmProgram* prog = vertGxpForIndex(idx);
            if (sceGxmShaderPatcherRegisterProgram(gxmPatcher, prog, &vertPatcherId[idx]) < 0) {
                return false;
            }

            SceGxmVertexAttribute attrs[6] {};
            unsigned int attrCount = 0;
            if (idx == 2) {
                // Compact 32-byte GpuMeshVertex stream 0 (aPosition, aNormal, aUV) + constant zero stream 1 (aLightUV, aFog)
                auto addMeshAttr = [&](const char* name, unsigned short streamIdx, unsigned short offset, unsigned char count) {
                    const SceGxmProgramParameter* p = sceGxmProgramFindParameterByName(prog, name);
                    if (p) {
                        attrs[attrCount].streamIndex = streamIdx;
                        attrs[attrCount].offset = offset;
                        attrs[attrCount].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
                        attrs[attrCount].componentCount = count;
                        attrs[attrCount].regIndex = static_cast<unsigned short>(sceGxmProgramParameterGetResourceIndex(p));
                        attrCount++;
                    }
                };
                addMeshAttr("aPosition", 0, static_cast<unsigned short>(offsetof(GpuMeshVertex, x)), 3);
                addMeshAttr("aNormal", 0, static_cast<unsigned short>(offsetof(GpuMeshVertex, nx)), 3);
                addMeshAttr("aUV", 0, static_cast<unsigned short>(offsetof(GpuMeshVertex, u)), 2);
                addMeshAttr("aLightUV", 1, 0, 2);
                addMeshAttr("aFog", 1, 0, 3);

                SceGxmVertexStream streams[2] {};
                streams[0].stride = sizeof(GpuMeshVertex);
                streams[0].indexSource = SCE_GXM_INDEX_SOURCE_INDEX_32BIT;
                streams[1].stride = 0;
                streams[1].indexSource = SCE_GXM_INDEX_SOURCE_INDEX_32BIT;

                if (sceGxmShaderPatcherCreateVertexProgram(gxmPatcher, vertPatcherId[idx], attrs, attrCount, streams, 2, &vertPrograms[idx]) < 0) {
                    return false;
                }
            } else {
                auto addAttr = [&](const char* name, unsigned short offset, unsigned char count) {
                    const SceGxmProgramParameter* p = sceGxmProgramFindParameterByName(prog, name);
                    if (p) {
                        attrs[attrCount].streamIndex = 0;
                        attrs[attrCount].offset = offset;
                        attrs[attrCount].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
                        attrs[attrCount].componentCount = count;
                        attrs[attrCount].regIndex = static_cast<unsigned short>(sceGxmProgramParameterGetResourceIndex(p));
                        attrCount++;
                    }
                };
                addAttr("aPosition", static_cast<unsigned short>(offsetof(GLVertex, x)), 3);
                addAttr("aUV", static_cast<unsigned short>(offsetof(GLVertex, u)), 2);
                addAttr("aLightUV", static_cast<unsigned short>(offsetof(GLVertex, lu)), 2);
                addAttr("aColor", static_cast<unsigned short>(offsetof(GLVertex, r)), 4);
                addAttr("aNormal", static_cast<unsigned short>(offsetof(GLVertex, nx)), 3);
                addAttr("aFog", static_cast<unsigned short>(offsetof(GLVertex, fogR)), 3);

                SceGxmVertexStream stream {};
                stream.stride = sizeof(GLVertex);
                stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_32BIT;

                if (sceGxmShaderPatcherCreateVertexProgram(gxmPatcher, vertPatcherId[idx], attrs, attrCount, &stream, 1, &vertPrograms[idx]) < 0) {
                    return false;
                }
            }

            VertexUniformParams& vp = vertParams[idx];
            vp.uViewProj = sceGxmProgramFindParameterByName(prog, "uViewProj");
            vp.uPan = sceGxmProgramFindParameterByName(prog, "uPan");
            vp.uScale = sceGxmProgramFindParameterByName(prog, "uScale");
            vp.uFullbright = sceGxmProgramFindParameterByName(prog, "uFullbright");
            vp.uTint = sceGxmProgramFindParameterByName(prog, "uTint");
            vp.uEye = sceGxmProgramFindParameterByName(prog, "uEye");
            vp.uForward = sceGxmProgramFindParameterByName(prog, "uForward");
            vp.uDetailDistance = sceGxmProgramFindParameterByName(prog, "uDetailDistance");
            vp.uModelOrigin = sceGxmProgramFindParameterByName(prog, "uModelOrigin");
            vp.uModelX = sceGxmProgramFindParameterByName(prog, "uModelX");
            vp.uModelY = sceGxmProgramFindParameterByName(prog, "uModelY");
            vp.uModelZ = sceGxmProgramFindParameterByName(prog, "uModelZ");
            vp.uAmbient = sceGxmProgramFindParameterByName(prog, "uAmbient");
            vp.uMeshParams = sceGxmProgramFindParameterByName(prog, "uMeshParams");
            vp.uMeshLightCount = sceGxmProgramFindParameterByName(prog, "uMeshLightCount");
            vp.uMeshLightPos[0] = sceGxmProgramFindParameterByName(prog, "uMeshLightPos0");
            vp.uMeshLightPos[1] = sceGxmProgramFindParameterByName(prog, "uMeshLightPos1");
            vp.uMeshLightPos[2] = sceGxmProgramFindParameterByName(prog, "uMeshLightPos2");
            vp.uMeshLightPos[3] = sceGxmProgramFindParameterByName(prog, "uMeshLightPos3");
            vp.uMeshLightColor[0] = sceGxmProgramFindParameterByName(prog, "uMeshLightColor0");
            vp.uMeshLightColor[1] = sceGxmProgramFindParameterByName(prog, "uMeshLightColor1");
            vp.uMeshLightColor[2] = sceGxmProgramFindParameterByName(prog, "uMeshLightColor2");
            vp.uMeshLightColor[3] = sceGxmProgramFindParameterByName(prog, "uMeshLightColor3");
            vp.uMeshLightSpot[0] = sceGxmProgramFindParameterByName(prog, "uMeshLightSpot0");
            vp.uMeshLightSpot[1] = sceGxmProgramFindParameterByName(prog, "uMeshLightSpot1");
            vp.uMeshLightSpot[2] = sceGxmProgramFindParameterByName(prog, "uMeshLightSpot2");
            vp.uMeshLightSpot[3] = sceGxmProgramFindParameterByName(prog, "uMeshLightSpot3");
            return true;
        }

        bool initClearAndBlitShaders()
        {
            // Clear shader
            const auto* cv = reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaClearVert_gxp);
            const auto* cf = reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaClearFrag_gxp);
            if (sceGxmShaderPatcherRegisterProgram(gxmPatcher, cv, &clearVertId) < 0) {
                return false;
            }
            if (sceGxmShaderPatcherRegisterProgram(gxmPatcher, cf, &clearFragId) < 0) {
                return false;
            }
            const SceGxmProgramParameter* cPos = sceGxmProgramFindParameterByName(cv, "aPos");
            SceGxmVertexAttribute cAttr {};
            cAttr.streamIndex = 0;
            cAttr.offset = 0;
            cAttr.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            cAttr.componentCount = 3;
            cAttr.regIndex = static_cast<unsigned short>(sceGxmProgramParameterGetResourceIndex(cPos));
            SceGxmVertexStream cStream {};
            cStream.stride = 12;
            cStream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_32BIT;
            if (sceGxmShaderPatcherCreateVertexProgram(gxmPatcher, clearVertId, &cAttr, 1, &cStream, 1, &clearVertProg) < 0) {
                return false;
            }
            SceGxmBlendInfo biColor = makeBlendInfo(BlendMode::Opaque, true);
            SceGxmBlendInfo biNoColor = makeBlendInfo(BlendMode::Opaque, false);
            if (sceGxmShaderPatcherCreateFragmentProgram(gxmPatcher, clearFragId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                    SCE_GXM_MULTISAMPLE_NONE, &biColor, cv, &clearFragColorProg) < 0) {
                return false;
            }
            if (sceGxmShaderPatcherCreateFragmentProgram(gxmPatcher, clearFragId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                    SCE_GXM_MULTISAMPLE_NONE, &biNoColor, cv, &clearFragDepthOnlyProg) < 0) {
                return false;
            }
            clearColorParam = sceGxmProgramFindParameterByName(cf, "uClearColor");

            // Blit shader
            const auto* bv = reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaBlitVert_gxp);
            const auto* bf = reinterpret_cast<const SceGxmProgram*>(vita_gxp::vitaBlitFrag_gxp);
            if (sceGxmShaderPatcherRegisterProgram(gxmPatcher, bv, &blitVertId) < 0) {
                return false;
            }
            if (sceGxmShaderPatcherRegisterProgram(gxmPatcher, bf, &blitFragId) < 0) {
                return false;
            }
            blitGammaParam = sceGxmProgramFindParameterByName(bf, "uGamma");
            const SceGxmProgramParameter* bPos = sceGxmProgramFindParameterByName(bv, "aPos");
            const SceGxmProgramParameter* bUv = sceGxmProgramFindParameterByName(bv, "aUV");
            SceGxmVertexAttribute bAttrs[2] {};
            bAttrs[0].streamIndex = 0;
            bAttrs[0].offset = 0;
            bAttrs[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            bAttrs[0].componentCount = 2;
            bAttrs[0].regIndex = static_cast<unsigned short>(sceGxmProgramParameterGetResourceIndex(bPos));
            bAttrs[1].streamIndex = 0;
            bAttrs[1].offset = 8;
            bAttrs[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            bAttrs[1].componentCount = 2;
            bAttrs[1].regIndex = static_cast<unsigned short>(sceGxmProgramParameterGetResourceIndex(bUv));
            SceGxmVertexStream bStream {};
            bStream.stride = sizeof(BlitVertex);
            bStream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_32BIT;
            if (sceGxmShaderPatcherCreateVertexProgram(gxmPatcher, blitVertId, bAttrs, 2, &bStream, 1, &blitVertProg) < 0) {
                return false;
            }
            if (sceGxmShaderPatcherCreateFragmentProgram(gxmPatcher, blitFragId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                    SCE_GXM_MULTISAMPLE_NONE, &biColor, bv, &blitFragProg) < 0) {
                return false;
            }
            return true;
        }
    }

    bool initialize()
    {
        if (initialized) {
            return true;
        }

        SceGxmInitializeParams initParams {};
        initParams.flags = 0;
        initParams.displayQueueMaxPendingCount = DisplayBufferCount - 1;
        initParams.displayQueueCallback = displayCallback;
        initParams.displayQueueCallbackDataSize = sizeof(DisplayCallbackData);
        initParams.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
        if (sceGxmInitialize(&initParams) < 0) {
            std::fprintf(stderr, "[GXM] sceGxmInitialize failed\n");
            return false;
        }

        // Ring buffers (512KB VDM ring for native 960x544 510-tile scenes like Liberty Island)
        if (!vdmRingMem.alloc("gxm_vdm", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 512 * 1024, 4096, 1) ||
            !vertexRingMem.alloc("gxm_vtx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4 * 1024 * 1024, 4096, 1) ||
            !fragmentRingMem.alloc("gxm_frg", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 2 * 1024 * 1024, 4096, 1) ||
            !fragmentUsseRingMem.alloc("gxm_fusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 2 * 1024 * 1024, 4096, 3)) {
            std::fprintf(stderr, "[GXM] ring buffer alloc failed\n");
            return false;
        }

        contextHostMem = std::malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
        SceGxmContextParams ctxParams {};
        ctxParams.hostMem = contextHostMem;
        ctxParams.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
        ctxParams.vdmRingBufferMem = vdmRingMem.base;
        ctxParams.vdmRingBufferMemSize = vdmRingMem.size;
        ctxParams.vertexRingBufferMem = vertexRingMem.base;
        ctxParams.vertexRingBufferMemSize = vertexRingMem.size;
        ctxParams.fragmentRingBufferMem = fragmentRingMem.base;
        ctxParams.fragmentRingBufferMemSize = fragmentRingMem.size;
        ctxParams.fragmentUsseRingBufferMem = fragmentUsseRingMem.base;
        ctxParams.fragmentUsseRingBufferMemSize = fragmentUsseRingMem.size;
        ctxParams.fragmentUsseRingBufferOffset = fragmentUsseRingMem.usseOffset;
        if (sceGxmCreateContext(&ctxParams, &gxmCtx) < 0) {
            std::fprintf(stderr, "[GXM] sceGxmCreateContext failed\n");
            return false;
        }

        // Display render target (960x544)
        SceGxmRenderTargetParams dispRtParams {};
        dispRtParams.flags = 0;
        dispRtParams.width = DisplayWidth;
        dispRtParams.height = DisplayHeight;
        dispRtParams.scenesPerFrame = 2;
        dispRtParams.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        dispRtParams.multisampleLocations = 0;
        dispRtParams.driverMemBlock = -1;
        if (sceGxmCreateRenderTarget(&dispRtParams, &displayRT) < 0) {
            std::fprintf(stderr, "[GXM] displayRT failed\n");
            return false;
        }

        for (int i = 0; i < DisplayBufferCount; i++) {
            size_t fbBytes = static_cast<size_t>(DisplayStride) * DisplayHeight * 4;
            if (!displayColorMem[i].alloc("gxm_disp_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, fbBytes, 256 * 1024, 1)) {
                std::fprintf(stderr, "[GXM] displayColorMem[%d] failed\n", i);
                return false;
            }
            std::memset(displayColorMem[i].base, 0, fbBytes);
            sceGxmColorSurfaceInit(&displayColorSurface[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8,
                SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, DisplayWidth, DisplayHeight, DisplayStride,
                displayColorMem[i].base);
            sceGxmSyncObjectCreate(&displaySync[i]);
        }

        const unsigned int dispDepthW = static_cast<unsigned int>(alignUp(DisplayWidth, SCE_GXM_TILE_SIZEX));
        const unsigned int dispDepthH = static_cast<unsigned int>(alignUp(DisplayHeight, SCE_GXM_TILE_SIZEY));
        if (!displayDepthMem.alloc("gxm_disp_ds", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                static_cast<size_t>(dispDepthW) * dispDepthH * 4, 256 * 1024, 1)) {
            std::fprintf(stderr, "[GXM] displayDepthMem failed\n");
            return false;
        }
        sceGxmDepthStencilSurfaceInit(&displayDepthSurface, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
            SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dispDepthW, displayDepthMem.base, nullptr);
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&displayDepthSurface, 1.0f);
        sceGxmDepthStencilSurfaceSetForceLoadMode(&displayDepthSurface, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
        sceGxmDepthStencilSurfaceSetForceStoreMode(&displayDepthSurface, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);

        // Pre-allocate offscreen 3D scene CDRAM at max offscreen preset (720x408) so runtime switching
        // between 640x368, 720x408, and 960x544 (DirectToDisplay) never reallocates CDRAM.
        for (int i = 0; i < DisplayBufferCount; i++) {
            size_t offBytes = static_cast<size_t>(MaxOffscreenStride) * MaxOffscreenHeight * 4;
            if (!offscreenColorMem[i].alloc("gxm_scene_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, offBytes, 256 * 1024, 1)) {
                std::fprintf(stderr, "[GXM] offscreenColorMem[%d] failed\n", i);
                return false;
            }
            std::memset(offscreenColorMem[i].base, 0, offBytes);
        }
        const unsigned int maxOffDepthW = static_cast<unsigned int>(alignUp(MaxOffscreenWidth, SCE_GXM_TILE_SIZEX));
        const unsigned int maxOffDepthH = static_cast<unsigned int>(alignUp(MaxOffscreenHeight, SCE_GXM_TILE_SIZEY));
        if (!offscreenDepthMem.alloc("gxm_scene_ds", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                static_cast<size_t>(maxOffDepthW) * maxOffDepthH * 4, 256 * 1024, 1)) {
            std::fprintf(stderr, "[GXM] offscreenDepthMem failed\n");
            return false;
        }
        if (!curDirectToDisplay) {
            if (!configureOffscreenTarget(curSceneWidth, curSceneHeight)) {
                return false;
            }
        }

        // Shader patcher
        if (!patcherBufferMem.alloc("gxm_sp_buf", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 1024 * 1024, 4096, 1) ||
            !patcherVertexUsseMem.alloc("gxm_sp_vusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 512 * 1024, 4096, 2) ||
            !patcherFragmentUsseMem.alloc("gxm_sp_fusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 512 * 1024, 4096, 3)) {
            std::fprintf(stderr, "[GXM] shader patcher mem alloc failed\n");
            return false;
        }
        SceGxmShaderPatcherParams spParams {};
        spParams.userData = nullptr;
        spParams.hostAllocCallback = patcherHostAlloc;
        spParams.hostFreeCallback = patcherHostFree;
        spParams.bufferAllocCallback = nullptr;
        spParams.bufferFreeCallback = nullptr;
        spParams.bufferMem = patcherBufferMem.base;
        spParams.bufferMemSize = patcherBufferMem.size;
        spParams.vertexUsseAllocCallback = nullptr;
        spParams.vertexUsseFreeCallback = nullptr;
        spParams.vertexUsseMem = patcherVertexUsseMem.base;
        spParams.vertexUsseMemSize = patcherVertexUsseMem.size;
        spParams.vertexUsseOffset = patcherVertexUsseMem.usseOffset;
        spParams.fragmentUsseAllocCallback = nullptr;
        spParams.fragmentUsseFreeCallback = nullptr;
        spParams.fragmentUsseMem = patcherFragmentUsseMem.base;
        spParams.fragmentUsseMemSize = patcherFragmentUsseMem.size;
        spParams.fragmentUsseOffset = patcherFragmentUsseMem.usseOffset;
        if (sceGxmShaderPatcherCreate(&spParams, &gxmPatcher) < 0) {
            std::fprintf(stderr, "[GXM] sceGxmShaderPatcherCreate failed\n");
            return false;
        }

        // GPU pools: CDRAM (try 88 -> 76 -> 64 MB) + LPDDR (32 -> 24 MB)
        if (!cdramPool.init("gxm_cdram_pool", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 88 * 1024 * 1024, 256 * 1024) &&
            !cdramPool.init("gxm_cdram_pool", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 76 * 1024 * 1024, 256 * 1024) &&
            !cdramPool.init("gxm_cdram_pool", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 64 * 1024 * 1024, 256 * 1024)) {
            std::fprintf(stderr, "[GXM] cdramPool init failed\n");
            return false;
        }
        if (!lpddrPool.init("gxm_lpddr_pool", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 32 * 1024 * 1024, 4096) &&
            !lpddrPool.init("gxm_lpddr_pool", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 20 * 1024 * 1024, 4096)) {
            std::fprintf(stderr, "[GXM] lpddrPool init failed\n");
            return false;
        }

        // Triple-buffered dynamic vertex & index rings
        for (int i = 0; i < DisplayBufferCount; i++) {
            if (!frameVertexRing[i].alloc("gxm_dyn_vtx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, FrameVertexRingSize, 4096, 1)) {
                std::fprintf(stderr, "[GXM] frameVertexRing[%d] failed\n", i);
                return false;
            }
            if (!frameIndexRing[i].alloc("gxm_dyn_idx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, FrameIndexRingSize, 4096, 1)) {
                std::fprintf(stderr, "[GXM] frameIndexRing[%d] failed\n", i);
                return false;
            }
        }

        // Shared identity index buffer (131,072 * uint32_t)
        if (!identityIndexMem.alloc("gxm_id_idx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, MaxIdentityIndices * sizeof(uint32_t), 4096, 1)) {
            std::fprintf(stderr, "[GXM] identityIndexMem failed\n");
            return false;
        }
        auto* idIdx = static_cast<uint32_t*>(identityIndexMem.base);
        for (uint32_t i = 0; i < MaxIdentityIndices; i++) {
            idIdx[i] = i;
        }

        // Static fullscreen blit quad vertices
        if (!utilVertexMem.alloc("gxm_util_vtx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4096, 4096, 1)) {
            return false;
        }
        blitQuadVerts = static_cast<BlitVertex*>(utilVertexMem.base);
        // NDC (-1,1)=top-left -> UV (0,0), (1,1)=top-right -> UV (1,0), (-1,-1)=bottom-left -> UV (0,1), (1,-1)=bottom-right -> UV (1,1)
        blitQuadVerts[0] = { -1.0f,  1.0f, 0.0f, 0.0f };
        blitQuadVerts[1] = {  1.0f,  1.0f, 1.0f, 0.0f };
        blitQuadVerts[2] = { -1.0f, -1.0f, 0.0f, 1.0f };
        blitQuadVerts[3] = {  1.0f,  1.0f, 1.0f, 0.0f };
        blitQuadVerts[4] = {  1.0f, -1.0f, 1.0f, 1.0f };
        blitQuadVerts[5] = { -1.0f, -1.0f, 0.0f, 1.0f };

        // Register uber vertex programs
        for (int i = 0; i < 3; i++) {
            if (!initUberVertexProgram(i)) {
                std::fprintf(stderr, "[GXM] initUberVertexProgram(%d) failed\n", i);
                return false;
            }
        }

        // Register uber fragment programs & cache uniform parameter handles
        for (int32_t v = 0; v < ProgramVariantCount; v++) {
            const SceGxmProgram* fp = fragGxpForVariant(v);
            if (sceGxmShaderPatcherRegisterProgram(gxmPatcher, fp, &fragPatcherId[v]) < 0) {
                std::fprintf(stderr, "[GXM] register frag %d failed\n", v);
                return false;
            }
            FragmentUniformParams& fup = fragParams[v];
            fup.uTextured = sceGxmProgramFindParameterByName(fp, "uTextured");
            fup.uHasLightmap = sceGxmProgramFindParameterByName(fp, "uHasLightmap");
            fup.uIsFog = sceGxmProgramFindParameterByName(fp, "uIsFog");
            fup.uTint = sceGxmProgramFindParameterByName(fp, "uTint");
            fup.uLightCount = sceGxmProgramFindParameterByName(fp, "uLightCount");
            fup.uLightPosition = sceGxmProgramFindParameterByName(fp, "uLightPosition");
            fup.uLightColor = sceGxmProgramFindParameterByName(fp, "uLightColor");
            fup.uLightDirection = sceGxmProgramFindParameterByName(fp, "uLightDirection");
        }

        if (!initClearAndBlitShaders()) {
            std::fprintf(stderr, "[GXM] initClearAndBlitShaders failed\n");
            return false;
        }

        // Prime display with black frame
        DisplayCallbackData cb { displayColorMem[0].base };
        sceGxmDisplayQueueAddEntry(displaySync[0], displaySync[0], &cb);
        frontBufferIndex = 0;
        backBufferIndex = 1;
        frameVertexOffset = 0;
        activeScene = ActiveScene::None;
        displaySceneUsedThisFrame = false;
        initialized = true;
        return true;
    }

    void shutdown()
    {
        if (!initialized) {
            return;
        }
        endCurrentScene();
        sceGxmDisplayQueueFinish();
        sceGxmFinish(gxmCtx);
        if (gxmPatcher) {
            sceGxmShaderPatcherDestroy(gxmPatcher);
            gxmPatcher = nullptr;
        }
        if (offscreenRT) {
            sceGxmDestroyRenderTarget(offscreenRT);
            offscreenRT = nullptr;
        }
        if (displayRT) {
            sceGxmDestroyRenderTarget(displayRT);
            displayRT = nullptr;
        }
        for (int i = 0; i < DisplayBufferCount; i++) {
            if (displaySync[i]) {
                sceGxmSyncObjectDestroy(displaySync[i]);
                displaySync[i] = nullptr;
            }
            displayColorMem[i].free();
            offscreenColorMem[i].free();
            frameVertexRing[i].free();
            frameIndexRing[i].free();
        }
        displayDepthMem.free();
        offscreenDepthMem.free();
        identityIndexMem.free();
        utilVertexMem.free();
        cdramPool.destroy();
        lpddrPool.destroy();
        patcherBufferMem.free();
        patcherVertexUsseMem.free();
        patcherFragmentUsseMem.free();
        if (gxmCtx) {
            sceGxmDestroyContext(gxmCtx);
            gxmCtx = nullptr;
        }
        std::free(contextHostMem);
        contextHostMem = nullptr;
        vdmRingMem.free();
        vertexRingMem.free();
        fragmentRingMem.free();
        fragmentUsseRingMem.free();
        sceGxmTerminate();
        initialized = false;
    }

    SceGxmContext* context() { return gxmCtx; }
    SceGxmShaderPatcher* shaderPatcher() { return gxmPatcher; }
    uint64_t frameIndex() { return currentFrame; }

    void* allocGpu(size_t size, size_t alignment, bool preferCdram)
    {
        auto tryAlloc = [&]() -> void* {
            std::lock_guard<std::mutex> lock(poolMutex);
            if (preferCdram) {
                if (void* p = cdramPool.alloc(size, alignment)) {
                    return p;
                }
                return lpddrPool.alloc(size, alignment);
            }
            if (void* p = lpddrPool.alloc(size, alignment)) {
                return p;
            }
            return cdramPool.alloc(size, alignment);
        };
        if (void* p = tryAlloc()) {
            return p;
        }
        // Pool full or fragmented with pending deferred frees: wait for GPU idle and reclaim all deferred blocks
        drainDeferredFrees();
        return tryAlloc();
    }

    void freeGpuDeferred(void* ptr)
    {
        if (!ptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(poolMutex);
        deferredFrees.push_back({ ptr, currentFrame });
    }

    void drainDeferredFrees()
    {
        if (!initialized) {
            return;
        }
        bool hasPending = false;
        {
            std::lock_guard<std::mutex> lock(poolMutex);
            hasPending = !deferredFrees.empty();
        }
        if (!hasPending) {
            return;
        }
        endCurrentScene();
        sceGxmFinish(gxmCtx);
        std::lock_guard<std::mutex> lock(poolMutex);
        for (const DeferredFree& df : deferredFrees) {
            if (cdramPool.owns(df.ptr)) {
                cdramPool.free(df.ptr);
            } else if (lpddrPool.owns(df.ptr)) {
                lpddrPool.free(df.ptr);
            }
        }
        deferredFrees.clear();
    }

    void* allocFrameVertices(size_t bytes)
    {
        size_t aligned = alignUp(bytes, 16);
        size_t off = frameVertexOffset.fetch_add(aligned, std::memory_order_relaxed);
        if (off + aligned > FrameVertexRingSize) {
            return nullptr;
        }
        return static_cast<uint8_t*>(frameVertexRing[backBufferIndex].base) + off;
    }

    uint32_t* allocFrameIndices(uint32_t count)
    {
        size_t bytes = alignUp(static_cast<size_t>(count) * sizeof(uint32_t), 16);
        if (frameIndexOffset + bytes > FrameIndexRingSize) {
            return nullptr;
        }
        auto* ptr = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(frameIndexRing[backBufferIndex].base) + frameIndexOffset);
        frameIndexOffset += bytes;
        return ptr;
    }

    const uint32_t* identityIndexBuffer()
    {
        return static_cast<const uint32_t*>(identityIndexMem.base);
    }

    const void* zeroVertexStream()
    {
        static void* zeroBuf = nullptr;
        if (!zeroBuf) {
            zeroBuf = allocGpu(16, 16, false);
            if (zeroBuf) {
                std::memset(zeroBuf, 0, 16);
            }
        }
        return zeroBuf;
    }

    int sceneWidth()
    {
        return curSceneWidth;
    }

    int sceneHeight()
    {
        return curSceneHeight;
    }

    bool isDirectToDisplay()
    {
        return curDirectToDisplay;
    }

    void setSceneResolution(int width, int height)
    {
        static_cast<void>(height);
        int w = 720;
        int h = 408;
        // Always route 3D through offscreenRT -> blitOffscreenToDisplay() so the in-game gamma/brightness
        // curve (uGamma) works identically across all three presets (640x368, 720x408, and 960x544).
        const bool direct = false;
        if (width >= 840) {
            w = DisplayWidth;
            h = DisplayHeight;
        } else if (width >= 680) {
            w = 720;
            h = 408;
        } else {
            w = 640;
            h = 368;
        }
        if (w == curSceneWidth && h == curSceneHeight && direct == curDirectToDisplay) {
            return;
        }
        if (gxmCtx) {
            endCurrentScene();
            sceGxmFinish(gxmCtx);
            if (!direct) {
                if (!configureOffscreenTarget(w, h)) {
                    return;
                }
            }
        }
        curSceneWidth = w;
        curSceneHeight = h;
        curSceneStride = w;
        curDirectToDisplay = direct;
    }

    void beginOffscreenScene()
    {
        if (curDirectToDisplay) {
            beginDisplayScene();
            return;
        }
        if (activeScene == ActiveScene::Offscreen) {
            return;
        }
        endCurrentScene();
        sceGxmBeginScene(gxmCtx, 0, offscreenRT, nullptr, nullptr, nullptr,
            &offscreenColorSurface[backBufferIndex], &offscreenDepthSurface);
        activeScene = ActiveScene::Offscreen;
        applyViewportAndScissor();
        applyDepthAndCull();
    }

    void beginDisplayScene()
    {
        if (activeScene == ActiveScene::Display) {
            return;
        }
        endCurrentScene();
        sceGxmBeginScene(gxmCtx, 0, displayRT, nullptr, nullptr, displaySync[backBufferIndex],
            &displayColorSurface[backBufferIndex], &displayDepthSurface);
        activeScene = ActiveScene::Display;
        displaySceneUsedThisFrame = true;
        applyViewportAndScissor();
        applyDepthAndCull();
    }

    void endCurrentScene()
    {
        if (activeScene != ActiveScene::None) {
            sceGxmEndScene(gxmCtx, nullptr, nullptr);
            activeScene = ActiveScene::None;
        }
    }

    bool inOffscreenScene()
    {
        return activeScene == ActiveScene::Offscreen;
    }

    int currentTargetWidth()
    {
        return activeScene == ActiveScene::Offscreen ? curSceneWidth : DisplayWidth;
    }

    int currentTargetHeight()
    {
        return activeScene == ActiveScene::Offscreen ? curSceneHeight : DisplayHeight;
    }

    void setActiveDepthState(bool test, bool write, DepthFunc func)
    {
        stDepthTest = test;
        stDepthWrite = write;
        stDepthFunc = func;
        applyDepthAndCull();
    }

    void setActiveCullState(bool enabled, bool frontClockwise)
    {
        stCullEnabled = enabled;
        stFrontClockwise = frontClockwise;
        applyDepthAndCull();
    }

    void setActiveViewport(int x, int y, int w, int h, float nearRange, float farRange)
    {
        stVpX = x;
        stVpY = y;
        stVpW = w;
        stVpH = h;
        stVpNear = nearRange;
        stVpFar = farRange;
        applyViewportAndScissor();
    }

    void setActiveScissor(bool enabled, int x, int y, int w, int h)
    {
        stScissorEnabled = enabled;
        stScX = x;
        stScY = y;
        stScW = w;
        stScH = h;
        applyViewportAndScissor();
    }

    void applyViewportAndScissor()
    {
        if (!gxmCtx || activeScene == ActiveScene::None) {
            return;
        }
        int fbW = currentTargetWidth();
        int fbH = currentTargetHeight();

        float xScale = static_cast<float>(stVpW) * 0.5f;
        float xOffset = static_cast<float>(stVpX) + xScale;
        float yScale = -static_cast<float>(stVpH) * 0.5f;
        float yOffset = static_cast<float>(fbH - stVpY) + yScale;
        float zScale = stVpFar - stVpNear;
        float zOffset = stVpNear;
        sceGxmSetViewport(gxmCtx, xOffset, xScale, yOffset, yScale, zOffset, zScale);

        if (stScissorEnabled) {
            int xMin = std::clamp(stScX, 0, fbW - 1);
            int xMax = std::clamp(stScX + stScW - 1, xMin, fbW - 1);
            int yMin = std::clamp(fbH - (stScY + stScH), 0, fbH - 1);
            int yMax = std::clamp(fbH - stScY - 1, yMin, fbH - 1);
            if (stScW <= 0 || stScH <= 0) {
                sceGxmSetRegionClip(gxmCtx, SCE_GXM_REGION_CLIP_ALL, 0, 0, static_cast<unsigned int>(fbW - 1), static_cast<unsigned int>(fbH - 1));
            } else {
                sceGxmSetRegionClip(gxmCtx, SCE_GXM_REGION_CLIP_OUTSIDE,
                    static_cast<unsigned int>(xMin), static_cast<unsigned int>(yMin),
                    static_cast<unsigned int>(xMax), static_cast<unsigned int>(yMax));
            }
        } else {
            sceGxmSetRegionClip(gxmCtx, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0,
                static_cast<unsigned int>(fbW - 1), static_cast<unsigned int>(fbH - 1));
        }
    }

    void applyDepthAndCull()
    {
        if (!gxmCtx || activeScene == ActiveScene::None) {
            return;
        }
        SceGxmDepthFunc df = SCE_GXM_DEPTH_FUNC_ALWAYS;
        if (stDepthTest) {
            switch (stDepthFunc) {
            case DepthFunc::LessEqual: df = SCE_GXM_DEPTH_FUNC_LESS_EQUAL; break;
            case DepthFunc::Equal: df = SCE_GXM_DEPTH_FUNC_EQUAL; break;
            case DepthFunc::Always: df = SCE_GXM_DEPTH_FUNC_ALWAYS; break;
            }
        }
        sceGxmSetFrontDepthFunc(gxmCtx, df);
        sceGxmSetBackDepthFunc(gxmCtx, df);
        SceGxmDepthWriteMode dw = stDepthWrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
        sceGxmSetFrontDepthWriteEnable(gxmCtx, dw);
        sceGxmSetBackDepthWriteEnable(gxmCtx, dw);

        SceGxmCullMode cm = SCE_GXM_CULL_NONE;
        if (stCullEnabled) {
            cm = stFrontClockwise ? SCE_GXM_CULL_CCW : SCE_GXM_CULL_CW;
        }
        sceGxmSetCullMode(gxmCtx, cm);
    }

    void clear(bool color, bool depth, float depthValue)
    {
        if (!color && !depth) {
            return;
        }
        if (activeScene == ActiveScene::None) {
            beginDisplayScene();
        }
        float* verts = static_cast<float*>(allocFrameVertices(9 * sizeof(float)));
        if (!verts) {
            return;
        }
        float z = std::clamp(depthValue, 0.0f, 1.0f);
        verts[0] = -1.0f; verts[1] = -1.0f; verts[2] = z;
        verts[3] =  3.0f; verts[4] = -1.0f; verts[5] = z;
        verts[6] = -1.0f; verts[7] =  3.0f; verts[8] = z;

        int fbW = currentTargetWidth();
        int fbH = currentTargetHeight();
        sceGxmSetViewport(gxmCtx, fbW * 0.5f, fbW * 0.5f, fbH * 0.5f, -fbH * 0.5f, 0.0f, 1.0f);
        sceGxmSetCullMode(gxmCtx, SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetBackDepthFunc(gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        SceGxmDepthWriteMode dw = depth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
        sceGxmSetFrontDepthWriteEnable(gxmCtx, dw);
        sceGxmSetBackDepthWriteEnable(gxmCtx, dw);
        sceGxmSetFrontPolygonMode(gxmCtx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
        sceGxmSetBackPolygonMode(gxmCtx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
        sceGxmSetFrontDepthBias(gxmCtx, 0, 0);
        sceGxmSetBackDepthBias(gxmCtx, 0, 0);

        sceGxmSetVertexProgram(gxmCtx, clearVertProg);
        sceGxmSetFragmentProgram(gxmCtx, color ? clearFragColorProg : clearFragDepthOnlyProg);
        if (color && clearColorParam) {
            void* fragUniform = nullptr;
            sceGxmReserveFragmentDefaultUniformBuffer(gxmCtx, &fragUniform);
            static constexpr float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            sceGxmSetUniformDataF(fragUniform, clearColorParam, 0, 4, black);
        }
        sceGxmSetVertexStream(gxmCtx, 0, verts);
        sceGxmDraw(gxmCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, identityIndexBuffer(), 3);

        // Restore caller state
        applyViewportAndScissor();
        applyDepthAndCull();
    }

    void setGammaExponent(float exponent)
    {
        blitGammaExponent = std::clamp(exponent, 0.2f, 2.5f);
    }

    void blitOffscreenToDisplay()
    {
        if (curDirectToDisplay) {
            beginDisplayScene();
            return;
        }
        beginDisplayScene();
        sceGxmSetViewport(gxmCtx, DisplayWidth * 0.5f, DisplayWidth * 0.5f, DisplayHeight * 0.5f, -DisplayHeight * 0.5f, 0.0f, 1.0f);
        sceGxmSetRegionClip(gxmCtx, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0, DisplayWidth - 1, DisplayHeight - 1);
        sceGxmSetCullMode(gxmCtx, SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetBackDepthFunc(gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(gxmCtx, SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetBackDepthWriteEnable(gxmCtx, SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetFrontPolygonMode(gxmCtx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
        sceGxmSetBackPolygonMode(gxmCtx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);

        sceGxmSetVertexProgram(gxmCtx, blitVertProg);
        sceGxmSetFragmentProgram(gxmCtx, blitFragProg);
        if (blitGammaParam) {
            void* fbuf = nullptr;
            if (sceGxmReserveFragmentDefaultUniformBuffer(gxmCtx, &fbuf) == SCE_OK && fbuf) {
                sceGxmSetUniformDataF(fbuf, blitGammaParam, 0, 1, &blitGammaExponent);
            }
        }
        sceGxmSetFragmentTexture(gxmCtx, 0, &offscreenColorTex[backBufferIndex]);
        sceGxmSetVertexStream(gxmCtx, 0, blitQuadVerts);
        sceGxmDraw(gxmCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, identityIndexBuffer(), 6);

        applyViewportAndScissor();
        applyDepthAndCull();
    }

    void readDisplayPixels(int width, int height, uint8_t* rgba)
    {
        if (!rgba || width <= 0 || height <= 0) {
            return;
        }
        endCurrentScene();
        sceGxmFinish(gxmCtx);
        const auto* src = static_cast<const uint8_t*>(displayColorMem[frontBufferIndex].base);
        int copyW = std::min(width, DisplayWidth);
        int copyH = std::min(height, DisplayHeight);
        // OpenGL readPixels is bottom-up
        for (int y = 0; y < copyH; y++) {
            int srcY = copyH - 1 - y;
            std::memcpy(rgba + static_cast<size_t>(y) * width * 4,
                src + static_cast<size_t>(srcY) * DisplayStride * 4,
                static_cast<size_t>(copyW) * 4);
        }
    }

    void swapBuffers(bool imeActive)
    {
        if (!initialized) {
            return;
        }
        if (!displaySceneUsedThisFrame) {
            beginDisplayScene();
        }
        endCurrentScene();

        if (imeActive) {
            SceCommonDialogUpdateParam updateParam {};
            updateParam.renderTarget.colorFormat = SCE_GXM_COLOR_FORMAT_A8B8G8R8;
            updateParam.renderTarget.surfaceType = SCE_GXM_COLOR_SURFACE_LINEAR;
            updateParam.renderTarget.width = DisplayWidth;
            updateParam.renderTarget.height = DisplayHeight;
            updateParam.renderTarget.strideInPixels = DisplayStride;
            updateParam.renderTarget.colorSurfaceData = displayColorMem[backBufferIndex].base;
            updateParam.renderTarget.depthSurfaceData = displayDepthMem.base;
            updateParam.displaySyncObject = displaySync[backBufferIndex];
            sceCommonDialogUpdate(&updateParam);
        }

        sceGxmPadHeartbeat(&displayColorSurface[backBufferIndex], displaySync[backBufferIndex]);

        DisplayCallbackData cb { displayColorMem[backBufferIndex].base };
        sceGxmDisplayQueueAddEntry(displaySync[frontBufferIndex], displaySync[backBufferIndex], &cb);

        frontBufferIndex = backBufferIndex;
        backBufferIndex = (backBufferIndex + 1) % DisplayBufferCount;
        currentFrame++;
        frameVertexOffset.store(0, std::memory_order_relaxed);
        frameIndexOffset = 0;
        displaySceneUsedThisFrame = false;

        flushDeferredFrees();
    }

    namespace {
        inline uint32_t rgba32(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255)
        {
            return static_cast<uint32_t>(r)
                | (static_cast<uint32_t>(g) << 8)
                | (static_cast<uint32_t>(b) << 16)
                | (static_cast<uint32_t>(a) << 24);
        }

        // Compact 5x7 uppercase/numeric/punctuation bitmap font (7 rows, MSB = bit 4)
        const uint8_t* loadingGlyph(char c)
        {
            if (c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - ('a' - 'A'));
            }
            static constexpr uint8_t kSpace[7] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
            static constexpr uint8_t kDot[7]   = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C };
            static constexpr uint8_t kDash[7]  = { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 };
            static constexpr uint8_t kColon[7] = { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 };
            static constexpr uint8_t kSlash[7] = { 0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10 };
            static constexpr uint8_t kPct[7]   = { 0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13 };
            static constexpr uint8_t kAmp[7]   = { 0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D };
            static constexpr uint8_t kApos[7]  = { 0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00 };
            static constexpr uint8_t kBang[7]  = { 0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04 };
            static constexpr uint8_t kUnder[7] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F };
            static constexpr uint8_t kDigits[10][7] = {
                { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, // 0
                { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E }, // 1
                { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F }, // 2
                { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E }, // 3
                { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, // 4
                { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E }, // 5
                { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E }, // 6
                { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 }, // 7
                { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, // 8
                { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C }, // 9
            };
            static constexpr uint8_t kLetters[26][7] = {
                { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, // A
                { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E }, // B
                { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E }, // C
                { 0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C }, // D
                { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F }, // E
                { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 }, // F
                { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F }, // G
                { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, // H
                { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, // I
                { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C }, // J
                { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 }, // K
                { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F }, // L
                { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 }, // M
                { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 }, // N
                { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, // O
                { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 }, // P
                { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D }, // Q
                { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 }, // R
                { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E }, // S
                { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 }, // T
                { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, // U
                { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 }, // V
                { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 }, // W
                { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 }, // X
                { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 }, // Y
                { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F }, // Z
            };
            if (c >= 'A' && c <= 'Z') {
                return kLetters[c - 'A'];
            }
            if (c >= '0' && c <= '9') {
                return kDigits[c - '0'];
            }
            switch (c) {
            case '.': return kDot;
            case '-': return kDash;
            case ':': return kColon;
            case '/': return kSlash;
            case '%': return kPct;
            case '&': return kAmp;
            case '\'': return kApos;
            case '!': return kBang;
            case '_': return kUnder;
            default: return kSpace;
            }
        }

        void fillRectFb(uint32_t* fb, int x, int y, int w, int h, uint32_t col)
        {
            int x0 = std::max(0, x);
            int y0 = std::max(0, y);
            int x1 = std::min(DisplayWidth, x + w);
            int y1 = std::min(DisplayHeight, y + h);
            for (int py = y0; py < y1; py++) {
                uint32_t* row = fb + static_cast<size_t>(py) * static_cast<size_t>(DisplayStride);
                for (int px = x0; px < x1; px++) {
                    row[px] = col;
                }
            }
        }

        void drawTextCenteredFb(uint32_t* fb, int centerX, int y, const char* text, int scale, uint32_t col, uint32_t shadowCol)
        {
            if (!text || !text[0]) {
                return;
            }
            int len = static_cast<int>(std::strlen(text));
            int adv = 6 * scale;
            int totalW = len * adv - scale;
            int startX = centerX - totalW / 2;
            for (int i = 0; i < len; i++) {
                const uint8_t* glyph = loadingGlyph(text[i]);
                int gx = startX + i * adv;
                for (int r = 0; r < 7; r++) {
                    uint8_t bits = glyph[r];
                    for (int c = 0; c < 5; c++) {
                        if (bits & (1u << (4 - c))) {
                            if (shadowCol != 0) {
                                fillRectFb(fb, gx + c * scale + 2, y + r * scale + 2, scale, scale, shadowCol);
                            }
                            fillRectFb(fb, gx + c * scale, y + r * scale, scale, scale, col);
                        }
                    }
                }
            }
        }
    }

    void presentLoadingScreen(const char* title, const char* subtitle, float progress)
    {
        if (!initialized) {
            return;
        }
        endCurrentScene();
        sceGxmFinish(gxmCtx);
        sceGxmDisplayQueueFinish();

        uint32_t* fb = static_cast<uint32_t*>(displayColorMem[backBufferIndex].base);
        if (!fb) {
            return;
        }

        // Deep Deus Ex navy-black background with subtle scanlines and faint tech grid
        const uint32_t bgEven = rgba32(5, 11, 20);
        const uint32_t bgOdd  = rgba32(3, 8, 15);
        const uint32_t gridCol = rgba32(9, 24, 38);
        for (int y = 0; y < DisplayHeight; y++) {
            uint32_t* row = fb + static_cast<size_t>(y) * static_cast<size_t>(DisplayStride);
            bool hGrid = (y % 32) == 0;
            uint32_t base = hGrid ? gridCol : ((y & 1) ? bgOdd : bgEven);
            for (int x = 0; x < DisplayWidth; x++) {
                row[x] = (!hGrid && (x % 32) == 0) ? gridCol : base;
            }
        }

        // Centered UNATCO terminal frame
        const int px = 140;
        const int py = 142;
        const int pw = 680;
        const int ph = 260;
        const uint32_t panelBg     = rgba32(8, 20, 34);
        const uint32_t borderCol   = rgba32(28, 108, 142);
        const uint32_t cornerCol   = rgba32(84, 224, 255);
        const uint32_t dividerCol  = rgba32(22, 82, 112);

        fillRectFb(fb, px, py, pw, ph, panelBg);
        // Thin outer border
        fillRectFb(fb, px, py, pw, 2, borderCol);
        fillRectFb(fb, px, py + ph - 2, pw, 2, borderCol);
        fillRectFb(fb, px, py, 2, ph, borderCol);
        fillRectFb(fb, px + pw - 2, py, 2, ph, borderCol);
        // Bright cyan corner L-brackets
        const int br = 22;
        fillRectFb(fb, px - 2, py - 2, br, 3, cornerCol);
        fillRectFb(fb, px - 2, py - 2, 3, br, cornerCol);
        fillRectFb(fb, px + pw - br + 2, py - 2, br, 3, cornerCol);
        fillRectFb(fb, px + pw - 1, py - 2, 3, br, cornerCol);
        fillRectFb(fb, px - 2, py + ph - 1, br, 3, cornerCol);
        fillRectFb(fb, px - 2, py + ph - br + 2, 3, br, cornerCol);
        fillRectFb(fb, px + pw - br + 2, py + ph - 1, br, 3, cornerCol);
        fillRectFb(fb, px + pw - 1, py + ph - br + 2, 3, br, cornerCol);

        // Header: DEUS EX
        drawTextCenteredFb(fb, DisplayWidth / 2, py + 24, "DEUS EX", 4, rgba32(104, 232, 255), rgba32(4, 10, 18));
        fillRectFb(fb, px + 40, py + 66, pw - 80, 2, dividerCol);

        // Status title & subtitle
        const char* safeTitle = (title && title[0]) ? title : "LOADING";
        const char* safeSub   = (subtitle && subtitle[0]) ? subtitle : "PLEASE WAIT...";
        drawTextCenteredFb(fb, DisplayWidth / 2, py + 92, safeTitle, 2, rgba32(225, 246, 255), rgba32(4, 10, 18));
        drawTextCenteredFb(fb, DisplayWidth / 2, py + 124, safeSub, 2, rgba32(110, 194, 224), rgba32(4, 10, 18));

        // Progress bar
        float clamped = std::clamp(progress, 0.0f, 1.0f);
        const int bx = px + 50;
        const int by = py + 172;
        const int bw = pw - 100;
        const int bh = 22;
        fillRectFb(fb, bx - 2, by - 2, bw + 4, bh + 4, borderCol);
        fillRectFb(fb, bx, by, bw, bh, rgba32(5, 13, 24));
        int fillW = static_cast<int>(static_cast<float>(bw - 4) * clamped + 0.5f);
        if (fillW > 0) {
            fillRectFb(fb, bx + 2, by + 2, fillW, bh - 4, rgba32(42, 188, 232));
            fillRectFb(fb, bx + 2, by + 2, fillW, 3, rgba32(148, 242, 255));
        }

        // Percentage label
        char pctBuf[16];
        std::snprintf(pctBuf, sizeof(pctBuf), "%d%%", static_cast<int>(clamped * 100.0f + 0.5f));
        drawTextCenteredFb(fb, DisplayWidth / 2, py + 212, pctBuf, 2, rgba32(150, 226, 248), rgba32(4, 10, 18));

        SceDisplayFrameBuf framebuf {};
        framebuf.size = sizeof(framebuf);
        framebuf.base = fb;
        framebuf.pitch = DisplayStride;
        framebuf.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
        framebuf.width = DisplayWidth;
        framebuf.height = DisplayHeight;
        sceDisplaySetFrameBuf(&framebuf, SCE_DISPLAY_SETBUF_NEXTFRAME);
        sceDisplayWaitVblankStart();
    }

    SceGxmVertexProgram* getVertexProgram(int32_t variant)
    {
        return vertPrograms[vertIndexForVariant(variant)];
    }

    const VertexUniformParams& getVertexParams(int32_t variant)
    {
        return vertParams[vertIndexForVariant(variant)];
    }

    SceGxmFragmentProgram* getFragmentProgram(int32_t variant, BlendMode blend, bool colorWrite)
    {
        int bi = static_cast<int>(blend);
        int cw = colorWrite ? 1 : 0;
        SceGxmFragmentProgram*& slot = fragPrograms[variant][bi][cw];
        if (!slot) {
            SceGxmBlendInfo blendInfo = makeBlendInfo(blend, colorWrite);
            const SceGxmProgram* vp = vertGxpForIndex(vertIndexForVariant(variant));
            sceGxmShaderPatcherCreateFragmentProgram(
                gxmPatcher,
                fragPatcherId[variant],
                SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                SCE_GXM_MULTISAMPLE_NONE,
                &blendInfo,
                vp,
                &slot);
        }
        return slot;
    }

    const FragmentUniformParams& getFragmentParams(int32_t variant)
    {
        return fragParams[variant];
    }
}

#endif
