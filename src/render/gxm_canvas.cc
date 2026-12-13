#ifdef DX_VITA_GXM

#include "render/gxm_canvas.h"
#include "render/gxm_device.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dx {
    GxmCanvas::GxmCanvas(GxmRenderDevice& deviceRef, GxmTextureCache& textureRef)
        : device(deviceRef)
        , textures(textureRef)
    {
        for (size_t i = 0; i < MaxBuckets; i++) {
            buckets[i].verts.reserve(128);
        }
    }

    void GxmCanvas::resetTextureCache()
    {
        for (size_t i = 0; i < TexCacheSize; i++) {
            texCache[i] = {};
        }
    }

    void GxmCanvas::begin(int w, int h)
    {
        viewWidth = std::max(w, 1);
        viewHeight = std::max(h, 1);
        cachedOrtho = orthoMatrix(static_cast<float>(viewWidth), static_cast<float>(viewHeight));
        for (size_t i = 0; i < activeBuckets; i++) {
            buckets[i].verts.clear();
        }
        activeBuckets = 0;
        clipping = false;
        resetTextureCache();
    }

    float GxmCanvas::width() const
    {
        return static_cast<float>(viewWidth);
    }

    float GxmCanvas::height() const
    {
        return static_cast<float>(viewHeight);
    }

    void GxmCanvas::flush()
    {
        if (activeBuckets == 0) {
            return;
        }
        device.useShader();
        device.setViewProj(cachedOrtho);
        device.setPan(0, 0);
        device.setScale(1, 1);
        device.setTint(1, 1, 1, 1);
        device.setDepthTest(false);
        device.setDepthWrite(false);
        device.setCulling(false);
        if (clipping) {
            device.enableScissor(clipRect[0], viewHeight - clipRect[1] - clipRect[3], clipRect[2], clipRect[3]);
        } else {
            device.disableScissor();
        }
        uint32_t whiteId = textures.white();
        for (size_t i = 0; i < activeBuckets; i++) {
            BatchBucket& b = buckets[i];
            if (b.verts.empty()) {
                continue;
            }
            int32_t flags = SHADER_Textured;
            BlendMode mode = BlendMode::Alpha;
            switch (b.style) {
            case BlendStyle::Masked:
                flags |= SHADER_AlphaTest;
                mode = BlendMode::Masked;
                break;
            case BlendStyle::Translucent:
                mode = BlendMode::Translucent;
                break;
            case BlendStyle::Modulated:
                mode = BlendMode::Modulated;
                if (b.masked) {
                    flags |= SHADER_AlphaTest;
                }
                break;
            case BlendStyle::None:
            case BlendStyle::Normal:
                mode = b.masked ? BlendMode::Masked : (b.texture == whiteId ? BlendMode::Alpha : BlendMode::Opaque);
                if (b.masked) {
                    flags |= SHADER_AlphaTest;
                }
                break;
            }
            device.setFlags(flags);
            device.setBlend(mode);
            device.bindTexture(b.texture);
            device.draw(b.verts, b.primitive);
            b.verts.clear();
        }
        activeBuckets = 0;
        if (clipping) {
            device.disableScissor();
        }
    }

    void GxmCanvas::setClip(float x, float y, float w, float h)
    {
        int rect[4] = {
            static_cast<int>(std::floor(x)),
            static_cast<int>(std::floor(y)),
            static_cast<int>(std::ceil(w)),
            static_cast<int>(std::ceil(h))
        };
        rect[2] = std::max(rect[2], 0);
        rect[3] = std::max(rect[3], 0);
        if (clipping && std::equal(rect, rect + 4, clipRect)) {
            return;
        }
        flush();
        clipping = true;
        std::copy(rect, rect + 4, clipRect);
    }

    void GxmCanvas::clearClip()
    {
        if (!clipping) {
            return;
        }
        flush();
        clipping = false;
    }

    GxmCanvas::BatchBucket& GxmCanvas::acquireBucket(uint32_t texture, BlendStyle style, bool masked, Primitive primitive, float x0, float y0, float x1, float y1)
    {
        // Scan newest-to-oldest: merge into an existing bucket with the same draw state
        // as long as no newer bucket overlaps this quad's AABB (preserves exact painter's order).
        for (size_t i = activeBuckets; i > 0; i--) {
            BatchBucket& b = buckets[i - 1];
            if (b.texture == texture && b.style == style && b.masked == masked && b.primitive == primitive) {
                if (x0 < b.minX) b.minX = x0;
                if (y0 < b.minY) b.minY = y0;
                if (x1 > b.maxX) b.maxX = x1;
                if (y1 > b.maxY) b.maxY = y1;
                return b;
            }
            if (x0 < b.maxX && x1 > b.minX && y0 < b.maxY && y1 > b.minY) {
                break;
            }
        }
        if (activeBuckets == MaxBuckets) {
            flush();
        }
        BatchBucket& b = buckets[activeBuckets++];
        b.texture = texture;
        b.style = style;
        b.masked = masked;
        b.primitive = primitive;
        b.minX = x0;
        b.minY = y0;
        b.maxX = x1;
        b.maxY = y1;
        b.verts.clear();
        return b;
    }

    void GxmCanvas::drawTile(UTexture* texture, float x, float y, float w, float h, float u, float v, float ul, float vl, LinearColor color, BlendStyle style, bool)
    {
        if (style == BlendStyle::None) {
            return;
        }
        uint32_t id = textures.white();
        float texWidth = 1.0f;
        float texHeight = 1.0f;
        bool masked = false;
        if (texture) {
            bool reqMasked = (style == BlendStyle::Masked);
            size_t slot = ((reinterpret_cast<uintptr_t>(texture) >> 4) ^ (reqMasked ? 17u : 0u)) & (TexCacheSize - 1);
            TexCacheEntry& entry = texCache[slot];
            if (entry.tex == texture && entry.reqMasked == reqMasked) {
                id = entry.id;
                texWidth = entry.w;
                texHeight = entry.h;
                masked = entry.masked;
            } else {
                UTexture* frame = textures.animated(texture);
                const GLTextureInfo* info = reqMasked ? textures.getMasked(frame) : textures.get(frame);
                if (!info) {
                    return;
                }
                id = info->id;
                texWidth = static_cast<float>(info->width);
                texHeight = static_cast<float>(info->height);
                masked = info->masked;
                entry.tex = texture;
                entry.reqMasked = reqMasked;
                entry.id = id;
                entry.w = texWidth;
                entry.h = texHeight;
                entry.masked = masked;
            }
        }
        float x0 = std::min(x, x + w);
        float y0 = std::min(y, y + h);
        float x1 = std::max(x, x + w);
        float y1 = std::max(y, y + h);
        BatchBucket& bucket = acquireBucket(id, style, masked, Primitive::Triangles, x0, y0, x1, y1);
        if (style == BlendStyle::Modulated) {
            color = { 1, 1, 1, 1 };
        }
        float invW = 1.0f / texWidth;
        float invH = 1.0f / texHeight;
        float u0 = u * invW;
        float v0 = v * invH;
        float u1 = (u + ul) * invW;
        float v1 = (v + vl) * invH;
        size_t base = bucket.verts.size();
        bucket.verts.resize(base + 6);
        GLVertex* dst = bucket.verts.data() + base;
        auto fill = [&](GLVertex& vert, float vx, float vy, float vu, float vv) {
            vert.x = vx;
            vert.y = vy;
            vert.u = vu;
            vert.v = vv;
            vert.r = color.r;
            vert.g = color.g;
            vert.b = color.b;
            vert.a = color.a;
        };
        fill(dst[0], x, y, u0, v0);
        fill(dst[1], x + w, y, u1, v0);
        fill(dst[2], x + w, y + h, u1, v1);
        dst[3] = dst[0];
        dst[4] = dst[2];
        fill(dst[5], x, y + h, u0, v1);
    }

    void GxmCanvas::drawTileShadowed(UTexture* texture, float x, float y, float w, float h, float u, float v, float ul, float vl, LinearColor color, BlendStyle style, float shadowOffset)
    {
        if (style != BlendStyle::Masked) {
            drawTile(texture, x + shadowOffset, y + shadowOffset, w, h, u, v, ul, vl, { 0.0f, 0.0f, 0.0f, 1.0f }, BlendStyle::Masked, false);
            drawTile(texture, x, y, w, h, u, v, ul, vl, color, style, false);
            return;
        }
        uint32_t id = textures.white();
        float texWidth = 1.0f;
        float texHeight = 1.0f;
        bool masked = false;
        if (texture) {
            size_t slot = ((reinterpret_cast<uintptr_t>(texture) >> 4) ^ 17u) & (TexCacheSize - 1);
            TexCacheEntry& entry = texCache[slot];
            if (entry.tex == texture && entry.reqMasked) {
                id = entry.id;
                texWidth = entry.w;
                texHeight = entry.h;
                masked = entry.masked;
            } else {
                UTexture* frame = textures.animated(texture);
                const GLTextureInfo* info = textures.getMasked(frame);
                if (!info) {
                    return;
                }
                id = info->id;
                texWidth = static_cast<float>(info->width);
                texHeight = static_cast<float>(info->height);
                masked = info->masked;
                entry.tex = texture;
                entry.reqMasked = true;
                entry.id = id;
                entry.w = texWidth;
                entry.h = texHeight;
                entry.masked = masked;
            }
        }
        float x0 = std::min(x, x + w);
        float y0 = std::min(y, y + h);
        float x1 = std::max(x, x + w) + shadowOffset;
        float y1 = std::max(y, y + h) + shadowOffset;
        BatchBucket& bucket = acquireBucket(id, BlendStyle::Masked, masked, Primitive::Triangles, x0, y0, x1, y1);
        float invW = 1.0f / texWidth;
        float invH = 1.0f / texHeight;
        float u0 = u * invW;
        float v0 = v * invH;
        float u1 = (u + ul) * invW;
        float v1 = (v + vl) * invH;
        size_t base = bucket.verts.size();
        bucket.verts.resize(base + 12);
        GLVertex* dst = bucket.verts.data() + base;
        auto fillCol = [](GLVertex& vert, float vx, float vy, float vu, float vv, const LinearColor& c) {
            vert.x = vx; vert.y = vy;
            vert.u = vu; vert.v = vv;
            vert.r = c.r; vert.g = c.g; vert.b = c.b; vert.a = c.a;
        };
        const LinearColor shadowCol { 0.0f, 0.0f, 0.0f, 1.0f };
        float sx = x + shadowOffset;
        float sy = y + shadowOffset;
        fillCol(dst[0], sx, sy, u0, v0, shadowCol);
        fillCol(dst[1], sx + w, sy, u1, v0, shadowCol);
        fillCol(dst[2], sx + w, sy + h, u1, v1, shadowCol);
        dst[3] = dst[0];
        dst[4] = dst[2];
        fillCol(dst[5], sx, sy + h, u0, v1, shadowCol);

        fillCol(dst[6], x, y, u0, v0, color);
        fillCol(dst[7], x + w, y, u1, v0, color);
        fillCol(dst[8], x + w, y + h, u1, v1, color);
        dst[9] = dst[6];
        dst[10] = dst[8];
        fillCol(dst[11], x, y + h, u0, v1, color);
    }

    void GxmCanvas::drawRect(float x, float y, float w, float h, LinearColor color, BlendStyle style)
    {
        drawTile(nullptr, x, y, w, h, 0, 0, 1, 1, color, style == BlendStyle::Masked ? BlendStyle::Normal : style, false);
    }

    void GxmCanvas::drawLine(float x1, float y1, float x2, float y2, LinearColor color)
    {
        float minX = std::min(x1, x2);
        float minY = std::min(y1, y2);
        float maxX = std::max(x1, x2) + 1.0f;
        float maxY = std::max(y1, y2) + 1.0f;
        BatchBucket& bucket = acquireBucket(textures.white(), BlendStyle::Normal, false, Primitive::Lines, minX, minY, maxX, maxY);
        GLVertex a;
        a.x = x1 + 0.5f;
        a.y = y1 + 0.5f;
        a.r = color.r;
        a.g = color.g;
        a.b = color.b;
        a.a = color.a;
        GLVertex b = a;
        b.x = x2 + 0.5f;
        b.y = y2 + 0.5f;
        bucket.verts.push_back(a);
        bucket.verts.push_back(b);
    }
}

#endif
