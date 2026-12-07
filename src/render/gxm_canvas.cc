#ifdef DX_VITA_GXM

#include "render/gxm_canvas.h"
#include "render/gxm_device.h"

#include <algorithm>
#include <cmath>

namespace dx {
    GxmCanvas::GxmCanvas(GxmRenderDevice& deviceRef, GxmTextureCache& textureRef)
        : device(deviceRef)
        , textures(textureRef)
    {
        vertices.reserve(2048);
    }

    void GxmCanvas::begin(int w, int h)
    {
        viewWidth = std::max(w, 1);
        viewHeight = std::max(h, 1);
        cachedOrtho = orthoMatrix(static_cast<float>(viewWidth), static_cast<float>(viewHeight));
        vertices.clear();
        clipping = false;
        lastTex = nullptr;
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
        if (vertices.empty()) {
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
        int32_t flags = SHADER_Textured;
        BlendMode mode = BlendMode::Alpha;
        switch (currentStyle) {
        case BlendStyle::Masked:
            flags |= SHADER_AlphaTest;
            mode = BlendMode::Masked;
            break;
        case BlendStyle::Translucent:
            mode = BlendMode::Translucent;
            break;
        case BlendStyle::Modulated:
            mode = BlendMode::Modulated;
            if (currentMasked) {
                flags |= SHADER_AlphaTest;
            }
            break;
        case BlendStyle::None:
        case BlendStyle::Normal:
            mode = currentMasked ? BlendMode::Masked : (currentTexture == textures.white() ? BlendMode::Alpha : BlendMode::Opaque);
            if (currentMasked) {
                flags |= SHADER_AlphaTest;
            }
            break;
        }
        device.setFlags(flags);
        device.setBlend(mode);
        device.bindTexture(currentTexture);
        device.draw(vertices, currentPrimitive);
        vertices.clear();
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

    void GxmCanvas::prepare(uint32_t texture, BlendStyle style, bool masked, Primitive primitive)
    {
        if (!vertices.empty() && (texture != currentTexture || style != currentStyle || masked != currentMasked || primitive != currentPrimitive)) {
            flush();
        }
        currentTexture = texture;
        currentStyle = style;
        currentMasked = masked;
        currentPrimitive = primitive;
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
            if (texture == lastTex && reqMasked == lastTexReqMasked) {
                id = lastTexId;
                texWidth = lastTexW;
                texHeight = lastTexH;
                masked = lastTexMasked;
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
                lastTex = texture;
                lastTexReqMasked = reqMasked;
                lastTexId = id;
                lastTexW = texWidth;
                lastTexH = texHeight;
                lastTexMasked = masked;
            }
        }
        prepare(id, style, masked, Primitive::Triangles);
        if (style == BlendStyle::Modulated) {
            color = { 1, 1, 1, 1 };
        }
        float invW = 1.0f / texWidth;
        float invH = 1.0f / texHeight;
        float u0 = u * invW;
        float v0 = v * invH;
        float u1 = (u + ul) * invW;
        float v1 = (v + vl) * invH;
        size_t base = vertices.size();
        vertices.resize(base + 6);
        GLVertex* dst = vertices.data() + base;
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

    void GxmCanvas::drawRect(float x, float y, float w, float h, LinearColor color, BlendStyle style)
    {
        drawTile(nullptr, x, y, w, h, 0, 0, 1, 1, color, style == BlendStyle::Masked ? BlendStyle::Normal : style, false);
    }

    void GxmCanvas::drawLine(float x1, float y1, float x2, float y2, LinearColor color)
    {
        prepare(textures.white(), BlendStyle::Normal, false, Primitive::Lines);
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
        vertices.push_back(a);
        vertices.push_back(b);
    }
}

#endif
