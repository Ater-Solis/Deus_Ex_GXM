#include "render/lightmap.h"

#include "core/objects.h"
#include "engine/props_engine.h"
#include "render/lighting.h"
#include "render/render_device.h"

#include <algorithm>
#include <cmath>
#ifdef __vita__
#include <SDL_mutex.h>
#include <SDL_thread.h>
#include <atomic>
#include <psp2/kernel/threadmgr.h>
#endif

namespace dx {
    namespace {
        struct SurfaceFrame {
            Vector axisU;
            Vector axisV;
            Vector normal;
            Vector base;
        };

        SurfaceFrame frameOf(UModel* model, const BspSurf& surf)
        {
            SurfaceFrame frame;
            frame.axisU = model->vectors.at(static_cast<size_t>(surf.vTextureU));
            frame.axisV = model->vectors.at(static_cast<size_t>(surf.vTextureV));
            frame.normal = model->vectors.at(static_cast<size_t>(surf.vNormal));
            frame.base = model->points.at(static_cast<size_t>(surf.pBase));
            return frame;
        }

        Vector solvePlanePoint(const SurfaceFrame& frame, float u, float v, float d)
        {
            const Vector& a = frame.axisU;
            const Vector& b = frame.axisV;
            const Vector& c = frame.normal;
            float determinant = a.dot(b.cross(c));
            if (std::abs(determinant) < 1e-12f) {
                return frame.base;
            }
            Vector result = (b.cross(c) * u + c.cross(a) * v + a.cross(b) * d) / determinant;
            return result;
        }

        constexpr uint8_t LE_TorchWaver = 1;
        constexpr uint8_t LE_FireWaver = 2;
        constexpr uint8_t LE_WateryShimmer = 3;
        constexpr uint8_t LE_CloudCast = 7;

        void loadShadow(UModel* model, const LightMapIndex& index, int32_t light, std::vector<uint8_t>& shadow)
        {
            int32_t width = index.uClamp;
            int32_t height = index.vClamp;
            int32_t pitch = (width + 7) / 8;
            size_t offset = static_cast<size_t>(index.dataOffset) + static_cast<size_t>(light) * static_cast<size_t>(pitch * height);
            shadow.assign(static_cast<size_t>(width * height), 0);
            if (offset + static_cast<size_t>(pitch * height) <= model->lightBits.size()) {
                const uint8_t* source = model->lightBits.data() + offset;
                static const int32_t weights[3][3] = { { 24, 40, 24 }, { 40, 64, 40 }, { 24, 40, 24 } };
                for (int32_t y = 0; y < height; y++) {
                    int32_t sy0 = y > 0 ? y - 1 : 0;
                    int32_t sy2 = y + 1 < height ? y + 1 : height - 1;
                    const uint8_t* r0 = source + sy0 * pitch;
                    const uint8_t* r1 = source + y * pitch;
                    const uint8_t* r2 = source + sy2 * pitch;
                    uint8_t* dstRow = shadow.data() + static_cast<size_t>(y * width);
                    for (int32_t x = 0; x < width; x++) {
                        int32_t sx0 = x > 0 ? x - 1 : 0;
                        int32_t sx2 = x + 1 < width ? x + 1 : width - 1;
                        int32_t b0 = (r0[sx0 >> 3] & (1 << (sx0 & 7))) ? weights[0][0] : 0;
                        if (r0[x >> 3] & (1 << (x & 7))) b0 += weights[0][1];
                        if (r0[sx2 >> 3] & (1 << (sx2 & 7))) b0 += weights[0][2];
                        int32_t b1 = (r1[sx0 >> 3] & (1 << (sx0 & 7))) ? weights[1][0] : 0;
                        if (r1[x >> 3] & (1 << (x & 7))) b1 += weights[1][1];
                        if (r1[sx2 >> 3] & (1 << (sx2 & 7))) b1 += weights[1][2];
                        int32_t b2 = (r2[sx0 >> 3] & (1 << (sx0 & 7))) ? weights[2][0] : 0;
                        if (r2[x >> 3] & (1 << (x & 7))) b2 += weights[2][1];
                        if (r2[sx2 >> 3] & (1 << (sx2 & 7))) b2 += weights[2][2];
                        int32_t value = (b0 * 255) / 320 + (b1 * 255) / 320 + (b2 * 255) / 320;
                        dstRow[x] = static_cast<uint8_t>(value);
                    }
                }
            }
            return;
        }

        void illuminate(UModel* model, const BspSurf& surf, const SurfaceLighting& lighting, UObject* light, const std::vector<uint8_t>& source, float time, LightmapClip& clip, std::vector<uint8_t>& illumination)
        {
            Vector location = actor::Location(light);
            PreparedLight prepared = prepareLight(light, location);
            clip = lightmapClip(model, surf, lighting.transform.local(location), prepared.radius);
            illumination.assign(static_cast<size_t>(lighting.width * lighting.height), 0);
            for (int32_t v = clip.minV; v < clip.maxV; v++) {
                for (int32_t u = clip.minU; u < clip.maxU; u++) {
                    size_t i = static_cast<size_t>(v * lighting.width + u);
                    int32_t src = source.empty() ? 127 : source[i];
                    if (src == 0) {
                        continue;
                    }
                    illumination[i] = static_cast<uint8_t>(lightIntensity(prepared, lighting.points[i], lighting.normal, time, src));
                }
            }
        }

