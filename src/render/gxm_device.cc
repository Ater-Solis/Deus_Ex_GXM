#ifdef DX_VITA_GXM

#include "render/gxm_device.h"
#include "render/gxm_context.h"

#include <algorithm>
#include <cstring>

namespace dx {
    namespace {
        constexpr size_t MaxVitaDynamicLights = 2;

        int32_t chooseVariant(int32_t flags)
        {
            if ((flags & SHADER_GpuMesh) != 0) {
                return (flags & SHADER_AlphaTest) != 0 ? 8 : 7;
            }
            if ((flags & (SHADER_Detail | SHADER_Fog)) != 0) {
                return 5;
            }
            bool alpha = (flags & SHADER_AlphaTest) != 0;
            if ((flags & SHADER_Dynamic) != 0) {
                return alpha ? 6 : 4;
            }
            if ((flags & SHADER_Lightmap) != 0) {
                return alpha ? 1 : 0;
            }
            return alpha ? 3 : 2;
        }

        inline void setIntUniform(void* buf, const SceGxmProgramParameter* param, int32_t value)
        {
            if (!param) {
                return;
            }
            float f = static_cast<float>(value);
            sceGxmSetUniformDataF(buf, param, 0, 1, &f);
        }
    }

    GxmRenderDevice::GxmRenderDevice()
        : canvas2d(*this, textures)
    {
        staticBuffers.resize(1); // slot 0 = invalid
        boundTex0 = textures.white();
        boundTex1 = textures.white();
    }

    GxmRenderDevice::~GxmRenderDevice()
    {
        for (size_t i = 1; i < staticBuffers.size(); i++) {
            if (staticBuffers[i].inUse && staticBuffers[i].data) {
                gxm::freeGpuDeferred(staticBuffers[i].data);
                staticBuffers[i].data = nullptr;
                staticBuffers[i].inUse = false;
            }
        }
    }

    void GxmRenderDevice::invalidateBoundPipeline()
    {
        hwVertProg = nullptr;
        hwFragProg = nullptr;
        hwTex0 = nullptr;
        hwTex1 = nullptr;
        vertUniformsDirty = true;
        fragUniformsDirty = true;
    }

    bool GxmRenderDevice::drawingToWindow()
    {
        return !gxm::inOffscreenScene();
    }

    void GxmRenderDevice::bindGammaTarget(int, int) {}
    void GxmRenderDevice::resolveGamma(int, int, float exponent)
    {
        gxm::setGammaExponent(exponent);
    }
    void GxmRenderDevice::applyGamma(int, int, float exponent)
    {
        gxm::setGammaExponent(exponent);
    }

    void GxmRenderDevice::beginScene(int, int, int, OcclusionQuality)
    {
        gxm::beginOffscreenScene();
        invalidateBoundPipeline();
        vpX = 0;
        vpY = 0;
        vpW = gxm::sceneWidth();
        vpH = gxm::sceneHeight();
        vpNear = 0.0f;
        vpFar = 1.0f;
        gxm::setActiveViewport(vpX, vpY, vpW, vpH, vpNear, vpFar);
        gxm::setActiveScissor(false, 0, 0, gxm::sceneWidth(), gxm::sceneHeight());
    }

    void GxmRenderDevice::endScene(int width, int height, bool)
    {
        gxm::endCurrentScene();
        gxm::blitOffscreenToDisplay();
        invalidateBoundPipeline();
        vpX = 0;
        vpY = 0;
        vpW = width > 0 ? width : gxm::DisplayWidth;
        vpH = height > 0 ? height : gxm::DisplayHeight;
        vpNear = 0.0f;
        vpFar = 1.0f;
        gxm::setActiveViewport(vpX, vpY, vpW, vpH, vpNear, vpFar);
        gxm::setActiveScissor(false, 0, 0, gxm::DisplayWidth, gxm::DisplayHeight);
    }

    void GxmRenderDevice::beginOcclusion() {}
    void GxmRenderDevice::setOcclusionSource(OcclusionSource) {}
    void GxmRenderDevice::applyOcclusion(float, float, float, float) {}

    void GxmRenderDevice::readPixels(int width, int height, uint8_t* rgba)
    {
        gxm::readDisplayPixels(width, height, rgba);
        invalidateBoundPipeline();
    }

