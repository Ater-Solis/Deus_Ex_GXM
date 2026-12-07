#pragma once

#ifdef DX_VITA_GXM

#include "engine/canvas.h"
#include "render/gl_math.h"
#include "render/gxm_texture_cache.h"
#include "render/render_device.h"

#include <cstdint>
#include <vector>

namespace dx {
    class GxmRenderDevice;

    class GxmCanvas : public Canvas2D {
    public:
        GxmCanvas(GxmRenderDevice& device, GxmTextureCache& textures);

        void begin(int width, int height);
        void flush();
        void resetTextureCache() { lastTex = nullptr; }

        float width() const override;
        float height() const override;
        void setClip(float x, float y, float w, float h) override;
        void clearClip() override;
        void drawTile(UTexture* texture, float x, float y, float w, float h, float u, float v, float ul, float vl, LinearColor color, BlendStyle style, bool smooth) override;
        void drawRect(float x, float y, float w, float h, LinearColor color, BlendStyle style) override;
        void drawLine(float x1, float y1, float x2, float y2, LinearColor color) override;

    private:
        void prepare(uint32_t texture, BlendStyle style, bool masked, Primitive primitive);

        GxmRenderDevice& device;
        GxmTextureCache& textures;
        int viewWidth = 1;
        int viewHeight = 1;
        Mat4 cachedOrtho {};
        bool clipping = false;
        int clipRect[4] = {};
        uint32_t currentTexture = 0;
        BlendStyle currentStyle = BlendStyle::Normal;
        bool currentMasked = false;
        Primitive currentPrimitive = Primitive::Triangles;
        UTexture* lastTex = nullptr;
        bool lastTexReqMasked = false;
        uint32_t lastTexId = 0;
        float lastTexW = 1.0f;
        float lastTexH = 1.0f;
        bool lastTexMasked = false;
        std::vector<GLVertex> vertices;
    };
}

#endif