        void merge(UObject* light, const LightmapClip& clip, const std::vector<uint8_t>& illumination, int32_t width, float time, std::vector<uint8_t>& bytes)
        {
            Vector color = lightColor(light, time);
            int64_t palette[3] = {
                static_cast<int64_t>(std::floor(color.x * 65536.0f)),
                static_cast<int64_t>(std::floor(color.y * 65536.0f)),
                static_cast<int64_t>(std::floor(color.z * 65536.0f)),
            };
            uint8_t effect = actor::LightEffect(light);
            int32_t key = 0;
            for (int32_t v = clip.minV; v < clip.maxV; v++) {
                for (int32_t u = clip.minU; u < clip.maxU; u++) {
                    size_t i = static_cast<size_t>(v * width + u);
                    int32_t intensity = illumination[i];
                    if (effect == LE_TorchWaver) {
                        intensity = appFloor(static_cast<float>(intensity * (0.95 + 0.05 * static_cast<double>(lightRandomBase(key++))))) & 0xff;
                    } else if (effect == LE_FireWaver) {
                        intensity = appFloor(static_cast<float>(intensity * (0.80 + 0.20 * static_cast<double>(lightRandomBase(key++))))) & 0xff;
                    } else if (effect == LE_WateryShimmer) {
                        intensity = appFloor(static_cast<float>(intensity * (0.60 + 0.40 * static_cast<double>(lightRandom(key++))))) & 0xff;
                    }
                    for (size_t c = 0; c < 3; c++) {
                        int64_t add = std::min((intensity * palette[c]) >> 16, int64_t { 127 });
                        bytes[i * 3 + c] = static_cast<uint8_t>(std::min<int64_t>(bytes[i * 3 + c] + add, 127));
                    }
                }
            }
        }

        int32_t pointLeafModel(const UModel* model, const Vector& p)
        {
            if (!model || model->nodes.empty()) {
                return -1;
            }
            int32_t nodeIndex = 0;
            while (nodeIndex >= 0 && static_cast<size_t>(nodeIndex) < model->nodes.size()) {
                const BspNode& node = model->nodes[static_cast<size_t>(nodeIndex)];
                float d = node.plane.x * p.x + node.plane.y * p.y + node.plane.z * p.z - node.plane.w;
                if (d >= 0.0f) {
                    if (node.front < 0) {
                        return node.leaf[1];
                    }
                    nodeIndex = node.front;
                } else {
                    if (node.back < 0) {
                        return node.leaf[0];
                    }
                    nodeIndex = node.back;
                }
            }
            return -1;
        }

        constexpr int32_t Padding = 2;

        void padPixels(const std::vector<uint8_t>& bytes, int32_t width, int32_t height, std::vector<uint8_t>& pixels)
        {
            pixels.resize(static_cast<size_t>((width + 2 * Padding) * (height + 2 * Padding) * 4));
            size_t at = 0;
            for (int32_t y = -Padding; y < height + Padding; y++) {
                for (int32_t x = -Padding; x < width + Padding; x++) {
                    size_t i = static_cast<size_t>(std::clamp(y, 0, height - 1) * width + std::clamp(x, 0, width - 1)) * 3;
                    pixels[at + 0] = static_cast<uint8_t>(bytes[i + 0] * 2);
                    pixels[at + 1] = static_cast<uint8_t>(bytes[i + 1] * 2);
                    pixels[at + 2] = static_cast<uint8_t>(bytes[i + 2] * 2);
                    pixels[at + 3] = 255;
                    at += 4;
                }
            }
        }
    }

    Vector lightmapTexelPoint(UModel* model, const BspSurf& surf, int32_t x, int32_t y)
    {
        const LightMapIndex& index = model->lightMaps.at(static_cast<size_t>(surf.lightMap));
        SurfaceFrame frame = frameOf(model, surf);
        float u = frame.axisU.dot(frame.base) + index.pan.x + static_cast<float>(x) * index.uScale;
        float v = frame.axisV.dot(frame.base) + index.pan.y + static_cast<float>(y) * index.vScale;
        float d = frame.normal.dot(frame.base);
        return solvePlanePoint(frame, u, v, d);
    }

    LightmapClip lightmapClip(UModel* model, const BspSurf& surf, const Vector& lightLocation, float radius)
    {
        const LightMapIndex& index = model->lightMaps.at(static_cast<size_t>(surf.lightMap));
        SurfaceFrame frame = frameOf(model, surf);
        float planeDot = (lightLocation - frame.base).dot(frame.normal);
        float planeRadius = sqrtApprox(static_cast<float>(std::max(static_cast<double>(radius * radius) * 1.05 - static_cast<double>(planeDot * planeDot), 0.0)));
        Vector center = lightLocation - frame.normal * planeDot;
        float centerU = (center - frame.base).dot(frame.axisU) - index.pan.x;
        float centerV = (center - frame.base).dot(frame.axisV) - index.pan.y;
        float radiusU = planeRadius * sqrtApprox(frame.axisU.sizeSquared());
        float radiusV = planeRadius * sqrtApprox(frame.axisV.sizeSquared());
        LightmapClip clip;
        clip.minU = std::max(static_cast<int32_t>(std::nearbyint((centerU - radiusU) / index.uScale)), 0);
        clip.minV = std::max(static_cast<int32_t>(std::nearbyint((centerV - radiusV) / index.vScale)), 0);
        clip.maxU = std::min(static_cast<int32_t>(std::nearbyint((centerU + radiusU) / index.uScale)), index.uClamp);
        clip.maxV = std::min(static_cast<int32_t>(std::nearbyint((centerV + radiusV) / index.vScale)), index.vClamp);
        return clip;
    }

    Vector LightmapTransform::point(const Vector& local) const
    {
        if (identity) {
            return local;
        }
        return location + untransformVector(rotation, (local - prePivot) * scale);
    }

    Vector LightmapTransform::direction(const Vector& local) const
    {
        if (identity) {
            return local;
        }
        return untransformVector(rotation, local * Vector { 1.0f / scale.x, 1.0f / scale.y, 1.0f / scale.z }).normal();
    }

    Vector LightmapTransform::local(const Vector& world) const
    {
        if (identity) {
            return world;
        }
        return transformVector(rotation, world - location) * Vector { 1.0f / scale.x, 1.0f / scale.y, 1.0f / scale.z } + prePivot;
    }

    SurfaceLighting prepareSurfaceLighting(UModel* model, const BspSurf& surf, const Vector& ambient, const LightmapTransform& transform, const std::vector<UObject*>* lights)
    {
        SurfaceLighting lighting;
        lighting.transform = transform;
        const LightMapIndex& index = model->lightMaps.at(static_cast<size_t>(surf.lightMap));
        lighting.width = std::max(index.uClamp, 1);
        lighting.height = std::max(index.vClamp, 1);
        size_t count = static_cast<size_t>(lighting.width * lighting.height);
        uint8_t ambientBytes[3] = {
            static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::floor(ambient.x * 64.0f)), 0, 255)),
            static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::floor(ambient.y * 64.0f)), 0, 255)),
            static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::floor(ambient.z * 64.0f)), 0, 255)),
        };
