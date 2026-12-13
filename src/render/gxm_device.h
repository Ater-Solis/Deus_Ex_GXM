#pragma once

#ifdef DX_VITA_GXM

#include "render/gxm_canvas.h"
#include "render/gxm_texture_cache.h"
#include "render/render_device.h"

#include <psp2/gxm.h>

#include <cstdint>
#include <vector>

namespace dx {
    class GxmRenderDevice : public RenderDevice {
    public:
        GxmRenderDevice();
        ~GxmRenderDevice() override;

        bool drawingToWindow() override;
        void bindGammaTarget(int width, int height) override;
        void resolveGamma(int width, int height, float exponent) override;
        void applyGamma(int width, int height, float exponent) override;
        void beginScene(int width, int height, int samples, OcclusionQuality ambientOcclusion) override;
        void endScene(int width, int height, bool fxaa) override;
        void beginOcclusion() override;
        void setOcclusionSource(OcclusionSource source) override;
        void applyOcclusion(float nearPlane, float farPlane, float tanHalfWidth, float tanHalfHeight) override;
        void readPixels(int width, int height, uint8_t* rgba) override;

        void setViewport(int x, int y, int width, int height) override;
        void enableScissor(int x, int y, int width, int height) override;
        void disableScissor() override;
        void clear(bool color, bool depth, float depthValue) override;
        void setDepthTest(bool enabled) override;
        void setDepthWrite(bool enabled) override;
        void setDepthFunc(DepthFunc func) override;
        void setDepthRange(float nearValue, float farValue) override;
        void setColorWrite(bool enabled) override;
        void setCulling(bool enabled) override;
        void setFrontFace(bool clockwise) override;
        void setWireframe(bool enabled) override;
        void setPolygonOffset(bool enabled, float factor, float units) override;
        void setBlend(BlendMode mode) override;
        void setClipPlanes(const float* planes, int32_t count) override;

        void useShader() override;
        void setViewProj(const Mat4& matrix) override;
        void setFlags(int32_t flags) override;
        void setQuality(bool smoothLightmap, float detailDistance) override;
        void setPan(float u, float v) override;
        void setScale(float u, float v) override;
        void setTint(float r, float g, float b, float a) override;
        void setEye(const Vector& eye, const Vector& forward) override;
        void setDynamicLights(const std::vector<DynamicLight>& lights) override;
        void setMeshUniforms(const GpuMeshUniforms& uniforms) override;
        void drawGpuVertices(const GLVertex* gpuVerts, int32_t count) override;
        uint32_t createStaticGpuMesh(const std::vector<GpuMeshVertex>& vertices) override;
        void drawGpuMeshVertices(const GpuMeshVertex* gpuVerts, int32_t count) override;
        void drawStaticGpuMesh(uint32_t geometry, int32_t count) override;
        void bindTexture(uint32_t texture) override;
        void bindLightmap(uint32_t texture) override;

        void draw(const std::vector<GLVertex>& vertices, Primitive primitive) override;
        void upload(const std::vector<GLVertex>& vertices) override;
        void drawRange(int32_t first, int32_t count) override;
        uint32_t createStatic(const std::vector<GLVertex>& vertices) override;
        void deleteStatic(uint32_t geometry) override;
        void bindStatic(uint32_t geometry) override;
        void drawStatic(uint32_t geometry, int32_t first, int32_t count) override;
        void drawStaticRanges(uint32_t geometry, const int32_t* firsts, const int32_t* counts, int32_t ranges) override;

        uint32_t createQuery() override;
        void deleteQuery(uint32_t query) override;
        void beginQuery(uint32_t query) override;
        void endQuery() override;
        bool queryResult(uint32_t query, bool& visible) override;

        void beginTextureFrame(double time) override;
        UTexture* animated(UTexture* texture) override;
        const GLTextureInfo* texture(UTexture* texture) override;
        const GLTextureInfo* maskedTexture(UTexture* texture) override;
        uint32_t whiteTexture() override;
        void setTextureOptions(float anisotropy, bool trilinear, float rate) override;
        void clearTextures() override;

        uint32_t createLightmap(int32_t size, const uint8_t* rgba) override;
        void updateLightmap(uint32_t texture, int32_t x, int32_t y, int32_t width, int32_t height, const uint8_t* rgba) override;
        void deleteLightmaps(const std::vector<uint32_t>& ids) override;

        Canvas2D& canvas() override;
        void beginCanvas(int width, int height) override;
        void flushCanvas() override;

    private:
        struct StaticBuffer {
            void* data = nullptr;
            int32_t vertexCount = 0;
            bool inUse = false;
        };

        void invalidateBoundPipeline();
        void flushDrawState(Primitive primitive);
        void submitStreamDraw(const GLVertex* verts, int32_t count, Primitive primitive);

        GxmTextureCache textures;
        GxmCanvas canvas2d;

        std::vector<StaticBuffer> staticBuffers;
        std::vector<uint32_t> freeStaticIds;
        const GLVertex* uploadedVerts = nullptr;
        int32_t uploadedCount = 0;

        // Cached logical state
        bool depthTest = true;
        bool depthWrite = true;
        DepthFunc depthFunc = DepthFunc::LessEqual;
        bool colorWrite = true;
        bool cullEnabled = false;
        bool frontClockwise = false;
        bool wireframe = false;
        int vpX = 0, vpY = 0, vpW = 960, vpH = 544;
        float vpNear = 0.0f, vpFar = 1.0f;
        bool scissorEnabled = false;
        int scX = 0, scY = 0, scW = 960, scH = 544;

        // Shader & uniform state
        int32_t currentFlags = 0;
        int32_t currentVariant = 2;
        BlendMode currentBlend = BlendMode::Opaque;
        Mat4 gxmViewProj {};
        float pan[2] = { 0.0f, 0.0f };
        float scale[2] = { 1.0f, 1.0f };
        float tint[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        float eyePos[3] = {};
        float eyeForward[3] = { 0.0f, 0.0f, 1.0f };
        float detailDistance = 512.0f;
        int32_t dynLightCount = 0;
        float dynLightPos[12] = {};
        float dynLightColor[12] = {};
        float dynLightDir[12] = {};
        GpuMeshUniforms meshUniforms {};
        uint32_t boundTex0 = 0;
        uint32_t boundTex1 = 0;

        // Hardware shadow state to skip redundant sceGxm calls
        SceGxmVertexProgram* hwVertProg = nullptr;
        SceGxmFragmentProgram* hwFragProg = nullptr;
        const SceGxmTexture* hwTex0 = nullptr;
        const SceGxmTexture* hwTex1 = nullptr;
        bool hwPolyLine = false;
        bool vertUniformsDirty = true;
        bool fragUniformsDirty = true;
    };
}

#endif
