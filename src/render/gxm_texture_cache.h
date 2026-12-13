#pragma once

#ifdef DX_VITA_GXM

#include "engine/resources.h"
#include "render/procedural.h"
#include "render/render_device.h"

#include <psp2/gxm.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace dx {
    struct GxmTextureAnimation {
        UTexture* current = nullptr;
        double lastUpdate = 0;
        float accumulator = 0;
        int32_t primeCurrent = 0;
    };

    class GxmTextureCache {
    public:
        GxmTextureCache();
        ~GxmTextureCache();
        GxmTextureCache(const GxmTextureCache&) = delete;
        GxmTextureCache& operator=(const GxmTextureCache&) = delete;

        void beginFrame(double time);
        UTexture* animated(UTexture* texture);
        const GLTextureInfo* get(UTexture* texture);
        const GLTextureInfo* getMasked(UTexture* texture);
        uint32_t white() const { return whiteTextureId; }
        void clear();
        void resetProcedural(UTexture* texture);
        void setConstantRate(float rate);

        // Direct texture/lightmap management for GxmRenderDevice
        uint32_t createTexture16(uint32_t width, uint32_t height, bool masked, bool smooth, bool clamp, const uint16_t* pixels);
        void updateTexture16(uint32_t id, uint32_t width, uint32_t height, const uint16_t* pixels);
        uint32_t createTexture32(uint32_t width, uint32_t height, bool smooth, bool clamp, const uint8_t* rgba);
        void updateTexture32Sub(uint32_t id, int32_t x, int32_t y, int32_t width, int32_t height, const uint8_t* rgba);
        void destroyTexture(uint32_t id);
        const SceGxmTexture* resolve(uint32_t id) const;

    private:
        struct Slot {
            SceGxmTexture tex {};
            void* data = nullptr;
            uint32_t width = 0;
            uint32_t height = 0;
            uint32_t stridePixels = 0;
            uint8_t bpp = 0;
            bool inUse = false;
        };

        static UTexture* advance(UTexture* head, GxmTextureAnimation& animation, double now, float constantRate);
        uint32_t allocSlot();
        bool upload(UTexture* texture, GLTextureInfo& info, bool masked);

        std::vector<Slot> slots;
        std::vector<uint32_t> freeSlots;
        std::unordered_map<UTexture*, GLTextureInfo> textures;
        std::unordered_map<UTexture*, GLTextureInfo> maskedTextures;
        std::unordered_map<UTexture*, GxmTextureAnimation> animations;
        std::unordered_map<UTexture*, uint64_t> proceduralFrames;
        std::unordered_map<UTexture*, uint32_t> proceduralAltIds;
        ProceduralTextures procedural;
        uint32_t whiteTextureId = 0;
        double time = 0;
        uint64_t frame = 0;
        uint64_t lastSyncProcFrame = 0;
        float constantRate = 0;
    };
}

#endif