    void GxmRenderDevice::setViewport(int x, int y, int width, int height)
    {
        if (gxm::inOffscreenScene()) {
            // Scale viewport from logical 960x544 display coordinates to active offscreen RT
            const int sw = gxm::sceneWidth();
            const int sh = gxm::sceneHeight();
            if (width == gxm::DisplayWidth && height == gxm::DisplayHeight && x == 0 && y == 0) {
                vpX = 0;
                vpY = 0;
                vpW = sw;
                vpH = sh;
            } else {
                float sx = static_cast<float>(sw) / static_cast<float>(gxm::DisplayWidth);
                float sy = static_cast<float>(sh) / static_cast<float>(gxm::DisplayHeight);
                vpX = static_cast<int>(x * sx);
                vpY = static_cast<int>(y * sy);
                vpW = std::max(1, static_cast<int>(width * sx + 0.5f));
                vpH = std::max(1, static_cast<int>(height * sy + 0.5f));
            }
        } else {
            vpX = x;
            vpY = y;
            vpW = width;
            vpH = height;
        }
        gxm::setActiveViewport(vpX, vpY, vpW, vpH, vpNear, vpFar);
    }

    void GxmRenderDevice::enableScissor(int x, int y, int width, int height)
    {
        scissorEnabled = true;
        if (gxm::inOffscreenScene()) {
            float sx = static_cast<float>(gxm::sceneWidth()) / static_cast<float>(gxm::DisplayWidth);
            float sy = static_cast<float>(gxm::sceneHeight()) / static_cast<float>(gxm::DisplayHeight);
            scX = static_cast<int>(x * sx);
            scY = static_cast<int>(y * sy);
            scW = static_cast<int>(width * sx + 0.5f);
            scH = static_cast<int>(height * sy + 0.5f);
        } else {
            scX = x;
            scY = y;
            scW = width;
            scH = height;
        }
        gxm::setActiveScissor(true, scX, scY, scW, scH);
    }

    void GxmRenderDevice::disableScissor()
    {
        if (!scissorEnabled) {
            return;
        }
        scissorEnabled = false;
        gxm::setActiveScissor(false, 0, 0, gxm::currentTargetWidth(), gxm::currentTargetHeight());
    }

    void GxmRenderDevice::clear(bool color, bool depth, float depthValue)
    {
        gxm::clear(color, depth, depthValue);
        invalidateBoundPipeline();
    }

    void GxmRenderDevice::setDepthTest(bool enabled)
    {
        if (depthTest != enabled) {
            depthTest = enabled;
            gxm::setActiveDepthState(depthTest, depthWrite, depthFunc);
        }
    }

    void GxmRenderDevice::setDepthWrite(bool enabled)
    {
        if (depthWrite != enabled) {
            depthWrite = enabled;
            gxm::setActiveDepthState(depthTest, depthWrite, depthFunc);
        }
    }

    void GxmRenderDevice::setDepthFunc(DepthFunc func)
    {
        if (depthFunc != func) {
            depthFunc = func;
            gxm::setActiveDepthState(depthTest, depthWrite, depthFunc);
        }
    }

    void GxmRenderDevice::setDepthRange(float nearValue, float farValue)
    {
        if (vpNear != nearValue || vpFar != farValue) {
            vpNear = nearValue;
            vpFar = farValue;
            gxm::setActiveViewport(vpX, vpY, vpW, vpH, vpNear, vpFar);
        }
    }

    void GxmRenderDevice::setColorWrite(bool enabled)
    {
        if (colorWrite != enabled) {
            colorWrite = enabled;
            hwFragProg = nullptr;
            fragUniformsDirty = true;
        }
    }

    void GxmRenderDevice::setCulling(bool enabled)
    {
        if (cullEnabled != enabled) {
            cullEnabled = enabled;
            gxm::setActiveCullState(cullEnabled, frontClockwise);
        }
    }

    void GxmRenderDevice::setFrontFace(bool clockwise)
    {
        if (frontClockwise != clockwise) {
            frontClockwise = clockwise;
            gxm::setActiveCullState(cullEnabled, frontClockwise);
        }
    }

    void GxmRenderDevice::setWireframe(bool enabled)
    {
        wireframe = enabled;
    }

    void GxmRenderDevice::setPolygonOffset(bool enabled, float factor, float units)
    {
        SceGxmContext* ctx = gxm::context();
        if (!ctx) {
            return;
        }
        int f = enabled ? static_cast<int>(factor) : 0;
        int u = enabled ? static_cast<int>(units) : 0;
        sceGxmSetFrontDepthBias(ctx, f, u);
        sceGxmSetBackDepthBias(ctx, f, u);
    }

