#ifdef DX_VITA_GXM

#include "render/gxm_texture_cache.h"
#include "render/gxm_context.h"

#include "core/objects.h"
#include "engine/props_engine.h"

#include <SDL_mutex.h>
#include <SDL_thread.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <vector>

namespace dx {
    namespace {
        inline uint32_t alignStridePixels(uint32_t width)
        {
            return (width + 7u) & ~7u;
        }

        void applyTexParams(SceGxmTexture* tex, bool smooth, bool clamp)
        {
            SceGxmTextureFilter filt = smooth ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT;
            SceGxmTextureAddrMode addr = clamp ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT;
            sceGxmTextureSetMinFilter(tex, filt);
            sceGxmTextureSetMagFilter(tex, filt);
            sceGxmTextureSetUAddrMode(tex, addr);
            sceGxmTextureSetVAddrMode(tex, addr);
        }

        struct AsyncGxmProcWorker {
            SDL_Thread* thread = nullptr;
            SDL_sem* sem = nullptr;
            SDL_mutex* mutex = nullptr;
            ProceduralTextures* owner = nullptr;
            UTexture* jobTex = nullptr;
            double jobTime = 0.0;
            bool jobMasked = false;
            bool busy = false;
            bool ready = false;
            UTexture* readyTex = nullptr;
            uint32_t readyW = 0;
            uint32_t readyH = 0;
            bool readyMasked = false;
            std::vector<uint8_t> scratchRgba;
            std::vector<uint16_t> readyPacked;

