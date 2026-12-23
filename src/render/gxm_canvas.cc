#ifdef DX_VITA_GXM

#include "render/gxm_canvas.h"
#include "render/gxm_device.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dx {
    namespace {
        inline bool clipQuad2D(float& x0, float& y0, float& x1, float& y1,
            float& u0, float& v0, float& u1, float& v1,
            float cLeft, float cTop, float cRight, float cBottom)
        {
            if (x1 < x0) {
                std::swap(x0, x1);
                std::swap(u0, u1);
            }
            if (y1 < y0) {
                std::swap(y0, y1);
                std::swap(v0, v1);
            }
            if (x1 <= x0 || y1 <= y0) {
                return false;
            }
            if (x1 <= cLeft || x0 >= cRight || y1 <= cTop || y0 >= cBottom) {
                return false;
            }
            if (x0 < cLeft) {
                u0 += (u1 - u0) * ((cLeft - x0) / (x1 - x0));
                x0 = cLeft;
            }
            if (x1 > cRight) {
                u1 -= (u1 - u0) * ((x1 - cRight) / (x1 - x0));
                x1 = cRight;
            }
            if (y0 < cTop) {
                v0 += (v1 - v0) * ((cTop - y0) / (y1 - y0));
                y0 = cTop;
            }
            if (y1 > cBottom) {
                v1 -= (v1 - v0) * ((y1 - cBottom) / (y1 - y0));
                y1 = cBottom;
            }
            return x1 > x0 && y1 > y0;
        }

        inline bool clipLine2D(float& x0, float& y0, float& x1, float& y1,
            float cLeft, float cTop, float cRight, float cBottom)
        {
            float dx = x1 - x0;
            float dy = y1 - y0;
            float t0 = 0.0f;
            float t1 = 1.0f;
            auto clipEdge = [&](float p, float q) -> bool {
                if (p == 0.0f) {
                    return q >= 0.0f;
                }
                float r = q / p;
                if (p < 0.0f) {
                    if (r > t1) return false;
                    if (r > t0) t0 = r;
                } else {
                    if (r < t0) return false;
                    if (r < t1) t1 = r;
                }
                return true;
            };
            if (!clipEdge(-dx, x0 - cLeft)) return false;
            if (!clipEdge(dx, cRight - x0)) return false;
            if (!clipEdge(-dy, y0 - cTop)) return false;
            if (!clipEdge(dy, cBottom - y0)) return false;
            if (t1 < 1.0f) {
                x1 = x0 + t1 * dx;
                y1 = y0 + t1 * dy;
            }
            if (t0 > 0.0f) {
                x0 = x0 + t0 * dx;
                y0 = y0 + t0 * dy;
            }
            return true;
        }
    }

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
        if (deferredCapture) {
            for (size_t i = 0; i < activeBuckets; i++) {
                BatchBucket& b = buckets[i];
                if (b.verts.empty()) {
                    continue;
                }
                if (recordingHud) {
                    hudSnapshot.emplace_back();
                    HudRecordCmd& hcmd = hudSnapshot.back();
                    hcmd.texture = b.texture;
                    hcmd.style = b.style;
                    hcmd.masked = b.masked;
                    hcmd.primitive = b.primitive;
                    hcmd.clipped = false;
                    hcmd.verts = b.verts;
                }
                deferredCmds.emplace_back();
                HudRecordCmd& dcmd = deferredCmds.back();
                dcmd.texture = b.texture;
                dcmd.style = b.style;
                dcmd.masked = b.masked;
                dcmd.primitive = b.primitive;
                dcmd.clipped = false;
                dcmd.verts.swap(b.verts);
                b.verts.clear();
            }
            activeBuckets = 0;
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
        device.disableScissor();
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
            if (recordingHud) {
                hudSnapshot.emplace_back();
                HudRecordCmd& cmd = hudSnapshot.back();
                cmd.texture = b.texture;
                cmd.style = b.style;
                cmd.masked = b.masked;
                cmd.primitive = b.primitive;
                cmd.clipped = false;
                cmd.verts = b.verts;
            }
            b.verts.clear();
        }
        activeBuckets = 0;
    }

    void GxmCanvas::setClip(float x, float y, float w, float h)
    {
        clipLeft = std::floor(x);
        clipTop = std::floor(y);
        clipRight = clipLeft + std::max(std::ceil(w), 0.0f);
        clipBottom = clipTop + std::max(std::ceil(h), 0.0f);
        clipping = true;
    }

    void GxmCanvas::clearClip()
    {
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
        float invW = 1.0f / texWidth;
        float invH = 1.0f / texHeight;
        float u0 = u * invW;
        float v0 = v * invH;
        float u1 = (u + ul) * invW;
        float v1 = (v + vl) * invH;
        float x0 = x;
        float y0 = y;
        float x1 = x + w;
        float y1 = y + h;
        if (clipping) {
            if (!clipQuad2D(x0, y0, x1, y1, u0, v0, u1, v1, clipLeft, clipTop, clipRight, clipBottom)) {
                return;
            }
        }
        float minX = std::min(x0, x1);
        float minY = std::min(y0, y1);
        float maxX = std::max(x0, x1);
        float maxY = std::max(y0, y1);
        BatchBucket& bucket = acquireBucket(id, style, masked, Primitive::Triangles, minX, minY, maxX, maxY);
        if (style == BlendStyle::Modulated) {
            color = { 1, 1, 1, 1 };
        }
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
        fill(dst[0], x0, y0, u0, v0);
        fill(dst[1], x1, y0, u1, v0);
        fill(dst[2], x1, y1, u1, v1);
        dst[3] = dst[0];
        dst[4] = dst[2];
        fill(dst[5], x0, y1, u0, v1);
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
        float invW = 1.0f / texWidth;
        float invH = 1.0f / texHeight;
        float u0 = u * invW;
        float v0 = v * invH;
        float u1 = (u + ul) * invW;
        float v1 = (v + vl) * invH;
        float sx0 = x + shadowOffset, sy0 = y + shadowOffset, sx1 = sx0 + w, sy1 = sy0 + h;
        float su0 = u0, sv0 = v0, su1 = u1, sv1 = v1;
        float fx0 = x, fy0 = y, fx1 = x + w, fy1 = y + h;
        float fu0 = u0, fv0 = v0, fu1 = u1, fv1 = v1;
        bool drawSh = !clipping || clipQuad2D(sx0, sy0, sx1, sy1, su0, sv0, su1, sv1, clipLeft, clipTop, clipRight, clipBottom);
        bool drawFg = !clipping || clipQuad2D(fx0, fy0, fx1, fy1, fu0, fv0, fu1, fv1, clipLeft, clipTop, clipRight, clipBottom);
        if (!drawSh && !drawFg) {
            return;
        }
        float minX = drawSh && drawFg ? std::min(std::min(sx0, sx1), std::min(fx0, fx1)) : (drawSh ? std::min(sx0, sx1) : std::min(fx0, fx1));
        float minY = drawSh && drawFg ? std::min(std::min(sy0, sy1), std::min(fy0, fy1)) : (drawSh ? std::min(sy0, sy1) : std::min(fy0, fy1));
        float maxX = drawSh && drawFg ? std::max(std::max(sx0, sx1), std::max(fx0, fx1)) : (drawSh ? std::max(sx0, sx1) : std::max(fx0, fx1));
        float maxY = drawSh && drawFg ? std::max(std::max(sy0, sy1), std::max(fy0, fy1)) : (drawSh ? std::max(sy0, sy1) : std::max(fy0, fy1));
        BatchBucket& bucket = acquireBucket(id, BlendStyle::Masked, masked, Primitive::Triangles, minX, minY, maxX, maxY);
        size_t addVerts = (drawSh ? 6 : 0) + (drawFg ? 6 : 0);
        size_t base = bucket.verts.size();
        bucket.verts.resize(base + addVerts);
        GLVertex* dst = bucket.verts.data() + base;
        auto fillCol = [](GLVertex& vert, float vx, float vy, float vu, float vv, const LinearColor& c) {
            vert.x = vx; vert.y = vy;
            vert.u = vu; vert.v = vv;
            vert.r = c.r; vert.g = c.g; vert.b = c.b; vert.a = c.a;
        };
        if (drawSh) {
            const LinearColor shadowCol { 0.0f, 0.0f, 0.0f, 1.0f };
            fillCol(dst[0], sx0, sy0, su0, sv0, shadowCol);
            fillCol(dst[1], sx1, sy0, su1, sv0, shadowCol);
            fillCol(dst[2], sx1, sy1, su1, sv1, shadowCol);
            dst[3] = dst[0];
            dst[4] = dst[2];
            fillCol(dst[5], sx0, sy1, su0, sv1, shadowCol);
            dst += 6;
        }
        if (drawFg) {
            fillCol(dst[0], fx0, fy0, fu0, fv0, color);
            fillCol(dst[1], fx1, fy0, fu1, fv0, color);
            fillCol(dst[2], fx1, fy1, fu1, fv1, color);
            dst[3] = dst[0];
            dst[4] = dst[2];
            fillCol(dst[5], fx0, fy1, fu0, fv1, color);
        }
    }

    void GxmCanvas::drawRect(float x, float y, float w, float h, LinearColor color, BlendStyle style)
    {
        drawTile(nullptr, x, y, w, h, 0, 0, 1, 1, color, style == BlendStyle::Masked ? BlendStyle::Normal : style, false);
    }

    void GxmCanvas::drawLine(float x1, float y1, float x2, float y2, LinearColor color)
    {
        if (clipping) {
            if (!clipLine2D(x1, y1, x2, y2, clipLeft, clipTop, clipRight, clipBottom)) {
                return;
            }
        }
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

    void GxmCanvas::beginHudRecord()
    {
        flush();
        hudSnapshot.clear();
        recordingHud = true;
    }

    void GxmCanvas::endHudRecord()
    {
        flush();
        recordingHud = false;
    }

    bool GxmCanvas::hasHudSnapshot() const
    {
        return !hudSnapshot.empty();
    }

    void GxmCanvas::clearHudSnapshot()
    {
        hudSnapshot.clear();
        recordingHud = false;
    }

    void GxmCanvas::replayHudSnapshot()
    {
        if (hudSnapshot.empty()) {
            return;
        }
        if (deferredCapture) {
            flush();
            deferredCmds.insert(deferredCmds.end(), hudSnapshot.begin(), hudSnapshot.end());
            return;
        }
        flush();
        device.useShader();
        device.setViewProj(cachedOrtho);
        device.setPan(0, 0);
        device.setScale(1, 1);
        device.setTint(1, 1, 1, 1);
        device.setDepthTest(false);
        device.setDepthWrite(false);
        device.setCulling(false);
        uint32_t whiteId = textures.white();
        bool curClip = false;
        int curRect[4] = {};
        device.disableScissor();
        for (const HudRecordCmd& cmd : hudSnapshot) {
            if (cmd.verts.empty()) {
                continue;
            }
            if (cmd.clipped != curClip || (cmd.clipped && !std::equal(cmd.clipRect, cmd.clipRect + 4, curRect))) {
                curClip = cmd.clipped;
                if (curClip) {
                    std::copy(cmd.clipRect, cmd.clipRect + 4, curRect);
                    device.enableScissor(curRect[0], viewHeight - curRect[1] - curRect[3], curRect[2], curRect[3]);
                } else {
                    device.disableScissor();
                }
            }
            int32_t flags = SHADER_Textured;
            BlendMode mode = BlendMode::Alpha;
            switch (cmd.style) {
            case BlendStyle::Masked:
                flags |= SHADER_AlphaTest;
                mode = BlendMode::Masked;
                break;
            case BlendStyle::Translucent:
                mode = BlendMode::Translucent;
                break;
            case BlendStyle::Modulated:
                mode = BlendMode::Modulated;
                if (cmd.masked) {
                    flags |= SHADER_AlphaTest;
                }
                break;
            case BlendStyle::None:
            case BlendStyle::Normal:
                mode = cmd.masked ? BlendMode::Masked : (cmd.texture == whiteId ? BlendMode::Alpha : BlendMode::Opaque);
                if (cmd.masked) {
                    flags |= SHADER_AlphaTest;
                }
                break;
            }
            device.setFlags(flags);
            device.setBlend(mode);
            device.bindTexture(cmd.texture);
            device.draw(cmd.verts, cmd.primitive);
        }
        if (curClip) {
            device.disableScissor();
        }
    }

    void GxmCanvas::beginDeferredFrame()
    {
        deferredCmds.clear();
        deferredCapture = true;
    }

    void GxmCanvas::endDeferredFrame()
    {
        flush();
        deferredCapture = false;
    }

    void GxmCanvas::replayDeferredFrame()
    {
        if (deferredCmds.empty()) {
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
        uint32_t whiteId = textures.white();
        bool curClip = false;
        int curRect[4] = {};
        device.disableScissor();
        for (const HudRecordCmd& cmd : deferredCmds) {
            if (cmd.verts.empty()) {
                continue;
            }
            if (cmd.clipped != curClip || (cmd.clipped && !std::equal(cmd.clipRect, cmd.clipRect + 4, curRect))) {
                curClip = cmd.clipped;
                if (curClip) {
                    std::copy(cmd.clipRect, cmd.clipRect + 4, curRect);
                    device.enableScissor(curRect[0], viewHeight - curRect[1] - curRect[3], curRect[2], curRect[3]);
                } else {
                    device.disableScissor();
                }
            }
            int32_t flags = SHADER_Textured;
            BlendMode mode = BlendMode::Alpha;
            switch (cmd.style) {
            case BlendStyle::Masked:
                flags |= SHADER_AlphaTest;
                mode = BlendMode::Masked;
                break;
            case BlendStyle::Translucent:
                mode = BlendMode::Translucent;
                break;
            case BlendStyle::Modulated:
                mode = BlendMode::Modulated;
                if (cmd.masked) {
                    flags |= SHADER_AlphaTest;
                }
                break;
            case BlendStyle::None:
            case BlendStyle::Normal:
                mode = cmd.masked ? BlendMode::Masked : (cmd.texture == whiteId ? BlendMode::Alpha : BlendMode::Opaque);
                if (cmd.masked) {
                    flags |= SHADER_AlphaTest;
                }
                break;
            }
            device.setFlags(flags);
            device.setBlend(mode);
            device.bindTexture(cmd.texture);
            device.draw(cmd.verts, cmd.primitive);
        }
        if (curClip) {
            device.disableScissor();
        }
        deferredCmds.clear();
    }
}

#endif