    void GxmRenderDevice::setBlend(BlendMode mode)
    {
        if (currentBlend != mode) {
            currentBlend = mode;
            hwFragProg = nullptr;
            fragUniformsDirty = true;
        }
    }

    void GxmRenderDevice::setClipPlanes(const float*, int32_t) {}

    void GxmRenderDevice::useShader()
    {
        // Program is bound lazily in flushDrawState()
    }

    void GxmRenderDevice::setViewProj(const Mat4& matrix)
    {
        // Remap OpenGL clip-space Z [-1, 1] -> sceGxm [0, 1]: z_gxm = 0.5 * z_gl + 0.5 * w_gl
        Mat4 remapped = matrix;
        for (size_t col = 0; col < 4; col++) {
            remapped[col * 4 + 2] = 0.5f * remapped[col * 4 + 2] + 0.5f * remapped[col * 4 + 3];
        }
        if (std::memcmp(gxmViewProj.data(), remapped.data(), sizeof(gxmViewProj)) == 0) {
            return;
        }
        gxmViewProj = remapped;
        vertUniformsDirty = true;
    }

    void GxmRenderDevice::setFlags(int32_t flags)
    {
        if (currentFlags != flags) {
            currentFlags = flags;
            int32_t v = chooseVariant(flags);
            if (v != currentVariant) {
                currentVariant = v;
                hwVertProg = nullptr;
                hwFragProg = nullptr;
            }
            vertUniformsDirty = true;
            fragUniformsDirty = true;
        }
    }

    void GxmRenderDevice::setQuality(bool, float newDetailDistance)
    {
        if (detailDistance != newDetailDistance) {
            detailDistance = newDetailDistance;
            vertUniformsDirty = true;
        }
    }

    void GxmRenderDevice::setPan(float u, float v)
    {
        if (pan[0] != u || pan[1] != v) {
            pan[0] = u;
            pan[1] = v;
            vertUniformsDirty = true;
        }
    }

    void GxmRenderDevice::setScale(float u, float v)
    {
        if (scale[0] != u || scale[1] != v) {
            scale[0] = u;
            scale[1] = v;
            vertUniformsDirty = true;
        }
    }

    void GxmRenderDevice::setTint(float r, float g, float b, float a)
    {
        if (tint[0] != r || tint[1] != g || tint[2] != b || tint[3] != a) {
            tint[0] = r;
            tint[1] = g;
            tint[2] = b;
            tint[3] = a;
            vertUniformsDirty = true;
            fragUniformsDirty = true;
        }
    }

    void GxmRenderDevice::setEye(const Vector& eye, const Vector& forward)
    {
        eyePos[0] = eye.x;
        eyePos[1] = eye.y;
        eyePos[2] = eye.z;
        eyeForward[0] = forward.x;
        eyeForward[1] = forward.y;
        eyeForward[2] = forward.z;
        vertUniformsDirty = true;
    }

    void GxmRenderDevice::setDynamicLights(const std::vector<DynamicLight>& lights)
    {
        size_t count = std::min(lights.size(), MaxVitaDynamicLights);
        dynLightCount = static_cast<int32_t>(count);
        for (size_t i = 0; i < MaxVitaDynamicLights; i++) {
            if (i < count) {
                const DynamicLight& l = lights[i];
                dynLightPos[i * 4 + 0] = l.location.x;
                dynLightPos[i * 4 + 1] = l.location.y;
                dynLightPos[i * 4 + 2] = l.location.z;
                dynLightPos[i * 4 + 3] = (l.radius > 1e-4f) ? (1.0f / l.radius) : 0.0f;
                dynLightColor[i * 4 + 0] = l.color.x;
                dynLightColor[i * 4 + 1] = l.color.y;
                dynLightColor[i * 4 + 2] = l.color.z;
                dynLightColor[i * 4 + 3] = 1.0f;
                if (l.cone < 0.9999f) {
                    float invRange = 1.0f / std::max(1.0f - l.cone, 0.001f);
                    dynLightDir[i * 4 + 0] = l.direction.x * invRange;
                    dynLightDir[i * 4 + 1] = l.direction.y * invRange;
                    dynLightDir[i * 4 + 2] = l.direction.z * invRange;
                    dynLightDir[i * 4 + 3] = -l.cone * invRange;
                } else {
                    dynLightDir[i * 4 + 0] = 0.0f;
                    dynLightDir[i * 4 + 1] = 0.0f;
                    dynLightDir[i * 4 + 2] = 0.0f;
                    dynLightDir[i * 4 + 3] = 1.0f;
                }
            } else {
                dynLightPos[i * 4 + 0] = 0.0f;
                dynLightPos[i * 4 + 1] = 0.0f;
                dynLightPos[i * 4 + 2] = 0.0f;
                dynLightPos[i * 4 + 3] = 0.0f;
                dynLightColor[i * 4 + 0] = 0.0f;
                dynLightColor[i * 4 + 1] = 0.0f;
                dynLightColor[i * 4 + 2] = 0.0f;
                dynLightColor[i * 4 + 3] = 0.0f;
                dynLightDir[i * 4 + 0] = 0.0f;
                dynLightDir[i * 4 + 1] = 0.0f;
                dynLightDir[i * 4 + 2] = 0.0f;
                dynLightDir[i * 4 + 3] = 1.0f;
            }
        }
        fragUniformsDirty = true;
    }