            void ensureStarted()
            {
                if (thread) {
                    return;
                }
                sem = SDL_CreateSemaphore(0);
                mutex = SDL_CreateMutex();
                auto entry = [](void* arg) -> int {
                    auto* self = static_cast<AsyncGxmProcWorker*>(arg);
                    if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, 0x80000) < 0) {
                        sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, 0x40000);
                    }
                    sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 172);
                    while (true) {
                        SDL_SemWait(self->sem);
                        SDL_LockMutex(self->mutex);
                        ProceduralTextures* proc = self->owner;
                        UTexture* tex = self->jobTex;
                        double t = self->jobTime;
                        bool masked = self->jobMasked;
                        if (!proc || !tex) {
                            self->busy = false;
                            SDL_UnlockMutex(self->mutex);
                            continue;
                        }
                        self->scratchRgba.clear();
                        uint32_t w = 0;
                        uint32_t h = 0;
                        bool changed = proc->update(tex, t, self->scratchRgba, w, h);
                        if (changed && !self->scratchRgba.empty() && w > 0 && h > 0) {
                            size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);
                            self->readyPacked.resize(pixelCount);
                            const uint8_t* rgba = self->scratchRgba.data();
                            if (masked) {
                                for (size_t i = 0; i < pixelCount; i++) {
                                    uint16_t r = static_cast<uint16_t>(rgba[i * 4 + 0] >> 3);
                                    uint16_t g = static_cast<uint16_t>(rgba[i * 4 + 1] >> 3);
                                    uint16_t b = static_cast<uint16_t>(rgba[i * 4 + 2] >> 3);
                                    uint16_t a = rgba[i * 4 + 3] >= 128 ? 1u : 0u;
                                    self->readyPacked[i] = static_cast<uint16_t>((r << 11) | (g << 6) | (b << 1) | a);
                                }
                            } else {
                                for (size_t i = 0; i < pixelCount; i++) {
                                    uint16_t r = static_cast<uint16_t>(rgba[i * 4 + 0] >> 3);
                                    uint16_t g = static_cast<uint16_t>(rgba[i * 4 + 1] >> 2);
                                    uint16_t b = static_cast<uint16_t>(rgba[i * 4 + 2] >> 3);
                                    self->readyPacked[i] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                                }
                            }
                            self->readyTex = tex;
                            self->readyW = w;
                            self->readyH = h;
                            self->readyMasked = masked;
                            self->ready = true;
                        }
                        self->busy = false;
                        SDL_UnlockMutex(self->mutex);
                    }
                    return 0;
                };
                thread = SDL_CreateThread(entry, "gxm_proc_tex", this);
            }

            void flush()
            {
                if (!mutex) {
                    return;
                }
                while (true) {
                    SDL_LockMutex(mutex);
                    bool b = busy;
                    if (!b) {
                        ready = false;
                        readyTex = nullptr;
                        jobTex = nullptr;
                        SDL_UnlockMutex(mutex);
                        return;
                    }
                    SDL_UnlockMutex(mutex);
                    sceKernelDelayThread(500);
                }
            }
        };

        AsyncGxmProcWorker asyncProc;
    }

    GxmTextureCache::GxmTextureCache()
    {
        slots.resize(1); // slot 0 = invalid
        uint8_t whitePixels[8 * 8 * 4];
        std::memset(whitePixels, 255, sizeof(whitePixels));
        whiteTextureId = createTexture32(8, 8, false, false, whitePixels);
    }

    GxmTextureCache::~GxmTextureCache()
    {
        clear();
        destroyTexture(whiteTextureId);
    }

    uint32_t GxmTextureCache::allocSlot()
    {
        if (!freeSlots.empty()) {
            uint32_t id = freeSlots.back();
            freeSlots.pop_back();
            slots[id] = Slot {};
            slots[id].inUse = true;
            return id;
        }
        uint32_t id = static_cast<uint32_t>(slots.size());
        slots.push_back(Slot {});
        slots[id].inUse = true;
        return id;
    }

    uint32_t GxmTextureCache::createTexture16(uint32_t width, uint32_t height, bool masked, bool smooth, bool clamp, const uint16_t* pixels)
    {
        if (width == 0 || height == 0) {
            return 0;
        }
        uint32_t stride = alignStridePixels(width);
        size_t bytes = static_cast<size_t>(stride) * height * 2;
        void* gpuMem = gxm::allocGpu(bytes, 16, true);
        if (!gpuMem) {
            return 0;
        }
        if (pixels) {
            if (stride == width) {
                std::memcpy(gpuMem, pixels, bytes);
            } else {
                auto* dst = static_cast<uint16_t*>(gpuMem);
                for (uint32_t y = 0; y < height; y++) {
                    std::memcpy(dst + static_cast<size_t>(y) * stride, pixels + static_cast<size_t>(y) * width, width * 2);
                }
            }
        } else {
            std::memset(gpuMem, 0, bytes);
        }
        uint32_t id = allocSlot();
        Slot& slot = slots[id];
        slot.data = gpuMem;
        slot.width = width;
        slot.height = height;
        slot.stridePixels = stride;
        slot.bpp = 2;
        SceGxmTextureFormat fmt = masked ? SCE_GXM_TEXTURE_FORMAT_U5U5U5U1_RGBA : SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB;
        sceGxmTextureInitLinear(&slot.tex, gpuMem, fmt, width, height, 0);
        applyTexParams(&slot.tex, smooth, clamp);
        return id;
    }

    void GxmTextureCache::updateTexture16(uint32_t id, uint32_t width, uint32_t height, const uint16_t* pixels)
    {
        if (id == 0 || id >= slots.size() || !slots[id].inUse || !pixels) {
            return;
        }
        Slot& slot = slots[id];
        if (slot.width != width || slot.height != height || slot.bpp != 2 || !slot.data) {
            return;
        }
        if (slot.stridePixels == width) {
            std::memcpy(slot.data, pixels, static_cast<size_t>(width) * height * 2);
        } else {
            auto* dst = static_cast<uint16_t*>(slot.data);
            for (uint32_t y = 0; y < height; y++) {
                std::memcpy(dst + static_cast<size_t>(y) * slot.stridePixels, pixels + static_cast<size_t>(y) * width, width * 2);
            }
        }
    }

    uint32_t GxmTextureCache::createTexture32(uint32_t width, uint32_t height, bool smooth, bool clamp, const uint8_t* rgba)
    {
        if (width == 0 || height == 0) {
            return 0;
        }
        uint32_t stride = alignStridePixels(width);
        size_t bytes = static_cast<size_t>(stride) * height * 4;
        void* gpuMem = gxm::allocGpu(bytes, 16, true);
        if (!gpuMem) {
            return 0;
        }
        if (rgba) {
            if (stride == width) {
                std::memcpy(gpuMem, rgba, bytes);
            } else {
                auto* dst = static_cast<uint8_t*>(gpuMem);
                for (uint32_t y = 0; y < height; y++) {
                    std::memcpy(dst + static_cast<size_t>(y) * stride * 4, rgba + static_cast<size_t>(y) * width * 4, width * 4);
                }
            }
        } else {
            std::memset(gpuMem, 0, bytes);
        }
        uint32_t id = allocSlot();
        Slot& slot = slots[id];
        slot.data = gpuMem;
        slot.width = width;
        slot.height = height;
        slot.stridePixels = stride;
        slot.bpp = 4;
        sceGxmTextureInitLinear(&slot.tex, gpuMem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, width, height, 0);
        applyTexParams(&slot.tex, smooth, clamp);
        return id;
    }

    void GxmTextureCache::updateTexture32Sub(uint32_t id, int32_t x, int32_t y, int32_t width, int32_t height, const uint8_t* rgba)
    {
        if (id == 0 || id >= slots.size() || !slots[id].inUse || !rgba || width <= 0 || height <= 0) {
            return;
        }
        Slot& slot = slots[id];
        if (!slot.data || slot.bpp != 4) {
            return;
        }
        auto* dst = static_cast<uint8_t*>(slot.data);
        for (int32_t row = 0; row < height; row++) {
            int32_t dy = y + row;
            if (dy < 0 || static_cast<uint32_t>(dy) >= slot.height) {
                continue;
            }
            std::memcpy(
                dst + (static_cast<size_t>(dy) * slot.stridePixels + static_cast<size_t>(x)) * 4,
                rgba + static_cast<size_t>(row) * static_cast<size_t>(width) * 4,
                static_cast<size_t>(width) * 4);
        }
    }

    void GxmTextureCache::destroyTexture(uint32_t id)
    {
        if (id == 0 || id >= slots.size() || !slots[id].inUse) {
            return;
        }
        if (slots[id].data) {
            gxm::freeGpuDeferred(slots[id].data);
            slots[id].data = nullptr;
        }
        slots[id].inUse = false;
        freeSlots.push_back(id);
    }

    const SceGxmTexture* GxmTextureCache::resolve(uint32_t id) const
    {
        if (id == 0 || id >= slots.size() || !slots[id].inUse) {
            return &slots[whiteTextureId].tex;
        }
        return &slots[id].tex;
    }

    void GxmTextureCache::clear()
    {
        for (auto& [texture, info] : textures) {
            destroyTexture(info.id);
        }
        textures.clear();
        for (auto& [texture, info] : maskedTextures) {
            destroyTexture(info.id);
        }
        maskedTextures.clear();
        for (auto& [texture, altId] : proceduralAltIds) {
            destroyTexture(altId);
        }
        proceduralAltIds.clear();
        animations.clear();
        proceduralFrames.clear();
        asyncProc.flush();
        procedural.clear();
    }

    void GxmTextureCache::resetProcedural(UTexture* texture)
    {
        procedural.reset(texture);
    }

    void GxmTextureCache::beginFrame(double now)
    {
        time = now;
        frame++;
    }

    void GxmTextureCache::setConstantRate(float rate)
    {
        constantRate = rate;
        procedural.setConstantRate(rate);
    }

    UTexture* GxmTextureCache::animated(UTexture* texture)
    {
        if (!texture || !texture->data || !texture::AnimNext(texture)) {
            return texture;
        }
        return advance(texture, animations[texture], time, constantRate);
    }

    UTexture* GxmTextureCache::advance(UTexture* texture, GxmTextureAnimation& animation, double now, float constantRate)
    {
        auto constantTimeTick = [&]() {
            UTexture* from = animation.current ? animation.current : texture;
            UObject* following = from->data ? texture::AnimNext(from) : nullptr;
            objects::ensureLoaded(following);
            UTexture* candidate = cast<UTexture>(following);
            animation.current = candidate ? candidate : texture;
        };
        if (now != animation.lastUpdate) {
            float delta = static_cast<float>(now - animation.lastUpdate);
            animation.lastUpdate = now;
            while (animation.primeCurrent < texture::PrimeCount(texture)) {
                animation.primeCurrent++;
                constantTimeTick();
            }
            float maxRate = texture::MaxFrameRate(texture);
            float minRate = texture::MinFrameRate(texture);
            if (maxRate == 0.0f && constantRate > 0.0f) {
                maxRate = constantRate;
                minRate = constantRate;
            }
            if (maxRate == 0.0f) {
                constantTimeTick();
            } else {
                float minTime = 1.0f / std::clamp(maxRate, 0.01f, 100.0f);
                float maxTime = 1.0f / std::clamp(minRate, 0.01f, 100.0f);
                animation.accumulator += delta;
                if (animation.accumulator >= minTime) {
                    constantTimeTick();
                    if (animation.accumulator < maxTime) {
                        animation.accumulator = 0;
                    } else {
                        animation.accumulator -= maxTime;
                        if (animation.accumulator > maxTime) {
                            animation.accumulator = maxTime;
                        }
                    }
                }
            }
        }
        return animation.current ? animation.current : texture;
    }

    const GLTextureInfo* GxmTextureCache::get(UTexture* texture)
    {
        if (!texture) {
            return nullptr;
        }
        objects::ensureLoaded(texture);
        auto it = textures.find(texture);
        if (it != textures.end() && !it->second.procedural) {
            return it->second.id ? &it->second : nullptr;
        }
        bool isProcedural = it != textures.end() ? it->second.procedural : ProceduralTextures::isProcedural(texture);
        if (isProcedural) {
            uint64_t& lastFrame = proceduralFrames[texture];
            // Offload large (>= 256x256) procedural textures (e.g. ocean water) to Core 3/2 without ever blocking Core 0!
            if (it != textures.end() && it->second.id && it->second.width * it->second.height >= 65536) {
                asyncProc.ensureStarted();
                if (SDL_TryLockMutex(asyncProc.mutex) == 0) {
                    if (asyncProc.ready && asyncProc.readyTex == texture) {
                        GLTextureInfo& info = it->second;
                        uint32_t& altId = proceduralAltIds[texture];
                        if (info.width == asyncProc.readyW && info.height == asyncProc.readyH && info.masked == asyncProc.readyMasked) {
                            if (altId == 0) {
                                uint32_t newId = createTexture16(info.width, info.height, info.masked, true, false, asyncProc.readyPacked.data());
                                if (newId != 0) {
                                    altId = newId;
                                    std::swap(info.id, altId);
                                }
                            } else {
                                std::swap(info.id, altId);
                                updateTexture16(info.id, info.width, info.height, asyncProc.readyPacked.data());
                            }
                        } else {
                            destroyTexture(info.id);
                            destroyTexture(altId);
                            altId = 0;
                            info.width = asyncProc.readyW;
                            info.height = asyncProc.readyH;
                            info.masked = asyncProc.readyMasked;
                            info.id = createTexture16(info.width, info.height, info.masked, true, false, asyncProc.readyPacked.data());
                        }
                        info.smooth = true;
                        info.levels = 1;
                        asyncProc.ready = false;
                        asyncProc.readyTex = nullptr;
                    }
                    if (!asyncProc.busy && !asyncProc.ready && (lastFrame == 0 || frame - lastFrame >= 8)) {
                        lastFrame = frame;
                        asyncProc.owner = &procedural;
                        asyncProc.jobTex = texture;
                        asyncProc.jobTime = time;
                        asyncProc.jobMasked = texture->masked();
                        asyncProc.busy = true;
                        SDL_UnlockMutex(asyncProc.mutex);
                        SDL_SemPost(asyncProc.sem);
                    } else {
                        SDL_UnlockMutex(asyncProc.mutex);
                    }
                }
                return &it->second;
            }
            if (it != textures.end() && it->second.id && (lastFrame == frame || (frame - lastFrame) < 2)) {
                return &it->second;
            }
            bool lockedProc = false;
            if (asyncProc.mutex) {
                if (it != textures.end() && it->second.id) {
                    if (SDL_TryLockMutex(asyncProc.mutex) != 0) {
                        // Worker is busy updating 256x256 water; reuse previous frame instead of stalling Core 0 for 25ms!
                        return &it->second;
                    }
                    lockedProc = true;
                } else {
                    SDL_LockMutex(asyncProc.mutex);
                    lockedProc = true;
                }
            }
            lastFrame = frame;
            static std::vector<uint8_t> rgba;
            rgba.clear();
            uint32_t width = 0;
            uint32_t height = 0;
            bool changed = procedural.update(texture, time, rgba, width, height);
            if (lockedProc) {
                SDL_UnlockMutex(asyncProc.mutex);
            }
            if (it != textures.end() && !changed) {
                return &it->second;
            }
            if (rgba.empty() || width == 0 || height == 0) {
                return it != textures.end() ? &it->second : nullptr;
            }
            GLTextureInfo& info = textures[texture];
            info.procedural = true;
            bool masked = texture->masked();
            size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
            static std::vector<uint16_t> packed;
            packed.resize(pixelCount);
            if (masked) {
                for (size_t i = 0; i < pixelCount; i++) {
                    uint16_t r = static_cast<uint16_t>(rgba[i * 4 + 0] >> 3);
                    uint16_t g = static_cast<uint16_t>(rgba[i * 4 + 1] >> 3);
                    uint16_t b = static_cast<uint16_t>(rgba[i * 4 + 2] >> 3);
                    uint16_t a = rgba[i * 4 + 3] >= 128 ? 1u : 0u;
                    packed[i] = static_cast<uint16_t>((r << 11) | (g << 6) | (b << 1) | a);
                }
            } else {
                for (size_t i = 0; i < pixelCount; i++) {
                    uint16_t r = static_cast<uint16_t>(rgba[i * 4 + 0] >> 3);
                    uint16_t g = static_cast<uint16_t>(rgba[i * 4 + 1] >> 2);
                    uint16_t b = static_cast<uint16_t>(rgba[i * 4 + 2] >> 3);
                    packed[i] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                }
            }
            uint32_t& altId = proceduralAltIds[texture];
            if (info.id != 0 && info.width == width && info.height == height && info.masked == masked) {
                if (altId == 0) {
                    uint32_t newId = createTexture16(width, height, masked, true, false, packed.data());
                    if (newId != 0) {
                        altId = newId;
                        std::swap(info.id, altId);
                    }
                } else {
                    std::swap(info.id, altId);
                    updateTexture16(info.id, width, height, packed.data());
                }
            } else {
                destroyTexture(info.id);
                destroyTexture(altId);
                altId = 0;
                info.width = width;
                info.height = height;
                info.masked = masked;
                info.id = createTexture16(width, height, masked, true, false, packed.data());
            }
            info.smooth = true;
            info.levels = 1;
            return info.id ? &info : nullptr;
        }

        GLTextureInfo& info = textures[texture];
        if (!texture->decodable()) {
            return nullptr;
        }
        return upload(texture, info, texture->masked()) ? &info : nullptr;
    }

    const GLTextureInfo* GxmTextureCache::getMasked(UTexture* texture)
    {
        if (!texture) {
            return nullptr;
        }
        objects::ensureLoaded(texture);
        if (texture->masked() || texture->format() != 0 || ProceduralTextures::isProcedural(texture) || !texture->decodable()) {
            return get(texture);
        }
        auto it = maskedTextures.find(texture);
        if (it != maskedTextures.end()) {
            return it->second.id ? &it->second : nullptr;
        }
        GLTextureInfo& info = maskedTextures[texture];
        return upload(texture, info, true) ? &info : nullptr;
    }

    bool GxmTextureCache::upload(UTexture* texture, GLTextureInfo& info, bool masked)
    {
        info.width = texture->width();
        info.height = texture->height();
        info.masked = masked;
        if (texture->mips.empty()) {
            return false;
        }
        const TextureMip& level = texture->mips[0];
        if (level.width == 0 || level.height == 0) {
            return false;
        }
        size_t pixelCount = static_cast<size_t>(level.width) * static_cast<size_t>(level.height);
        std::vector<uint16_t> packed(pixelCount);
        bool smooth = !texture::bNoSmooth(texture);

        if (texture->format() == 0) {
            UPalette* pal = texture->palette();
            if (!pal || pal->colors.size() < 256) {
                return false;
            }
            auto& mutLevel = const_cast<TextureMip&>(level);
            mutLevel.ensureData();
            if (mutLevel.data.size() < pixelCount) {
                return false;
            }
            uint16_t pal16[256];
            if (info.masked) {
                pal16[0] = 0;
                for (size_t c = 1; c < 256; c++) {
                    uint32_t color = pal->colors[c];
                    uint16_t r = static_cast<uint16_t>((color & 0xff) >> 3);
                    uint16_t g = static_cast<uint16_t>(((color >> 8) & 0xff) >> 3);
                    uint16_t b = static_cast<uint16_t>(((color >> 16) & 0xff) >> 3);
                    pal16[c] = static_cast<uint16_t>((r << 11) | (g << 6) | (b << 1) | 1u);
                }
            } else {
                for (size_t c = 0; c < 256; c++) {
                    uint32_t color = pal->colors[c];
                    uint16_t r = static_cast<uint16_t>((color & 0xff) >> 3);
                    uint16_t g = static_cast<uint16_t>(((color >> 8) & 0xff) >> 2);
                    uint16_t b = static_cast<uint16_t>(((color >> 16) & 0xff) >> 3);
                    pal16[c] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                }
            }
            for (size_t i = 0; i < pixelCount; i++) {
                packed[i] = pal16[mutLevel.data[i]];
            }
            if (mutLevel.lazyPackage && !mutLevel.data.empty()) {
                mutLevel.data.clear();
                mutLevel.data.shrink_to_fit();
            }
        } else {
            std::vector<uint8_t> pixels;
            try {
                pixels = texture->rgba(0);
            } catch (const std::exception&) {
                return false;
            }
            if (level.lazyPackage && !level.data.empty()) {
                auto& mutLevel = const_cast<TextureMip&>(level);
                mutLevel.data.clear();
                mutLevel.data.shrink_to_fit();
            }
            if (info.masked) {
                for (size_t i = 0; i < pixelCount; i++) {
                    uint16_t r = static_cast<uint16_t>(pixels[i * 4 + 0] >> 3);
                    uint16_t g = static_cast<uint16_t>(pixels[i * 4 + 1] >> 3);
                    uint16_t b = static_cast<uint16_t>(pixels[i * 4 + 2] >> 3);
                    uint16_t a = pixels[i * 4 + 3] >= 128 ? 1u : 0u;
                    packed[i] = static_cast<uint16_t>((r << 11) | (g << 6) | (b << 1) | a);
                }
            } else {
                for (size_t i = 0; i < pixelCount; i++) {
                    uint16_t r = static_cast<uint16_t>(pixels[i * 4 + 0] >> 3);
                    uint16_t g = static_cast<uint16_t>(pixels[i * 4 + 1] >> 2);
                    uint16_t b = static_cast<uint16_t>(pixels[i * 4 + 2] >> 3);
                    packed[i] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                }
            }
        }

        info.id = createTexture16(level.width, level.height, info.masked, smooth, false, packed.data());
        if (!info.id) {
            return false;
        }
        info.smooth = smooth;
        info.levels = 1;
        return true;
    }
}

#endif