#ifdef __vita__
        const uint8_t minAmb = transform.identity ? 2 : 6;
        ambientBytes[0] = std::max(ambientBytes[0], minAmb);
        ambientBytes[1] = std::max(ambientBytes[1], minAmb);
        ambientBytes[2] = std::max(ambientBytes[2], minAmb);
#endif
        lighting.base.resize(count * 3);
        for (size_t i = 0; i < count; i++) {
            lighting.base[i * 3 + 0] = ambientBytes[0];
            lighting.base[i * 3 + 1] = ambientBytes[1];
            lighting.base[i * 3 + 2] = ambientBytes[2];
        }
        lighting.points.resize(count);
        Vector p00 = transform.point(lightmapTexelPoint(model, surf, 0, 0));
        Vector stepX = transform.point(lightmapTexelPoint(model, surf, 1, 0)) - p00;
        Vector stepY = transform.point(lightmapTexelPoint(model, surf, 0, 1)) - p00;
        for (int32_t y = 0; y < lighting.height; y++) {
            Vector row = p00 + stepY * static_cast<float>(y);
            Vector* dst = lighting.points.data() + static_cast<size_t>(y * lighting.width);
            for (int32_t x = 0; x < lighting.width; x++) {
                dst[x] = row + stepX * static_cast<float>(x);
            }
        }
        lighting.normal = transform.direction(model->vectors.at(static_cast<size_t>(surf.vNormal)).normal());
        std::vector<uint8_t> shadow;
        std::vector<uint8_t> illumination;
        if (lights) {
            Vector worldBase = transform.point(model->points.at(static_cast<size_t>(surf.pBase)));
            for (UObject* light : *lights) {
                if (!lightOnSurfaces(light) || (actor::Location(light) - worldBase).dot(lighting.normal) <= 0) {
                    continue;
                }
                if (lightBakedOnSurfaces(light)) {
                    LightmapClip clip;
                    illuminate(model, surf, lighting, light, {}, 0, clip, illumination);
                    merge(light, clip, illumination, lighting.width, 0, lighting.base);
                    continue;
                }
                SurfaceLighting::Light entry;
                entry.light = light;
                entry.moving = lightMovesOnSurfaces(light);
                lighting.lights.push_back(std::move(entry));
            }
            // If an opened mover face received no direct front-hemisphere light (e.g. angled hatch),
            // apply soft indirect bounce from the gathered leaf lights so it doesn't stay pitch black.
            if (lighting.lights.empty()) {
                uint8_t maxB = 0;
                for (uint8_t b : lighting.base) {
                    if (b > maxB) maxB = b;
                }
                if (maxB <= 4) {
                    for (UObject* light : *lights) {
                        if (!lightOnSurfaces(light)) {
                            continue;
                        }
                        PreparedLight pl = prepareLight(light, actor::Location(light));
                        if (pl.radiusSquared <= 0.0f) {
                            continue;
                        }
                        Vector col = lightColor(light, 0.0f);
                        int64_t pal[3] = {
                            static_cast<int64_t>(std::floor(col.x * 65536.0f)),
                            static_cast<int64_t>(std::floor(col.y * 65536.0f)),
                            static_cast<int64_t>(std::floor(col.z * 65536.0f)),
                        };
                        for (size_t idx = 0; idx < count; idx++) {
                            Vector delta = pl.location - lighting.points[idx];
                            float d2 = delta.sizeSquared();
                            if (d2 >= pl.radiusSquared) {
                                continue;
                            }
                            float falloff = lightDistanceFalloff(d2 / pl.radiusSquared);
                            float invDist = d2 > 1e-4f ? (1.0f / sqrtApprox(d2)) : 0.0f;
                            float facing = 0.35f + 0.65f * std::max(0.0f, lighting.normal.dot(delta) * invDist);
                            int32_t intensity = static_cast<int32_t>(falloff * facing * 42.0f);
                            if (intensity > 0) {
                                for (size_t c = 0; c < 3; c++) {
                                    int64_t add = std::min((intensity * pal[c]) >> 16, int64_t { 14 });
                                    lighting.base[idx * 3 + c] = static_cast<uint8_t>(std::min<int64_t>(lighting.base[idx * 3 + c] + add, 16));
                                }
                            }
                        }
                    }
                }
            }
            return lighting;
        }
        if (index.lightActors < 0) {
            return lighting;
        }
        for (size_t slot = static_cast<size_t>(index.lightActors); slot < model->lights.size(); slot++) {
            UObject* light = model->lights[slot];
            if (!light) {
                break;
            }
            objects::ensureLoaded(light);
            if (!lightOnSurfaces(light)) {
                continue;
            }
            int32_t shadowIndex = static_cast<int32_t>(slot) - index.lightActors;
            if (lightBakedOnSurfaces(light)) {
                LightmapClip clip;
                loadShadow(model, index, shadowIndex, shadow);
                illuminate(model, surf, lighting, light, shadow, 0, clip, illumination);
                merge(light, clip, illumination, lighting.width, 0, lighting.base);
                continue;
            }
            SurfaceLighting::Light entry;
            entry.light = light;
            entry.moving = lightMovesOnSurfaces(light);
            if (!entry.moving) {
                loadShadow(model, index, shadowIndex, entry.source);
            }
            lighting.lights.push_back(std::move(entry));
        }
        return lighting;
    }

    void evaluateSurfaceLighting(SurfaceLighting& lighting, UModel* model, const BspSurf& surf, float time, std::vector<uint8_t>& bytes)
    {
        bytes = lighting.base;
        for (SurfaceLighting::Light& entry : lighting.lights) {
            if (!lightOnSurfaces(entry.light)) {
                continue;
            }
            uint8_t effect = actor::LightEffect(entry.light);
            bool spatial = entry.moving || (lightEffectSpatialDynamic(effect) && effect != LE_CloudCast);
            if (spatial || !entry.cached) {
                illuminate(model, surf, lighting, entry.light, entry.source, time, entry.clip, entry.illumination);
                entry.cached = !spatial;
            }
            merge(entry.light, entry.clip, entry.illumination, lighting.width, time, bytes);
        }
    }

    LightmapTexels computeLightmap(UModel* model, const BspSurf& surf, const Vector& ambient, float time)
    {
        SurfaceLighting lighting = prepareSurfaceLighting(model, surf, ambient);
        std::vector<uint8_t> bytes;
        evaluateSurfaceLighting(lighting, model, surf, time, bytes);
        LightmapTexels result;
        result.width = lighting.width;
        result.height = lighting.height;
        size_t count = static_cast<size_t>(result.width * result.height);
        result.colors.resize(count);
        for (size_t i = 0; i < count; i++) {
            result.colors[i] = Vector { static_cast<float>(bytes[i * 3 + 0]), static_cast<float>(bytes[i * 3 + 1]), static_cast<float>(bytes[i * 3 + 2]) } * (1.0f / 127.5f);
        }
        return result;
    }

    LightmapAtlas::LightmapAtlas(RenderDevice& renderDevice, int32_t size)
        : device(renderDevice)
        , PageSize(size)
    {
    }

    bool LightmapAtlas::built() const
    {
        return isBuilt;
    }

    LightmapAtlas::~LightmapAtlas()
    {
        clear();
    }

    void LightmapAtlas::clear()
    {
        device.deleteLightmaps(textures);
        textures.clear();
        device.deleteLightmaps(fogTextures);
        fogTextures.clear();
        pages.clear();
        placements.clear();
        variantPlacements.clear();
        variantIndex.clear();
        animated.clear();
        isBuilt = false;
    }

    bool LightmapAtlas::place(int32_t width, int32_t height, LightmapPlacement& placement)
    {
        int32_t paddedWidth = width + 2 * Padding;
        int32_t paddedHeight = height + 2 * Padding;
        if (paddedWidth > PageSize || paddedHeight > PageSize) {
            return false;
        }
        for (int32_t attempt = 0; attempt < 2; attempt++) {
            if (pages.empty() || attempt == 1) {
#ifdef __vita__
                if (!pages.empty() && !pages.back().pixels.empty()) {
                    textures.push_back(device.createLightmap(PageSize, pages.back().pixels.data()));
                    pages.back().pixels.clear();
                    pages.back().pixels.shrink_to_fit();
                }
#endif
                Page page;
                page.pixels.assign(static_cast<size_t>(PageSize * PageSize * 4), 255);
                pages.push_back(std::move(page));
            }
            Page& page = pages.back();
            if (page.shelfX + paddedWidth > PageSize) {
                page.shelfX = 0;
                page.shelfY += page.shelfHeight;
                page.shelfHeight = 0;
            }
            if (page.shelfY + paddedHeight <= PageSize) {
                placement.page = static_cast<int32_t>(pages.size() - 1);
                placement.x = page.shelfX + Padding;
                placement.y = page.shelfY + Padding;
                placement.width = width;
                placement.height = height;
                page.shelfX += paddedWidth;
                page.shelfHeight = std::max(page.shelfHeight, paddedHeight);
                return true;
            }
        }
        return false;
    }

    void LightmapAtlas::store(UModel* model, size_t surfIndex, const Vector& ambient, float time, const LightmapTransform& transform, const std::vector<UObject*>* lights, LightmapPlacement& placement, int32_t variant, std::vector<int32_t>* surfAnimated)
    {
        const BspSurf& surf = model->surfs[surfIndex];
        SurfaceLighting lighting = prepareSurfaceLighting(model, surf, ambient, transform, lights);
        if (!place(lighting.width, lighting.height, placement)) {
            return;
        }
        std::vector<uint8_t> bytes;
        std::vector<uint8_t> pixels;
        evaluateSurfaceLighting(lighting, model, surf, time, bytes);
        padPixels(bytes, lighting.width, lighting.height, pixels);
        Page& page = pages[static_cast<size_t>(placement.page)];
        size_t rowBytes = static_cast<size_t>(lighting.width + 2 * Padding) * 4;
        for (int32_t y = 0; y < lighting.height + 2 * Padding; y++) {
            size_t at = static_cast<size_t>(((placement.y - Padding + y) * PageSize + placement.x - Padding) * 4);
            std::copy_n(pixels.data() + static_cast<size_t>(y) * rowBytes, rowBytes, page.pixels.data() + at);
        }
        if (!lighting.lights.empty()) {
            if (surfAnimated) {
                (*surfAnimated)[surfIndex] = static_cast<int32_t>(animated.size());
            }
            Animated entry;
            entry.surf = surfIndex;
            entry.lightMap = static_cast<size_t>(surf.lightMap);
            entry.variant = variant;
            entry.lighting = std::move(lighting);
            entry.bytes = bytes;
            animated.push_back(std::move(entry));
        }
    }

    const LightmapPlacement* LightmapAtlas::placementFor(int32_t lightMap, int32_t zone) const
    {
        if (lightMap < 0 || static_cast<size_t>(lightMap) >= placements.size()) {
            return nullptr;
        }
        if (zone >= 0) {
            auto found = variantIndex.find((static_cast<uint64_t>(lightMap) << 8) | static_cast<uint64_t>(zone & 0xff));
            if (found != variantIndex.end()) {
                return &variantPlacements[found->second].second;
            }
        }
        return &placements[static_cast<size_t>(lightMap)];
    }

    void LightmapAtlas::build(UModel* model, const std::vector<Vector>& surfAmbient, float time, const LightmapTransform& transform, const std::vector<UObject*>* lights, const std::vector<LightmapVariant>* variants)
    {
        clear();
        isBuilt = true;
        placements.assign(model->lightMaps.size(), LightmapPlacement {});
        std::vector<int32_t> surfAnimated(model->surfs.size(), -1);
#ifdef __vita__
        for (UObject* light : model->lights) {
            if (light) {
                objects::ensureLoaded(light);
            }
        }
        std::vector<size_t> surfJobs;
        std::vector<uint8_t> lmClaimed(model->lightMaps.size(), 0);
        surfJobs.reserve(model->lightMaps.size());
        for (size_t surfIndex = 0; surfIndex < model->surfs.size(); surfIndex++) {
            const BspSurf& surf = model->surfs[surfIndex];
            if (surf.lightMap < 0 || static_cast<size_t>(surf.lightMap) >= model->lightMaps.size()) {
                continue;
            }
            if (lmClaimed[static_cast<size_t>(surf.lightMap)]) {
                continue;
            }
            lmClaimed[static_cast<size_t>(surf.lightMap)] = 1;
            surfJobs.push_back(surfIndex);
        }

        if (lights == nullptr && surfJobs.size() >= 32) {
            // Precompute all light properties once on Core 0 (zero ensureLoaded/prepareLight/lightColor calls inside 4-core workers)
            struct PreLight {
                bool onSurfaces = false;
                bool baked = false;
                bool moving = false;
                uint8_t effect = 0;
                Vector localLoc;
                PreparedLight prepared {};
                int64_t palette[3] = {};
            };
            std::vector<PreLight> preLights(model->lights.size());
            for (size_t i = 0; i < model->lights.size(); i++) {
                UObject* l = model->lights[i];
                if (!l || !lightOnSurfaces(l)) {
                    continue;
                }
                PreLight& pl = preLights[i];
                pl.onSurfaces = true;
                pl.baked = lightBakedOnSurfaces(l);
                pl.moving = lightMovesOnSurfaces(l);
                pl.effect = actor::LightEffect(l);
                Vector loc = actor::Location(l);
                pl.localLoc = transform.local(loc);
                pl.prepared = prepareLight(l, loc);
                Vector col = lightColor(l, pl.baked ? 0.0f : time);
                pl.palette[0] = static_cast<int64_t>(std::floor(col.x * 65536.0f));
                pl.palette[1] = static_cast<int64_t>(std::floor(col.y * 65536.0f));
                pl.palette[2] = static_cast<int64_t>(std::floor(col.z * 65536.0f));
            }

            std::vector<int32_t> surfLeaf(model->surfs.size(), -1);
            for (const BspNode& node : model->nodes) {
                if (node.surf >= 0 && static_cast<size_t>(node.surf) < surfLeaf.size() && surfLeaf[static_cast<size_t>(node.surf)] < 0 && node.leaf[1] >= 0) {
                    surfLeaf[static_cast<size_t>(node.surf)] = node.leaf[1];
                }
            }

            std::atomic<size_t> nextJob { 0 };
            SDL_mutex* placeMutex = SDL_CreateMutex();
            struct FastWorkerCtx {
                LightmapAtlas* atlas;
                UModel* model;
                const std::vector<Vector>* surfAmbient;
                const std::vector<int32_t>* surfLeaf;
                float time;
                const LightmapTransform* transform;
                const std::vector<size_t>* surfJobs;
                const std::vector<PreLight>* preLights;
                std::vector<int32_t>* surfAnimated;
                std::atomic<size_t>* nextJob;
                SDL_mutex* placeMutex;
                int affinity;
            };
            struct FastEntry {
                static int run(void* argp)
                {
                    const FastWorkerCtx* ctx = static_cast<const FastWorkerCtx*>(argp);
                    if (ctx->affinity != 0) {
                        if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, ctx->affinity) < 0 && ctx->affinity == 0x80000) {
                            sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, 0x40000);
                        }
                    }
                    // Thread-local reusable buffers: zero malloc/free lock contention across 4 cores!
                    std::vector<uint8_t> base;
                    std::vector<Vector> points;
                    std::vector<uint8_t> shadow;
                    std::vector<uint8_t> scratchBytes;
                    std::vector<uint8_t> pixels;
                    base.reserve(4096 * 3);
                    points.reserve(4096);
                    shadow.reserve(4096);
                    scratchBytes.reserve(4096 * 3);
                    pixels.reserve(4600 * 4);

                    UModel* m = ctx->model;
                    const size_t total = ctx->surfJobs->size();
                    const LightmapTransform& xform = *ctx->transform;
                    while (true) {
                        size_t start = ctx->nextJob->fetch_add(16, std::memory_order_relaxed);
                        if (start >= total) {
                            break;
                        }
                        size_t end = std::min(start + 16, total);
                        for (size_t j = start; j < end; j++) {
                            size_t surfIndex = (*ctx->surfJobs)[j];
                            const BspSurf& surf = m->surfs[surfIndex];
                            const LightMapIndex& index = m->lightMaps[static_cast<size_t>(surf.lightMap)];
                            int32_t w = std::max(index.uClamp, 1);
                            int32_t h = std::max(index.vClamp, 1);
                            size_t count = static_cast<size_t>(w * h);
                            Vector ambient = surfIndex < ctx->surfAmbient->size() ? (*ctx->surfAmbient)[surfIndex] : Vector {};
                            const uint8_t minAmb = xform.identity ? 2 : 6;
                            uint8_t amb[3] = {
                                std::max(static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::floor(ambient.x * 64.0f)), 0, 255)), minAmb),
                                std::max(static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::floor(ambient.y * 64.0f)), 0, 255)), minAmb),
                                std::max(static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::floor(ambient.z * 64.0f)), 0, 255)), minAmb),
                            };
                            base.resize(count * 3);
                            for (size_t i = 0; i < count; i++) {
                                base[i * 3 + 0] = amb[0];
                                base[i * 3 + 1] = amb[1];
                                base[i * 3 + 2] = amb[2];
                            }
                            points.resize(count);
                            SurfaceFrame sf = frameOf(m, surf);
                            float u0 = sf.axisU.dot(sf.base) + index.pan.x;
                            float v0 = sf.axisV.dot(sf.base) + index.pan.y;
                            float d = sf.normal.dot(sf.base);
                            Vector p00 = xform.point(solvePlanePoint(sf, u0, v0, d));
                            Vector stepX = xform.point(solvePlanePoint(sf, u0 + index.uScale, v0, d)) - p00;
                            Vector stepY = xform.point(solvePlanePoint(sf, u0, v0 + index.vScale, d)) - p00;
                            for (int32_t y = 0; y < h; y++) {
                                Vector row = p00 + stepY * static_cast<float>(y);
                                Vector* dst = points.data() + static_cast<size_t>(y * w);
                                for (int32_t x = 0; x < w; x++) {
                                    dst[x] = row + stepX * static_cast<float>(x);
                                }
                            }
                            Vector normal = xform.direction(sf.normal.normal());
                            bool hasDynamic = false;
                            if (index.lightActors >= 0) {
                                float axisULen = sqrtApprox(sf.axisU.sizeSquared());
                                float axisVLen = sqrtApprox(sf.axisV.sizeSquared());
                                float invUScale = 1.0f / index.uScale;
                                float invVScale = 1.0f / index.vScale;
                                for (size_t slot = static_cast<size_t>(index.lightActors); slot < m->lights.size(); slot++) {
                                    UObject* light = m->lights[slot];
                                    if (!light) {
                                        break;
                                    }
                                    const PreLight& pl = (*ctx->preLights)[slot];
                                    if (!pl.onSurfaces) {
                                        continue;
                                    }
                                    if (!pl.baked) {
                                        hasDynamic = true;
                                        continue;
                                    }
                                    // Inline lightmapClip + fused shadow/illuminate/merge for baked lights (zero extra buffers!)
                                    float planeDot = (pl.localLoc - sf.base).dot(sf.normal);
                                    double rSq = static_cast<double>(pl.prepared.radius * pl.prepared.radius) * 1.05 - static_cast<double>(planeDot * planeDot);
                                    if (rSq <= 0.0) {
                                        continue;
                                    }
                                    float planeRadius = sqrtApprox(static_cast<float>(rSq));
                                    Vector center = pl.localLoc - sf.normal * planeDot;
                                    float centerU = (center - sf.base).dot(sf.axisU) - index.pan.x;
                                    float centerV = (center - sf.base).dot(sf.axisV) - index.pan.y;
                                    float radiusU = planeRadius * axisULen;
                                    float radiusV = planeRadius * axisVLen;
                                    int32_t minU = std::max(static_cast<int32_t>(std::nearbyint((centerU - radiusU) * invUScale)), 0);
                                    int32_t minV = std::max(static_cast<int32_t>(std::nearbyint((centerV - radiusV) * invVScale)), 0);
                                    int32_t maxU = std::min(static_cast<int32_t>(std::nearbyint((centerU + radiusU) * invUScale)), index.uClamp);
                                    int32_t maxV = std::min(static_cast<int32_t>(std::nearbyint((centerV + radiusV) * invVScale)), index.vClamp);
                                    if (minU >= maxU || minV >= maxV) {
                                        continue;
                                    }
                                    int32_t shadowIndex = static_cast<int32_t>(slot) - index.lightActors;
                                    loadShadow(m, index, shadowIndex, shadow);
                                    const uint8_t* shData = shadow.data();
                                    const bool hasSh = !shadow.empty();
                                    const uint8_t eff = pl.effect;
                                    int32_t key = 0;
                                    for (int32_t v = minV; v < maxV; v++) {
                                        size_t rowOff = static_cast<size_t>(v * w);
                                        for (int32_t u = minU; u < maxU; u++) {
                                            size_t idx = rowOff + static_cast<size_t>(u);
                                            int32_t src = hasSh ? shData[idx] : 127;
                                            if (src == 0) {
                                                if (eff == LE_TorchWaver || eff == LE_FireWaver || eff == LE_WateryShimmer) {
                                                    key++;
                                                }
                                                continue;
                                            }
                                            int32_t intensity = lightIntensity(pl.prepared, points[idx], normal, 0.0f, src);
                                            if (eff == LE_TorchWaver) {
                                                intensity = appFloor(static_cast<float>(intensity * (0.95 + 0.05 * static_cast<double>(lightRandomBase(key++))))) & 0xff;
                                            } else if (eff == LE_FireWaver) {
                                                intensity = appFloor(static_cast<float>(intensity * (0.80 + 0.20 * static_cast<double>(lightRandomBase(key++))))) & 0xff;
                                            } else if (eff == LE_WateryShimmer) {
                                                intensity = appFloor(static_cast<float>(intensity * (0.60 + 0.40 * static_cast<double>(lightRandom(key++))))) & 0xff;
                                            }
                                            if (intensity > 0) {
                                                for (size_t c = 0; c < 3; c++) {
                                                    int64_t add = std::min((intensity * pl.palette[c]) >> 16, int64_t { 127 });
                                                    base[idx * 3 + c] = static_cast<uint8_t>(std::min<int64_t>(base[idx * 3 + c] + add, 127));
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            if (!hasDynamic) {
                                // If the entire surface baked completely pitch-black (e.g. a recessed BSP
                                // pedestal under an overhanging table with an empty lightActors list, or a
                                // hatch shaft wall in a zone with AmbientBrightness=0), add soft indirect
                                // room bounce from lights in this surface's list or its front BSP leaf.
                                // Dark rooms with no nearby lights remain dark.
                                uint8_t maxBase = 0;
                                for (size_t i = 0; i < count * 3; i++) {
                                    if (base[i] > maxBase) {
                                        maxBase = base[i];
                                    }
                                }
                                if (maxBase <= 4) {
                                    int32_t listStart = index.lightActors;
                                    // Treat an empty light list (m->lights[listStart] == nullptr) the same as -1!
                                    if (listStart >= 0 && (static_cast<size_t>(listStart) >= m->lights.size() || !m->lights[static_cast<size_t>(listStart)])) {
                                        listStart = -1;
                                    }
                                    if (listStart < 0 && !m->leaves.empty()) {
                                        int32_t lf = (surfIndex < ctx->surfLeaf->size()) ? (*ctx->surfLeaf)[surfIndex] : -1;
                                        if (lf < 0 && count > 0) {
                                            Vector center = points[count / 2];
                                            lf = pointLeafModel(m, center + normal * 8.0f);
                                            if (lf < 0) {
                                                lf = pointLeafModel(m, center + normal * 24.0f);
                                            }
                                        }
                                        if (lf >= 0 && static_cast<size_t>(lf) < m->leaves.size()) {
                                            listStart = m->leaves[static_cast<size_t>(lf)].permeating;
                                        }
                                    }
                                    if (listStart >= 0) {
                                        for (size_t slot = static_cast<size_t>(listStart); slot < m->lights.size(); slot++) {
                                            UObject* light = m->lights[slot];
                                            if (!light) {
                                                break;
                                            }
                                            const PreLight& pl = (*ctx->preLights)[slot];
                                            if (!pl.onSurfaces || pl.prepared.radiusSquared <= 0.0f) {
                                                continue;
                                            }
                                            for (size_t idx = 0; idx < count; idx++) {
                                                Vector delta = pl.prepared.location - points[idx];
                                                float d2 = delta.sizeSquared();
                                                if (d2 >= pl.prepared.radiusSquared) {
                                                    continue;
                                                }
                                                float falloff = lightDistanceFalloff(d2 / pl.prepared.radiusSquared);
                                                if (falloff <= 0.0f) {
                                                    continue;
                                                }
                                                float invDist = d2 > 1e-4f ? (1.0f / sqrtApprox(d2)) : 0.0f;
                                                float facing = 0.35f + 0.65f * std::max(0.0f, normal.dot(delta) * invDist);
                                                int32_t intensity = static_cast<int32_t>(falloff * facing * 42.0f);
                                                if (intensity > 0) {
                                                    for (size_t c = 0; c < 3; c++) {
                                                        int64_t add = std::min((intensity * pl.palette[c]) >> 16, int64_t { 14 });
                                                        base[idx * 3 + c] = static_cast<uint8_t>(std::min<int64_t>(base[idx * 3 + c] + add, 16));
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            SurfaceLighting dynLighting;
                            const std::vector<uint8_t>* finalBytes = &base;
                            if (hasDynamic) {
                                dynLighting.width = w;
                                dynLighting.height = h;
                                dynLighting.transform = xform;
                                dynLighting.normal = normal;
                                dynLighting.base = base;
                                dynLighting.points = points;
                                for (size_t slot = static_cast<size_t>(index.lightActors); slot < m->lights.size(); slot++) {
                                    UObject* light = m->lights[slot];
                                    if (!light) {
                                        break;
                                    }
                                    const PreLight& pl = (*ctx->preLights)[slot];
                                    if (!pl.onSurfaces || pl.baked) {
                                        continue;
                                    }
                                    SurfaceLighting::Light entry;
                                    entry.light = light;
                                    entry.moving = pl.moving;
                                    if (!entry.moving) {
                                        loadShadow(m, index, static_cast<int32_t>(slot) - index.lightActors, entry.source);
                                    }
                                    dynLighting.lights.push_back(std::move(entry));
                                }
                                evaluateSurfaceLighting(dynLighting, m, surf, ctx->time, scratchBytes);
                                finalBytes = &scratchBytes;
                            }
                            padPixels(*finalBytes, w, h, pixels);
                            SDL_LockMutex(ctx->placeMutex);
                            LightmapPlacement& placement = ctx->atlas->placements[static_cast<size_t>(surf.lightMap)];
                            if (ctx->atlas->place(w, h, placement)) {
                                Page& page = ctx->atlas->pages[static_cast<size_t>(placement.page)];
                                size_t rowBytes = static_cast<size_t>(w + 2 * Padding) * 4;
                                for (int32_t y = 0; y < h + 2 * Padding; y++) {
                                    size_t at = static_cast<size_t>(((placement.y - Padding + y) * ctx->atlas->PageSize + placement.x - Padding) * 4);
                                    std::copy_n(pixels.data() + static_cast<size_t>(y) * rowBytes, rowBytes, page.pixels.data() + at);
                                }
                                if (hasDynamic) {
                                    (*ctx->surfAnimated)[surfIndex] = static_cast<int32_t>(ctx->atlas->animated.size());
                                    Animated entry;
                                    entry.surf = surfIndex;
                                    entry.lightMap = static_cast<size_t>(surf.lightMap);
                                    entry.variant = -1;
                                    entry.lighting = std::move(dynLighting);
                                    entry.bytes = scratchBytes;
                                    ctx->atlas->animated.push_back(std::move(entry));
                                }
                            }
                            SDL_UnlockMutex(ctx->placeMutex);
                        }
                    }
                    return 0;
                }
            };

            FastWorkerCtx ctx0 { this, model, &surfAmbient, &surfLeaf, time, &transform, &surfJobs, &preLights, &surfAnimated, &nextJob, placeMutex, 0 };
            FastWorkerCtx ctx1 { this, model, &surfAmbient, &surfLeaf, time, &transform, &surfJobs, &preLights, &surfAnimated, &nextJob, placeMutex, 0x20000 };
            FastWorkerCtx ctx2 { this, model, &surfAmbient, &surfLeaf, time, &transform, &surfJobs, &preLights, &surfAnimated, &nextJob, placeMutex, 0x40000 };
            FastWorkerCtx ctx3 { this, model, &surfAmbient, &surfLeaf, time, &transform, &surfJobs, &preLights, &surfAnimated, &nextJob, placeMutex, 0x80000 };
            SDL_Thread* t1 = SDL_CreateThread(FastEntry::run, "lm_c1", &ctx1);
            SDL_Thread* t2 = SDL_CreateThread(FastEntry::run, "lm_c2", &ctx2);
            SDL_Thread* t3 = SDL_CreateThread(FastEntry::run, "lm_c3", &ctx3);
            FastEntry::run(&ctx0);
            if (t1) SDL_WaitThread(t1, nullptr);
            if (t2) SDL_WaitThread(t2, nullptr);
            if (t3) SDL_WaitThread(t3, nullptr);
            SDL_DestroyMutex(placeMutex);
        } else {
            for (size_t surfIndex : surfJobs) {
                const BspSurf& surf = model->surfs[surfIndex];
                LightmapPlacement& placement = placements[static_cast<size_t>(surf.lightMap)];
                Vector ambient = surfIndex < surfAmbient.size() ? surfAmbient[surfIndex] : Vector {};
                store(model, surfIndex, ambient, time, transform, lights, placement, -1, &surfAnimated);
            }
        }
#else
        for (size_t surfIndex = 0; surfIndex < model->surfs.size(); surfIndex++) {
            const BspSurf& surf = model->surfs[surfIndex];
            if (surf.lightMap < 0 || static_cast<size_t>(surf.lightMap) >= model->lightMaps.size()) {
                continue;
            }
            LightmapPlacement& placement = placements[static_cast<size_t>(surf.lightMap)];
            if (placement.page >= 0) {
                continue;
            }
            Vector ambient = surfIndex < surfAmbient.size() ? surfAmbient[surfIndex] : Vector {};
            store(model, surfIndex, ambient, time, transform, lights, placement, -1, &surfAnimated);
        }
#endif
        if (variants) {
            variantPlacements.reserve(variants->size());
            for (const LightmapVariant& variant : *variants) {
                const BspSurf& surf = model->surfs[static_cast<size_t>(variant.surf)];
                if (surf.lightMap < 0 || static_cast<size_t>(surf.lightMap) >= model->lightMaps.size()) {
                    continue;
                }
                uint64_t key = (static_cast<uint64_t>(surf.lightMap) << 8) | variant.zone;
                variantIndex[key] = variantPlacements.size();
                variantPlacements.emplace_back(key, LightmapPlacement {});
                store(model, static_cast<size_t>(variant.surf), variant.ambient, time, transform, lights, variantPlacements.back().second, static_cast<int32_t>(variantPlacements.size() - 1), nullptr);
            }
        }
        for (const BspNode& node : model->nodes) {
            if (node.surf < 0 || static_cast<size_t>(node.surf) >= surfAnimated.size() || surfAnimated[static_cast<size_t>(node.surf)] < 0) {
                continue;
            }
            animated[static_cast<size_t>(surfAnimated[static_cast<size_t>(node.surf)])].zones |= 1ull << (node.zone[1] & 63);
        }
        for (Animated& entry : animated) {
            if (entry.variant < 0 || surfAnimated[entry.surf] < 0) {
                continue;
            }
            entry.zones = 1ull << (variantPlacements[static_cast<size_t>(entry.variant)].first & 63);
        }
        textures.resize(pages.size(), 0);
        for (size_t i = 0; i < pages.size(); i++) {
            if (!textures[i] && !pages[i].pixels.empty()) {
                textures[i] = device.createLightmap(PageSize, pages[i].pixels.data());
            }
            pages[i].pixels.clear();
            pages[i].pixels.shrink_to_fit();
        }
    }

    void LightmapAtlas::animate(UModel* model, float time, uint64_t frame, const std::function<bool(size_t surf, uint64_t zones)>& visible)
    {
        std::vector<uint8_t> bytes;
#ifdef __vita__
        int updatesThisFrame = 0;
#endif
        for (Animated& entry : animated) {
#ifdef __vita__
            if (entry.frame != 0 && frame - entry.frame < 6) {
                continue;
            }
            if (updatesThisFrame >= 2) {
                break;
            }
#endif
            if (entry.frame == frame || !visible(entry.surf, entry.zones)) {
                continue;
            }
            entry.frame = frame;
            evaluateSurfaceLighting(entry.lighting, model, model->surfs[entry.surf], time, bytes);
            if (bytes == entry.bytes) {
                continue;
            }
            entry.bytes.swap(bytes);
            const LightmapPlacement& placement = entry.variant >= 0 ? variantPlacements[static_cast<size_t>(entry.variant)].second : placements[entry.lightMap];
            padPixels(entry.bytes, entry.lighting.width, entry.lighting.height, entry.pixels);
            device.updateLightmap(textures[static_cast<size_t>(placement.page)], placement.x - Padding, placement.y - Padding, entry.lighting.width + 2 * Padding, entry.lighting.height + 2 * Padding, entry.pixels.data());
#ifdef __vita__
            updatesThisFrame++;
#endif
        }
    }

    bool LightmapAtlas::texCoord(UModel* model, const BspSurf& surf, const Vector& point, float& s, float& t, int32_t& page, int32_t zone) const
    {
        const LightmapPlacement* found = placementFor(surf.lightMap, zone);
        if (!found || found->page < 0) {
            return false;
        }
        const LightmapPlacement& placement = *found;
        if (placement.page < 0) {
            return false;
        }
        const LightMapIndex& index = model->lightMaps[static_cast<size_t>(surf.lightMap)];
        SurfaceFrame frame = frameOf(model, surf);
        float panU = frame.axisU.dot(frame.base) + index.pan.x - 0.5f * index.uScale;
        float panV = frame.axisV.dot(frame.base) + index.pan.y - 0.5f * index.vScale;
        float localS = (frame.axisU.dot(point) - panU) / index.uScale;
        float localT = (frame.axisV.dot(point) - panV) / index.vScale;
        s = (static_cast<float>(placement.x) + localS) / static_cast<float>(PageSize);
        t = (static_cast<float>(placement.y) + localT) / static_cast<float>(PageSize);
        page = placement.page;
        return true;
    }

    void LightmapAtlas::uploadFog(const BspSurf& surf, int32_t width, int32_t height, const std::vector<uint8_t>& bytes)
    {
        if (surf.lightMap < 0 || static_cast<size_t>(surf.lightMap) >= placements.size()) {
            return;
        }
        std::vector<const LightmapPlacement*> targets { &placements[static_cast<size_t>(surf.lightMap)] };
        for (const auto& [key, variant] : variantPlacements) {
            if ((key >> 8) == static_cast<uint64_t>(surf.lightMap)) {
                targets.push_back(&variant);
            }
        }
        if (fogTextures.empty() && !textures.empty()) {
            fogTextures.resize(textures.size());
            std::vector<uint8_t> zeros(static_cast<size_t>(PageSize * PageSize * 4), 0);
            for (uint32_t& id : fogTextures) {
                id = device.createLightmap(PageSize, zeros.data());
            }
        }
        padPixels(bytes, width, height, fogPixels);
        for (size_t i = 3; i < fogPixels.size(); i += 4) {
            fogPixels[i] = 0;
        }
        for (const LightmapPlacement* placement : targets) {
            if (placement->page < 0 || static_cast<size_t>(placement->page) >= fogTextures.size()) {
                continue;
            }
            device.updateLightmap(fogTextures[static_cast<size_t>(placement->page)], placement->x - Padding, placement->y - Padding, width + 2 * Padding, height + 2 * Padding, fogPixels.data());
        }
    }

    uint32_t LightmapAtlas::fogTexture(int32_t page) const
    {
        if (page < 0 || static_cast<size_t>(page) >= fogTextures.size()) {
            return 0;
        }
        return fogTextures[static_cast<size_t>(page)];
    }

    uint32_t LightmapAtlas::texture(int32_t page) const
    {
        if (page < 0 || static_cast<size_t>(page) >= textures.size()) {
            return 0;
        }
        return textures[static_cast<size_t>(page)];
    }
}