    void GxmRenderDevice::setMeshUniforms(const GpuMeshUniforms& uniforms)
    {
        meshUniforms = uniforms;
        vertUniformsDirty = true;
    }

    void GxmRenderDevice::bindTexture(uint32_t texture)
    {
        boundTex0 = texture ? texture : textures.white();
    }

    void GxmRenderDevice::bindLightmap(uint32_t texture)
    {
        boundTex1 = texture ? texture : textures.white();
    }

    void GxmRenderDevice::flushDrawState(Primitive primitive)
    {
        SceGxmContext* ctx = gxm::context();
        if (!ctx) {
            return;
        }
        if (!gxm::inOffscreenScene()) {
            gxm::beginDisplayScene();
        }

        SceGxmVertexProgram* vp = gxm::getVertexProgram(currentVariant);
        SceGxmFragmentProgram* fp = gxm::getFragmentProgram(currentVariant, currentBlend, colorWrite);
        if (vp != hwVertProg) {
            sceGxmSetVertexProgram(ctx, vp);
            hwVertProg = vp;
            vertUniformsDirty = true;
        }
        if (fp != hwFragProg) {
            sceGxmSetFragmentProgram(ctx, fp);
            hwFragProg = fp;
            fragUniformsDirty = true;
        }

        bool needLine = (primitive == Primitive::Lines) || wireframe;
        if (needLine != hwPolyLine) {
            SceGxmPolygonMode pm = needLine ? SCE_GXM_POLYGON_MODE_LINE : SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
            sceGxmSetFrontPolygonMode(ctx, pm);
            sceGxmSetBackPolygonMode(ctx, pm);
            hwPolyLine = needLine;
        }

        const SceGxmTexture* t0 = textures.resolve(boundTex0);
        if (t0 != hwTex0) {
            sceGxmSetFragmentTexture(ctx, 0, t0);
            hwTex0 = t0;
        }
        if (currentVariant == 0 || currentVariant == 1 || currentVariant == 4 || currentVariant == 5 || currentVariant == 6) {
            const SceGxmTexture* t1 = textures.resolve(boundTex1);
            if (t1 != hwTex1) {
                sceGxmSetFragmentTexture(ctx, 1, t1);
                hwTex1 = t1;
            }
        }

        if (vertUniformsDirty) {
            void* vbuf = nullptr;
            if (sceGxmReserveVertexDefaultUniformBuffer(ctx, &vbuf) == SCE_OK && vbuf) {
            const auto& p = gxm::getVertexParams(currentVariant);
            if (p.uViewProj) {
                sceGxmSetUniformDataF(vbuf, p.uViewProj, 0, 16, gxmViewProj.data());
            }
            if (p.uPan) {
                sceGxmSetUniformDataF(vbuf, p.uPan, 0, 2, pan);
            }
            if (p.uScale) {
                sceGxmSetUniformDataF(vbuf, p.uScale, 0, 2, scale);
            }
            if (p.uFullbright) {
                float fb = (currentFlags & SHADER_Fullbright) != 0 ? 1.0f : 0.0f;
                sceGxmSetUniformDataF(vbuf, p.uFullbright, 0, 1, &fb);
            }
            if (p.uTint) {
                sceGxmSetUniformDataF(vbuf, p.uTint, 0, 4, tint);
            }
            if (p.uEye) {
                const float* e = (currentVariant == 7 || currentVariant == 8) ? meshUniforms.eye : eyePos;
                sceGxmSetUniformDataF(vbuf, p.uEye, 0, 3, e);
            }
            if (p.uForward) {
                sceGxmSetUniformDataF(vbuf, p.uForward, 0, 3, eyeForward);
            }
            if (p.uDetailDistance) {
                sceGxmSetUniformDataF(vbuf, p.uDetailDistance, 0, 1, &detailDistance);
            }
            if (currentVariant == 7 || currentVariant == 8) {
                if (p.uModelOrigin) sceGxmSetUniformDataF(vbuf, p.uModelOrigin, 0, 3, meshUniforms.origin);
                if (p.uModelX) sceGxmSetUniformDataF(vbuf, p.uModelX, 0, 3, meshUniforms.xAxis);
                if (p.uModelY) sceGxmSetUniformDataF(vbuf, p.uModelY, 0, 3, meshUniforms.yAxis);
                if (p.uModelZ) sceGxmSetUniformDataF(vbuf, p.uModelZ, 0, 3, meshUniforms.zAxis);
                if (p.uAmbient) sceGxmSetUniformDataF(vbuf, p.uAmbient, 0, 3, meshUniforms.ambient);
                if (p.uMeshParams) sceGxmSetUniformDataF(vbuf, p.uMeshParams, 0, 4, meshUniforms.params);
                setIntUniform(vbuf, p.uMeshLightCount, meshUniforms.lightCount);
                for (int li = 0; li < 4; li++) {
                    if (p.uMeshLightPos[li]) {
                        sceGxmSetUniformDataF(vbuf, p.uMeshLightPos[li], 0, 4, meshUniforms.lightPos + li * 4);
                    }
                    if (p.uMeshLightColor[li]) {
                        sceGxmSetUniformDataF(vbuf, p.uMeshLightColor[li], 0, 4, meshUniforms.lightColor + li * 4);
                    }
                    if (p.uMeshLightSpot[li]) {
                        sceGxmSetUniformDataF(vbuf, p.uMeshLightSpot[li], 0, 4, meshUniforms.lightSpot + li * 4);
                    }
                }
            }
            }
            vertUniformsDirty = false;
        }

        if (fragUniformsDirty) {
            const auto& fpParams = gxm::getFragmentParams(currentVariant);
            if (fpParams.uTextured || fpParams.uHasLightmap || fpParams.uIsFog || fpParams.uTint || fpParams.uLightCount) {
                void* fbuf = nullptr;
                if (sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fbuf) == SCE_OK && fbuf) {
                if (fpParams.uTextured) {
                    float t = (currentFlags & SHADER_Textured) != 0 ? 1.0f : 0.0f;
                    sceGxmSetUniformDataF(fbuf, fpParams.uTextured, 0, 1, &t);
                }
                if (fpParams.uHasLightmap) {
                    float lm = (currentFlags & SHADER_Lightmap) != 0 ? 1.0f : 0.0f;
                    sceGxmSetUniformDataF(fbuf, fpParams.uHasLightmap, 0, 1, &lm);
                }
                if (fpParams.uIsFog) {
                    float fg = (currentFlags & SHADER_Fog) != 0 ? 1.0f : 0.0f;
                    sceGxmSetUniformDataF(fbuf, fpParams.uIsFog, 0, 1, &fg);
                }
                if (fpParams.uTint) {
                    sceGxmSetUniformDataF(fbuf, fpParams.uTint, 0, 4, tint);
                }
                if (fpParams.uLightCount) {
                    setIntUniform(fbuf, fpParams.uLightCount, dynLightCount);
                }
                if (fpParams.uLightPosition && dynLightCount > 0) {
                    sceGxmSetUniformDataF(fbuf, fpParams.uLightPosition, 0, static_cast<unsigned int>(MaxVitaDynamicLights * 4), dynLightPos);
                }
                if (fpParams.uLightColor && dynLightCount > 0) {
                    sceGxmSetUniformDataF(fbuf, fpParams.uLightColor, 0, static_cast<unsigned int>(MaxVitaDynamicLights * 4), dynLightColor);
                }
                if (fpParams.uLightDirection && dynLightCount > 0) {
                    sceGxmSetUniformDataF(fbuf, fpParams.uLightDirection, 0, static_cast<unsigned int>(MaxVitaDynamicLights * 4), dynLightDir);
                }
                }
            }
            fragUniformsDirty = false;
        }
    }

    void GxmRenderDevice::submitStreamDraw(const GLVertex* verts, int32_t count, Primitive primitive)
    {
        if (!verts || count <= 0) {
            return;
        }
        SceGxmContext* ctx = gxm::context();
        SceGxmPrimitiveType gxmPrim = (primitive == Primitive::Lines) ? SCE_GXM_PRIMITIVE_LINES : SCE_GXM_PRIMITIVE_TRIANGLES;
        const int32_t maxChunk = (primitive == Primitive::Lines) ? 131070 : 131070;
        const uint32_t* idIdx = gxm::identityIndexBuffer();

        int32_t offset = 0;
        while (offset < count) {
            int32_t chunk = std::min(count - offset, maxChunk);
            sceGxmSetVertexStream(ctx, 0, verts + offset);
            sceGxmDraw(ctx, gxmPrim, SCE_GXM_INDEX_FORMAT_U32, idIdx, static_cast<unsigned int>(chunk));
            offset += chunk;
        }
    }

    void GxmRenderDevice::draw(const std::vector<GLVertex>& vertices, Primitive primitive)
    {
        if (vertices.empty()) {
            return;
        }
        size_t bytes = vertices.size() * sizeof(GLVertex);
        auto* dst = static_cast<GLVertex*>(gxm::allocFrameVertices(bytes));
        if (!dst) {
            return;
        }
        std::memcpy(dst, vertices.data(), bytes);
        flushDrawState(primitive);
        submitStreamDraw(dst, static_cast<int32_t>(vertices.size()), primitive);
    }

    void GxmRenderDevice::upload(const std::vector<GLVertex>& vertices)
    {
        uploadedVerts = nullptr;
        uploadedCount = 0;
        if (vertices.empty()) {
            return;
        }
        size_t bytes = vertices.size() * sizeof(GLVertex);
        auto* dst = static_cast<GLVertex*>(gxm::allocFrameVertices(bytes));
        if (!dst) {
            return;
        }
        std::memcpy(dst, vertices.data(), bytes);
        uploadedVerts = dst;
        uploadedCount = static_cast<int32_t>(vertices.size());
    }

    void GxmRenderDevice::drawRange(int32_t first, int32_t count)
    {
        if (!uploadedVerts || first < 0 || count <= 0 || first + count > uploadedCount) {
            return;
        }
        flushDrawState(Primitive::Triangles);
        submitStreamDraw(uploadedVerts + first, count, Primitive::Triangles);
    }

    uint32_t GxmRenderDevice::createStatic(const std::vector<GLVertex>& vertices)
    {
        if (vertices.empty()) {
            return 0;
        }
        size_t bytes = vertices.size() * sizeof(GLVertex);
        void* mem = gxm::allocGpu(bytes, 16, true);
        if (!mem) {
            return 0;
        }
        std::memcpy(mem, vertices.data(), bytes);
        uint32_t id = 0;
        if (!freeStaticIds.empty()) {
            id = freeStaticIds.back();
            freeStaticIds.pop_back();
        } else {
            id = static_cast<uint32_t>(staticBuffers.size());
            staticBuffers.push_back(StaticBuffer {});
        }
        staticBuffers[id].data = mem;
        staticBuffers[id].vertexCount = static_cast<int32_t>(vertices.size());
        staticBuffers[id].inUse = true;
        return id;
    }

    void GxmRenderDevice::deleteStatic(uint32_t geometry)
    {
        if (geometry == 0 || geometry >= staticBuffers.size() || !staticBuffers[geometry].inUse) {
            return;
        }
        if (staticBuffers[geometry].data) {
            gxm::freeGpuDeferred(staticBuffers[geometry].data);
            staticBuffers[geometry].data = nullptr;
        }
        staticBuffers[geometry].vertexCount = 0;
        staticBuffers[geometry].inUse = false;
        freeStaticIds.push_back(geometry);
    }

    void GxmRenderDevice::bindStatic(uint32_t) {}

    void GxmRenderDevice::drawStatic(uint32_t geometry, int32_t first, int32_t count)
    {
        if (geometry == 0 || geometry >= staticBuffers.size() || !staticBuffers[geometry].inUse || count <= 0) {
            return;
        }
        const auto* base = static_cast<const GLVertex*>(staticBuffers[geometry].data);
        flushDrawState(Primitive::Triangles);
        submitStreamDraw(base + first, count, Primitive::Triangles);
    }

    void GxmRenderDevice::drawStaticRanges(uint32_t geometry, const int32_t* firsts, const int32_t* counts, int32_t ranges)
    {
        if (geometry == 0 || geometry >= staticBuffers.size() || !staticBuffers[geometry].inUse || ranges <= 0) {
            return;
        }
        const auto* base = static_cast<const GLVertex*>(staticBuffers[geometry].data);
        flushDrawState(Primitive::Triangles);
        SceGxmContext* ctx = gxm::context();
        const uint32_t* idIdx = gxm::identityIndexBuffer();

        if (ranges == 1) {
            int32_t c = counts[0];
            if (c <= 0) {
                return;
            }
            if (static_cast<uint32_t>(c) <= gxm::MaxIdentityIndices) {
                sceGxmSetVertexStream(ctx, 0, base + firsts[0]);
                sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, idIdx, static_cast<unsigned int>(c));
            } else {
                submitStreamDraw(base + firsts[0], c, Primitive::Triangles);
            }
            return;
        }

        // Coalesce multiple ranges into a single sceGxmDraw using the per-frame dynamic index ring!
        uint32_t totalCount = 0;
        uint32_t maxVertIndex = 0;
        for (int32_t i = 0; i < ranges; i++) {
            int32_t c = counts[i];
            if (c > 0) {
                totalCount += static_cast<uint32_t>(c);
                uint32_t endIdx = static_cast<uint32_t>(firsts[i] + c);
                if (endIdx > maxVertIndex) {
                    maxVertIndex = endIdx;
                }
            }
        }
        if (totalCount == 0) {
            return;
        }
        if (maxVertIndex <= 65535u) {
            // Half the CPU write & GPU index fetch bandwidth using U16 indices via cached scratch + memcpy burst
            uint32_t u32Words = (totalCount + 1u) >> 1;
            if (uint32_t* idxMem = gxm::allocFrameIndices(u32Words)) {
                static std::vector<uint16_t> scratch16;
                if (scratch16.size() < totalCount) {
                    scratch16.resize(totalCount);
                }
                uint16_t* out = scratch16.data();
                for (int32_t i = 0; i < ranges; i++) {
                    uint16_t f = static_cast<uint16_t>(firsts[i]);
                    int32_t c = counts[i];
                    for (int32_t k = 0; k < c; k++) {
                        *out++ = static_cast<uint16_t>(f + static_cast<uint16_t>(k));
                    }
                }
                std::memcpy(idxMem, scratch16.data(), static_cast<size_t>(totalCount) * sizeof(uint16_t));
                sceGxmSetVertexStream(ctx, 0, base);
                sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, idxMem, totalCount);
                return;
            }
        } else if (uint32_t* idx = gxm::allocFrameIndices(totalCount)) {
            static std::vector<uint32_t> scratch32;
            if (scratch32.size() < totalCount) {
                scratch32.resize(totalCount);
            }
            uint32_t* out = scratch32.data();
            for (int32_t i = 0; i < ranges; i++) {
                uint32_t f = static_cast<uint32_t>(firsts[i]);
                int32_t c = counts[i];
                for (int32_t k = 0; k < c; k++) {
                    *out++ = f + static_cast<uint32_t>(k);
                }
            }
            std::memcpy(idx, scratch32.data(), static_cast<size_t>(totalCount) * sizeof(uint32_t));
            sceGxmSetVertexStream(ctx, 0, base);
            sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, idx, totalCount);
            return;
        }

        // Fallback if index ring is full
        for (int32_t i = 0; i < ranges; i++) {
            int32_t c = counts[i];
            if (c <= 0) {
                continue;
            }
            if (static_cast<uint32_t>(c) <= gxm::MaxIdentityIndices) {
                sceGxmSetVertexStream(ctx, 0, base + firsts[i]);
                sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, idIdx, static_cast<unsigned int>(c));
            } else {
                submitStreamDraw(base + firsts[i], c, Primitive::Triangles);
            }
        }
    }

    void GxmRenderDevice::drawGpuVertices(const GLVertex* gpuVerts, int32_t count)
    {
        if (!gpuVerts || count <= 0) {
            return;
        }
        flushDrawState(Primitive::Triangles);
        submitStreamDraw(gpuVerts, count, Primitive::Triangles);
    }

    uint32_t GxmRenderDevice::createStaticGpuMesh(const std::vector<GpuMeshVertex>& vertices)
    {
        if (vertices.empty()) {
            return 0;
        }
        size_t bytes = vertices.size() * sizeof(GpuMeshVertex);
        void* mem = gxm::allocGpu(bytes, 16, true);
        if (!mem) {
            return 0;
        }
        std::memcpy(mem, vertices.data(), bytes);
        uint32_t id = 0;
        if (!freeStaticIds.empty()) {
            id = freeStaticIds.back();
            freeStaticIds.pop_back();
        } else {
            id = static_cast<uint32_t>(staticBuffers.size());
            staticBuffers.push_back(StaticBuffer {});
        }
        staticBuffers[id].data = mem;
        staticBuffers[id].vertexCount = static_cast<int32_t>(vertices.size());
        staticBuffers[id].inUse = true;
        return id;
    }

    void GxmRenderDevice::drawGpuMeshVertices(const GpuMeshVertex* gpuVerts, int32_t count)
    {
        if (!gpuVerts || count <= 0) {
            return;
        }
        flushDrawState(Primitive::Triangles);
        SceGxmContext* ctx = gxm::context();
        const uint32_t* idIdx = gxm::identityIndexBuffer();
        const void* zeroStream = gxm::zeroVertexStream();
        constexpr int32_t maxChunk = 131070;
        int32_t offset = 0;
        while (offset < count) {
            int32_t chunk = std::min(count - offset, maxChunk);
            sceGxmSetVertexStream(ctx, 0, gpuVerts + offset);
            sceGxmSetVertexStream(ctx, 1, zeroStream);
            sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, idIdx, static_cast<unsigned int>(chunk));
            offset += chunk;
        }
    }

    void GxmRenderDevice::drawStaticGpuMesh(uint32_t geometry, int32_t count)
    {
        if (geometry == 0 || geometry >= staticBuffers.size() || !staticBuffers[geometry].inUse || count <= 0) {
            return;
        }
        const auto* base = static_cast<const GpuMeshVertex*>(staticBuffers[geometry].data);
        drawGpuMeshVertices(base, count);
    }

    uint32_t GxmRenderDevice::createQuery() { return 0; }
    void GxmRenderDevice::deleteQuery(uint32_t) {}
    void GxmRenderDevice::beginQuery(uint32_t) {}
    void GxmRenderDevice::endQuery() {}
    bool GxmRenderDevice::queryResult(uint32_t, bool& visible)
    {
        visible = true;
        return true;
    }

    void GxmRenderDevice::beginTextureFrame(double time)
    {
        textures.beginFrame(time);
    }

    UTexture* GxmRenderDevice::animated(UTexture* texture)
    {
        return textures.animated(texture);
    }

    const GLTextureInfo* GxmRenderDevice::texture(UTexture* texture)
    {
        return textures.get(texture);
    }

    const GLTextureInfo* GxmRenderDevice::maskedTexture(UTexture* texture)
    {
        return textures.getMasked(texture);
    }

    uint32_t GxmRenderDevice::whiteTexture()
    {
        return textures.white();
    }

    void GxmRenderDevice::setTextureOptions(float, bool, float rate)
    {
        textures.setConstantRate(rate);
    }

    void GxmRenderDevice::clearTextures()
    {
        canvas2d.resetTextureCache();
        textures.clear();
    }

    uint32_t GxmRenderDevice::createLightmap(int32_t size, const uint8_t* rgba)
    {
        return textures.createTexture32(static_cast<uint32_t>(size), static_cast<uint32_t>(size), true, true, rgba);
    }

    void GxmRenderDevice::updateLightmap(uint32_t texture, int32_t x, int32_t y, int32_t width, int32_t height, const uint8_t* rgba)
    {
        textures.updateTexture32Sub(texture, x, y, width, height, rgba);
    }

    void GxmRenderDevice::deleteLightmaps(const std::vector<uint32_t>& ids)
    {
        for (uint32_t id : ids) {
            textures.destroyTexture(id);
        }
    }

    Canvas2D& GxmRenderDevice::canvas()
    {
        return canvas2d;
    }

    void GxmRenderDevice::beginCanvas(int width, int height)
    {
        canvas2d.begin(width, height);
    }

    void GxmRenderDevice::flushCanvas()
    {
        canvas2d.flush();
    }
}

#endif
