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
        void resetTextureCache();

        float width() const override;
        float height() const override;
        void setClip(float x, float y, float w, float h) override;
        void clearClip() override;
        void drawTile(UTexture* texture, float x, float y, float w, float h, float u, float v, float ul, float vl, LinearColor color, BlendStyle style, bool smooth) override;
        void drawTileShadowed(UTexture* texture, float x, float y, float w, float h, float u, float v, float ul, float vl, LinearColor color, BlendStyle style, float shadowOffset) override;
        void drawRect(float x, float y, float w, float h, LinearColor color, BlendStyle style) override;
        void drawLine(float x1, float y1, float x2, float y2, LinearColor color) override;
        void beginHudRecord() override;
        void endHudRecord() override;
        bool hasHudSnapshot() const override;
        void replayHudSnapshot() override;
        void clearHudSnapshot() override;
        void beginDeferredFrame() override;
        void endDeferredFrame() override;
        void replayDeferredFrame() override;

    private:
        static constexpr size_t TexCacheSize = 32;
        static constexpr size_t MaxBuckets = 32;

        struct TexCacheEntry {
            UTexture* tex = nullptr;
            bool reqMasked = false;
            uint32_t id = 0;
            float w = 1.0f;
            float h = 1.0f;
            bool masked = false;
        };

        struct BatchBucket {
            uint32_t texture = 0;
            BlendStyle style = BlendStyle::Normal;
            bool masked = false;
            Primitive primitive = Primitive::Triangles;
            float minX = 0.0f;
            float minY = 0.0f;
            float maxX = 0.0f;
            float maxY = 0.0f;
            std::vector<GLVertex> verts;
        };

        struct HudRecordCmd {
            uint32_t texture = 0;
            BlendStyle style = BlendStyle::Normal;
            bool masked = false;
            Primitive primitive = Primitive::Triangles;
            bool clipped = false;
            int clipRect[4] = {};
            std::vector<GLVertex> verts;
        };

        BatchBucket& acquireBucket(uint32_t texture, BlendStyle style, bool masked, Primitive primitive, float x0, float y0, float x1, float y1);

        GxmRenderDevice& device;
        GxmTextureCache& textures;
        int viewWidth = 1;
        int viewHeight = 1;
        Mat4 cachedOrtho {};
        bool clipping = false;
        float clipLeft = 0.0f;
        float clipTop = 0.0f;
        float clipRight = 0.0f;
        float clipBottom = 0.0f;
        TexCacheEntry texCache[TexCacheSize] {};
        BatchBucket buckets[MaxBuckets] {};
        size_t activeBuckets = 0;
        bool recordingHud = false;
        bool deferredCapture = false;
        std::vector<HudRecordCmd> hudSnapshot;
        std::vector<HudRecordCmd> deferredCmds;
    };
}

#endif
