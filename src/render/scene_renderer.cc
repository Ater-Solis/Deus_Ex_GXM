#include "render/scene_renderer.h"

#include "core/objects.h"
#include "engine/mesh.h"
#include "engine/props_engine.h"
#include "engine/world.h"
#ifdef DX_VITA_GXM
#include "render/gxm_context.h"
#include "render/gxm_device.h"
#else
#include "render/gl_device.h"
#endif
#include "render/lighting.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#ifdef __vita__
#include <SDL_mutex.h>
#include <SDL_thread.h>
#include <arm_neon.h>
#include <cstdarg>
#include <cstdio>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
extern "C" void dxVitaLogAppend(const char* text, size_t len);
#endif

namespace dx {
    namespace {
#ifdef __vita__
        void vitaRenderLog(const char* fmt, ...)
        {
            char buf[512];
            va_list args;
            va_start(args, fmt);
            int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
            va_end(args);
            if (n <= 0) {
                return;
            }
            size_t len = static_cast<size_t>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1)));
            dxVitaLogAppend(buf, len);
        }

        struct VitaRenderProfile {
            double lightsMs = 0.0;
            double visMs = 0.0;
            double skyMs = 0.0;
            double mirrorsMs = 0.0;
            double coronasMs = 0.0;
            double beginEndMs = 0.0;
            double worldMs = 0.0;
            double worldGatherMs = 0.0;
            double actorsMs = 0.0;
            double transMs = 0.0;
            double fogMs = 0.0;
            int transSurfs = 0;
            int transItems = 0;
            double actorCullMs = 0.0;
            double preposeSetupMs = 0.0;
            double preposeWorkMs = 0.0;
            double actorDrawMs = 0.0;
            double actorFlushMs = 0.0;
            int actorDrawn = 0;
            int meshFastHits = 0;
            int meshMisses = 0;
            double drawGpuStaticMs = 0.0;
            double drawMeshWithMs = 0.0;
            double drawMeshWithHitMs = 0.0;
            double drawMeshWithMissMs = 0.0;
            const char* mwMaxClass = "";
            double mwMaxSingleMs = 0.0;
            double drawBrushMs = 0.0;
            double drawSpriteMs = 0.0;
            double drawDecalMs = 0.0;
            int skyActorsCount = 0;
            int frames = 0;
        };
        struct VitaRenderable {
            UObject* actor = nullptr;
            uint8_t flags = 0; // bit 0: Mover, bit 1: Pawn, bit 2: bStatic (fast path), bit 3: hasRenderIter
            uint8_t cachedDrawType = 255;
            uint8_t cachedZone = 0;
            int32_t cachedLeaf = -2;
            Vector lastLoc { 1e30f, 1e30f, 1e30f };
            float cachedDrawScale = -1.0f;
            float cachedRadius = 0.0f;
            UObject* cachedAsset = nullptr;
        };
        std::vector<VitaRenderable> vitaRenderables;
        ULevel* vitaRenderablesLevel = nullptr;
        size_t vitaScannedActors = 0;
        UObject* vitaLastActor = nullptr;
        std::unordered_set<UObject*> vitaRenderableSet;

        VitaRenderProfile vitaProf;
#endif
        constexpr float sceneNearPlane = 4.0f;
        constexpr float sceneFarPlane = 65536.0f;
        constexpr float overlayNearPlane = 1.0f;
        const Name nameActor("Actor");
        const Name nameDecal("Decal");
        const Name nameLevelInfo("LevelInfo");
        const Name nameMover("Mover");
        const Name namePawn("Pawn");
        const Name namePlayerPawn("PlayerPawn");
        const Name nameSkyZoneInfo("SkyZoneInfo");
        const Name nameZoneInfo("ZoneInfo");

        constexpr uint32_t PF_Invisible = 0x00000001;
        constexpr uint32_t PF_Masked = 0x00000002;
        constexpr uint32_t PF_Translucent = 0x00000004;
        constexpr uint32_t PF_Environment = 0x00000010;
        constexpr uint32_t PF_Modulated = 0x00000040;
        constexpr uint32_t PF_FakeBackdrop = 0x00000080;
        constexpr uint32_t PF_TwoSided = 0x00000100;
        constexpr uint32_t PF_AutoUPan = 0x00000200;
        constexpr uint32_t PF_AutoVPan = 0x00000400;
        constexpr uint32_t PF_SmallWavy = 0x00002000;
        constexpr uint32_t PF_SpecialLit = 0x00100000;
        constexpr uint32_t PF_Unlit = 0x00400000;
        constexpr uint32_t PF_Portal = 0x04000000;
        constexpr uint32_t PF_Mirrored = 0x08000000;
        constexpr int32_t MaxFrameRecursion = 4;

        constexpr uint8_t DT_Sprite = 1;
        constexpr uint8_t DT_Mesh = 2;
        constexpr uint8_t DT_Brush = 3;
        constexpr uint8_t DT_SpriteAnimOnce = 7;

        constexpr uint8_t STY_None = 0;
        constexpr uint8_t STY_Masked = 2;
        constexpr uint8_t STY_Translucent = 3;
        constexpr uint8_t STY_Modulated = 4;

        bool isTranslucentFlags(uint32_t flags)
        {
            return (flags & (PF_Translucent | PF_Modulated)) != 0;
        }

        uint32_t styleFlags(UObject* actor)
        {
            switch (actor::Style(actor)) {
            case STY_Masked:
                return PF_Masked;
            case STY_Translucent:
                return PF_Translucent;
            case STY_Modulated:
                return PF_Modulated;
            default:
                return 0;
            }
        }

        uint32_t textureFlags(UTexture* texture)
        {
            if (!texture || !texture->data) {
                return 0;
            }
            uint32_t flags = 0;
            if (texture::bMasked(texture)) {
                flags |= PF_Masked;
            }
            if (texture::bTransparent(texture)) {
                flags |= PF_Translucent;
            }
            if (texture::bModulate(texture)) {
                flags |= PF_Modulated;
            }
            if (texture::bUnlit(texture)) {
                flags |= PF_Unlit;
            }
            if (texture::bTwoSided(texture)) {
                flags |= PF_TwoSided;
            }
            return flags;
        }

        UTexture* asTexture(UObject* object)
        {
            if (!object) {
                return nullptr;
            }
            objects::ensureLoaded(object);
            return cast<UTexture>(object);
        }

        void boundingSphere(const std::vector<Vector>& points, Vector& center, float& radius)
        {
            if (points.empty()) {
                center = {};
                radius = 0;
                return;
            }
            Vector low = points[0];
            Vector high = points[0];
            for (const Vector& point : points) {
                low = { std::min(low.x, point.x), std::min(low.y, point.y), std::min(low.z, point.z) };
                high = { std::max(high.x, point.x), std::max(high.y, point.y), std::max(high.z, point.z) };
            }
            center = (low + high) * 0.5f;
            float radiusSquared = 0;
            for (const Vector& point : points) {
                radiusSquared = std::max(radiusSquared, (point - center).sizeSquared());
            }
            radius = std::sqrt(radiusSquared) + 1.0f;
        }

        bool sameVector(const Vector& a, const Vector& b)
        {
            return a.x == b.x && a.y == b.y && a.z == b.z;
        }
#ifdef __vita__
        inline float fastRsqrtNeon(float x)
        {
            float32x2_t v = vdup_n_f32(x);
            float32x2_t est = vrsqrte_f32(v);
            est = vmul_f32(est, vrsqrts_f32(vmul_f32(v, est), est));
            return vget_lane_f32(est, 0);
        }

        inline float32x4_t vrsqrtq_f32_fast(float32x4_t v)
        {
            float32x4_t est = vrsqrteq_f32(v);
            return vmulq_f32(est, vrsqrtsq_f32(vmulq_f32(v, est), est));
        }

        inline float32x4_t vrcpq_f32_fast(float32x4_t v)
        {
            float32x4_t est = vrecpeq_f32(v);
            return vmulq_f32(est, vrecpsq_f32(v, est));
        }

        inline void transformPoseNeon(const Vector& origin, const Vector& ax, const Vector& ay, const Vector& az,
                                      const std::vector<Vector>& pose, const std::vector<Vector>& normals,
                                      std::vector<Vector>& world, std::vector<Vector>& worldNormals)
        {
            const size_t n = pose.size();
            world.resize(n);
            worldNormals.resize(n);
            const float orgArr[4] = { origin.x, origin.y, origin.z, 0.0f };
            const float axArr[4] = { ax.x, ax.y, ax.z, 0.0f };
            const float ayArr[4] = { ay.x, ay.y, ay.z, 0.0f };
            const float azArr[4] = { az.x, az.y, az.z, 0.0f };
            const float32x4_t vOrg = vld1q_f32(orgArr);
            const float32x4_t vAx = vld1q_f32(axArr);
            const float32x4_t vAy = vld1q_f32(ayArr);
            const float32x4_t vAz = vld1q_f32(azArr);
            for (size_t i = 0; i < n; i++) {
                const Vector& p = pose[i];
                float32x4_t w = vmlaq_n_f32(vmlaq_n_f32(vmlaq_n_f32(vOrg, vAx, p.x), vAy, p.y), vAz, p.z);
                world[i].x = vgetq_lane_f32(w, 0);
                world[i].y = vgetq_lane_f32(w, 1);
                world[i].z = vgetq_lane_f32(w, 2);

                const Vector& nm = normals[i];
                float32x4_t wn = vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(vAx, nm.x), vAy, nm.y), vAz, nm.z);
                float nx = vgetq_lane_f32(wn, 0);
                float ny = vgetq_lane_f32(wn, 1);
                float nz = vgetq_lane_f32(wn, 2);
                float lenSq = nx * nx + ny * ny + nz * nz;
                if (lenSq > 1e-12f) {
                    float invLen = fastRsqrtNeon(lenSq);
                    worldNormals[i] = { nx * invLen, ny * invLen, nz * invLen };
                } else {
                    worldNormals[i] = { 0.0f, 0.0f, 0.0f };
                }
            }
        }

        inline void lightVerticesNeon(const std::vector<Vector>& world, const std::vector<Vector>& worldNormals,
                                      const Vector& viewLocation, const Vector& ambient, float scaleGlow,
                                      UObject* selfActor, const UObject* const* lightActors,
                                      const PreparedLight* lightPrepared, const Vector* lightColors, size_t lightCount,
                                      std::vector<Vector>& outLit)
        {
            const size_t n = world.size();
            outLit.resize(n);
            const float glowMul = 1.4f * scaleGlow;
            const float32x4_t vZero = vdupq_n_f32(0.0f);
            const float32x4_t vOne = vdupq_n_f32(1.0f);
            const float32x4_t vOneHalf = vdupq_n_f32(1.5f);
            const float32x4_t vTwo = vdupq_n_f32(2.0f);
            const float32x4_t vSix = vdupq_n_f32(6.0f);
            const float32x4_t vEps = vdupq_n_f32(1e-6f);
            const float32x4_t vViewX = vdupq_n_f32(viewLocation.x);
            const float32x4_t vViewY = vdupq_n_f32(viewLocation.y);
            const float32x4_t vViewZ = vdupq_n_f32(viewLocation.z);
            const float32x4_t vGlow = vdupq_n_f32(glowMul);
            const float32x4_t vAmbR = vdupq_n_f32(ambient.x);
            const float32x4_t vAmbG = vdupq_n_f32(ambient.y);
            const float32x4_t vAmbB = vdupq_n_f32(ambient.z);

            // Pre-filter active lights for this mesh
            struct SimdLight {
                float lx, ly, lz, rSq, invR, cr, cg, cb;
                float sx, sy, sz, outer, invSpot;
            };
            SimdLight sl[4];
            size_t slCount = 0;
            for (size_t i = 0; i < lightCount && slCount < 4; i++) {
                if (lightActors[i] == selfActor || lightPrepared[i].radius <= 0.0f) {
                    continue;
                }
                float outer = lightPrepared[i].outer;
                if (outer >= 1.0f) {
                    continue;
                }
                sl[slCount++] = {
                    lightPrepared[i].location.x, lightPrepared[i].location.y, lightPrepared[i].location.z,
                    lightPrepared[i].radius * lightPrepared[i].radius, 1.0f / lightPrepared[i].radius,
                    lightColors[i].x, lightColors[i].y, lightColors[i].z,
                    lightPrepared[i].spotDirection.x, lightPrepared[i].spotDirection.y, lightPrepared[i].spotDirection.z,
                    outer, outer > 0.0f ? (1.0f / (1.0f - outer)) : 0.0f
                };
            }

            if (slCount == 0) {
                Vector c { std::min(ambient.x, 1.0f), std::min(ambient.y, 1.0f), std::min(ambient.z, 1.0f) };
                for (size_t i = 0; i < n; i++) {
                    outLit[i] = c;
                }
                return;
            }

            const size_t nrmCount = worldNormals.size();
            size_t idx = 0;
            for (; idx + 4 <= n; idx += 4) {
                float pxA[4], pyA[4], pzA[4], nxA[4], nyA[4], nzA[4];
                for (size_t k = 0; k < 4; k++) {
                    const Vector& p = world[idx + k];
                    pxA[k] = p.x; pyA[k] = p.y; pzA[k] = p.z;
                    if (idx + k < nrmCount) {
                        const Vector& nm = worldNormals[idx + k];
                        nxA[k] = nm.x; nyA[k] = nm.y; nzA[k] = nm.z;
                    } else {
                        nxA[k] = 0.0f; nyA[k] = 0.0f; nzA[k] = 1.0f;
                    }
                }
                float32x4_t px = vld1q_f32(pxA);
                float32x4_t py = vld1q_f32(pyA);
                float32x4_t pz = vld1q_f32(pzA);
                float32x4_t nx = vld1q_f32(nxA);
                float32x4_t ny = vld1q_f32(nyA);
                float32x4_t nz = vld1q_f32(nzA);

                float32x4_t tpx = vsubq_f32(px, vViewX);
                float32x4_t tpy = vsubq_f32(py, vViewY);
                float32x4_t tpz = vsubq_f32(pz, vViewZ);
                float32x4_t ptSq = vmlaq_f32(vmlaq_f32(vmulq_f32(tpx, tpx), tpy, tpy), tpz, tpz);
                float32x4_t invPtSq = vrcpq_f32_fast(vmaxq_f32(ptSq, vEps));

                float32x4_t accR = vZero;
                float32x4_t accG = vZero;
                float32x4_t accB = vZero;

                for (size_t li = 0; li < slCount; li++) {
                    const SimdLight& L = sl[li];
                    float32x4_t dx = vsubq_f32(vdupq_n_f32(L.lx), px);
                    float32x4_t dy = vsubq_f32(vdupq_n_f32(L.ly), py);
                    float32x4_t dz = vsubq_f32(vdupq_n_f32(L.lz), pz);
                    float32x4_t distSq = vmlaq_f32(vmlaq_f32(vmulq_f32(dx, dx), dy, dy), dz, dz);
                    uint32x4_t inRange = vandq_u32(vcltq_f32(distSq, vdupq_n_f32(L.rSq)), vcgtq_f32(distSq, vZero));
                    float32x4_t safeDistSq = vmaxq_f32(distSq, vEps);
                    float32x4_t invDist = vrsqrtq_f32_fast(safeDistSq);
                    float32x4_t dist = vmulq_f32(safeDistSq, invDist);

                    float32x4_t ndotd = vmlaq_f32(vmlaq_f32(vmulq_f32(dx, nx), dy, ny), dz, nz);
                    float32x4_t inc = vmlaq_f32(vOne, ndotd, invDist);
                    float32x4_t g = vmaxq_f32(vsubq_f32(vmulq_f32(inc, inc), vOneHalf), vZero);

                    // mirrored - point = delta - 2 * normal * ndotd
                    float32x4_t twoNdotD = vmulq_f32(vTwo, ndotd);
                    float32x4_t mx = vmlsq_f32(dx, nx, twoNdotD);
                    float32x4_t my = vmlsq_f32(dy, ny, twoNdotD);
                    float32x4_t mz = vmlsq_f32(dz, nz, twoNdotD);
                    float32x4_t spec = vmlaq_f32(vmlaq_f32(vmulq_f32(mx, tpx), my, tpy), mz, tpz);
                    float32x4_t posSpec = vmaxq_f32(spec, vZero);
                    float32x4_t specTerm = vminq_f32(vmulq_f32(vmulq_f32(vSix, vmulq_f32(posSpec, posSpec)), vmulq_f32(vmulq_f32(invDist, invDist), invPtSq)), vOneHalf);
                    g = vaddq_f32(g, specTerm);

                    float32x4_t atten = vmaxq_f32(vmlsq_f32(vOne, dist, vdupq_n_f32(L.invR)), vZero);
                    g = vmulq_f32(g, atten);
                    if (L.outer > 0.0f) {
                        float32x4_t sdot = vmlaq_f32(vmlaq_f32(vmulq_f32(dx, vdupq_n_f32(L.sx)), dy, vdupq_n_f32(L.sy)), dz, vdupq_n_f32(L.sz));
                        float32x4_t cosine = vmulq_f32(sdot, invDist);
                        float32x4_t spot = vmaxq_f32(vmulq_f32(vsubq_f32(cosine, vdupq_n_f32(L.outer)), vdupq_n_f32(L.invSpot)), vZero);
                        g = vmulq_f32(g, vmulq_f32(spot, spot));
                    }
                    g = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(g), inRange));

                    accR = vmlaq_f32(accR, g, vdupq_n_f32(L.cr));
                    accG = vmlaq_f32(accG, g, vdupq_n_f32(L.cg));
                    accB = vmlaq_f32(accB, g, vdupq_n_f32(L.cb));
                }

                float32x4_t outR = vminq_f32(vmlaq_f32(vAmbR, accR, vGlow), vOne);
                float32x4_t outG = vminq_f32(vmlaq_f32(vAmbG, accG, vGlow), vOne);
                float32x4_t outB = vminq_f32(vmlaq_f32(vAmbB, accB, vGlow), vOne);
                float rA[4], gA[4], bA[4];
                vst1q_f32(rA, outR);
                vst1q_f32(gA, outG);
                vst1q_f32(bA, outB);
                for (size_t k = 0; k < 4; k++) {
                    outLit[idx + k] = { rA[k], gA[k], bA[k] };
                }
            }
            for (; idx < n; idx++) {
                const Vector& point = world[idx];
                const Vector nrm = idx < nrmCount ? worldNormals[idx] : Vector { 0, 0, 1 };
                Vector toPoint = point - viewLocation;
                float ptSq = toPoint.sizeSquared();
                Vector acc {};
                for (size_t li = 0; li < slCount; li++) {
                    const SimdLight& L = sl[li];
                    Vector delta { L.lx - point.x, L.ly - point.y, L.lz - point.z };
                    float distSq = delta.sizeSquared();
                    if (distSq >= L.rSq || distSq <= 0.0f) continue;
                    float invDist = fastRsqrtNeon(distSq);
                    float dist = distSq * invDist;
                    float ndotd = delta.dot(nrm);
                    float inc = 1.0f + ndotd * invDist;
                    float g = std::max(inc * inc - 1.5f, 0.0f);
                    Vector mp = delta - nrm * (2.0f * ndotd);
                    float spec = mp.dot(toPoint);
                    if (spec > 0.0f && ptSq > 0.0f) {
                        g += std::min(6.0f * spec * spec * (invDist * invDist) / ptSq, 1.5f);
                    }
                    g *= std::max(1.0f - dist * L.invR, 0.0f);
                    if (L.outer > 0.0f) {
                        float cosine = (delta.x * L.sx + delta.y * L.sy + delta.z * L.sz) * invDist;
                        if (cosine <= L.outer) continue;
                        float spot = (cosine - L.outer) * L.invSpot;
                        g *= spot * spot;
                    }
                    if (g > 0.0f) {
                        acc.x += L.cr * g;
                        acc.y += L.cg * g;
                        acc.z += L.cb * g;
                    }
                }
                Vector c = acc * glowMul + ambient;
                outLit[idx] = { std::min(c.x, 1.0f), std::min(c.y, 1.0f), std::min(c.z, 1.0f) };
            }
        }
#endif

        bool samePrepared(const PreparedLight& a, const PreparedLight& b)
        {
            return sameVector(a.location, b.location) && a.radius == b.radius && a.effect == b.effect && sameVector(a.spotDirection, b.spotDirection) && a.outer == b.outer;
        }

        bool timeDependentEffect(uint8_t effect)
        {
            return effect == 5 || effect == 6;
        }

        Vector scaleOf(uint8_t* scaleStruct)
        {
            Vector value = *reinterpret_cast<Vector*>(scaleStruct);
            if (value.x == 0 && value.y == 0 && value.z == 0) {
                return { 1, 1, 1 };
            }
            return value;
        }
    }

    UTexture* meshSkin(UObject* actor, UMesh* mesh, size_t index)
    {
        UTexture* skin = index < 8 ? asTexture(actor::MultiSkins(actor, static_cast<int>(index))) : nullptr;
        if (skin) {
            return skin;
        }
        UTexture* meshTexture = index < mesh->textures.size() ? asTexture(mesh->textures[index]) : nullptr;
        if (index != 0 && meshTexture) {
            return meshTexture;
        }
        UTexture* actorSkin = asTexture(actor::Skin(actor));
        if (actorSkin) {
            return actorSkin;
        }
        return meshTexture;
    }

    UTexture* meshEnvironmentMap(UObject* actor, UMesh* mesh, UObject* zone, UObject* levelInfo, UTexture* skinOverride)
    {
        if (UTexture* texture = asTexture(actor::Texture(actor))) {
            return texture;
        }
        if (zone && zone->data && zone->isA(nameZoneInfo)) {
            if (UTexture* texture = asTexture(zoneinfo::EnvironmentMap(zone))) {
                return texture;
            }
        }
        if (levelInfo && levelInfo->data) {
            if (UTexture* texture = asTexture(zoneinfo::EnvironmentMap(levelInfo))) {
                return texture;
            }
        }
        UTexture* last = nullptr;
        for (size_t i = 0; i < mesh->textures.size(); i++) {
            if (UTexture* texture = skinOverride ? skinOverride : meshSkin(actor, mesh, i)) {
                last = texture;
            }
        }
        return last;
    }

    void environmentCoords(const Vector& eyeToPoint, const Vector& normal, float& u, float& v)
    {
        Vector direction = eyeToPoint.normal();
        Vector reflected = direction - normal * (2.0f * direction.dot(normal));
        u = (reflected.x + 1.0f) * 0.5f;
        v = (reflected.y + 1.0f) * 0.5f;
    }

    UObject* frameSkyZone(UObject* zone)
    {
        if (!zone || !zone->data || !zone->isA(nameZoneInfo)) {
            return nullptr;
        }
        UObject* sky = zoneinfo::SkyZone(zone);
        if (!sky || !sky->data || sky->destroyed || !sky->isA(nameSkyZoneInfo)) {
            return nullptr;
        }
        return sky;
    }

    UTexture* matrixTexture(UObject* viewport)
    {
        if (!viewport || !viewport->data || viewport->destroyed || !viewport->isA(namePlayerPawn)) {
            return nullptr;
        }
        return asTexture(actor::Sprite(viewport));
    }

    UTexture* spriteAnimOnceFrame(UObject* actor, UTexture* texture)
    {
        int32_t count = 1;
        for (UTexture* test = asTexture(texture::AnimNext(texture)); test && test != texture; test = asTexture(texture::AnimNext(test))) {
            count++;
        }
        double ratio = 1.0 - static_cast<double>(actor::LifeSpan(actor)) / static_cast<double>(actor::LifeSpan(actor->cls->defaultObject));
        double fraction = ratio < 0.0 ? 0.0 : (ratio < 1.0 ? ratio : 1.0);
        float scaled = static_cast<float>(fraction * static_cast<double>(count));
        int32_t frame = static_cast<int32_t>(std::nearbyint(scaled - 0.5f));
        frame = frame < 0 ? 0 : std::min(frame, count - 1);
        while (frame-- > 0) {
            texture = asTexture(texture::AnimNext(texture));
        }
        return texture;
    }

    bool drawnAsSprite(uint8_t drawType)
    {
        return drawType == DT_Sprite || drawType == DT_SpriteAnimOnce;
    }

    SceneRenderer::SceneRenderer()
#ifdef DX_VITA_GXM
        : device(std::make_unique<GxmRenderDevice>())
#else
        : device(std::make_unique<GLRenderDevice>())
#endif
        , lightmaps(*device)
    {
        startTime = static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) / 1e6;
    }

    SceneRenderer::~SceneRenderer()
    {
        flushLevel();
    }

    void SceneRenderer::setTime(double seconds)
    {
        time = seconds;
        timeSet = true;
    }

    void SceneRenderer::setViewportTime(double seconds)
    {
        viewportTime = seconds;
    }

    void SceneRenderer::setRenderMode(RenderMode mode)
    {
        renderMode = mode;
    }

#ifdef DX_VITA_GXM
    void SceneRenderer::prepareLevel(ULevel* level, const std::vector<UObject*>& actors)
    {
        if (level && levelData.level != level) {
            buildLevel(level, actors);
        }
    }

    void SceneRenderer::captureVitaIterators(ULevel* level, const std::vector<UObject*>& actors)
    {
        vitaIterItems.clear();
        vitaPawnSnaps.clear();
        vitaIterCaptured = false;
        if (!iteratorHook || !level || vitaRenderablesLevel != level) {
            static_cast<void>(actors);
            return;
        }
        // Pre-ensure any newly spawned actors (and their Mesh/Texture/Skin) on Core 0 while Core 2 is idle
        // so Core 2 never calls objects::ensureLoaded() concurrently with Core 0's World::spawn().
        for (size_t i = actors.size(); i > 0 && i + 64 > actors.size(); i--) {
            UObject* a = actors[i - 1];
            if (!a || a->destroyed) {
                continue;
            }
            if (!a->loaded) {
                objects::ensureLoaded(a);
            }
            if (a->data && a->isA(nameActor)) {
                if (UObject* m = actor::Mesh(a); m && !m->loaded) objects::ensureLoaded(m);
                if (UObject* t = actor::Texture(a); t && !t->loaded) objects::ensureLoaded(t);
                if (UObject* s = actor::Skin(a); s && !s->loaded) objects::ensureLoaded(s);
            }
        }
        static const Name nameLaserEmitter("LaserEmitter");
        for (const VitaRenderable& entry : vitaRenderables) {
            UObject* actor = entry.actor;
            if (!actor || actor->destroyed || !actor->data || actor::bDeleteMe(actor)) {
                continue;
            }
            // Snapshot every active Pawn's transform + animation state on Core 0 while Core 2 is idle
            // so Core 2 never reads torn/probed physWalking locations or mid-tick crouch/turn animations in mirrors.
            if (entry.flags & 2) {
                VitaPawnSnap& ps = vitaPawnSnaps[actor];
                ps.location = actor::Location(actor);
                ps.prePivot = actor::PrePivot(actor);
                ps.rotation = actor::Rotation(actor);
                ps.drawScale = actor::DrawScale(actor);
                ps.animState.sequence = actor::AnimSequence(actor);
                ps.animState.frame = actor::AnimFrame(actor);
                for (int slot = 0; slot < 4; slot++) {
                    ps.animState.blendSequences[slot] = actor::BlendAnimSequence(actor, slot);
                    ps.animState.blendFrames[slot] = actor::BlendAnimFrame(actor, slot);
                }
            }
            if (!(entry.flags & 8) || actor::bHidden(actor)) {
                continue;
            }
            if (actor::RenderIteratorClass(actor) == nullptr) {
                continue;
            }
            bool isLaser = actor->isA(nameLaserEmitter);
            iteratorHook(actor, [&](UObject* item) {
                if (!item || item->destroyed || !item->data) {
                    return;
                }
                VitaIterItem snap;
                snap.owner = actor;
                snap.proxy = item;
                snap.location = actor::Location(item);
                snap.rotation = actor::Rotation(item);
                snap.drawScale = actor::DrawScale(item);
                snap.scaleGlow = actor::ScaleGlow(item);
                snap.fatness = actor::Fatness(item);
                snap.style = actor::Style(item);
                snap.drawType = actor::DrawType(item);
                snap.bUnlit = actor::bUnlit(item);
                snap.bMeshEnviroMap = actor::bMeshEnviroMap(item);
                snap.texture = actor::Texture(item);
                snap.skin = actor::Skin(item);
                snap.mesh = actor::Mesh(item);
                snap.isLaser = isLaser;
                vitaIterItems.push_back(snap);
            });
        }
        vitaIterCaptured = true;
    }

    void SceneRenderer::clearVitaIterators()
    {
        vitaIterItems.clear();
        vitaPawnSnaps.clear();
        vitaIterCaptured = false;
    }
#endif

    void SceneRenderer::flushLevel()
    {
#ifdef __vita__
        waitAsyncOcclusion();
        asyncVis.ready = false;
        asyncVis.result.reset();
        asyncVis.model = nullptr;
        vitaVisCache.visibility.reset();
        vitaVisCache.model = nullptr;
        for (int i = 0; i < 4; i++) {
            portalVisCache[i].visibility.reset();
            portalVisCache[i].model = nullptr;
        }
        skyVisCache.visibility.reset();
        skyVisCache.model = nullptr;
        vitaRenderables.clear();
        vitaRenderableSet.clear();
        vitaRenderablesLevel = nullptr;
        vitaScannedActors = 0;
        vitaLastActor = nullptr;
        cachedSkyLevel = nullptr;
        cachedSkyZone = 0;
        cachedSkyFrame = 0;
        cachedSkyActors.clear();
        cachedGatherVis = nullptr;
        cachedGatherGen = 0;
        cachedGatherZoneMask = 0;
        cachedBatchFirsts.clear();
        cachedBatchCounts.clear();
#endif
        if (levelData.vao) {
            device->deleteStatic(levelData.vao);
        }
        if (levelData.detailVao) {
            device->deleteStatic(levelData.detailVao);
        }
        if (levelData.mirrorVao) {
            device->deleteStatic(levelData.mirrorVao);
        }
        for (size_t i = 0; i < 2; i++) {
            if (levelData.flatVaos[i]) {
                device->deleteStatic(levelData.flatVaos[i]);
            }
        }
        levelData = LevelData {};
        touchedBatches.clear();
        device->flushCanvas();
        device->clearTextures();
        lightmaps.clear();
        triangleCache.clear();
        poseCaches.clear();
#ifdef __vita__
        for (auto& kv : meshDrawCaches) {
            releaseMeshCacheVbos(kv.second);
        }
        staticMeshDraws.clear();
        for (auto& kv : gpuMeshCache) {
            for (const GpuMeshGroup& g : kv.second.groups) {
                if (g.vao) {
                    device->deleteStatic(g.vao);
                }
            }
        }
        gpuMeshCache.clear();
        gpuMeshDraws.clear();
        gpuMeshUniformPool.clear();
        meshMaskedSlotCache.clear();
#ifdef DX_VITA_GXM
        dx::gxm::drainDeferredFrees();
#endif
#endif
        meshDrawCaches.clear();
        brushDrawCaches.clear();
        decalCaches.clear();
        meshBatches.clear();
        brushBatches.clear();
        meshBatchFlags.clear();
        meshBatchTextures.clear();
        meshBatchExtras.clear();
        actorLightCache.clear();
        lights.clear();
        nonStaticLights.clear();
        lightPrepared.clear();
        lightColors.clear();
        lightIndex.clear();
        dynamicLights.clear();
        actorLights.clear();
        actorLightPrepared.clear();
        actorLightColors.clear();
        volumetrics.clear();
        moverMirrors.clear();
        for (CoronaLight& corona : coronas) {
            corona = {};
        }
        coronaTime = -1.0;
        translucentCount = 0;
        std::vector<TranslucentItem>().swap(translucentItems);
        scratchTranslucentSurfaces.clear();
        for (auto& [actor, state] : occlusion) {
            if (state.query) {
                device->deleteQuery(state.query);
            }
        }
        occlusion.clear();
#ifdef __vita__
        vitaVisCache = {};
#endif
    }

    Canvas2D& SceneRenderer::canvas()
    {
        return device->canvas();
    }

    void SceneRenderer::beginFrame(int width, int height)
    {
        if (!timeSet) {
            double now = static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) / 1e6;
            time = now - startTime;
        }
        currentTime = viewportTime >= 0 ? viewportTime : time;
        lightDelta = lastFrameTime < 0 ? 0 : std::clamp(static_cast<int32_t>((currentTime - lastFrameTime) * 768.0), 0, 255);
        lastFrameTime = currentTime;
        lightFrameCount++;
        tickLightRandoms(static_cast<float>(time));
        frameWidth = std::max(width, 1);
        frameHeight = std::max(height, 1);
        viewAspect = static_cast<float>(frameWidth) / static_cast<float>(frameHeight);
        device->beginTextureFrame(currentTime);
        offscreen = device->drawingToWindow() && std::abs(gammaExponent - 1.0f) >= 0.0001f;
        if (offscreen) {
            device->bindGammaTarget(frameWidth, frameHeight);
        }
        device->setViewport(0, 0, frameWidth, frameHeight);
        device->setDepthWrite(true);
        device->clear(true, true, 1.0f);
        device->beginCanvas(frameWidth, frameHeight);
    }

    void SceneRenderer::endFrame()
    {
        device->flushCanvas();
        device->setBlend(BlendMode::Opaque);
    }

    void SceneRenderer::applyBrightness(float brightness)
    {
        float exponent = 1.0f / (2.5f * std::max(brightness, 0.01f));
        gammaExponent = exponent;
        device->flushCanvas();
        if (offscreen) {
            offscreen = false;
            device->resolveGamma(frameWidth, frameHeight, exponent);
            return;
        }
        if (std::abs(exponent - 1.0f) < 0.0001f) {
            return;
        }
        device->applyGamma(frameWidth, frameHeight, exponent);
    }

    void SceneRenderer::setOptions(const RenderOptions& newOptions)
    {
        device->setTextureOptions(newOptions.anisotropy, newOptions.trilinear, newOptions.textureRate);
        if (newOptions.smoothLightmaps != options.smoothLightmaps || newOptions.detailDistance != options.detailDistance) {
            device->setQuality(newOptions.smoothLightmaps, newOptions.detailDistance);
        }
        options = newOptions;
    }

    void SceneRenderer::readPixels(std::vector<uint8_t>& rgba, int& width, int& height)
    {
        device->flushCanvas();
        width = frameWidth;
        height = frameHeight;
        rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
        std::vector<uint8_t> raw(rgba.size());
        device->readPixels(width, height, raw.data());
        size_t stride = static_cast<size_t>(width) * 4;
        for (size_t y = 0; y < static_cast<size_t>(height); y++) {
            std::copy_n(raw.data() + y * stride, stride, rgba.data() + (static_cast<size_t>(height) - 1 - y) * stride);
        }
    }

    SceneRenderer::View SceneRenderer::makeView(const Vector& location, const Rotator& rotation, float fov, float nearPlane)
    {
        View view = makeView(location, rotationAxes(rotation), fov, nearPlane);
        view.rotation = rotation;
        return view;
    }

    SceneRenderer::View SceneRenderer::makeView(const Vector& location, const Coords& axes, float fov, float nearPlane)
    {
        View view;
        view.location = location;
        view.fov = fov;
        view.axes = axes;
        float aspect = viewAspect;
        view.tanHalfWidth = std::tan(fov * Pi / 360.0f);
        view.tanHalfHeight = view.tanHalfWidth / aspect;
        view.viewProj = mat4Multiply(projectionMatrix(fov, aspect, nearPlane, sceneFarPlane), viewMatrix(location, axes));
        return view;
    }

    UObject* SceneRenderer::zoneActor(uint8_t zone) const
    {
        if (levelData.model && zone < levelData.model->zones.size()) {
            UObject* actor = levelData.model->zones[zone].zoneActor;
            if (actor) {
                objects::ensureLoaded(actor);
                return actor;
            }
        }
        return levelData.levelInfo;
    }

    uint8_t SceneRenderer::pointZone(const Vector& p) const
    {
        UModel* model = levelData.model;
        if (!model || model->nodes.empty()) {
            return 0;
        }
        int32_t node = 0;
        uint8_t zoneIndex = 0;
        for (int guard = 0; guard < 10000 && node >= 0 && static_cast<size_t>(node) < model->nodes.size(); guard++) {
            const BspNode& current = model->nodes[static_cast<size_t>(node)];
            float distance = current.plane.x * p.x + current.plane.y * p.y + current.plane.z * p.z - current.plane.w;
            bool front = distance >= 0;
            zoneIndex = current.zone[front ? 1 : 0];
            int32_t next = front ? current.front : current.back;
            if (next <= 0) {
                break;
            }
            node = next;
        }
        return zoneIndex;
    }

    int32_t SceneRenderer::pointLeaf(const Vector& p) const
    {
        UModel* model = levelData.model;
        if (!model || model->nodes.empty()) {
            return -1;
        }
        int32_t node = 0;
        int32_t leaf = -1;
        for (int guard = 0; guard < 10000 && node >= 0 && static_cast<size_t>(node) < model->nodes.size(); guard++) {
            const BspNode& current = model->nodes[static_cast<size_t>(node)];
            float distance = current.plane.x * p.x + current.plane.y * p.y + current.plane.z * p.z - current.plane.w;
            bool front = distance >= 0;
            leaf = current.leaf[front ? 1 : 0];
            int32_t next = front ? current.front : current.back;
            if (next <= 0) {
                break;
            }
            node = next;
        }
        return leaf;
    }

    uint8_t SceneRenderer::actorZone(UObject* actor) const
    {
        uint8_t* region = actor::Region(actor);
        if (*reinterpret_cast<UObject**>(region)) {
            return region[sizeof(UObject*) + sizeof(int32_t)];
        }
        return pointZone(actor::Location(actor));
    }

    UObject* SceneRenderer::zoneForActor(UObject* actor)
    {
        UObject* zone = *reinterpret_cast<UObject**>(actor::Region(actor));
        if (zone) {
            return zone;
        }
        return zoneActor(pointZone(actor::Location(actor)));
    }

    uint64_t SceneRenderer::visibleZones(uint8_t zone) const
    {
        UModel* model = levelData.model;
        if (!model || zone == 0 || zone >= model->zones.size()) {
            return ~0ull;
        }
        uint64_t mask = model->zones[zone].visibility;
        if (mask == 0) {
            return ~0ull;
        }
        return mask | 1ull | (1ull << zone);
    }

    bool SceneRenderer::inFrustum(const View& view, const Vector& center, float radius) const
    {
        Vector delta = center - view.location;
        float forward = delta.dot(view.axes.xAxis);
        if (forward < -radius) {
            return false;
        }
        if (forward > 0 && radius * static_cast<float>(frameWidth) * 0.5f < forward * view.tanHalfWidth) {
            return false;
        }
        for (const Plane& plane : view.cullPlanes) {
            if (plane.x * center.x + plane.y * center.y + plane.z * center.z + plane.w < -radius) {
                return false;
            }
        }
        return !sphereOutsideView(view, center, radius);
    }

    void SceneRenderer::occludeView(View& view, const std::vector<ScreenSpan>* open)
    {
        std::shared_ptr<ViewVisibility> visibility = std::make_shared<ViewVisibility>();
        view.visibility = visibility;
        visibility->mirrorSpans.resize(levelData.mirrors.size());
        UModel* model = levelData.model;
        if (!model || model->nodes.empty()) {
            return;
        }
#ifdef __vita__
        if (!open && view.recursion == 0 && vitaVisCache.model == model && vitaVisCache.zoneMask == view.zoneMask && vitaVisCache.visibility
            && (view.location - vitaVisCache.eye).sizeSquared() < 16.0f
            && view.axes.xAxis.dot(vitaVisCache.fwd) > 0.999f
            && view.axes.yAxis.dot(vitaVisCache.right) > 0.999f) {
            view.visibility = vitaVisCache.visibility;
            return;
        }
        int32_t spanWidth = std::max(viewportWidth / 8, 1);
        int32_t spanHeight = std::max(viewportHeight / 8, 1);
        if (open) {
            spans.reset(spanWidth, spanHeight, *open);
        } else {
            spans.reset(spanWidth, spanHeight);
        }
        const Vector& eye = view.location;
        const Coords& axes = view.axes;
        float halfWidth = static_cast<float>(spanWidth) * 0.5f;
        float halfHeight = static_cast<float>(spanHeight) * 0.5f;
        float scaleX = halfWidth / view.tanHalfWidth;
        float scaleY = halfHeight / view.tanHalfHeight;
        float guardWidth = view.tanHalfWidth * 1.02f;
        float guardHeight = view.tanHalfHeight * 1.02f;
        std::array<Plane, 13> planes;
        int32_t planeCount = 0;
        auto addPlane = [&](const Vector& normal, const Vector& point) {
            planes[static_cast<size_t>(planeCount++)] = { normal.x, normal.y, normal.z, -normal.dot(point) };
        };
        addPlane(axes.xAxis, eye + axes.xAxis * sceneNearPlane);
        addPlane(axes.xAxis * guardWidth - axes.yAxis, eye);
        addPlane(axes.xAxis * guardWidth + axes.yAxis, eye);
        addPlane(axes.xAxis * guardHeight - axes.zAxis, eye);
        addPlane(axes.xAxis * guardHeight + axes.zAxis, eye);
        for (int32_t i = 0; i < view.clipCount; i++) {
            planes[static_cast<size_t>(planeCount++)] = view.clipPlanes[static_cast<size_t>(i)];
        }
        auto distance = [](const Plane& plane, const Vector& point) {
            return plane.x * point.x + plane.y * point.y + plane.z * point.z + plane.w;
        };
        auto project = [&](const Vector& point) {
            Vector delta = point - eye;
            float forward = delta.dot(axes.xAxis);
            float invF = 1.0f / forward;
            return ScreenPoint { halfWidth + delta.dot(axes.yAxis) * invF * scaleX, halfHeight - delta.dot(axes.zAxis) * invF * scaleY };
        };
        int32_t occludedPolys = 0;
        auto boxVisible = [&](const BoundingBox& box, bool testSpans) {
            // Fast 1-dot-product positive-vertex AABB frustum cull
            for (int32_t p = 0; p < planeCount; p++) {
                const Plane& pl = planes[static_cast<size_t>(p)];
                float px = pl.x >= 0.0f ? box.max.x : box.min.x;
                float py = pl.y >= 0.0f ? box.max.y : box.min.y;
                float pz = pl.z >= 0.0f ? box.max.z : box.min.z;
                if (pl.x * px + pl.y * py + pl.z * pz + pl.w < 0.0f) {
                    return false;
                }
            }
            if (!testSpans || occludedPolys == 0) {
                return true;
            }
            float left = std::numeric_limits<float>::max();
            float right = std::numeric_limits<float>::lowest();
            float top = std::numeric_limits<float>::max();
            float bottom = std::numeric_limits<float>::lowest();
            for (int32_t c = 0; c < 8; c++) {
                Vector corner { (c & 1) ? box.max.x : box.min.x, (c & 2) ? box.max.y : box.min.y, (c & 4) ? box.max.z : box.min.z };
                Vector delta = corner - eye;
                float forward = delta.dot(axes.xAxis);
                if (forward < sceneNearPlane) {
                    return spans.rectVisible(0, 0, spanWidth, spanHeight);
                }
                float invF = 1.0f / forward;
                float sx = halfWidth + delta.dot(axes.yAxis) * invF * scaleX;
                float sy = halfHeight - delta.dot(axes.zAxis) * invF * scaleY;
                left = std::min(left, sx);
                right = std::max(right, sx);
                top = std::min(top, sy);
                bottom = std::max(bottom, sy);
            }
            left = std::clamp(left, -1.0f, static_cast<float>(spanWidth) + 1.0f);
            right = std::clamp(right, -1.0f, static_cast<float>(spanWidth) + 1.0f);
            top = std::clamp(top, -1.0f, static_cast<float>(spanHeight) + 1.0f);
            bottom = std::clamp(bottom, -1.0f, static_cast<float>(spanHeight) + 1.0f);
            return spans.rectVisible(static_cast<int32_t>(std::floor(left)) - 1, static_cast<int32_t>(std::floor(top)) - 1, static_cast<int32_t>(std::ceil(right)) + 1, static_cast<int32_t>(std::ceil(bottom)) + 1);
        };
        const std::vector<BspNode>& nodes = model->nodes;
        int32_t sequence = 0;
        Vector clipA[64];
        Vector clipB[64];
        ScreenPoint screen[64];
        std::vector<ScreenPoint> pendingPoints;
        std::vector<int32_t> pendingCounts;
        pendingPoints.reserve(256);
        pendingCounts.reserve(32);
        auto processPolygon = [&](int32_t index) {
            const BspNode& node = nodes[static_cast<size_t>(index)];
            if (node.numVertices < 3 || node.surf < 0 || static_cast<size_t>(node.surf) >= levelData.surfFlags.size()) {
                return;
            }
            uint32_t flags = levelData.surfFlags[static_cast<size_t>(node.surf)];
            float side = node.plane.x * eye.x + node.plane.y * eye.y + node.plane.z * eye.z - node.plane.w;
            bool twoSided = (flags & (PF_TwoSided | PF_Portal)) != 0;
            if (side < -1.0f && !twoSided) {
                return;
            }
            bool drawn = false;
            for (int32_t e = levelData.nodeEmitStart[static_cast<size_t>(index)]; e < levelData.nodeEmitStart[static_cast<size_t>(index) + 1]; e++) {
                if (view.zoneMask & (1ull << (levelData.batches[static_cast<size_t>(levelData.nodeEmits[static_cast<size_t>(e)].batch)].zone & 63))) {
                    drawn = true;
                    break;
                }
            }
            if (!drawn) {
                return;
            }
            bool backdrop = (flags & PF_FakeBackdrop) && levelData.hasBackdrop;
            int32_t mirror = (view.recursion == 0 && (flags & PF_Mirrored)) ? levelData.nodeMirror[static_cast<size_t>(index)] : -1;
            bool occluder = backdrop || !(flags & (PF_Masked | PF_Translucent | PF_Modulated | PF_Invisible | PF_Portal));
            const Vector& firstPt = model->points[static_cast<size_t>(model->verts[static_cast<size_t>(node.vertPool)].vertex)];
            bool tooFarToOcclude = !backdrop && mirror < 0 && (firstPt - eye).sizeSquared() > 2400.0f * 2400.0f;
            if (!backdrop && mirror < 0 && (!occluder || tooFarToOcclude) && occludedPolys == 0) {
                visibility->nodes.push_back(index);
                visibility->nodeSequence.push_back(sequence++);
                return;
            }
            int32_t count = std::min<int32_t>(node.numVertices, 32);
            bool needsNearClip = false;
            bool allBehind = true;
            const Plane& nearPlane = planes[0];
            for (int32_t i = 0; i < count; i++) {
                const Vector& pt = model->points[static_cast<size_t>(model->verts[static_cast<size_t>(node.vertPool + i)].vertex)];
                clipA[i] = pt;
                float d = distance(nearPlane, pt);
                if (d < 0.0f) {
                    needsNearClip = true;
                } else {
                    allBehind = false;
                }
            }
            if (allBehind) {
                return;
            }
            if (view.clipCount > 0) {
                const Plane& cp = view.clipPlanes[0];
                bool allBehindClip = true;
                for (int32_t i = 0; i < count; i++) {
                    if (distance(cp, clipA[i]) >= -0.5f) {
                        allBehindClip = false;
                        break;
                    }
                }
                if (allBehindClip) {
                    return;
                }
            }
            Vector* input = clipA;
            if (needsNearClip) {
                int32_t produced = 0;
                for (int32_t i = 0; i < count; i++) {
                    const Vector& a = clipA[i];
                    const Vector& b = clipA[(i + 1) % count];
                    float da = distance(nearPlane, a);
                    float db = distance(nearPlane, b);
                    if (da >= 0.0f) {
                        clipB[produced++] = a;
                    }
                    if ((da >= 0.0f) != (db >= 0.0f) && produced < 63) {
                        clipB[produced++] = a + (b - a) * (da / (da - db));
                    }
                }
                if (produced < 3) {
                    return;
                }
                input = clipB;
                count = produced;
            }
            float minX = std::numeric_limits<float>::max();
            float maxX = std::numeric_limits<float>::lowest();
            float minY = std::numeric_limits<float>::max();
            float maxY = std::numeric_limits<float>::lowest();
            for (int32_t i = 0; i < count; i++) {
                screen[i] = project(input[i]);
                minX = std::min(minX, screen[i].x);
                maxX = std::max(maxX, screen[i].x);
                minY = std::min(minY, screen[i].y);
                maxY = std::max(maxY, screen[i].y);
            }
            if (maxX < 0.0f || minX > static_cast<float>(spanWidth) || maxY < 0.0f || minY > static_cast<float>(spanHeight)) {
                return;
            }
            if (mirror >= 0 || backdrop) {
                scratchSpans.clear();
                if (!spans.polygonVisible(screen, count, &scratchSpans)) {
                    return;
                }
                if (mirror >= 0 && static_cast<size_t>(mirror) < visibility->mirrorSpans.size()) {
                    std::vector<ScreenSpan>& target = visibility->mirrorSpans[static_cast<size_t>(mirror)];
                    target.insert(target.end(), scratchSpans.begin(), scratchSpans.end());
                } else if (backdrop) {
                    visibility->backdropSpans.insert(visibility->backdropSpans.end(), scratchSpans.begin(), scratchSpans.end());
                }
            } else if (occludedPolys > 0) {
                int32_t x0 = static_cast<int32_t>(std::floor(minX)) - 1;
                int32_t y0 = static_cast<int32_t>(std::floor(minY)) - 1;
                int32_t x1 = static_cast<int32_t>(std::ceil(maxX)) + 1;
                int32_t y1 = static_cast<int32_t>(std::ceil(maxY)) + 1;
                if (!spans.rectVisible(x0, y0, x1, y1)) {
                    return;
                }
            }
            visibility->nodes.push_back(index);
            visibility->nodeSequence.push_back(sequence++);
            if (view.recursion == 0 && occluder && !tooFarToOcclude && (side > 0 || twoSided) && (maxY - minY >= 2.0f) && (maxX - minX >= 2.0f)) {
                pendingCounts.push_back(count);
                pendingPoints.insert(pendingPoints.end(), screen, screen + count);
            }
        };
        auto visitLeaf = [&](int32_t leaf) {
            if (leaf >= 0 && static_cast<size_t>(leaf) < model->leaves.size()) {
                visibility->leaves.emplace_back(leaf, sequence);
            }
            sequence++;
        };
        std::vector<std::pair<int32_t, int32_t>> stack;
        stack.reserve(256);
        stack.emplace_back(0, 0);
        while (!stack.empty() && !spans.full()) {
            auto [index, stage] = stack.back();
            stack.pop_back();
            const BspNode& node = nodes[static_cast<size_t>(index)];
            bool front = node.plane.x * eye.x + node.plane.y * eye.y + node.plane.z * eye.z - node.plane.w > 0;
            if (stage == 0) {
                bool zoneHidden = view.zoneMask != ~0ull && node.zoneMask && !(node.zoneMask & view.zoneMask);
                bool hasChildren = (node.front > 0 || node.back > 0);
                if (zoneHidden || (node.renderBound >= 0 && static_cast<size_t>(node.renderBound) < model->nodeBounds.size() && model->nodeBounds[static_cast<size_t>(node.renderBound)].valid && !boxVisible(model->nodeBounds[static_cast<size_t>(node.renderBound)], hasChildren))) {
                    visibility->culled.emplace_back(index, sequence++);
                    continue;
                }
                stack.emplace_back(index, 1);
                int32_t nearChild = front ? node.front : node.back;
                if (nearChild > 0) {
                    stack.emplace_back(nearChild, 0);
                } else {
                    visitLeaf(node.leaf[front ? 1 : 0]);
                }
                continue;
            }
            pendingPoints.clear();
            pendingCounts.clear();
            for (int32_t plane = index; plane >= 0 && static_cast<size_t>(plane) < nodes.size();) {
                processPolygon(plane);
                int32_t next = nodes[static_cast<size_t>(plane)].iPlane;
                if (next == plane) {
                    break;
                }
                plane = next;
            }
            size_t offset = 0;
            for (int32_t count : pendingCounts) {
                spans.occlude(pendingPoints.data() + offset, count);
                occludedPolys++;
                offset += static_cast<size_t>(count);
            }
            int32_t farChild = front ? node.back : node.front;
            if (farChild > 0) {
                stack.emplace_back(farChild, 0);
            } else {
                visitLeaf(node.leaf[front ? 0 : 1]);
            }
        }
        visibility->endSequence = sequence;
        if (!open && view.recursion == 0) {
            vitaVisCache.model = model;
            vitaVisCache.zoneMask = view.zoneMask;
            vitaVisCache.eye = view.location;
            vitaVisCache.fwd = view.axes.xAxis;
            vitaVisCache.right = view.axes.yAxis;
            vitaVisCache.visibility = visibility;
        }
        return;
#else
        int32_t spanWidth = viewportWidth;
        int32_t spanHeight = viewportHeight;
        if (open) {
            spans.reset(spanWidth, spanHeight, *open);
        } else {
            spans.reset(spanWidth, spanHeight);
        }
        const Vector& eye = view.location;
        const Coords& axes = view.axes;
        float halfWidth = static_cast<float>(spanWidth) * 0.5f;
        float halfHeight = static_cast<float>(spanHeight) * 0.5f;
        float scaleX = halfWidth / view.tanHalfWidth;
        float scaleY = halfHeight / view.tanHalfHeight;
        float guardWidth = view.tanHalfWidth * 1.02f;
        float guardHeight = view.tanHalfHeight * 1.02f;
        std::array<Plane, 13> planes;
        int32_t planeCount = 0;
        auto addPlane = [&](const Vector& normal, const Vector& point) {
            planes[static_cast<size_t>(planeCount++)] = { normal.x, normal.y, normal.z, -normal.dot(point) };
        };
        addPlane(axes.xAxis, eye + axes.xAxis * sceneNearPlane);
        addPlane(axes.xAxis * guardWidth - axes.yAxis, eye);
        addPlane(axes.xAxis * guardWidth + axes.yAxis, eye);
        addPlane(axes.xAxis * guardHeight - axes.zAxis, eye);
        addPlane(axes.xAxis * guardHeight + axes.zAxis, eye);
        for (int32_t i = 0; i < view.clipCount; i++) {
            planes[static_cast<size_t>(planeCount++)] = view.clipPlanes[static_cast<size_t>(i)];
        }
        auto distance = [](const Plane& plane, const Vector& point) {
            return plane.x * point.x + plane.y * point.y + plane.z * point.z + plane.w;
        };
        auto project = [&](const Vector& point) {
            Vector delta = point - eye;
            float forward = delta.dot(axes.xAxis);
            return ScreenPoint { halfWidth + delta.dot(axes.yAxis) / forward * scaleX, halfHeight - delta.dot(axes.zAxis) / forward * scaleY };
        };
        auto boxVisible = [&](const BoundingBox& box) {
            Vector corners[8];
            for (int32_t c = 0; c < 8; c++) {
                corners[c] = { (c & 1) ? box.max.x : box.min.x, (c & 2) ? box.max.y : box.min.y, (c & 4) ? box.max.z : box.min.z };
            }
            for (int32_t p = 0; p < planeCount; p++) {
                bool outside = true;
                for (const Vector& corner : corners) {
                    if (distance(planes[static_cast<size_t>(p)], corner) >= 0) {
                        outside = false;
                        break;
                    }
                }
                if (outside) {
                    return false;
                }
            }
            float left = std::numeric_limits<float>::max();
            float right = std::numeric_limits<float>::lowest();
            float top = std::numeric_limits<float>::max();
            float bottom = std::numeric_limits<float>::lowest();
            for (const Vector& corner : corners) {
                if ((corner - eye).dot(axes.xAxis) < sceneNearPlane) {
                    return spans.rectVisible(0, 0, spanWidth, spanHeight);
                }
                ScreenPoint point = project(corner);
                left = std::min(left, point.x);
                right = std::max(right, point.x);
                top = std::min(top, point.y);
                bottom = std::max(bottom, point.y);
            }
            left = std::clamp(left, -1.0f, static_cast<float>(spanWidth) + 1.0f);
            right = std::clamp(right, -1.0f, static_cast<float>(spanWidth) + 1.0f);
            top = std::clamp(top, -1.0f, static_cast<float>(spanHeight) + 1.0f);
            bottom = std::clamp(bottom, -1.0f, static_cast<float>(spanHeight) + 1.0f);
            return spans.rectVisible(static_cast<int32_t>(std::floor(left)) - 1, static_cast<int32_t>(std::floor(top)) - 1, static_cast<int32_t>(std::ceil(right)) + 1, static_cast<int32_t>(std::ceil(bottom)) + 1);
        };
#ifdef __vita__
        bool mirrorsActive = (view.recursion < 1);
#else
        bool mirrorsActive = view.recursion < MaxFrameRecursion - 1;
#endif
        const std::vector<BspNode>& nodes = model->nodes;
        int32_t sequence = 0;
        Vector clipA[64];
        Vector clipB[64];
        ScreenPoint screen[64];
        std::vector<ScreenPoint> pendingPoints;
        std::vector<int32_t> pendingCounts;
        auto processPolygon = [&](int32_t index) {
            const BspNode& node = nodes[static_cast<size_t>(index)];
            if (node.numVertices < 3 || node.surf < 0 || static_cast<size_t>(node.surf) >= levelData.surfFlags.size()) {
                return;
            }
            uint32_t flags = levelData.surfFlags[static_cast<size_t>(node.surf)];
            float side = node.plane.x * eye.x + node.plane.y * eye.y + node.plane.z * eye.z - node.plane.w;
            bool twoSided = (flags & (PF_TwoSided | PF_Portal)) != 0;
            if (side < -1.0f && !twoSided) {
                return;
            }
            bool drawn = false;
            for (int32_t e = levelData.nodeEmitStart[static_cast<size_t>(index)]; e < levelData.nodeEmitStart[static_cast<size_t>(index) + 1]; e++) {
                if (view.zoneMask & (1ull << (levelData.batches[static_cast<size_t>(levelData.nodeEmits[static_cast<size_t>(e)].batch)].zone & 63))) {
                    drawn = true;
                    break;
                }
            }
            if (!drawn) {
                return;
            }
            Vector* input = clipA;
            Vector* output = clipB;
            int32_t count = std::min<int32_t>(node.numVertices, 32);
            for (int32_t i = 0; i < count; i++) {
                input[i] = model->points[static_cast<size_t>(model->verts[static_cast<size_t>(node.vertPool + i)].vertex)];
            }
            for (int32_t p = 0; p < planeCount && count >= 3; p++) {
                const Plane& plane = planes[static_cast<size_t>(p)];
                int32_t produced = 0;
                for (int32_t i = 0; i < count; i++) {
                    const Vector& a = input[i];
                    const Vector& b = input[(i + 1) % count];
                    float da = distance(plane, a);
                    float db = distance(plane, b);
                    if (da >= 0) {
                        output[produced++] = a;
                    }
                    if ((da >= 0) != (db >= 0) && produced < 63) {
                        output[produced++] = a + (b - a) * (da / (da - db));
                    }
                }
                std::swap(input, output);
                count = produced;
            }
            if (count < 3) {
                return;
            }
            for (int32_t i = 0; i < count; i++) {
                screen[i] = project(input[i]);
            }
            int32_t mirror = mirrorsActive && (flags & PF_Mirrored) ? levelData.nodeMirror[static_cast<size_t>(index)] : -1;
            bool backdrop = (flags & PF_FakeBackdrop) && levelData.hasBackdrop;
            scratchSpans.clear();
            if (!spans.polygonVisible(screen, count, (mirror >= 0 || backdrop) ? &scratchSpans : nullptr)) {
                return;
            }
            visibility->nodes.push_back(index);
            visibility->nodeSequence.push_back(sequence++);
            if (mirror >= 0) {
                std::vector<ScreenSpan>& target = visibility->mirrorSpans[static_cast<size_t>(mirror)];
                target.insert(target.end(), scratchSpans.begin(), scratchSpans.end());
            } else if (backdrop) {
                visibility->backdropSpans.insert(visibility->backdropSpans.end(), scratchSpans.begin(), scratchSpans.end());
            }
            bool occluder = mirror >= 0 || backdrop || !(flags & (PF_Masked | PF_Translucent | PF_Modulated | PF_Invisible | PF_Portal));
            if (occluder && (side > 0 || twoSided)) {
                pendingCounts.push_back(count);
                pendingPoints.insert(pendingPoints.end(), screen, screen + count);
            }
        };
        auto visitLeaf = [&](int32_t leaf) {
            if (leaf >= 0 && static_cast<size_t>(leaf) < model->leaves.size()) {
                visibility->leaves.emplace_back(leaf, sequence);
            }
            sequence++;
        };
        std::vector<std::pair<int32_t, int32_t>> stack;
        stack.emplace_back(0, 0);
        while (!stack.empty() && !spans.full()) {
            auto [index, stage] = stack.back();
            stack.pop_back();
            const BspNode& node = nodes[static_cast<size_t>(index)];
            bool front = node.plane.x * eye.x + node.plane.y * eye.y + node.plane.z * eye.z - node.plane.w > 0;
            if (stage == 0) {
                bool zoneHidden = view.zoneMask != ~0ull && node.zoneMask && !(node.zoneMask & view.zoneMask);
                if (zoneHidden || (node.renderBound >= 0 && static_cast<size_t>(node.renderBound) < model->nodeBounds.size() && model->nodeBounds[static_cast<size_t>(node.renderBound)].valid && !boxVisible(model->nodeBounds[static_cast<size_t>(node.renderBound)]))) {
                    visibility->culled.emplace_back(index, sequence++);
                    continue;
                }
                stack.emplace_back(index, 1);
                int32_t nearChild = front ? node.front : node.back;
                if (nearChild > 0) {
                    stack.emplace_back(nearChild, 0);
                } else {
                    visitLeaf(node.leaf[front ? 1 : 0]);
                }
                continue;
            }
            pendingPoints.clear();
            pendingCounts.clear();
            for (int32_t plane = index; plane >= 0 && static_cast<size_t>(plane) < nodes.size();) {
                processPolygon(plane);
                int32_t next = nodes[static_cast<size_t>(plane)].iPlane;
                if (next == plane) {
                    break;
                }
                plane = next;
            }
            size_t offset = 0;
            for (int32_t count : pendingCounts) {
                spans.occlude(pendingPoints.data() + offset, count);
                offset += static_cast<size_t>(count);
            }
            int32_t farChild = front ? node.back : node.front;
            if (farChild > 0) {
                stack.emplace_back(farChild, 0);
            } else {
                visitLeaf(node.leaf[front ? 0 : 1]);
            }
        }
        visibility->endSequence = sequence;
#endif
    }

    void SceneRenderer::gatherVisible(const View& view)
    {
        visibleStamp++;
        if (!view.visibility) {
            for (int32_t batch : touchedBatches) {
                levelData.batchRanges[static_cast<size_t>(batch)].clear();
            }
            touchedBatches.clear();
            return;
        }
        UModel* model = levelData.model;
        const ViewVisibility& visibility = *view.visibility;
#ifdef __vita__
        if (visibility.prebuiltValid && visibility.prebuiltZoneMask == view.zoneMask && view.recursion == 0) {
            for (const auto& [leaf, sequence] : visibility.leaves) {
                leafOrder[static_cast<size_t>(leaf)] = -sequence;
                levelData.leafStamp[static_cast<size_t>(leaf)] = visibleStamp;
            }
            for (const auto& [node, sequence] : visibility.culled) {
                levelData.cullOrder[static_cast<size_t>(node)] = -sequence;
                levelData.cullStamp[static_cast<size_t>(node)] = visibleStamp;
            }
            fallbackOrder = -visibility.endSequence - 1;
            uint32_t* nodeSt = levelData.nodeStamp.data();
            const uint32_t stamp = visibleStamp;
            for (int32_t node : visibility.nodes) {
                nodeSt[static_cast<size_t>(node)] = stamp;
            }
            if ((sceneFrame & 1u) == 0u && !view.isPortal) {
                uint32_t* surfSt = levelData.surfStamp.data();
                if (visibility.nodeSurfs.size() == visibility.nodes.size()) {
                    for (int32_t surf : visibility.nodeSurfs) {
                        surfSt[static_cast<size_t>(surf)] = stamp;
                    }
                } else {
                    const BspNode* bspNodes = model->nodes.data();
                    for (int32_t node : visibility.nodes) {
                        surfSt[static_cast<size_t>(bspNodes[static_cast<size_t>(node)].surf)] = stamp;
                    }
                }
            }
            return;
        }
#endif
        for (int32_t batch : touchedBatches) {
            levelData.batchRanges[static_cast<size_t>(batch)].clear();
        }
        touchedBatches.clear();
        for (size_t i = 0; i < visibility.nodes.size(); i++) {
            nodeOrder[static_cast<size_t>(visibility.nodes[i])] = -visibility.nodeSequence[i];
        }
        for (const auto& [leaf, sequence] : visibility.leaves) {
            leafOrder[static_cast<size_t>(leaf)] = -sequence;
            levelData.leafStamp[static_cast<size_t>(leaf)] = visibleStamp;
        }
        for (const auto& [node, sequence] : visibility.culled) {
            levelData.cullOrder[static_cast<size_t>(node)] = -sequence;
            levelData.cullStamp[static_cast<size_t>(node)] = visibleStamp;
        }
        fallbackOrder = -visibility.endSequence - 1;
        for (int32_t node : visibility.nodes) {
            levelData.nodeStamp[static_cast<size_t>(node)] = visibleStamp;
            levelData.surfStamp[static_cast<size_t>(model->nodes[static_cast<size_t>(node)].surf)] = visibleStamp;
            for (int32_t e = levelData.nodeEmitStart[static_cast<size_t>(node)]; e < levelData.nodeEmitStart[static_cast<size_t>(node) + 1]; e++) {
                const NodeEmit& emit = levelData.nodeEmits[static_cast<size_t>(e)];
                std::vector<std::array<int32_t, 3>>& ranges = levelData.batchRanges[static_cast<size_t>(emit.batch)];
                if (ranges.empty()) {
                    touchedBatches.push_back(emit.batch);
                }
                ranges.push_back({ emit.first, emit.count, node });
            }
        }
    }

    bool SceneRenderer::sphereReachesVisible(const View& view, const Vector& center, float radius, int32_t knownLeaf)
    {
        UModel* model = levelData.model;
        if (!view.visibility || !model || model->nodes.empty()) {
            return true;
        }
        int32_t leaf = (knownLeaf >= -1) ? knownLeaf : pointLeaf(center);
        if (leaf >= 0 && static_cast<size_t>(leaf) < levelData.leafStamp.size() && levelData.leafStamp[static_cast<size_t>(leaf)] == visibleStamp) {
            return true;
        }
#ifdef __vita__
        constexpr int32_t maxBudget = 32;
#else
        constexpr int32_t maxBudget = 256;
#endif
        const BspNode* nodes = model->nodes.data();
        const uint32_t* cullSt = levelData.cullStamp.data();
        const uint32_t* leafSt = levelData.leafStamp.data();
        const size_t leafCount = levelData.leafStamp.size();
        const uint32_t stamp = visibleStamp;
        int32_t stack[64];
        int sp = 0;
        stack[sp++] = 0;
        for (int32_t budget = maxBudget; sp > 0; budget--) {
            if (budget <= 0) {
                return true;
            }
            int32_t index = stack[--sp];
            if (cullSt[index] == stamp) {
                continue;
            }
            const BspNode& node = nodes[index];
            float distance = node.plane.x * center.x + node.plane.y * center.y + node.plane.z * center.z - node.plane.w;
            for (int32_t side = 1; side >= 0; side--) {
                if (side ? distance <= -radius : distance >= radius) {
                    continue;
                }
                int32_t child = side ? node.front : node.back;
                if (child > 0) {
                    if (sp < 64) {
                        stack[sp++] = child;
                    }
                    continue;
                }
                int32_t touched = node.leaf[side];
                if (touched >= 0 && static_cast<size_t>(touched) < leafCount && leafSt[touched] == stamp) {
                    return true;
                }
            }
        }
        return false;
    }

    float SceneRenderer::actorRadius(UObject* actor) const
    {
        float drawScale = std::max(std::abs(actor::DrawScale(actor)), 0.01f);
        UObject* meshObject = actor::Mesh(actor);
        if (actor::DrawType(actor) == DT_Mesh && meshObject) {
            UMesh* mesh = cast<UMesh>(meshObject);
            if (mesh && mesh->meshBounds.valid) {
                Vector extent = (mesh->meshBounds.max - mesh->meshBounds.min) * 0.5f;
                float scale = std::max({ std::abs(mesh->scale.x), std::abs(mesh->scale.y), std::abs(mesh->scale.z) });
                return extent.size() * scale * drawScale + 32.0f;
            }
            return 256.0f * drawScale;
        }
        if (actor::DrawType(actor) == DT_Brush) {
            UObject* brushObject = actor::Brush(actor);
            if (brushObject) {
                objects::ensureLoaded(brushObject);
            }
            UModel* brush = brushObject ? cast<UModel>(brushObject) : nullptr;
            if (!brush || !brush->bounds.valid) {
                return 4096.0f;
            }
            Vector scale = scaleOf(brush::MainScale(actor));
            Vector prePivot = actor::PrePivot(actor);
            float radius = 0;
            for (int32_t c = 0; c < 8; c++) {
                Vector corner { (c & 1) ? brush->bounds.max.x : brush->bounds.min.x, (c & 2) ? brush->bounds.max.y : brush->bounds.min.y, (c & 4) ? brush->bounds.max.z : brush->bounds.min.z };
                radius = std::max(radius, ((corner - prePivot) * scale).size());
            }
            return radius + 32.0f;
        }
        return 128.0f * drawScale + 32.0f;
    }

    void SceneRenderer::buildLevel(ULevel* level, const std::vector<UObject*>& actors)
    {
#ifdef __vita__
        auto tBuildStart = std::chrono::steady_clock::now();
#endif
        flushLevel();
        levelData.level = level;
        levelData.model = level->model;
        objects::ensureLoaded(level->model);
        for (UObject* actor : actors) {
            if (actor && actor->isA(nameLevelInfo)) {
                levelData.levelInfo = actor;
                break;
            }
        }
        UModel* model = level->model;
        if (!model) {
            return;
        }

        std::vector<int32_t> surfZone(model->surfs.size(), -1);
        for (const BspNode& node : model->nodes) {
            if (node.surf >= 0 && static_cast<size_t>(node.surf) < surfZone.size() && surfZone[static_cast<size_t>(node.surf)] < 0) {
                surfZone[static_cast<size_t>(node.surf)] = node.zone[1];
            }
        }
        std::vector<Vector> surfAmbient(model->surfs.size());
        for (size_t i = 0; i < model->surfs.size(); i++) {
            surfAmbient[i] = zoneAmbient(zoneActor(static_cast<uint8_t>(std::max(surfZone[i], 0))));
        }
        std::vector<LightmapVariant> variants;
        std::set<std::pair<int32_t, uint8_t>> variantKeys;
        for (const BspNode& node : model->nodes) {
            if (node.surf < 0 || static_cast<size_t>(node.surf) >= model->surfs.size()) {
                continue;
            }
            const BspSurf& surf = model->surfs[static_cast<size_t>(node.surf)];
            for (int side = 1; side >= 0; side--) {
                if (side == 0 && !(surf.polyFlags & (PF_TwoSided | PF_Portal))) {
                    continue;
                }
                uint8_t zone = node.zone[side];
                Vector ambient = zoneAmbient(zoneActor(zone));
                if (sameVector(ambient, surfAmbient[static_cast<size_t>(node.surf)])) {
                    continue;
                }
                if (variantKeys.insert({ node.surf, zone }).second) {
                    variants.push_back({ node.surf, zone, ambient });
                }
            }
        }
        bool allowFloorMirrors = false;
#ifdef __vita__
        if (level && level->outer && !level->outer->name.none()) {
            const char* pkgName = level->outer->name.c_str();
            if (iequals(pkgName, "00_Intro") || iequals(pkgName, "SaveGame_00_Intro")) {
                allowFloorMirrors = true;
            }
        }
#endif
        lightmaps.build(model, surfAmbient, static_cast<float>(time), {}, nullptr, &variants);
#ifdef __vita__
        auto tAfterLightmaps = std::chrono::steady_clock::now();
        vitaRenderLog("[SceneRenderer] buildLevel: lightmaps done in %.1fms\n",
            std::chrono::duration<double, std::milli>(tAfterLightmaps - tBuildStart).count());
#endif
        levelData.fogFrame.assign(model->surfs.size(), 0);
        levelData.fogCache.assign(model->surfs.size(), {});
        levelData.fogged.assign(model->surfs.size(), 0);
        levelData.surfNodes.assign(model->surfs.size(), {});
        for (size_t i = 0; i < model->nodes.size(); i++) {
            int32_t surf = model->nodes[i].surf;
            if (surf >= 0 && static_cast<size_t>(surf) < model->surfs.size()) {
                levelData.surfNodes[static_cast<size_t>(surf)].push_back(static_cast<int32_t>(i));
            }
        }
        levelData.surfFlags.assign(model->surfs.size(), 0);
        for (size_t i = 0; i < model->surfs.size(); i++) {
            UTexture* texture = asTexture(model->surfs[i].texture);
            if (!texture) {
                texture = levelData.levelInfo ? asTexture(levelinfo::DefaultTexture(levelData.levelInfo)) : nullptr;
            }
            uint32_t sFlags = model->surfs[i].polyFlags | textureFlags(texture);
#ifdef __vita__
            if (!allowFloorMirrors && (sFlags & PF_Mirrored)) {
                Vector n = model->vectors.at(static_cast<size_t>(model->surfs[i].vNormal)).normal();
                if (std::abs(n.z) > 0.7f) {
                    sFlags &= ~(PF_Mirrored | PF_Translucent);
                }
            }
#endif
            levelData.surfFlags[i] = sFlags;
        }

        struct Key {
            UTexture* texture;
            uint32_t flags;
            int32_t page;
            uint8_t zone;

            bool operator<(const Key& o) const
            {
#ifdef __vita__
                // Group by shader/blend flags then lightmap page then texture so drawWorld minimizes
                // GXM program switches and lightmap texture re-binds.
                if (flags != o.flags) {
                    return flags < o.flags;
                }
                if (page != o.page) {
                    return page < o.page;
                }
                if (texture != o.texture) {
                    return texture < o.texture;
                }
                return zone < o.zone;
#else
                if (texture != o.texture) {
                    return texture < o.texture;
                }
                if (flags != o.flags) {
                    return flags < o.flags;
                }
                if (page != o.page) {
                    return page < o.page;
                }
                return zone < o.zone;
#endif
            }
        };

        struct GroupData {
            std::vector<GLVertex> vertices;
            std::vector<std::array<int32_t, 6>> surfRanges;
            std::vector<std::array<int32_t, 3>> nodeRanges;
        };
        std::map<Key, GroupData> groups;
        std::map<UTexture*, std::pair<float, float>> texelSizes;
        std::map<Key, std::vector<GLVertex>> detailGroups;
        struct MirrorPlaneKey {
            int32_t nx, ny, nz, dist;
            uint8_t zone;
            bool operator<(const MirrorPlaneKey& o) const
            {
                return std::tie(nx, ny, nz, dist, zone) < std::tie(o.nx, o.ny, o.nz, o.dist, o.zone);
            }
        };
        struct MirrorGroupData {
            int32_t sampleSurf = -1;
            std::vector<GLVertex> vertices;
        };
        std::map<MirrorPlaneKey, MirrorGroupData> mirrorGroups;
        std::vector<std::pair<int32_t, MirrorPlaneKey>> mirrorNodes;
        std::map<Key, std::vector<std::array<int32_t, 3>>> detailSizes;
        std::vector<GLVertex> polygon;
        polygon.reserve(32);
        for (const BspNode& node : model->nodes) {
            if (node.numVertices < 3 || node.surf < 0 || static_cast<size_t>(node.surf) >= model->surfs.size()) {
                continue;
            }
            const BspSurf& surf = model->surfs[static_cast<size_t>(node.surf)];
            if (surf.polyFlags & PF_Invisible) {
                continue;
            }
            if (surf.polyFlags & PF_FakeBackdrop) {
                levelData.hasBackdrop = true;
            }
            UTexture* texture = asTexture(surf.texture);
            if (!texture) {
                texture = levelData.levelInfo ? asTexture(levelinfo::DefaultTexture(levelData.levelInfo)) : nullptr;
            }
            float texWidth = texture && texture->width() ? static_cast<float>(texture->width()) : 64.0f;
            float texHeight = texture && texture->height() ? static_cast<float>(texture->height()) : 64.0f;
            if (texture && ProceduralTextures::isProcedural(texture)) {
                texWidth = static_cast<float>(std::max(bitmap::UClamp(texture), 1));
                texHeight = static_cast<float>(std::max(bitmap::VClamp(texture), 1));
                if (!texture->mips.empty() && texture->mips[0].width > 0) {
                    texWidth = static_cast<float>(texture->mips[0].width);
                    texHeight = static_cast<float>(texture->mips[0].height);
                }
            }
            float drawScale = texture && texture->data ? texture::DrawScale(texture) : 1.0f;
            if (drawScale <= 0) {
                drawScale = 1;
            }
            texelSizes[texture] = { texWidth * drawScale, texHeight * drawScale };
            const Vector& base = model->points.at(static_cast<size_t>(surf.pBase));
            const Vector& axisU = model->vectors.at(static_cast<size_t>(surf.vTextureU));
            const Vector& axisV = model->vectors.at(static_cast<size_t>(surf.vTextureV));
            Vector surfaceNormal = model->vectors.at(static_cast<size_t>(surf.vNormal)).normal();
            uint32_t combinedFlags = surf.polyFlags | textureFlags(texture);
            bool unlit = (combinedFlags & (PF_Unlit | PF_Modulated)) != 0;
            auto emit = [&](uint8_t zone, const Vector& sideAmbient, uint32_t flagMask, bool reversed) {
                int32_t page = -1;
                polygon.clear();
                for (uint8_t i = 0; i < node.numVertices; i++) {
                    const BspVert& vert = model->verts.at(static_cast<size_t>(node.vertPool) + i);
                    const Vector& point = model->points.at(static_cast<size_t>(vert.vertex));
                    GLVertex vertex;
                    vertex.x = point.x;
                    vertex.y = point.y;
                    vertex.z = point.z;
                    vertex.nx = surfaceNormal.x;
                    vertex.ny = surfaceNormal.y;
                    vertex.nz = surfaceNormal.z;
                    vertex.u = ((point - base).dot(axisU) + static_cast<float>(surf.panU)) / (texWidth * drawScale);
                    vertex.v = ((point - base).dot(axisV) + static_cast<float>(surf.panV)) / (texHeight * drawScale);
                    if (!unlit) {
                        int32_t vertexPage = -1;
                        if (lightmaps.texCoord(model, surf, point, vertex.lu, vertex.lv, vertexPage, zone)) {
                            page = vertexPage;
                        } else {
                            const Vector& zoneLight = sideAmbient;
                            Vector ambient = Vector { std::floor(zoneLight.x * 64.0f), std::floor(zoneLight.y * 64.0f), std::floor(zoneLight.z * 64.0f) } * (2.0f / 127.5f);
                            if (ambient.x < 0.02f && ambient.y < 0.02f && ambient.z < 0.02f && node.leaf[1] >= 0 && static_cast<size_t>(node.leaf[1]) < model->leaves.size()) {
                                int32_t perm = model->leaves[static_cast<size_t>(node.leaf[1])].permeating;
                                if (perm >= 0) {
                                    Vector bounce {};
                                    for (size_t slot = static_cast<size_t>(perm); slot < model->lights.size() && model->lights[slot]; slot++) {
                                        UObject* light = model->lights[slot];
                                        if (!lightOnSurfaces(light) || !lightBakedOnSurfaces(light)) {
                                            continue;
                                        }
                                        PreparedLight pl = prepareLight(light, actor::Location(light));
                                        float d2 = (pl.location - point).sizeSquared();
                                        if (pl.radiusSquared <= 0.0f || d2 >= pl.radiusSquared) {
                                            continue;
                                        }
                                        float falloff = lightDistanceFalloff(d2 / pl.radiusSquared);
                                        if (falloff > 0.0f) {
                                            bounce += lightColor(light, 0.0f) * (falloff * 0.14f);
                                        }
                                    }
                                    ambient.x = std::min(ambient.x + bounce.x, 0.18f);
                                    ambient.y = std::min(ambient.y + bounce.y, 0.18f);
                                    ambient.z = std::min(ambient.z + bounce.z, 0.18f);
                                }
                            }
#ifdef __vita__
                            ambient.x = std::max(ambient.x, 0.030f);
                            ambient.y = std::max(ambient.y, 0.030f);
                            ambient.z = std::max(ambient.z, 0.030f);
#endif
                            vertex.r = std::min(ambient.x, 1.0f);
                            vertex.g = std::min(ambient.y, 1.0f);
                            vertex.b = std::min(ambient.z, 1.0f);
                        }
                    }
                    polygon.push_back(vertex);
                }
                if (reversed) {
                    std::reverse(polygon.begin(), polygon.end());
                }
                uint32_t emitFlags = (surf.polyFlags | textureFlags(texture)) & flagMask;
                bool allowMirror = (surf.polyFlags & PF_Mirrored) && !reversed;
#ifdef __vita__
                if (!allowFloorMirrors && (surf.polyFlags & PF_Mirrored) && std::abs(surfaceNormal.z) > 0.7f) {
                    allowMirror = false;
                    emitFlags &= ~(PF_Mirrored | PF_Translucent);
                }
#endif
                Key key { texture, emitFlags, page, zone };
                if (allowMirror) {
                    Vector mNormal = model->vectors.at(static_cast<size_t>(surf.vNormal)).normal();
                    float mDist = mNormal.dot(model->points.at(static_cast<size_t>(surf.pBase)));
                    MirrorPlaneKey mKey {
                        static_cast<int32_t>(std::lround(mNormal.x * 64.0f)),
                        static_cast<int32_t>(std::lround(mNormal.y * 64.0f)),
                        static_cast<int32_t>(std::lround(mNormal.z * 64.0f)),
                        static_cast<int32_t>(std::lround(mDist * 0.5f)),
                        zone
                    };
                    MirrorGroupData& mg = mirrorGroups[mKey];
                    if (mg.sampleSurf < 0) {
                        mg.sampleSurf = node.surf;
                    }
                    mirrorNodes.push_back({ static_cast<int32_t>(&node - model->nodes.data()), mKey });
                    for (size_t i = 1; i + 1 < polygon.size(); i++) {
                        mg.vertices.push_back(polygon[0]);
                        mg.vertices.push_back(polygon[i]);
                        mg.vertices.push_back(polygon[i + 1]);
                    }
                }
                GroupData& gd = groups[key];
                std::vector<GLVertex>& group = gd.vertices;
                if (polygon.size() >= 3) {
                    int32_t first = static_cast<int32_t>(group.size());
                    int32_t count = static_cast<int32_t>((polygon.size() - 2) * 3);
                    int32_t nodeIdx = static_cast<int32_t>(&node - model->nodes.data());
                    gd.surfRanges.push_back({ first, count, node.surf, node.zone[0], node.zone[1], nodeIdx });
                    gd.nodeRanges.push_back({ first, count, nodeIdx });
                }
                for (size_t i = 1; i + 1 < polygon.size(); i++) {
                    group.push_back(polygon[0]);
                    group.push_back(polygon[i]);
                    group.push_back(polygon[i + 1]);
                }
#ifndef __vita__
                UTexture* detail = texture && texture->data && !(surf.polyFlags & PF_Portal) ? asTexture(texture::DetailTexture(texture)) : nullptr;
                if (detail && polygon.size() >= 3) {
                    float detailScale = detail->data && texture::DrawScale(detail) > 0 ? texture::DrawScale(detail) : 1.0f;
                    float detailWidth = static_cast<float>(std::max(detail->width(), 1u)) * detailScale;
                    float detailHeight = static_cast<float>(std::max(detail->height(), 1u)) * detailScale;
                    std::vector<GLVertex>& detailGroup = detailGroups[key];
                    for (size_t i = 1; i + 1 < polygon.size(); i++) {
                        for (size_t corner : { size_t { 0 }, i, i + 1 }) {
                            GLVertex vertex = polygon[corner];
                            Vector point { vertex.x, vertex.y, vertex.z };
                            vertex.u = (point - base).dot(axisU) / detailWidth;
                            vertex.v = (point - base).dot(axisV) / detailHeight;
                            detailGroup.push_back(vertex);
                        }
                    }
                    detailSizes[key].push_back({ static_cast<int32_t>((polygon.size() - 2) * 3), node.surf, static_cast<int32_t>(&node - model->nodes.data()) });
                }
#endif
            };
            uint8_t frontZone = node.zone[1];
            uint8_t backZone = node.zone[0];
            Vector frontAmbient = zoneAmbient(zoneActor(frontZone));
            Vector backAmbient = zoneAmbient(zoneActor(backZone));
            if ((surf.polyFlags & (PF_TwoSided | PF_Portal)) && !unlit && !sameVector(frontAmbient, backAmbient)) {
                emit(frontZone, frontAmbient, ~PF_TwoSided, false);
                emit(backZone, backAmbient, ~PF_TwoSided, true);
            } else {
                emit(frontZone, frontAmbient, ~0u, false);
            }
        }

#ifdef __vita__
        auto tAfterBsp = std::chrono::steady_clock::now();
#endif
        std::vector<GLVertex> all;
        size_t totalVerts = 0;
        for (const auto& [key, gd] : groups) {
            totalVerts += gd.vertices.size();
        }
        all.reserve(totalVerts);
        levelData.batches.reserve(groups.size());
        std::vector<GLVertex> detailVertices;
        for (auto& [key, gd] : groups) {
            std::vector<GLVertex>& vertices = gd.vertices;
            Batch batch;
            batch.texture = key.texture;
            batch.polyFlags = key.flags;
            batch.lightmapPage = key.page;
            batch.zone = key.zone;
            auto isFogZone = [&](int32_t zone) {
                UObject* zoneObject = zoneActor(static_cast<uint8_t>(zone));
                return zoneObject && zoneObject->data && zoneObject->isA(nameZoneInfo) && zoneinfo::bFogZone(zoneObject);
            };
            for (const std::array<int32_t, 6>& range : gd.surfRanges) {
                if (isFogZone(range[3]) || isFogZone(range[4])) {
                    batch.fogZone = true;
                    break;
                }
            }
            if (batch.fogZone) {
                batch.surfPolys.reserve(gd.surfRanges.size());
                for (std::array<int32_t, 6> range : gd.surfRanges) {
                    range[0] += static_cast<int32_t>(all.size());
                    range[3] = isFogZone(range[3]) ? 1 : 0;
                    range[4] = isFogZone(range[4]) ? 1 : 0;
                    batch.surfPolys.push_back(range);
                }
            }
            batch.nodePolys.reserve(gd.nodeRanges.size());
            for (std::array<int32_t, 3> range : gd.nodeRanges) {
                range[0] += static_cast<int32_t>(all.size());
                batch.nodePolys.push_back(range);
            }
            auto tsIt = texelSizes.find(key.texture);
            if (tsIt != texelSizes.end()) {
                batch.uSize = tsIt->second.first;
                batch.vSize = tsIt->second.second;
            }
            auto detailGroup = detailGroups.find(key);
            if (detailGroup != detailGroups.end()) {
                batch.detail = asTexture(texture::DetailTexture(key.texture));
                int32_t at = static_cast<int32_t>(detailVertices.size());
                for (const auto& [size, surfIndex, node] : detailSizes[key]) {
                    batch.detailPolys.push_back({ at, size, surfIndex, node });
                    at += size;
                }
                for (const GLVertex& vertex : detailGroup->second) {
                    levelData.detailPoints.push_back({ vertex.x, vertex.y, vertex.z });
                }
                detailVertices.insert(detailVertices.end(), detailGroup->second.begin(), detailGroup->second.end());
#ifdef __vita__
                detailGroup->second.clear();
                detailGroup->second.shrink_to_fit();
#endif
            }
            batch.first = static_cast<int32_t>(all.size());
            batch.count = static_cast<int32_t>(vertices.size());
            batch.boundsMin = { vertices[0].x, vertices[0].y, vertices[0].z };
            batch.boundsMax = batch.boundsMin;
            for (const GLVertex& vertex : vertices) {
                batch.boundsMin = { std::min(batch.boundsMin.x, vertex.x), std::min(batch.boundsMin.y, vertex.y), std::min(batch.boundsMin.z, vertex.z) };
                batch.boundsMax = { std::max(batch.boundsMax.x, vertex.x), std::max(batch.boundsMax.y, vertex.y), std::max(batch.boundsMax.z, vertex.z) };
            }
            all.insert(all.end(), vertices.begin(), vertices.end());
#ifdef __vita__
            vertices.clear();
            vertices.shrink_to_fit();
            gd.surfRanges.clear();
            gd.surfRanges.shrink_to_fit();
            gd.nodeRanges.clear();
            gd.nodeRanges.shrink_to_fit();
#endif
            levelData.batches.push_back(std::move(batch));
        }
        if (!all.empty()) {
            levelData.vao = device->createStatic(all);
#ifdef __vita__
            all.clear();
            all.shrink_to_fit();
#endif
        }
#ifndef __vita__
        levelData.vertices = all;
        for (const BspNode& node : model->nodes) {
            if (node.numVertices < 3 || node.surf < 0 || static_cast<size_t>(node.surf) >= model->surfs.size()) {
                continue;
            }
            std::vector<GLVertex> polygon;
            for (uint8_t i = 0; i < node.numVertices; i++) {
                const Vector& point = model->points.at(static_cast<size_t>(model->verts.at(static_cast<size_t>(node.vertPool) + i).vertex));
                GLVertex vertex;
                vertex.x = point.x;
                vertex.y = point.y;
                vertex.z = point.z;
                polygon.push_back(vertex);
            }
            for (size_t i = 0; i < polygon.size(); i++) {
                levelData.wireVertices.push_back(polygon[i]);
                levelData.wireVertices.push_back(polygon[(i + 1) % polygon.size()]);
            }
            if (model->surfs[static_cast<size_t>(node.surf)].polyFlags & PF_Portal) {
                for (size_t i = 1; i + 1 < polygon.size(); i++) {
                    levelData.portalVertices.push_back(polygon[0]);
                    levelData.portalVertices.push_back(polygon[i]);
                    levelData.portalVertices.push_back(polygon[i + 1]);
                }
            }
        }
#endif
        if (!detailVertices.empty()) {
            levelData.detailVao = device->createStatic(detailVertices);
        }
        levelData.nodeEmitStart.assign(model->nodes.size() + 1, 0);
        for (const Batch& batch : levelData.batches) {
            for (const auto& [first, count, node] : batch.nodePolys) {
                levelData.nodeEmitStart[static_cast<size_t>(node) + 1]++;
            }
        }
        for (size_t i = 0; i < model->nodes.size(); i++) {
            levelData.nodeEmitStart[i + 1] += levelData.nodeEmitStart[i];
        }
        levelData.nodeEmits.resize(static_cast<size_t>(levelData.nodeEmitStart.back()));
        std::vector<int32_t> emitFill(levelData.nodeEmitStart.begin(), levelData.nodeEmitStart.end() - 1);
        for (size_t b = 0; b < levelData.batches.size(); b++) {
            for (const auto& [first, count, node] : levelData.batches[b].nodePolys) {
                levelData.nodeEmits[static_cast<size_t>(emitFill[static_cast<size_t>(node)]++)] = { static_cast<int32_t>(b), first, count };
            }
        }
        levelData.nodeStamp.assign(model->nodes.size(), 0);
        levelData.surfStamp.assign(model->surfs.size(), 0);
        levelData.leafStamp.assign(model->leaves.size(), 0);
        levelData.nodeVolumetrics.assign(model->nodes.size(), 0);
        levelData.leafVolumetrics.assign(model->leaves.size(), 0);
        for (const ConvexLeaf& leaf : model->leaves) {
            levelData.anyVolumetric = levelData.anyVolumetric || leaf.volumetric >= 0;
        }
        levelData.cullStamp.assign(model->nodes.size(), 0);
        levelData.cullOrder.assign(model->nodes.size(), 0);
        nodeOrder.assign(model->nodes.size(), 0);
        leafOrder.assign(model->leaves.size(), 0);
        levelData.batchRanges.assign(levelData.batches.size(), {});
        levelData.nodeMirror.assign(model->nodes.size(), -1);
        std::map<MirrorPlaneKey, int32_t> mirrorIndex;
        std::vector<GLVertex> mirrorVertices;
        for (const auto& [key, mg] : mirrorGroups) {
            const std::vector<GLVertex>& vertices = mg.vertices;
            mirrorIndex[key] = static_cast<int32_t>(levelData.mirrors.size());
            const BspSurf& surf = model->surfs[static_cast<size_t>(mg.sampleSurf)];
            MirrorSurface mirror;
            mirror.normal = model->vectors.at(static_cast<size_t>(surf.vNormal)).normal();
            mirror.distance = mirror.normal.dot(model->points.at(static_cast<size_t>(surf.pBase)));
            mirror.zone = key.zone;
            mirror.polyFlags = surf.polyFlags | textureFlags(asTexture(surf.texture));
            mirror.first = static_cast<int32_t>(mirrorVertices.size());
            mirror.count = static_cast<int32_t>(vertices.size());
            Vector tangent = std::abs(mirror.normal.z) < 0.9f ? Vector { 0, 0, 1 }.cross(mirror.normal).normal() : Vector { 1, 0, 0 }.cross(mirror.normal).normal();
            Vector bitangent = mirror.normal.cross(tangent);
            std::vector<std::pair<std::pair<float, float>, Vector>> projected;
            for (const GLVertex& vertex : vertices) {
                Vector point { vertex.x, vertex.y, vertex.z };
                projected.push_back({ { point.dot(tangent), point.dot(bitangent) }, point });
            }
            std::sort(projected.begin(), projected.end(), [](const auto& a, const auto& b) {
                return a.first < b.first;
            });
            auto turn = [](const std::pair<float, float>& o, const std::pair<float, float>& a, const std::pair<float, float>& b) {
                return (a.first - o.first) * (b.second - o.second) - (a.second - o.second) * (b.first - o.first);
            };
            std::vector<size_t> chain;
            for (int pass = 0; pass < 2; pass++) {
                size_t start = chain.size();
                for (size_t k = 0; k < projected.size(); k++) {
                    size_t i = pass == 0 ? k : projected.size() - 1 - k;
                    while (chain.size() >= start + 2 && turn(projected[chain[chain.size() - 2]].first, projected[chain.back()].first, projected[i].first) <= 0.01f) {
                        chain.pop_back();
                    }
                    chain.push_back(i);
                }
                chain.pop_back();
            }
            for (size_t i : chain) {
                mirror.hull.push_back(projected[i].second);
            }
            boundingSphere(mirror.hull, mirror.center, mirror.radius);
            mirrorVertices.insert(mirrorVertices.end(), vertices.begin(), vertices.end());
            levelData.mirrors.push_back(mirror);
        }
        for (const auto& [node, key] : mirrorNodes) {
            levelData.nodeMirror[static_cast<size_t>(node)] = mirrorIndex[key];
        }
        if (!mirrorVertices.empty()) {
            levelData.mirrorVao = device->createStatic(mirrorVertices);
        }
#ifdef __vita__
        auto tAfterVbo = std::chrono::steady_clock::now();
        for (const Batch& b : levelData.batches) {
            if (b.texture) {
                if (UTexture* anim = device->animated(b.texture)) {
                    device->texture(anim);
                }
            }
        }
        auto tAfterTex = std::chrono::steady_clock::now();
        // Pre-build static Mover lightmap atlases during map load to eliminate 150-210ms room-entry spikes (e.g. UNATCO HQ doors/elevators)
        if (level) {
            for (UObject* a : level->actors) {
                if (!a || a->destroyed || !a->data || !a->isA(nameMover)) {
                    continue;
                }
                if (mover::bDynamicLightMover(a)) {
                    continue;
                }
                UObject* brushObj = actor::Brush(a);
                if (!brushObj) {
                    continue;
                }
                objects::ensureLoaded(brushObj);
                UModel* brush = cast<UModel>(brushObj);
                if (!brush || !brush->polys || brush->lightMaps.empty()) {
                    continue;
                }
                drawMoverSurfaces(a, brush);
            }
            brushBatches.clear();
        }
        auto tBuildEnd = std::chrono::steady_clock::now();
        double totalMs = std::chrono::duration<double, std::milli>(tBuildEnd - tBuildStart).count();
        double lmMs = std::chrono::duration<double, std::milli>(tAfterLightmaps - tBuildStart).count();
        double bspMs = std::chrono::duration<double, std::milli>(tAfterBsp - tAfterLightmaps).count();
        double vboMs = std::chrono::duration<double, std::milli>(tAfterVbo - tAfterBsp).count();
        double texMs = std::chrono::duration<double, std::milli>(tAfterTex - tAfterVbo).count();
        double movMs = std::chrono::duration<double, std::milli>(tBuildEnd - tAfterTex).count();
        vitaRenderLog("[SceneRenderer] buildLevel: total=%.1fms (lm=%.1fms, bsp=%.1fms, vbo=%.1fms, tex=%.1fms, mov=%.1fms, batches=%u, nodes=%u)\n",
            totalMs, lmMs, bspMs, vboMs, texMs, movMs, static_cast<unsigned>(levelData.batches.size()), static_cast<unsigned>(model->nodes.size()));
#endif
    }

    void SceneRenderer::applyBlend(uint32_t polyFlags, int32_t extraFlags)
    {
        int32_t flags = SHADER_Textured | extraFlags;
        if (renderMode == RenderMode::Unlit) {
            flags = (flags | SHADER_Fullbright) & ~(SHADER_Lightmap | SHADER_Dynamic);
        }
        if (polyFlags & PF_Translucent) {
            device->setBlend(BlendMode::Translucent);
        } else if (polyFlags & PF_Modulated) {
            device->setBlend(BlendMode::Modulated);
        } else if (polyFlags & PF_Masked) {
            device->setBlend(BlendMode::Masked);
            flags |= SHADER_AlphaTest;
        } else {
            device->setBlend(BlendMode::Opaque);
        }
        device->setFlags(flags);
        if (polyFlags & PF_TwoSided) {
            device->setCulling(false);
        } else {
            device->setCulling(true);
        }
    }

    void SceneRenderer::drawLevelGeometry(const View& view, bool translucentPass)
    {
        if (!levelData.vao) {
            return;
        }
        device->useShader();
        device->setViewProj(view.viewProj);
        device->setTint(1, 1, 1, 1);
        uint32_t uploadedLights = ~0u;
        device->setDepthTest(true);
        device->setDepthFunc(DepthFunc::LessEqual);
        device->setFrontFace(!view.mirrored);
        device->bindStatic(levelData.vao);
        if (!translucentPass) {
#ifdef __vita__
            auto tg0 = (view.recursion == 0) ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
            bool gatherCacheHit = (view.recursion == 0 && view.visibility
                && view.visibility.get() == cachedGatherVis
                && view.visibility->generation == cachedGatherGen
                && view.zoneMask == cachedGatherZoneMask);
            if (!gatherCacheHit) {
                gatherVisible(view);
                if (view.recursion == 0 && view.visibility) {
                    cachedGatherVis = view.visibility.get();
                    cachedGatherGen = view.visibility->generation;
                    cachedGatherZoneMask = view.zoneMask;
                } else {
                    cachedGatherVis = nullptr;
                }
            }
            if (view.recursion == 0) {
                vitaProf.worldGatherMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tg0).count();
            }
            if (!view.isPortal && (sceneFrame & 1u) == 0u) {
                lightmaps.animate(levelData.model, static_cast<float>(time), static_cast<uint64_t>(lightFrameCount), [&](size_t surf, uint64_t zones) {
                    return (view.zoneMask & zones) && levelData.surfStamp[surf] == visibleStamp;
                });
            }
#else
            gatherVisible(view);
            lightmaps.animate(levelData.model, static_cast<float>(time), static_cast<uint64_t>(lightFrameCount), [&](size_t surf, uint64_t zones) {
                return (view.zoneMask & zones) && levelData.surfStamp[surf] == visibleStamp;
            });
#endif
        }
        bool skyActive = levelData.hasBackdrop;
#ifdef __vita__
        bool mirrorsActive = (view.recursion < 1 && vitaMirrorsDrawnThisFrame > 0);
#else
        bool mirrorsActive = view.recursion < MaxFrameRecursion - 1;
#endif
#ifdef __vita__
        const bool usePrebuilt = (view.recursion == 0 && view.visibility
            && view.visibility->prebuiltValid
            && view.visibility->prebuiltZoneMask == view.zoneMask);
        if (usePrebuilt) {
            const ViewVisibility& vis = *view.visibility;
            if (translucentPass) {
                scratchTranslucentSurfaces = vis.translucentSurfaces;
                return;
            }
            if (mirrorsActive && !levelData.mirrors.empty()) {
                device->setBlend(BlendMode::Opaque);
                device->setFlags(0);
                device->setDepthWrite(true);
                device->setColorWrite(false);
                device->setCulling(false);
                device->setPolygonOffset(true, -1.0f, -1.0f);
                for (size_t mi = 0; mi < levelData.mirrors.size(); mi++) {
                    if (mi < vis.mirrorSpans.size() && !vis.mirrorSpans[mi].empty()) {
                        const MirrorSurface& m = levelData.mirrors[mi];
                        if (view.zoneMask & (1ull << (m.zone & 63))) {
                            device->drawStatic(levelData.mirrorVao, m.first, m.count);
                        }
                    }
                }
                device->setPolygonOffset(false, 0.0f, 0.0f);
                device->setColorWrite(true);
            }
            for (const PrebuiltBatch& pb : vis.opaqueBatches) {
                if (mirrorsActive && pb.isMirror) {
                    continue;
                }
                const Batch& batch = levelData.batches[static_cast<size_t>(pb.batchIndex)];
                drawBatch(batch, view, vis.opaqueFirsts.data() + pb.rangeOffset, vis.opaqueCounts.data() + pb.rangeOffset, pb.rangeCount, -1, uploadedLights);
            }
            device->setPan(0, 0);
            device->setScale(1, 1);
            device->setBlend(BlendMode::Opaque);
            return;
        }
#endif
        if (translucentPass) {
            std::vector<TranslucentSurface>& surfaces = scratchTranslucentSurfaces;
            surfaces.clear();
#ifdef __vita__
            for (int32_t idx : touchedBatches) {
                size_t index = static_cast<size_t>(idx);
#else
            for (size_t index = 0; index < levelData.batches.size(); index++) {
#endif
                const Batch& batch = levelData.batches[index];
                std::vector<std::array<int32_t, 3>>& ranges = levelData.batchRanges[index];
                if (ranges.empty() || !isTranslucentFlags(batch.polyFlags) || !(view.zoneMask & (1ull << (batch.zone & 63)))) {
                    continue;
                }
                if ((batch.polyFlags & PF_FakeBackdrop) && skyActive) {
                    continue;
                }
                std::sort(ranges.begin(), ranges.end());
                for (const auto& [first, count, node] : ranges) {
                    surfaces.push_back({ nodeOrder[static_cast<size_t>(node)], &batch, first, count, node });
                }
            }
            std::stable_sort(surfaces.begin(), surfaces.end(), [](const TranslucentSurface& a, const TranslucentSurface& b) {
                return a.order < b.order;
            });
            return;
        }
        auto collectRanges = [&](int32_t index, bool allowMerge) {
            std::vector<std::array<int32_t, 3>>& ranges = levelData.batchRanges[static_cast<size_t>(index)];
            std::sort(ranges.begin(), ranges.end());
            scratchFirsts.clear();
            scratchCounts.clear();
#ifdef __vita__
            int32_t maxGap = allowMerge ? 512 : 0;
#else
            int32_t maxGap = 0;
            (void)allowMerge;
#endif
            for (const auto& [first, count, node] : ranges) {
                if (!scratchFirsts.empty()) {
                    int32_t prevEnd = scratchFirsts.back() + scratchCounts.back();
                    if (first <= prevEnd + maxGap) {
                        int32_t newEnd = std::max(prevEnd, first + count);
                        scratchCounts.back() = newEnd - scratchFirsts.back();
                        continue;
                    }
                }
                scratchFirsts.push_back(first);
                scratchCounts.push_back(count);
            }
        };
        if (mirrorsActive && !levelData.mirrors.empty()) {
            device->setBlend(BlendMode::Opaque);
            device->setFlags(0);
            device->setColorWrite(false);
            for (int32_t index : touchedBatches) {
                const Batch& batch = levelData.batches[static_cast<size_t>(index)];
                if (!(batch.polyFlags & PF_Mirrored) || !(view.zoneMask & (1ull << (batch.zone & 63)))) {
                    continue;
                }
                if (batch.polyFlags & PF_TwoSided) {
                    device->setCulling(false);
                } else {
                    device->setCulling(true);
                }
                collectRanges(index, false);
                device->drawStaticRanges(levelData.vao, scratchFirsts.data(), scratchCounts.data(), static_cast<int32_t>(scratchFirsts.size()));
            }
            device->setColorWrite(true);
        }
        for (int32_t index : touchedBatches) {
            const Batch& batch = levelData.batches[static_cast<size_t>(index)];
            if (isTranslucentFlags(batch.polyFlags) || !(view.zoneMask & (1ull << (batch.zone & 63)))) {
                continue;
            }
            if (mirrorsActive && (batch.polyFlags & PF_Mirrored)) {
                continue;
            }
            bool canMerge = (view.recursion == 0) && !(batch.polyFlags & (PF_Mirrored | PF_FakeBackdrop));
            collectRanges(index, canMerge);
            drawBatch(batch, view, scratchFirsts.data(), scratchCounts.data(), static_cast<int32_t>(scratchFirsts.size()), -1, uploadedLights);
        }
        device->setPan(0, 0);
        device->setScale(1, 1);
        device->setBlend(BlendMode::Opaque);
    }

    void SceneRenderer::drawBatch(const Batch& batch, const View& view, const int32_t* firsts, const int32_t* counts, int32_t ranges, int32_t onlyNode, uint32_t& uploadedLights)
    {
        bool backdropMask = (batch.polyFlags & PF_FakeBackdrop) && levelData.hasBackdrop;
        UTexture* matrix = matrixTexture(World::current ? World::current->player() : nullptr);
        bool flat = renderMode == RenderMode::ZonePortal || renderMode == RenderMode::BspCuts;
        uint32_t geometry = flat ? flatVao() : levelData.vao;
        UTexture* texture = nullptr;
        const GLTextureInfo* info = nullptr;
#ifdef __vita__
        if (!matrix && batch.texStaticState == 1 && batch.cachedTexInfo) {
            info = batch.cachedTexInfo;
        } else {
            texture = device->animated(matrix ? matrix : batch.texture);
            info = device->texture(texture);
            if (!matrix && batch.texStaticState == 0) {
                if (info && !info->procedural && batch.texture && (!batch.texture->data || !texture::AnimNext(batch.texture))) {
                    batch.cachedTexInfo = info;
                    batch.texStaticState = 1;
                } else if (info || !batch.texture) {
                    batch.texStaticState = -1;
                }
            }
        }
#else
        texture = device->animated(matrix ? matrix : batch.texture);
        info = device->texture(texture);
#endif
        uint32_t textureId = info && !flat && renderMode != RenderMode::LightingOnly ? info->id : device->whiteTexture();
        int32_t extra = 0;
        bool batchUnlit = flat || (batch.polyFlags & (PF_Unlit | PF_Modulated)) != 0;
        uint32_t lightMask = batchUnlit ? 0u : litMask(batch.boundsMin, batch.boundsMax, (batch.polyFlags & PF_SpecialLit) != 0);
        if (lightMask) {
            extra |= SHADER_Dynamic;
            if (lightMask != uploadedLights) {
                batchLights.clear();
                for (size_t i = 0; i < dynamicLights.size(); i++) {
                    if (lightMask & (1u << i)) {
                        batchLights.push_back(dynamicLights[i]);
                    }
                }
                device->setDynamicLights(batchLights);
                uploadedLights = lightMask;
            }
        }
        if (batch.lightmapPage >= 0 && !flat) {
            extra |= SHADER_Lightmap;
            device->bindLightmap(lightmaps.texture(batch.lightmapPage));
        }
        device->setOcclusionSource(batchUnlit ? OcclusionSource::None : OcclusionSource::World);
        applyBlend(flat ? batch.polyFlags & PF_TwoSided : batch.polyFlags, extra);
        float panU = 0;
        float panV = 0;
        float levelTime = static_cast<float>(time);
        if (batch.polyFlags & (PF_AutoUPan | PF_AutoVPan)) {
            UObject* zone = zoneActor(batch.zone);
            if (zone && zone->isA(nameZoneInfo)) {
                if (batch.polyFlags & PF_AutoUPan) {
                    panU += autoPanTexels(levelTime, zoneinfo::TexUPanSpeed(zone));
                }
                if (batch.polyFlags & PF_AutoVPan) {
                    panV += autoPanTexels(levelTime, zoneinfo::TexVPanSpeed(zone));
                }
            }
        }
        if (batch.polyFlags & PF_SmallWavy) {
            panU += smallWavyPanU(levelTime);
            panV += smallWavyPanV(levelTime);
        }
        float uSize = batch.uSize;
        float vSize = batch.vSize;
        if (matrix && info) {
            float matrixScale = texture->data && texture::DrawScale(texture) > 0 ? texture::DrawScale(texture) : 1.0f;
            uSize = static_cast<float>(info->width) * matrixScale;
            vSize = static_cast<float>(info->height) * matrixScale;
        }
        device->setScale(batch.uSize / uSize, batch.vSize / vSize);
        device->setPan(panU / uSize, panV / vSize);
        device->bindTexture(textureId);
        if (backdropMask) {
            device->setBlend(BlendMode::Opaque);
            device->setFlags(0);
            device->setColorWrite(false);
            device->drawStaticRanges(geometry, firsts, counts, ranges);
            device->setColorWrite(true);
            return;
        }
#ifdef __vita__
        bool mirrorBias = (view.recursion == 0 && vitaMirrorsDrawnThisFrame > 0 && (batch.polyFlags & PF_Mirrored) != 0);
        if (mirrorBias) {
            device->setPolygonOffset(true, -1.0f, -1.0f);
        }
#endif
        device->drawStaticRanges(geometry, firsts, counts, ranges);
#ifdef __vita__
        if (mirrorBias) {
            device->setPolygonOffset(false, 0.0f, 0.0f);
        }
#endif
        device->setScale(1, 1);
        if (renderMode == RenderMode::Textured) {
            drawFog(batch, view, onlyNode);
#ifndef __vita__
            drawDetail(batch, view, onlyNode);
#endif
        }
    }

    void SceneRenderer::applyClip(const View& view)
    {
        device->setClipPlanes(&view.clipPlanes[0].x, view.clipCount);
    }

    void SceneRenderer::drawFrameContent(const View& view, const std::vector<UObject*>& actors, UObject* viewActor, bool occlude)
    {
#ifdef __vita__
        bool prof = (view.recursion == 0);
        bool preculled = false;
        if (prof && !view.isPortal) {
            // Ensure visibleStamp & leafStamp are stamped for THIS frame's view before culling actors
            // (drawSky() runs before drawFrameContent and advances visibleStamp for the skybox!).
            auto tg0 = std::chrono::steady_clock::now();
            bool gatherCacheHit = (view.visibility
                && view.visibility.get() == cachedGatherVis
                && view.visibility->generation == cachedGatherGen
                && view.zoneMask == cachedGatherZoneMask);
            if (!gatherCacheHit) {
                gatherVisible(view);
                if (view.visibility) {
                    cachedGatherVis = view.visibility.get();
                    cachedGatherGen = view.visibility->generation;
                    cachedGatherZoneMask = view.zoneMask;
                } else {
                    cachedGatherVis = nullptr;
                }
            }
            vitaProf.worldGatherMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tg0).count();
            auto tc0 = std::chrono::steady_clock::now();
            cullActorsVita(actors, view, viewActor);
            vitaProf.actorCullMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tc0).count();
            vitaProf.actorDrawn += static_cast<int>(scratchCandidates.size());
            beginPreposeActorsVita(scratchCandidates, view);
            preculled = true;
        }
        auto t0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
#endif
        device->useShader();
        applyClip(view);
        drawMoverMirrorDepth(view);
        drawLevelGeometry(view, false);
#ifdef __vita__
        auto t1 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
        drawActors(actors, view, viewActor, occlude, preculled);
#else
        drawActors(actors, view, viewActor, occlude, false);
#endif
#ifdef __vita__
        auto t2 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
#endif
        if (view.recursion == 0) {
            device->applyOcclusion(sceneNearPlane, sceneFarPlane, view.tanHalfWidth, view.tanHalfHeight);
        }
        drawLevelGeometry(view, true);
#ifdef __vita__
        auto t3 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
#endif
        flushTranslucent(view);
#ifdef __vita__
        if (prof) {
            auto t4 = std::chrono::steady_clock::now();
            vitaProf.worldMs += std::chrono::duration<double, std::milli>(t1 - t0).count()
                + std::chrono::duration<double, std::milli>(t3 - t2).count();
            vitaProf.actorsMs += std::chrono::duration<double, std::milli>(t2 - t1).count();
            vitaProf.transMs += std::chrono::duration<double, std::milli>(t4 - t3).count();
        }
#endif
        if (view.clipCount) {
            View plain;
            applyClip(plain);
        }
    }

    void SceneRenderer::drawSky(const View& frame, const std::vector<UObject*>& actors, UObject* viewActor)
    {
        UObject* skyZone = frameSkyZone(zoneActor(pointZone(frame.location)));
        if (!skyZone) {
            levelData.hasBackdrop = false;
            return;
        }
        if (!frame.visibility || frame.visibility->backdropSpans.empty()) {
            return;
        }
        Coords skyAxes = rotationAxes(actor::Rotation(skyZone));
        Coords axes;
        axes.xAxis = untransformVector(skyAxes, frame.axes.xAxis);
        axes.yAxis = untransformVector(skyAxes, frame.axes.yAxis);
        axes.zAxis = untransformVector(skyAxes, frame.axes.zAxis);
        View sky = makeView(actor::Location(skyZone), axes, frame.fov, sceneNearPlane);
        uint8_t skyIndex = pointZone(actor::Location(skyZone));
        sky.zoneMask = skyIndex != 0 ? (1ull << (skyIndex & 63)) : ~0ull;
        sky.mirrored = frame.mirrored;
        sky.recursion = frame.recursion + 1;
#ifdef __vita__
        if (skyVisCache.visibility && skyVisCache.model == levelData.model && skyVisCache.zoneMask == sky.zoneMask
            && skyVisCache.mirrored == sky.mirrored
            && (sky.location - skyVisCache.eye).sizeSquared() < 16.0f * 16.0f
            && sky.axes.xAxis.dot(skyVisCache.fwd) > 0.992f) {
            sky.visibility = skyVisCache.visibility;
        } else {
            View skyWide = makeView(actor::Location(skyZone), axes, std::min(frame.fov + 20.0f, 125.0f), sceneNearPlane);
            skyWide.zoneMask = sky.zoneMask;
            skyWide.mirrored = sky.mirrored;
            skyWide.recursion = sky.recursion;
            occludeView(skyWide, nullptr);
            if (skyWide.visibility) {
                static uint64_t nextSkyGen = 2000000;
                skyWide.visibility->generation = nextSkyGen++;
                buildPrebuiltVisibility(*skyWide.visibility, sky.zoneMask);
                sky.visibility = skyWide.visibility;
                skyVisCache.model = levelData.model;
                skyVisCache.zoneMask = sky.zoneMask;
                skyVisCache.mirrored = sky.mirrored;
                skyVisCache.eye = sky.location;
                skyVisCache.fwd = sky.axes.xAxis;
                skyVisCache.visibility = sky.visibility;
            }
        }
#else
        occludeView(sky, &frame.visibility->backdropSpans);
#endif
        device->useShader();
        View plain;
        applyClip(plain);
        drawLevelGeometry(sky, false);
#ifdef __vita__
        if (skyIndex != 0) {
            if (cachedSkyLevel != levelData.level || cachedSkyZone != skyIndex || (sceneFrame - cachedSkyFrame >= 30)) {
                cachedSkyLevel = levelData.level;
                cachedSkyZone = skyIndex;
                cachedSkyFrame = sceneFrame;
                cachedSkyActors.clear();
                for (UObject* actor : actors) {
                    if (!actor || actor->destroyed || !actor->data || actor::bHidden(actor)) {
                        continue;
                    }
                    if (actor::DrawType(actor) == 0 && !actor::RenderIteratorClass(actor)) {
                        continue;
                    }
                    uint8_t* region = actor::Region(actor);
                    if (!*reinterpret_cast<UObject**>(region)) {
                        continue;
                    }
                    uint8_t z = region[sizeof(UObject*) + sizeof(int32_t)];
                    if (z != skyIndex) {
                        continue;
                    }
                    cachedSkyActors.push_back(actor);
                }
            }
            vitaProf.skyActorsCount += static_cast<int>(cachedSkyActors.size());
            if (!cachedSkyActors.empty()) {
                drawActors(cachedSkyActors, sky, viewActor, false);
            }
        } else {
            drawActors(actors, sky, viewActor, false);
        }
#else
        drawActors(actors, sky, viewActor, false);
#endif
        drawLevelGeometry(sky, true);
        flushTranslucent(sky);
    }

    void SceneRenderer::markMirror(const View& view, const MirrorSurface& mirror)
    {
        device->useShader();
        device->setViewProj(view.viewProj);
        applyClip(view);
        device->setBlend(BlendMode::Opaque);
        device->setFlags(0);
        device->setDepthWrite(true);
        device->clear(false, true, 0.0f);
        device->setDepthTest(true);
        device->setDepthFunc(DepthFunc::Always);
#ifdef DX_VITA_GXM
        device->setDepthRange(0.999999f, 1.0f);
#else
        device->setDepthRange(1.0f, 1.0f);
#endif
        device->setCulling(false);
        device->setColorWrite(false);
        if (mirror.vertices.empty()) {
            device->drawStatic(levelData.mirrorVao, mirror.first, mirror.count);
        } else {
            device->draw(mirror.vertices, Primitive::Triangles);
        }
        device->setColorWrite(true);
        device->setDepthRange(0.0f, 1.0f);
        device->setDepthFunc(DepthFunc::LessEqual);
    }

    void SceneRenderer::drawMirrors(const View& view, const std::vector<UObject*>& actors)
    {
#ifdef __vita__
        if (view.recursion >= 1) {
            return;
        }
#else
        if (view.recursion >= MaxFrameRecursion - 1) {
            return;
        }
#endif
#ifdef __vita__
        int mirrorsDrawn = 0;
        // Pick up to 2 closest significant mirrors (prevents 8 FPS in mirror-heavy maps like 00_Training),
        // then sort those back-to-front so a distant mirror can never overwrite a closer one.
        std::vector<std::pair<float, size_t>> sortedMirrors;
        const size_t totalMirrors = levelData.mirrors.size() + moverMirrors.size();
        sortedMirrors.reserve(totalMirrors);
        for (size_t mi = 0; mi < totalMirrors; mi++) {
            bool moving = mi >= levelData.mirrors.size();
            const MirrorSurface& m = moving ? moverMirrors[mi - levelData.mirrors.size()] : levelData.mirrors[mi];
            const std::vector<ScreenSpan>* open = moving ? nullptr : &view.visibility->mirrorSpans[mi];
            if (moving ? !inFrustum(view, m.center, m.radius) : open->empty()) {
                continue;
            }
            if (!(view.zoneMask & (1ull << (m.zone & 63)))) {
                continue;
            }
            float distSq = (m.center - view.location).sizeSquared();
            float maxMirrorDist = 1600.0f + m.radius;
            if (distSq > maxMirrorDist * maxMirrorDist) {
                continue;
            }
            sortedMirrors.emplace_back(distSq, mi);
        }
        std::sort(sortedMirrors.begin(), sortedMirrors.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });
        constexpr size_t MaxVitaMirrors = 4;
        if (sortedMirrors.size() > MaxVitaMirrors) {
            sortedMirrors.resize(MaxVitaMirrors);
        }
        std::sort(sortedMirrors.begin(), sortedMirrors.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        for (const auto& [distSq, mirrorIndex] : sortedMirrors) {
            (void)distSq;
            bool moving = mirrorIndex >= levelData.mirrors.size();
            const MirrorSurface& mirror = moving ? moverMirrors[mirrorIndex - levelData.mirrors.size()] : levelData.mirrors[mirrorIndex];
#else
        for (size_t mirrorIndex = 0; mirrorIndex < levelData.mirrors.size() + moverMirrors.size(); mirrorIndex++) {
            bool moving = mirrorIndex >= levelData.mirrors.size();
            const MirrorSurface& mirror = moving ? moverMirrors[mirrorIndex - levelData.mirrors.size()] : levelData.mirrors[mirrorIndex];
            const std::vector<ScreenSpan>* open = moving ? nullptr : &view.visibility->mirrorSpans[mirrorIndex];
            if (moving ? !inFrustum(view, mirror.center, mirror.radius) : open->empty()) {
                continue;
            }
#endif
            if (!(view.zoneMask & (1ull << (mirror.zone & 63)))) {
                continue;
            }
            float side = mirror.normal.dot(view.location) - mirror.distance;
            if (side < -1.0f && !(mirror.polyFlags & PF_TwoSided)) {
                continue;
            }
            Vector normal = side >= 0 ? mirror.normal : -mirror.normal;
            float distance = side >= 0 ? mirror.distance : -mirror.distance;
            auto reflect = [&](const Vector& direction) {
                return direction - normal * (2.0f * normal.dot(direction));
            };
            auto reflectPoint = [&](const Vector& point) {
                return point - normal * (2.0f * (normal.dot(point) - distance));
            };
            Coords axes;
            axes.xAxis = reflect(view.axes.xAxis);
            axes.yAxis = reflect(view.axes.yAxis);
            axes.zAxis = reflect(view.axes.zAxis);
            View child = makeView(reflectPoint(view.location), axes, view.fov, sceneNearPlane);
            child.zoneMask = visibleZones(mirror.zone);
            child.recursion = view.recursion + 1;
            child.mirrored = !view.mirrored;
            child.fog = view.fog;
            child.clipPlanes[0] = { normal.x, normal.y, normal.z, -distance };
            child.clipCount = 1;
#ifdef DX_VITA_GXM
            // GXM precompiled shaders do not implement user clip planes, so encode the mirror plane
            // directly into the projection matrix via Lengyel's oblique near-plane clipping.
            // Plane C in view space satisfies C * V > 0 on the visible side (normal * P - distance > 0),
            // so C * Q > 0 at the far frustum corner Q and scale = 2 / (C * Q) > 0 at all view angles.
            {
                float cw = normal.dot(child.location) - distance;
                if (cw < -0.5f) {
                    float cx = axes.yAxis.dot(normal);
                    float cy = axes.zAxis.dot(normal);
                    float cz = -axes.xAxis.dot(normal);
                    Mat4 proj = projectionMatrix(view.fov, viewAspect, sceneNearPlane, sceneFarPlane);
                    auto sgn = [](float v) { return v > 0.0f ? 1.0f : (v < 0.0f ? -1.0f : 0.0f); };
                    float qx = sgn(cx) / proj[0];
                    float qy = sgn(cy) / proj[5];
                    float qz = -1.0f;
                    float qw = (1.0f + proj[10]) / proj[14];
                    float dotCq = cx * qx + cy * qy + cz * qz + cw * qw;
                    if (dotCq > 1e-4f) {
                        float scale = 2.0f / dotCq;
                        proj[2] = cx * scale - proj[3];
                        proj[6] = cy * scale - proj[7];
                        proj[10] = cz * scale - proj[11];
                        proj[14] = cw * scale - proj[15];
                        child.viewProj = mat4Multiply(proj, viewMatrix(child.location, axes));
                    }
                }
            }
#endif
            auto pyramid = [&](const std::vector<Vector>& polygon) {
                std::vector<Plane> planes;
                if (polygon.size() < 3) {
                    return planes;
                }
                Vector middle;
                for (const Vector& point : polygon) {
                    middle += point;
                }
                middle = middle / static_cast<float>(polygon.size());
                for (size_t i = 0; i < polygon.size(); i++) {
                    Vector a = polygon[i] - child.location;
                    Vector b = polygon[(i + 1) % polygon.size()] - child.location;
                    Vector edgeNormal = a.cross(b).normal();
                    if (edgeNormal.dot(middle - child.location) < 0) {
                        edgeNormal = -edgeNormal;
                    }
                    planes.push_back({ edgeNormal.x, edgeNormal.y, edgeNormal.z, -edgeNormal.dot(child.location) });
                }
                return planes;
            };
            if (!view.portal.empty()) {
                std::vector<Vector> inherited;
                for (const Vector& point : view.portal) {
                    inherited.push_back(reflectPoint(point));
                }
                std::vector<Plane> planes = pyramid(inherited);
                if (child.clipCount + static_cast<int32_t>(planes.size()) <= 8) {
                    for (const Plane& plane : planes) {
                        child.clipPlanes[static_cast<size_t>(child.clipCount++)] = plane;
                    }
                }
            }
            child.cullPlanes = pyramid(mirror.hull);
            child.cullPlanes.push_back(child.clipPlanes[0]);
            child.portal = mirror.hull;
#ifdef __vita__
            occludeView(child, nullptr);
#else
            occludeView(child, open);
#endif
            drawMirrors(child, actors);
            if (levelData.hasBackdrop) {
                markMirror(view, mirror);
                drawSky(child, actors, nullptr);
            }
            markMirror(view, mirror);
            if (child.fog) {
                collectVolumetrics(child);
            }
            drawFrameContent(child, actors, nullptr, false);
#ifdef __vita__
            mirrorsDrawn++;
            vitaMirrorsDrawnThisFrame = mirrorsDrawn;
#endif
        }
    }

    void SceneRenderer::collectMoverMirrors(const std::vector<UObject*>& actors)
    {
        moverMirrors.clear();
        for (UObject* actor : actors) {
            if (!actor || actor->destroyed) {
                continue;
            }
            objects::ensureLoaded(actor);
            if (!actor->data || !actor->isA(nameMover) || actor::DrawType(actor) != DT_Brush || actor::bHidden(actor)) {
                continue;
            }
            UModel* brush = cast<UModel>(actor::Brush(actor));
            if (!brush) {
                continue;
            }
            objects::ensureLoaded(brush);
            if (!brush->polys) {
                continue;
            }
            objects::ensureLoaded(brush->polys);
            LightmapTransform transform;
            transform.identity = false;
            transform.location = actor::Location(actor);
            transform.rotation = rotationAxes(actor::Rotation(actor));
            transform.scale = scaleOf(brush::MainScale(actor));
            transform.prePivot = actor::PrePivot(actor);
            for (const Poly& poly : brush->polys->polys) {
                uint32_t flags = poly.polyFlags | textureFlags(asTexture(poly.texture));
                if (!(flags & PF_Mirrored) || (flags & (PF_Invisible | PF_Portal)) || poly.vertices.size() < 3) {
                    continue;
                }
                MirrorSurface mirror;
                mirror.normal = transform.direction(poly.normal).normal();
#ifdef __vita__
                if (std::abs(mirror.normal.z) > 0.7f) {
                    continue;
                }
#endif
                mirror.polyFlags = flags;
                for (const Vector& point : poly.vertices) {
                    mirror.hull.push_back(transform.point(point));
                    mirror.center += mirror.hull.back();
                }
                mirror.center = mirror.center / static_cast<float>(mirror.hull.size());
                mirror.distance = mirror.normal.dot(mirror.hull[0]);
                for (const Vector& point : mirror.hull) {
                    mirror.radius = std::max(mirror.radius, (point - mirror.center).size());
                }
                mirror.zone = pointZone(mirror.center + mirror.normal * 2.0f);
                for (size_t i = 1; i + 1 < mirror.hull.size(); i++) {
                    for (const Vector& point : { mirror.hull[0], mirror.hull[i], mirror.hull[i + 1] }) {
                        GLVertex vertex;
                        vertex.x = point.x;
                        vertex.y = point.y;
                        vertex.z = point.z;
                        mirror.vertices.push_back(vertex);
                    }
                }
                moverMirrors.push_back(std::move(mirror));
            }
        }
    }

    void SceneRenderer::drawMoverMirrorDepth(const View& view)
    {
        if (moverMirrors.empty() || view.recursion >= MaxFrameRecursion - 1) {
            return;
        }
        device->setViewProj(view.viewProj);
        device->setBlend(BlendMode::Opaque);
        device->setFlags(0);
        device->setDepthTest(true);
        device->setDepthFunc(DepthFunc::LessEqual);
        device->setFrontFace(!view.mirrored);
        device->setColorWrite(false);
        device->setPolygonOffset(true, 1.0f, 1.0f);
        for (const MirrorSurface& mirror : moverMirrors) {
            if (!(view.zoneMask & (1ull << (mirror.zone & 63)))) {
                continue;
            }
            device->setCulling(!(mirror.polyFlags & PF_TwoSided));
            device->draw(mirror.vertices, Primitive::Triangles);
        }
        device->setPolygonOffset(false, 0.0f, 0.0f);
        device->setColorWrite(true);
    }

    void SceneRenderer::collectVolumetrics(const View& view)
    {
        volumetrics.clear();
        volumetricPalettes.clear();
        volumetricColors.clear();
        fogStamp++;
        volumetricSignature = 1469598103934665603ull;
#ifdef __vita__
        (void)view;
        return;
#endif
        auto mix = [&](float value) {
            uint32_t bits = std::bit_cast<uint32_t>(value);
            volumetricSignature = (volumetricSignature ^ bits) * 1099511628211ull;
        };
        std::vector<UObject*> found;
        auto outside = [&](const Vector& location, float radius) {
            return sphereOutsideView(view, location, radius);
        };
        auto add = [&](UObject* light) {
            float brightness = 0;
            Vector color = lightColor(light, static_cast<float>(time), &brightness);
            volumetrics.push_back(prepareVolumetric(actor::Location(light) - view.location, actor::VolumeRadius(light), brightness, actor::VolumeBrightness(light)));
            volumetricPalettes.push_back({ static_cast<int64_t>(std::floor(color.x * 65536.0f)), static_cast<int64_t>(std::floor(color.y * 65536.0f)), static_cast<int64_t>(std::floor(color.z * 65536.0f)) });
            volumetricColors.push_back(color);
            const Vector& location = actor::Location(light);
            mix(location.x);
            mix(location.y);
            mix(location.z);
            mix(volumetrics.back().radius);
            mix(volumetrics.back().brightness);
            mix(color.x);
            mix(color.y);
            mix(color.z);
            found.push_back(light);
        };
        std::vector<UObject*> dynamicVolumetrics;
        std::vector<int32_t> dynamicLeaves;
        for (UObject* light : lights) {
            if (((actor::bStatic(light) || actor::bNoDelete(light)) && !actor::bDynamicLight(light)) || actor::LightRadius(light) == 0) {
                continue;
            }
            if (!actor::VolumeRadius(light) || !actor::VolumeBrightness(light)) {
                continue;
            }
            UObject* zone = zoneForActor(light);
            if (!zone || !zone->data || !zone->isA(nameZoneInfo) || !zoneinfo::bFogZone(zone)) {
                continue;
            }
            float radius = 25.0f * (static_cast<float>(actor::VolumeRadius(light)) + 1.0f);
            if (outside(actor::Location(light), radius) || outside(actor::Location(light), std::max(radius, lightRadius(light)))) {
                continue;
            }
            dynamicVolumetrics.push_back(light);
            dynamicLeaves.push_back(pointLeaf(actor::Location(light)));
        }
        UModel* model = levelData.model;
        if (!model || model->nodes.empty() || !view.visibility || (!levelData.anyVolumetric && dynamicVolumetrics.empty())) {
            return;
        }
        auto visitLeaf = [&](int32_t leafIndex) {
            if (leafIndex < 0 || static_cast<size_t>(leafIndex) >= model->leaves.size()) {
                return;
            }
            const ConvexLeaf& leaf = model->leaves[static_cast<size_t>(leafIndex)];
            if (!(view.zoneMask & (1ull << (leaf.zone & 63)))) {
                return;
            }
            if (leaf.volumetric >= 0) {
                for (size_t i = static_cast<size_t>(leaf.volumetric); i < model->lights.size() && model->lights[i]; i++) {
                    UObject* light = model->lights[i];
                    if (!light->data || light->destroyed || std::find(found.begin(), found.end(), light) != found.end()) {
                        continue;
                    }
                    float radius = 25.0f * (static_cast<float>(actor::VolumeRadius(light)) + 1.0f);
                    if ((actor::Location(light) - view.location).sizeSquared() > radius * radius && outside(actor::Location(light), radius)) {
                        continue;
                    }
                    add(light);
                }
            }
            for (size_t i = 0; i < dynamicVolumetrics.size(); i++) {
                if (dynamicLeaves[i] == leafIndex && std::find(found.begin(), found.end(), dynamicVolumetrics[i]) == found.end()) {
                    add(dynamicVolumetrics[i]);
                }
            }
            levelData.leafVolumetrics[static_cast<size_t>(leafIndex)] = static_cast<int32_t>(volumetrics.size());
        };
        const ViewVisibility& visibility = *view.visibility;
        size_t nextLeaf = 0;
        for (size_t i = 0; i <= visibility.nodes.size(); i++) {
            int32_t sequence = i < visibility.nodes.size() ? visibility.nodeSequence[i] : std::numeric_limits<int32_t>::max();
            while (nextLeaf < visibility.leaves.size() && visibility.leaves[nextLeaf].second < sequence) {
                visitLeaf(visibility.leaves[nextLeaf++].first);
            }
            if (i < visibility.nodes.size()) {
                levelData.nodeVolumetrics[static_cast<size_t>(visibility.nodes[i])] = static_cast<int32_t>(volumetrics.size());
            }
        }
        mix(static_cast<float>(volumetrics.size()));
    }

    Vector SceneRenderer::meshFog(const Vector& point, const View& view, size_t count) const
    {
        Vector fog;
        for (size_t i = 0; i < count; i++) {
            float value = 2.0f * volumetricFog(volumetrics[i], point - view.location);
            if (i > 0 && value == 0) {
                continue;
            }
            Vector local = volumetricColors[i] * value;
            local = { std::min(local.x, 1.0f), std::min(local.y, 1.0f), std::min(local.z, 1.0f) };
            if (i == 0) {
                fog = local;
            } else {
                fog = fog + local - local * fog;
            }
        }
        return fog;
    }

    bool SceneRenderer::surfaceFog(int32_t surfIndex, const View& view)
    {
        size_t index = static_cast<size_t>(surfIndex);
        if (levelData.fogFrame[index] == fogStamp) {
            return levelData.fogged[index] != 0;
        }
        levelData.fogFrame[index] = fogStamp;
        levelData.fogged[index] = 0;
        FogCache& cache = levelData.fogCache[index];
        int32_t count = 0;
        for (int32_t node : levelData.surfNodes[index]) {
            if (levelData.nodeStamp[static_cast<size_t>(node)] == visibleStamp) {
                count = std::max(count, levelData.nodeVolumetrics[static_cast<size_t>(node)]);
            }
        }
#ifdef __vita__
        if (cache.valid && cache.signature == volumetricSignature && cache.count == count && (cache.eye - view.location).sizeSquared() < 16.0f * 16.0f) {
#else
        if (cache.valid && cache.signature == volumetricSignature && cache.count == count && sameVector(cache.eye, view.location)) {
#endif
            levelData.fogged[index] = cache.fogged ? 1 : 0;
            return cache.fogged;
        }
        cache.valid = true;
        cache.fogged = false;
        cache.signature = volumetricSignature;
        cache.eye = view.location;
        cache.count = count;
        UModel* model = levelData.model;
        const BspSurf& surf = model->surfs[index];
        if (surf.lightMap < 0 || static_cast<size_t>(surf.lightMap) >= model->lightMaps.size()) {
            return false;
        }
        const LightMapIndex& lightMap = model->lightMaps[static_cast<size_t>(surf.lightMap)];
        int32_t width = std::max(lightMap.uClamp, 1);
        int32_t height = std::max(lightMap.vClamp, 1);
        std::vector<Vector>& points = levelData.fogPoints[surfIndex];
        if (points.empty()) {
            points.resize(static_cast<size_t>(width * height));
            for (int32_t y = 0; y < height; y++) {
                for (int32_t x = 0; x < width; x++) {
                    points[static_cast<size_t>(y * width + x)] = lightmapTexelPoint(model, surf, x, y);
                }
            }
        }
        if (cache.extent < 0) {
            Vector low = points[0];
            Vector high = points[0];
            for (const Vector& point : points) {
                low = { std::min(low.x, point.x), std::min(low.y, point.y), std::min(low.z, point.z) };
                high = { std::max(high.x, point.x), std::max(high.y, point.y), std::max(high.z, point.z) };
            }
            cache.center = (low + high) * 0.5f;
            cache.extent = (high - low).size() * 0.5f;
        }
        std::vector<uint8_t>& bytes = scratchFog;
        bytes.assign(points.size() * 3, 0);
        bool any = false;
        for (size_t light = 0; light < static_cast<size_t>(count); light++) {
            const VolumetricLight& info = volumetrics[light];
            const std::array<int64_t, 3>& palette = volumetricPalettes[light];
            Vector toCenter = cache.center - view.location;
            float along = std::clamp(info.location.dot(toCenter) / std::max(toCenter.sizeSquared(), 1e-6f), 0.0f, 1.0f);
            if ((info.location - toCenter * along).size() - cache.extent > info.radius) {
                continue;
            }
            for (size_t i = 0; i < points.size(); i++) {
                float value = volumetricFog(info, points[i] - view.location);
                int64_t level = static_cast<int64_t>(std::nearbyint(value * 255.0f));
                if (level <= 0) {
                    continue;
                }
                for (size_t c = 0; c < 3; c++) {
                    uint8_t add = static_cast<uint8_t>(std::min<int64_t>((level * palette[c]) >> 16, 127));
                    bytes[i * 3 + c] = fogMerge(bytes[i * 3 + c], add);
                    any = any || bytes[i * 3 + c] != 0;
                }
            }
        }
        if (!any) {
            return false;
        }
        lightmaps.uploadFog(surf, width, height, bytes);
        levelData.fogged[index] = 1;
        cache.fogged = true;
        return true;
    }

    void SceneRenderer::drawFog(const Batch& batch, const View& view, int32_t onlyNode)
    {
        if (!view.fog || !batch.fogZone || volumetrics.empty() || batch.lightmapPage < 0) {
            return;
        }
#ifdef __vita__
        auto tf0 = std::chrono::steady_clock::now();
#endif
        bool started = false;
        for (const auto& [first, count, surfIndex, backFog, frontFog, node] : batch.surfPolys) {
            if ((onlyNode >= 0 && node != onlyNode) || levelData.nodeStamp[static_cast<size_t>(node)] != visibleStamp) {
                continue;
            }
            const BspSurf& surf = levelData.model->surfs[static_cast<size_t>(surfIndex)];
            const Vector& normal = levelData.model->vectors[static_cast<size_t>(surf.vNormal)];
            bool front = normal.dot(view.location - levelData.model->points[static_cast<size_t>(surf.pBase)]) > 0;
            if (!(front ? frontFog : backFog) || !surfaceFog(surfIndex, view)) {
                continue;
            }
            if (!started) {
                device->setBlend(BlendMode::Highlight);
                device->setFlags(SHADER_Fog);
                device->bindLightmap(lightmaps.fogTexture(batch.lightmapPage));
                if (batch.polyFlags & PF_Masked) {
                    device->setDepthFunc(DepthFunc::Equal);
                }
                started = true;
            }
            device->drawStatic(levelData.vao, first, count);
        }
        if (started) {
            device->setDepthFunc(DepthFunc::LessEqual);
        }
#ifdef __vita__
        vitaProf.fogMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tf0).count();
#endif
    }

    void SceneRenderer::drawDetail(const Batch& batch, const View& view, int32_t onlyNode)
    {
#ifdef __vita__
        (void)batch;
        (void)view;
        (void)onlyNode;
        return;
#endif
        if (!batch.detail || batch.detailPolys.empty() || !levelData.detailVao) {
            return;
        }
        const Vector& forward = view.axes.xAxis;
        Vector nearest { forward.x > 0 ? batch.boundsMin.x : batch.boundsMax.x, forward.y > 0 ? batch.boundsMin.y : batch.boundsMax.y, forward.z > 0 ? batch.boundsMin.z : batch.boundsMax.z };
        if ((nearest - view.location).dot(forward) >= options.detailDistance) {
            return;
        }
        const GLTextureInfo* info = device->texture(device->animated(batch.detail));
        if (!info) {
            return;
        }
        bool started = false;
        for (const auto& [first, count, surfIndex, node] : batch.detailPolys) {
            if ((onlyNode >= 0 && node != onlyNode) || levelData.nodeStamp[static_cast<size_t>(node)] != visibleStamp) {
                continue;
            }
            if (batch.fogZone && view.fog && static_cast<size_t>(surfIndex) < levelData.fogFrame.size() && levelData.fogFrame[static_cast<size_t>(surfIndex)] == fogStamp && levelData.fogged[static_cast<size_t>(surfIndex)]) {
                continue;
            }
            bool near = false;
            for (int32_t i = first; i < first + count; i++) {
                if ((levelData.detailPoints[static_cast<size_t>(i)] - view.location).dot(forward) < options.detailDistance) {
                    near = true;
                    break;
                }
            }
            if (!near) {
                continue;
            }
            if (!started) {
                device->setBlend(BlendMode::Modulated);
                device->setFlags(SHADER_Detail);
                device->setPan(0, 0);
                device->setEye(view.location, forward);
                device->bindTexture(info->id);
                device->setPolygonOffset(true, -2.0f, -2.0f);
                started = true;
            }
            device->drawStatic(levelData.detailVao, first, count);
        }
        if (started) {
            device->setPolygonOffset(false, 0.0f, 0.0f);
        }
    }

    uint32_t SceneRenderer::litMask(const Vector& low, const Vector& high, bool specialLit) const
    {
        uint32_t mask = 0;
        for (size_t i = 0; i < dynamicLights.size(); i++) {
            const DynamicLight& light = dynamicLights[i];
            if (light.specialLit != specialLit) {
                continue;
            }
            Vector closest { std::clamp(light.location.x, low.x, high.x), std::clamp(light.location.y, low.y, high.y), std::clamp(light.location.z, low.z, high.z) };
            if ((closest - light.location).sizeSquared() < light.radius * light.radius) {
                mask |= 1u << i;
            }
        }
        return mask;
    }

    void SceneRenderer::selectLights(const Vector& location, float extent)
    {
        actorLights.clear();
        actorLightPrepared.clear();
        actorLightColors.clear();
        for (size_t i = 0; i < lights.size(); i++) {
            const PreparedLight& prepared = lightPrepared[i];
            float reach = prepared.radius + extent;
            if ((prepared.location - location).sizeSquared() < reach * reach) {
                actorLights.push_back(lights[i]);
                actorLightPrepared.push_back(prepared);
                actorLightColors.push_back(lightColors[i]);
            }
        }
    }

    void SceneRenderer::selectActorLights(UObject* actor)
    {
        actorLights.clear();
        actorLightPrepared.clear();
        actorLightColors.clear();
        UModel* model = levelData.model;
        if (actor::bUnlit(actor) || !model) {
            return;
        }
        int32_t actorLeaf = *reinterpret_cast<int32_t*>(actor::Region(actor) + sizeof(UObject*));
        Vector actorLocation = actor::Location(actor);
        if (actorLeaf < 0) {
            actorLeaf = pointLeaf(actorLocation);
            if (actorLeaf < 0) {
                Vector fwd = rotationAxes(actor::Rotation(actor)).xAxis;
                actorLeaf = pointLeaf(actorLocation + fwd * 16.0f);
            }
            if (actorLeaf < 0) {
                actorLeaf = pointLeaf(actorLocation + Vector { 0, 0, 16.0f });
            }
            if (actorLeaf < 0) {
                actorLeaf = pointLeaf(actorLocation + Vector { 0, 0, -16.0f });
            }
        }
        auto fallbackNearestLights = [&]() {
            int bestIdx[2] = { -1, -1 };
            float bestScore[2] = { -1.0f, -1.0f };
            bool wantSpecial = actor::bSpecialLit(actor) != 0;
            for (size_t i = 0; i < lights.size(); i++) {
                UObject* l = lights[i];
                if (!l || l == actor || l->destroyed || !l->data) {
                    continue;
                }
                if ((actor::bSpecialLit(l) != 0) != wantSpecial) {
                    continue;
                }
                const PreparedLight& p = lightPrepared[i];
                if (p.radius <= 0.0f) {
                    continue;
                }
                float reach = p.radius;
                float distSq = (p.location - actorLocation).sizeSquared();
                if (distSq >= reach * reach) {
                    continue;
                }
                float bright = static_cast<float>(actor::LightBrightness(l));
                float score = (1.0f - std::sqrt(distSq) / reach) * bright;
                if (score > bestScore[0]) {
                    bestScore[1] = bestScore[0];
                    bestIdx[1] = bestIdx[0];
                    bestScore[0] = score;
                    bestIdx[0] = static_cast<int>(i);
                } else if (score > bestScore[1]) {
                    bestScore[1] = score;
                    bestIdx[1] = static_cast<int>(i);
                }
            }
            for (int k = 0; k < 2; k++) {
                if (bestIdx[k] < 0) {
                    continue;
                }
                size_t idx = static_cast<size_t>(bestIdx[k]);
                PreparedLight p = lightPrepared[idx];
                p.outer = 0.0f; // Soft omnidirectional indirect bounce
                actorLights.push_back(lights[idx]);
                actorLightPrepared.push_back(p);
                actorLightColors.push_back(lightColors[idx] * 0.35f);
            }
        };
        if (actorLeaf < 0 || model->leaves.empty() || static_cast<size_t>(actorLeaf) >= model->leaves.size()) {
            fallbackNearestLights();
            return;
        }
        auto cached = actorLightCache.find(actor);
        bool firstSee = cached == actorLightCache.end();
        std::vector<LightSender>& senders = actorLightCache[actor];
        senders.erase(std::remove_if(senders.begin(), senders.end(), [](const LightSender& sender) {
            return !sender.light || sender.light->destroyed;
        }),
            senders.end());
        lightConsider.clear();
        considerTag++;
        auto consider = [&](UObject* light, int32_t factor) {
            if (!light || light->destroyed || !light->data || actor::ExtraTag(light) == considerTag) {
                return;
            }
            float distSquared = (actor::Location(light) - actorLocation).sizeSquared();
            float radius = 25.0f * (static_cast<float>(actor::LightRadius(light)) + 1.0f);
            if (((actor::bSpecialLit(actor) != 0) != (actor::bSpecialLit(light) != 0)) || radius * radius <= distSquared) {
                return;
            }
            float bright = static_cast<float>(actor::LightBrightness(light));
            if (actor::LightEffect(light) == 17) {
                bright = static_cast<float>(static_cast<double>(bright) * 0.75);
                radius = static_cast<float>(static_cast<double>(radius) * 0.75);
            }
            float tag = static_cast<float>((1.0 - static_cast<double>(std::sqrt(distSquared) / radius)) * static_cast<double>(bright) * 1024.0);
            actor::LightingTag(light) = static_cast<int32_t>(std::nearbyint(tag));
            actor::ExtraTag(light) = considerTag;
            actor::SpecialTag(light) = factor;
            lightConsider.push_back(light);
        };
        for (const LightSender& sender : senders) {
            consider(sender.light, sender.factor);
        }
        int32_t permeating = model->leaves[static_cast<size_t>(actorLeaf)].permeating;
        if (permeating >= 0) {
            for (size_t i = static_cast<size_t>(permeating); i < model->lights.size() && model->lights[i] && lightConsider.size() < 120; i++) {
                consider(model->lights[i], 0);
            }
        }
        for (UObject* light : nonStaticLights) {
            if (lightConsider.size() >= 120) {
                break;
            }
            consider(light, 255);
        }
        std::sort(lightConsider.begin(), lightConsider.end(), [](UObject* a, UObject* b) {
            return actor::LightingTag(a) > actor::LightingTag(b);
        });
        std::vector<UObject*>& accepted = scratchAcceptedLights;
        accepted.clear();
        int32_t numVisible = 0;
        int32_t numStaticVisible = 0;
        int32_t threshold = -1;
        World* world = World::current;
        for (UObject* light : lightConsider) {
            bool isStatic = actor::bStatic(light) != 0;
            bool visible = false;
            if (actor::LightingTag(light) < threshold || (isStatic ? numStaticVisible : numVisible) >= 8) {
                visible = false;
            } else if (!isStatic && actor::bMovable(light)) {
                visible = true;
#ifdef __vita__
            } else if (firstSee || actor::SpecialTag(light) == 0 || ((static_cast<int32_t>(light->handle) ^ lightFrameCount) & 0xf) == 0) {
#else
            } else if (firstSee || ((static_cast<int32_t>(light->handle) ^ lightFrameCount) & 0xf) == 0) {
#endif
                CheckResult hit;
                visible = !world || !world->bspLineCheck(hit, actorLocation, actor::Location(light), {});
                if (visible && firstSee) {
                    actor::SpecialTag(light) = 255;
                }
            } else {
                visible = (actor::SpecialTag(light) & 1) != 0;
            }
            if (visible) {
                numVisible++;
                if (isStatic) {
                    numStaticVisible++;
                }
                if (threshold == -1) {
                    threshold = actor::LightingTag(light) / 8;
                }
                accepted.push_back(light);
#ifdef __vita__
                actor::SpecialTag(light) = 255;
#else
                actor::SpecialTag(light) = std::min(actor::SpecialTag(light) + lightDelta, 255) | 1;
#endif
            } else {
                actor::SpecialTag(light) = std::max(actor::SpecialTag(light) - lightDelta, 0) & ~1;
                if (actor::SpecialTag(light) > 0) {
                    accepted.push_back(light);
                }
            }
        }
        senders.clear();
        for (UObject* light : lightConsider) {
            if (senders.size() >= 16) {
                break;
            }
            if (actor::SpecialTag(light) > 1) {
                senders.push_back({ light, actor::SpecialTag(light) });
            }
        }
        for (UObject* light : accepted) {
#ifdef __vita__
            if (actor::LightType(light) == 0 || actor::LightBrightness(light) == 0 || light == actor || actorLights.size() >= 4) {
#else
            if (actor::LightType(light) == 0 || actor::LightBrightness(light) == 0 || light == actor || actorLights.size() >= 256) {
#endif
                continue;
            }
            auto found = lightIndex.find(light);
            PreparedLight prepared = found != lightIndex.end() ? lightPrepared[found->second] : prepareLight(light, actor::Location(light));
            Vector color = found != lightIndex.end() ? lightColors[found->second] : lightColor(light, static_cast<float>(time));
            float factor = static_cast<float>(static_cast<double>(actor::SpecialTag(light)) * (1.0 / 255.0));
            actorLights.push_back(light);
            actorLightPrepared.push_back(prepared);
            actorLightColors.push_back(color * factor);
        }
        // If direct center-to-light LOS was blocked (e.g. a mesh sitting under a solid BSP table/desk/shelf
        // in a brightly lit room), probe 4 open-air horizontal offsets around the actor. Both actor->offset
        // and offset->light must be BSP-clear so light NEVER leaks through solid walls into dark corners.
        if (actorLights.empty() && world && !lightConsider.empty()) {
            float probeOff = std::clamp(actor::CollisionRadius(actor) + 24.0f, 36.0f, 64.0f);
            Vector fwd = rotationAxes(actor::Rotation(actor)).xAxis;
            const Vector offsets[5] = {
                fwd * 18.0f,
                { probeOff, 0.0f, 0.0f },
                { -probeOff, 0.0f, 0.0f },
                { 0.0f, probeOff, 0.0f },
                { 0.0f, -probeOff, 0.0f },
            };
            Vector validCorners[5];
            int cornerCount = 0;
            CheckResult hit;
            for (int d = 0; d < 5; d++) {
                Vector c = actorLocation + offsets[d];
                if (!world->bspLineCheck(hit, actorLocation, c, {})) {
                    validCorners[cornerCount++] = c;
                }
            }
            if (cornerCount > 0) {
                int tested = 0;
                for (UObject* light : lightConsider) {
                    if (actorLights.size() >= 2 || tested >= 4) {
                        break;
                    }
                    if (!light || light == actor || actor::LightType(light) == 0 || actor::LightBrightness(light) == 0) {
                        continue;
                    }
                    tested++;
                    Vector lightLoc = actor::Location(light);
                    bool cornerSeesLight = false;
                    for (int c = 0; c < cornerCount; c++) {
                        if (!world->bspLineCheck(hit, validCorners[c], lightLoc, {})) {
                            cornerSeesLight = true;
                            break;
                        }
                    }
                    if (cornerSeesLight) {
                        auto found = lightIndex.find(light);
                        PreparedLight prepared = found != lightIndex.end() ? lightPrepared[found->second] : prepareLight(light, lightLoc);
                        Vector color = found != lightIndex.end() ? lightColors[found->second] : lightColor(light, static_cast<float>(time));
                        actorLights.push_back(light);
                        actorLightPrepared.push_back(prepared);
                        actorLightColors.push_back(color * 0.60f);
                    }
                }
            }
        }
    }

    void SceneRenderer::collectLights(const std::vector<UObject*>& actors)
    {
        lights.clear();
        nonStaticLights.clear();
        lightPrepared.clear();
        lightColors.clear();
        lightIndex.clear();
        for (UObject* actor : actors) {
            if (isLightSource(actor)) {
                lightIndex[actor] = lights.size();
                lights.push_back(actor);
                if (!actor::bStatic(actor)) {
                    nonStaticLights.push_back(actor);
                }
                lightPrepared.push_back(prepareLight(actor, actor::Location(actor)));
                lightColors.push_back(lightColor(actor, static_cast<float>(time)));
            }
        }
    }

    void SceneRenderer::collectDynamicLights(const Vector& viewLocation)
    {
        std::vector<std::pair<float, UObject*>> candidates;
        for (UObject* light : lights) {
            if (((actor::bStatic(light) || actor::bNoDelete(light)) && !actor::bDynamicLight(light)) || actor::LightRadius(light) == 0) {
                continue;
            }
            float radius = lightRadius(light);
            float distance = (actor::Location(light) - viewLocation).size() - radius;
            candidates.emplace_back(distance, light);
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });
        dynamicLights.clear();
        for (const auto& [distance, light] : candidates) {
            if (dynamicLights.size() >= MaxDynamicLights) {
                break;
            }
#ifdef __vita__
            // Skip distant dynamic lights that cannot meaningfully illuminate nearby geometry
            // and would otherwise push entire BSP batches onto the multi-light dynamic fragment shader.
            if (distance > 1200.0f) {
                break;
            }
#endif
            DynamicLight entry;
            entry.location = actor::Location(light);
            entry.radius = lightRadius(light);
            entry.color = lightColor(light, static_cast<float>(time));
#ifdef __vita__
            if (entry.color.x + entry.color.y + entry.color.z < 0.02f) {
                continue;
            }
#endif
            entry.specialLit = actor::bSpecialLit(light) != 0;
            uint8_t effect = actor::LightEffect(light);
            if (effect == 8 || effect == 12) {
                entry.direction = -rotationVector(actor::Rotation(light));
                entry.cone = 1.0f - static_cast<float>(actor::LightCone(light)) / 256.0f;
            }
            dynamicLights.push_back(entry);
        }
    }

    bool SceneRenderer::sphereOutsideView(const View& view, const Vector& location, float radius) const
    {
        Vector delta = location - view.location;
        float forward = delta.dot(view.axes.xAxis);
        float right = delta.dot(view.axes.yAxis);
        float up = delta.dot(view.axes.zAxis);
        float widthScale = 1.0f / std::sqrt(1.0f + view.tanHalfWidth * view.tanHalfWidth);
        float heightScale = 1.0f / std::sqrt(1.0f + view.tanHalfHeight * view.tanHalfHeight);
        return (forward * view.tanHalfWidth - right) * widthScale < -radius || (forward * view.tanHalfWidth + right) * widthScale < -radius || (forward * view.tanHalfHeight - up) * heightScale < -radius || (forward * view.tanHalfHeight + up) * heightScale < -radius;
    }

    bool SceneRenderer::sphereReachesLeaf(const Vector& center, float radius, int32_t leaf) const
    {
        UModel* model = levelData.model;
        if (!model || model->nodes.empty() || leaf < 0) {
            return false;
        }
        std::vector<int32_t> stack { 0 };
        while (!stack.empty()) {
            const BspNode& node = model->nodes[static_cast<size_t>(stack.back())];
            stack.pop_back();
            float distance = node.plane.x * center.x + node.plane.y * center.y + node.plane.z * center.z - node.plane.w;
            if (distance > -radius) {
                if (node.front > 0) {
                    stack.push_back(node.front);
                } else if (node.leaf[1] == leaf) {
                    return true;
                }
            }
            if (distance < radius) {
                if (node.back > 0) {
                    stack.push_back(node.back);
                } else if (node.leaf[0] == leaf) {
                    return true;
                }
            }
        }
        return false;
    }

    void SceneRenderer::addCorona(UObject* light, const Vector& origin, float delta, size_t& free, UObject* viewportActor)
    {
        if (!light || !light->data || light->destroyed || !actor::bCorona(light) || !actor::Skin(light) || actor::bDeleteMe(light)) {
            return;
        }
        World* world = World::current;
        if (!world) {
            return;
        }
        CheckResult hit;
#ifdef DX_VITA_GXM
        // Use immutable static BSP lineCheck on Vita so pipelined Core 2 never reads collisionHash
        // while Core 0's World::tick(N+1) is mutating collisionHash in moveActor().
        if (world->bspLineCheck(hit, origin, actor::Location(light), {})) {
            return;
        }
        static_cast<void>(viewportActor);
#else
        if (world->lineCheck(hit, origin, actor::Location(light), {}, nullptr, TRACE_Level | TRACE_Movers)) {
            return;
        }
        if (world->lineCheck(hit, origin, actor::Location(light), {}, nullptr, TRACE_Pawns | TRACE_Others) && hit.actor != viewportActor) {
            return;
        }
#endif
        for (CoronaLight& corona : coronas) {
            if (corona.actor == light) {
                corona.bright = std::min(corona.bright + 2.0f * delta, 1.0f);
                return;
            }
        }
        while (free < std::size(coronas) && coronas[free].actor) {
            free++;
        }
        if (free < std::size(coronas)) {
            coronas[free].actor = light;
            coronas[free].bright = std::min(2.0f * delta, 1.0f);
        }
    }

    void SceneRenderer::drawCoronas(const View& view, int x, int y, int width, int height)
    {
        UModel* model = levelData.model;
        World* world = World::current;
        UObject* viewportActor = world ? world->player() : nullptr;
        if (!model || !viewportActor || viewportActor->destroyed || !*reinterpret_cast<UObject**>(actor::Region(viewportActor))) {
            return;
        }
        int32_t leaf = *reinterpret_cast<int32_t*>(actor::Region(viewportActor) + sizeof(UObject*));
        if (leaf < 0 || static_cast<size_t>(leaf) >= model->leaves.size()) {
            return;
        }
        if (coronaTime < 0) {
            coronaTime = currentTime;
        }
#ifdef __vita__
        if ((sceneFrame % 3u) == 0u || coronaTime == currentTime) {
            float delta = static_cast<float>(3.0 * (currentTime - coronaTime));
            coronaTime = currentTime;
            for (CoronaLight& corona : coronas) {
                if (corona.actor) {
                    corona.bright -= delta;
                    if (corona.bright < 0) {
                        corona.actor = nullptr;
                    }
                }
            }
            size_t free = 0;
            int32_t permeating = model->leaves[static_cast<size_t>(leaf)].permeating;
            if (permeating >= 0) {
                for (size_t i = static_cast<size_t>(permeating); i < model->lights.size() && model->lights[i]; i++) {
                    UObject* light = model->lights[i];
                    if (light && light->data && !light->destroyed && actor::bCorona(light) && actor::Skin(light) && !actor::bDeleteMe(light)) {
                        addCorona(light, view.location, delta, free, viewportActor);
                    }
                }
            }
            for (UObject* light : nonStaticLights) {
                if (!light || !light->data || light->destroyed || !actor::bCorona(light) || !actor::Skin(light) || actor::bDeleteMe(light)) {
                    continue;
                }
                if ((actor::bStatic(light) || actor::bNoDelete(light)) && !actor::bDynamicLight(light)) {
                    continue;
                }
                float maxRadius = std::max(lightRadius(light), 25.0f * (static_cast<float>(actor::VolumeRadius(light)) + 1.0f));
                if (actor::LightRadius(light) == 0 || sphereOutsideView(view, actor::Location(light), maxRadius) || !sphereReachesLeaf(actor::Location(light), lightRadius(light), leaf)) {
                    continue;
                }
                addCorona(light, view.location, delta, free, viewportActor);
            }
        }
#else
        float delta = static_cast<float>(3.0 * (currentTime - coronaTime));
        coronaTime = currentTime;
        for (CoronaLight& corona : coronas) {
            if (corona.actor) {
                corona.bright -= delta;
                if (corona.bright < 0) {
                    corona.actor = nullptr;
                }
            }
        }
        size_t free = 0;
        int32_t permeating = model->leaves[static_cast<size_t>(leaf)].permeating;
        if (permeating >= 0) {
            for (size_t i = static_cast<size_t>(permeating); i < model->lights.size() && model->lights[i]; i++) {
                addCorona(model->lights[i], view.location, delta, free, viewportActor);
            }
        }
        for (UObject* light : lights) {
            if ((actor::bStatic(light) || actor::bNoDelete(light)) && !actor::bDynamicLight(light)) {
                continue;
            }
            float maxRadius = std::max(lightRadius(light), 25.0f * (static_cast<float>(actor::VolumeRadius(light)) + 1.0f));
            if (actor::LightRadius(light) == 0 || sphereOutsideView(view, actor::Location(light), maxRadius) || !sphereReachesLeaf(actor::Location(light), lightRadius(light), leaf)) {
                continue;
            }
            addCorona(light, view.location, delta, free, viewportActor);
        }
#endif
        UObject* sprite = viewportActor->isA(namePlayerPawn) ? actor::Sprite(viewportActor) : nullptr;
        float halfWidth = static_cast<float>(width) * 0.5f;
        float halfHeight = static_cast<float>(height) * 0.5f;
        float projection = halfWidth / view.tanHalfWidth;
        for (const CoronaLight& corona : coronas) {
            UObject* light = corona.actor;
            if (!light || light->destroyed) {
                continue;
            }
            Vector delta3 = actor::Location(light) - view.location;
            float depth = delta3.dot(view.axes.xAxis);
            if (depth <= 1.0f) {
                continue;
            }
            uint8_t hue = actor::LightHue(light);
            float h = static_cast<float>(hue);
            Vector base;
            if (hue < 86) {
                base = { (85.0f - h) / 85.0f, h / 85.0f, 0.0f };
            } else if (hue < 171) {
                base = { 0.0f, (170.0f - h) / 85.0f, (h - 85.0f) / 85.0f };
            } else {
                base = { (h - 170.0f) / 85.0f, 0.0f, (255.0f - h) / 84.0f };
            }
            float alpha = static_cast<float>(actor::LightSaturation(light)) / 255.0f;
            Vector color = (base + (Vector { 1, 1, 1 } - base) * alpha) * corona.bright;
            float scale = static_cast<float>(width) * actor::DrawScale(light) * 0.2f;
            float screenX = delta3.dot(view.axes.yAxis) * projection / depth + halfWidth + static_cast<float>(x);
            float screenY = -delta3.dot(view.axes.zAxis) * projection / depth + halfHeight + static_cast<float>(y);
            if (UTexture* spriteTexture = asTexture(sprite)) {
                UTexture* frame = device->animated(spriteTexture);
                actor::Skin(light) = frame ? frame : spriteTexture;
            }
            UTexture* skin = asTexture(actor::Skin(light));
            if (!skin) {
                continue;
            }
            device->canvas().drawTile(skin, screenX - scale * 0.5f, screenY - scale * 0.5f, scale, scale, 0, 0, static_cast<float>(skin->width()), static_cast<float>(skin->height()), { color.x, color.y, color.z, 1 }, BlendStyle::Translucent, true);
        }
    }

    Vector SceneRenderer::actorLight(UObject* actor, const Vector& point, const Vector& normal, const Vector& ambient, float scaleGlow, bool unlit, const Vector* eye)
    {
        if (unlit) {
            return { 1, 1, 1 };
        }
        Vector lit;
        for (size_t i = 0; i < actorLights.size(); i++) {
            UObject* light = actorLights[i];
            if (light == actor) {
                continue;
            }
            const PreparedLight& prepared = actorLightPrepared[i];
            Vector delta = prepared.location - point;
            float distSq = delta.sizeSquared();
            float radiusSq = prepared.radius * prepared.radius;
            if (distSq >= radiusSq || distSq <= 0.0f) {
                continue;
            }
            float distance = std::sqrt(distSq);
            float invDist = 1.0f / distance;
            float incidence = 1.0f + delta.dot(normal) * invDist;
            float g = std::max(incidence * incidence - 1.5f, 0.0f);
            if (eye) {
                Vector toPoint = point - *eye;
                Vector mirrored = prepared.location - normal * (2.0f * normal.dot(delta));
                float specular = (mirrored - point).dot(toPoint);
                float pointSquared = toPoint.sizeSquared();
                if (specular > 0 && pointSquared > 0) {
                    g += 6.0f * specular * specular * (invDist * invDist) / pointSquared;
                }
            }
            g *= 1.0f - distance / prepared.radius;
            if (g > 0) {
                lit += actorLightColors[i] * g;
            }
        }
        Vector color = lit * (1.4f * scaleGlow) + ambient;
        return { std::min(color.x, 1.0f), std::min(color.y, 1.0f), std::min(color.z, 1.0f) };
    }

    const std::vector<MeshTriangle>& SceneRenderer::meshTriangles(UMesh* mesh)
    {
        auto it = triangleCache.find(mesh);
        if (it == triangleCache.end()) {
            it = triangleCache.emplace(mesh, mesh->triangles()).first;
        }
        return it->second;
    }

    void SceneRenderer::setActorOrder(UObject* actor, const View& view)
    {
        UModel* model = levelData.model;
        Vector location = actor::Location(actor);
        currentOrder = fallbackOrder;
#ifdef __vita__
        int32_t actorLeaf = *reinterpret_cast<int32_t*>(actor::Region(actor) + sizeof(UObject*));
        if (actorLeaf >= 0 && static_cast<size_t>(actorLeaf) < leafOrder.size() && levelData.leafStamp[static_cast<size_t>(actorLeaf)] == visibleStamp) {
            currentOrder = leafOrder[static_cast<size_t>(actorLeaf)];
            currentDistance = (location - view.location).size();
            return;
        }
#endif
        int32_t index = 0;
        for (int guard = 0; model && guard < 10000 && static_cast<size_t>(index) < model->nodes.size(); guard++) {
            if (levelData.cullStamp[static_cast<size_t>(index)] == visibleStamp) {
                currentOrder = levelData.cullOrder[static_cast<size_t>(index)];
                break;
            }
            const BspNode& node = model->nodes[static_cast<size_t>(index)];
            bool front = node.plane.x * location.x + node.plane.y * location.y + node.plane.z * location.z - node.plane.w >= 0;
            int32_t next = front ? node.front : node.back;
            if (next <= 0) {
                int32_t leaf = node.leaf[front ? 1 : 0];
                if (leaf >= 0 && static_cast<size_t>(leaf) < leafOrder.size() && levelData.leafStamp[static_cast<size_t>(leaf)] == visibleStamp) {
                    currentOrder = leafOrder[static_cast<size_t>(leaf)];
                }
                break;
            }
            index = next;
        }
        currentDistance = (actor::Location(actor) - view.location).size();
    }

    void SceneRenderer::queueTranslucent(uint32_t flags, uint32_t texture, const GroupExtra& extra, const std::vector<GLVertex>& vertices)
    {
        if (translucentCount == translucentItems.size()) {
            translucentItems.emplace_back();
        }
        TranslucentItem& item = translucentItems[translucentCount++];
        item.order = currentOrder;
        item.distance = currentDistance;
        item.flags = flags;
        item.texture = texture;
        item.extra = extra;
#ifdef __vita__
        item.gpuMesh = false;
        item.staticVao = 0;
        item.staticCount = 0;
#endif
        item.vertices.assign(vertices.begin(), vertices.end());
    }

#ifdef __vita__
    void SceneRenderer::queueTranslucentGpuMesh(uint32_t flags, uint32_t texture, uint32_t vao, int32_t count, const GpuMeshUniforms& uniforms, const GpuMeshVertex* dynVerts)
    {
        if (translucentCount == translucentItems.size()) {
            translucentItems.emplace_back();
        }
        TranslucentItem& item = translucentItems[translucentCount++];
        item.order = currentOrder;
        item.distance = currentDistance;
        item.flags = flags;
        item.texture = texture;
        item.extra = {};
        item.gpuMesh = true;
        item.staticVao = vao;
        item.staticCount = count;
        item.dynVerts = dynVerts;
        item.meshUniforms = uniforms;
    }
#endif

    void SceneRenderer::flushTranslucent(const View& view)
    {
        std::vector<TranslucentSurface>& surfaces = scratchTranslucentSurfaces;
        if (translucentCount == 0 && surfaces.empty()) {
            return;
        }
#ifdef __vita__
        if (view.recursion == 0) {
            vitaProf.transSurfs += static_cast<int>(surfaces.size());
            vitaProf.transItems += static_cast<int>(translucentCount);
        }
#endif
        applyView(view);
        device->setDepthWrite(false);
        static std::vector<size_t> order;
        order.resize(translucentCount);
        for (size_t i = 0; i < translucentCount; i++) {
            order[i] = i;
        }
        if (translucentCount > 1) {
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                const TranslucentItem& first = translucentItems[a];
                const TranslucentItem& second = translucentItems[b];
                if (first.order != second.order) {
                    return first.order < second.order;
                }
                return first.distance > second.distance;
            });
        }
        size_t nextSurface = 0;
        uint32_t uploadedLights = ~0u;
        auto drawSurfacesBefore = [&](int32_t limit) {
            bool drew = false;
#ifdef __vita__
            size_t startSurf = nextSurface;
            while (nextSurface < surfaces.size() && surfaces[nextSurface].order <= limit) {
                nextSurface++;
            }
            if (nextSurface > startSurf) {
                // Both PF_Translucent (a + (1-a)*dst) and PF_Modulated (2*a*dst) are mathematically commutative,
                // so grouping surfaces in this slice by Batch* produces identical pixels while collapsing ~240 draw calls into ~4.
                auto sliceBegin = surfaces.begin() + static_cast<ptrdiff_t>(startSurf);
                auto sliceEnd = surfaces.begin() + static_cast<ptrdiff_t>(nextSurface);
                if (nextSurface - startSurf > 1) {
                    std::sort(sliceBegin, sliceEnd, [](const TranslucentSurface& a, const TranslucentSurface& b) {
                        if (a.batch != b.batch) {
                            return a.batch < b.batch;
                        }
                        return a.first < b.first;
                    });
                }
                for (size_t s = startSurf; s < nextSurface;) {
                    const Batch* batch = surfaces[s].batch;
                    scratchFirsts.clear();
                    scratchCounts.clear();
                    while (s < nextSurface && surfaces[s].batch == batch) {
                        int32_t first = surfaces[s].first;
                        int32_t count = surfaces[s].count;
                        if (!scratchFirsts.empty()) {
                            int32_t prevEnd = scratchFirsts.back() + scratchCounts.back();
                            if (first <= prevEnd) {
                                int32_t newEnd = std::max(prevEnd, first + count);
                                scratchCounts.back() = newEnd - scratchFirsts.back();
                                s++;
                                continue;
                            }
                        }
                        scratchFirsts.push_back(first);
                        scratchCounts.push_back(count);
                        s++;
                    }
                    drawBatch(*batch, view, scratchFirsts.data(), scratchCounts.data(), static_cast<int32_t>(scratchFirsts.size()), -1, uploadedLights);
                    drew = true;
                }
            }
#else
            while (nextSurface < surfaces.size() && surfaces[nextSurface].order <= limit) {
                const TranslucentSurface& firstSurf = surfaces[nextSurface++];
                const Batch* batch = firstSurf.batch;
                drawBatch(*batch, view, &firstSurf.first, &firstSurf.count, 1, firstSurf.node, uploadedLights);
                drew = true;
            }
#endif
            if (drew) {
                device->setPan(0, 0);
                device->setScale(1, 1);
                device->setOcclusionSource(OcclusionSource::Mesh);
            }
        };
#ifdef __vita__
        static std::vector<GLVertex> coalescedVerts;
        for (size_t idx = 0; idx < order.size();) {
            const TranslucentItem& item = translucentItems[order[idx]];
            drawSurfacesBefore(item.order - 1);
            if (item.gpuMesh) {
                applyBlend(item.flags, SHADER_GpuMesh);
                device->setCulling(false);
                device->bindTexture(renderMode == RenderMode::LightingOnly ? device->whiteTexture() : item.texture);
                device->setMeshUniforms(item.meshUniforms);
#ifdef DX_VITA_GXM
                if (item.dynVerts) {
                    device->drawGpuMeshVertices(item.dynVerts, item.staticCount);
                } else {
                    device->drawStaticGpuMesh(item.staticVao, item.staticCount);
                }
#else
                device->drawStatic(item.staticVao, 0, item.staticCount);
#endif
                idx++;
                continue;
            }
            size_t nextIdx = idx + 1;
            // Coalesce consecutive translucent actor items with identical state & no interleaved BSP surfaces
            while (nextIdx < order.size()) {
                const TranslucentItem& other = translucentItems[order[nextIdx]];
                if (other.gpuMesh) {
                    break;
                }
                if (nextSurface < surfaces.size() && surfaces[nextSurface].order <= other.order - 1) {
                    break;
                }
                if (other.flags != item.flags || other.texture != item.texture
                    || other.extra.lightmap != item.extra.lightmap || other.extra.lightMask != item.extra.lightMask
                    || other.extra.cull != item.extra.cull) {
                    break;
                }
                nextIdx++;
            }
            if (nextIdx == idx + 1) {
                drawGroup(item.flags, item.texture, item.extra, item.vertices);
            } else {
                coalescedVerts.clear();
                for (size_t k = idx; k < nextIdx; k++) {
                    const auto& v = translucentItems[order[k]].vertices;
                    coalescedVerts.insert(coalescedVerts.end(), v.begin(), v.end());
                }
                drawGroup(item.flags, item.texture, item.extra, coalescedVerts);
            }
            if (item.extra.lightMask) {
                uploadedLights = ~0u;
            }
            idx = nextIdx;
        }
#else
        for (size_t index : order) {
            const TranslucentItem& item = translucentItems[index];
            drawSurfacesBefore(item.order - 1);
            drawGroup(item.flags, item.texture, item.extra, item.vertices);
            if (item.extra.lightMask) {
                uploadedLights = ~0u;
            }
        }
#endif
        drawSurfacesBefore(std::numeric_limits<int32_t>::max());
        surfaces.clear();
        translucentCount = 0;
        device->setBlend(BlendMode::Opaque);
    }

    void SceneRenderer::flushMeshBatches()
    {
        flushBatches(meshBatches);
#ifdef __vita__
        if (!staticMeshDraws.empty()) {
            std::sort(staticMeshDraws.begin(), staticMeshDraws.end(), [](const StaticMeshDraw& a, const StaticMeshDraw& b) {
                return a.key < b.key;
            });
            uint64_t lastKey = ~0ull;
            device->setCulling(false);
            for (const StaticMeshDraw& draw : staticMeshDraws) {
                if (draw.key != lastKey) {
                    applyBlend(draw.flags, 0);
                    device->setCulling(false);
                    device->bindTexture(renderMode == RenderMode::LightingOnly ? device->whiteTexture() : draw.texture);
                    lastKey = draw.key;
                }
                device->drawStatic(draw.vao, 0, draw.count);
            }
            staticMeshDraws.clear();
            device->setBlend(BlendMode::Opaque);
        }
        if (!gpuMeshDraws.empty()) {
            std::sort(gpuMeshDraws.begin(), gpuMeshDraws.end(), [](const GpuMeshDraw& a, const GpuMeshDraw& b) {
                return a.key < b.key;
            });
            uint64_t lastKey = ~0ull;
            device->setCulling(false);
            for (const GpuMeshDraw& draw : gpuMeshDraws) {
                if (draw.key != lastKey) {
                    applyBlend(draw.flags, SHADER_GpuMesh);
                    device->setCulling(false);
                    device->bindTexture(renderMode == RenderMode::LightingOnly ? device->whiteTexture() : draw.texture);
                    lastKey = draw.key;
                }
                device->setMeshUniforms(gpuMeshUniformPool[draw.uniformIdx]);
#ifdef DX_VITA_GXM
                if (draw.dynVerts) {
                    device->drawGpuMeshVertices(draw.dynVerts, draw.count);
                } else {
                    device->drawStaticGpuMesh(draw.vao, draw.count);
                }
#else
                device->drawStatic(draw.vao, 0, draw.count);
#endif
            }
            gpuMeshDraws.clear();
            gpuMeshUniformPool.clear();
            device->setBlend(BlendMode::Opaque);
        }
#endif
    }

    void SceneRenderer::drawGroup(uint32_t flags, uint32_t texture, const GroupExtra& extra, const std::vector<GLVertex>& vertices)
    {
        if (vertices.empty()) {
            return;
        }
        if (!extra.lightmap || renderMode == RenderMode::Unlit) {
            applyBlend(flags, 0);
            device->setCulling(false);
            device->bindTexture(renderMode == RenderMode::LightingOnly ? device->whiteTexture() : texture);
            device->draw(vertices, Primitive::Triangles);
            return;
        }
        int32_t shaderFlags = SHADER_Lightmap;
        if (extra.lightMask) {
            shaderFlags |= SHADER_Dynamic;
            batchLights.clear();
            for (size_t i = 0; i < dynamicLights.size(); i++) {
                if (extra.lightMask & (1u << i)) {
                    batchLights.push_back(dynamicLights[i]);
                }
            }
            device->setDynamicLights(batchLights);
        }
        device->bindLightmap(extra.lightmap);
        device->bindTexture(renderMode == RenderMode::LightingOnly ? device->whiteTexture() : texture);
        applyBlend(flags, shaderFlags);
        if (extra.cull) {
            device->setCulling(true);
        } else {
            device->setCulling(false);
        }
        device->draw(vertices, Primitive::Triangles);
    }

    void SceneRenderer::flushBatches(std::unordered_map<uint64_t, std::vector<GLVertex>>& batches)
    {
        for (auto& [key, vertices] : batches) {
            drawGroup(meshBatchFlags[key], meshBatchTextures[key], meshBatchExtras[key], vertices);
            vertices.clear();
        }
        device->setBlend(BlendMode::Opaque);
    }

    bool SceneRenderer::sameLights(const LightState& state) const
    {
        if (state.actors.size() != actorLights.size()) {
            return false;
        }
        for (size_t i = 0; i < actorLights.size(); i++) {
            if (state.actors[i] != actorLights[i] || !sameVector(state.colors[i], actorLightColors[i]) || !samePrepared(state.prepared[i], actorLightPrepared[i])) {
                return false;
            }
        }
        return true;
    }

    void SceneRenderer::storeLights(LightState& state) const
    {
        state.actors = actorLights;
        state.prepared = actorLightPrepared;
        state.colors = actorLightColors;
    }

#ifdef __vita__
    void SceneRenderer::releaseMeshCacheVbos(MeshDrawCache& cache)
    {
        bool hadVbo = false;
        for (EmittedGroup& group : cache.groups) {
            if (group.staticVao) {
                device->deleteStatic(group.staticVao);
                group.staticVao = 0;
                group.staticCount = 0;
                hadVbo = true;
            }
        }
        if (hadVbo) {
            cache.groups.clear();
            cache.cacheable = false;
        }
        cache.staticHits = 0;
    }

    bool SceneRenderer::drawMeshGpuStatic(UObject* actor, UObject* lightActor, UMesh* mesh, UObject* animSource, const MeshTransform& transform, const View& view, const MeshAnimState& animState, bool doLod, int32_t vertexSubset, int32_t modelVerts, MeshDrawCache* existingCache)
    {
        bool skipFogBailout = (actor::bUnlit(actor) != 0)
            || (actor::Style(actor) == STY_Translucent)
            || (actor::Style(actor) == STY_Modulated)
            || (mesh->frameVerts <= 64)
#ifdef __vita__
            || (actor::AnimRate(animSource) == 0.0f && !actor->isA(namePawn))
#endif
            ;
        if ((!skipFogBailout && view.fog && !volumetrics.empty())
            || (renderMode != RenderMode::Textured && renderMode != RenderMode::Unlit && renderMode != RenderMode::LightingOnly)) {
            return false;
        }
        bool hasBlend = false;
        for (int slot = 0; slot < 4; slot++) {
            if (!animState.blendSequences[slot].none() && animState.blendFrames[slot] != 0.0f) {
                hasBlend = true;
                break;
            }
        }
        bool canCacheStatic = !hasBlend
            && (actor::AnimRate(animSource) == 0.0f)
            && (animState.frame >= 0.0f)
            && !animSource->isA(namePawn);

        // Fast-path for repeated same-frame static proxy draws (e.g. 30-80 segments of one LaserProxy/ParticleProxy):
        // skips gpuMeshCache hash lookup, zone/ambient lookup, and skin/texture resolution on segments 2..N.
        struct ProxyFastGroup {
            uint32_t vao = 0;
            int32_t count = 0;
            uint32_t drawFlags = 0;
            uint32_t texId = 0;
            bool translucent = false;
            float param2 = 0.0f;
            float param3 = 0.0f;
        };
        struct ProxyFastCache {
            uint64_t frame = 0;
            UObject* actor = nullptr;
            UMesh* mesh = nullptr;
            UObject* skin = nullptr;
            UObject* tex = nullptr;
            uint8_t style = 0;
            bool unlit = false;
            uint32_t seqIdx = 0;
            int32_t qFrame = 0;
            GpuMeshUniforms baseUniforms {};
            std::vector<ProxyFastGroup> groups;
        };
        static ProxyFastCache proxyCache;
        bool unlitActorEarly = actor::bUnlit(actor) != 0;
        if (canCacheStatic && actor == lightActor && dx::gxm::inOffscreenScene()) {
            int32_t qf = static_cast<int32_t>(animState.frame * 64.0f + (animState.frame >= 0.0f ? 0.5f : -0.5f));
            if (proxyCache.frame == sceneFrame && proxyCache.actor == actor && proxyCache.mesh == mesh
                && proxyCache.skin == actor::Skin(actor) && proxyCache.tex == actor::Texture(actor)
                && proxyCache.style == actor::Style(actor) && proxyCache.unlit == unlitActorEarly
                && proxyCache.seqIdx == animState.sequence.index()
                && proxyCache.qFrame == qf && !proxyCache.groups.empty()) {
                float scaleGlow = actor::ScaleGlow(actor);
                uint8_t glow = actor::AmbientGlow(actor);
                float clampedGlow = std::clamp(0.5f * scaleGlow + static_cast<float>(glow) / 256.0f, 0.0f, 1.0f);
                GpuMeshUniforms u = proxyCache.baseUniforms;
                u.origin[0] = transform.origin.x; u.origin[1] = transform.origin.y; u.origin[2] = transform.origin.z;
                u.xAxis[0] = transform.x.x; u.xAxis[1] = transform.x.y; u.xAxis[2] = transform.x.z;
                u.yAxis[0] = transform.y.x; u.yAxis[1] = transform.y.y; u.yAxis[2] = transform.y.z;
                u.zAxis[0] = transform.z.x; u.zAxis[1] = transform.z.y; u.zAxis[2] = transform.z.z;
                u.eye[0] = view.location.x; u.eye[1] = view.location.y; u.eye[2] = view.location.z;
                u.params[0] = 1.4f * scaleGlow;
                u.params[1] = clampedGlow;
                for (const ProxyFastGroup& pg : proxyCache.groups) {
                    u.params[2] = pg.param2;
                    u.params[3] = pg.param3;
                    if (pg.translucent) {
                        queueTranslucentGpuMesh(pg.drawFlags, pg.texId, pg.vao, pg.count, u, nullptr);
                    } else {
                        uint32_t mode = (pg.drawFlags & PF_Masked) ? 3u : 0u;
                        uint64_t drawKey = (static_cast<uint64_t>(pg.texId) << 8) | mode;
                        pushGpuMeshDraw(pg.vao, pg.count, nullptr, pg.drawFlags, pg.texId, drawKey, u);
                    }
                }
                vitaProf.meshFastHits++;
                return true;
            }
        }

#ifdef DX_VITA_GXM
        // Per-actor static mesh fast-cache: skips gpuMeshCache lookup, zone/ambient, skin/texture resolution,
        // and light selection for stationary/static meshes (90%+ hit rate at Castle Clinton & Battery Park).
        UObject* playerActorEarly = World::current ? World::current->player() : nullptr;
        bool isPlayerEarly = (lightActor == playerActorEarly);
        static uint64_t cachedMatrixFrame = 0;
        static UObject* cachedMatrixPlayer = nullptr;
        static UTexture* cachedMatrixTex = nullptr;
        if (cachedMatrixFrame != sceneFrame || cachedMatrixPlayer != playerActorEarly) {
            cachedMatrixFrame = sceneFrame;
            cachedMatrixPlayer = playerActorEarly;
            cachedMatrixTex = matrixTexture(playerActorEarly);
        }
        UTexture* matrixEarly = cachedMatrixTex;
        MeshDrawCache* fastCachePtr = nullptr;
        int32_t fastQFrame = 0;
        if (canCacheStatic && !isPlayerEarly && !matrixEarly && dx::gxm::inOffscreenScene()) {
            fastCachePtr = existingCache ? existingCache : &meshDrawCaches[{ actor, mesh, lightActor }];
            MeshDrawCache& fc = *fastCachePtr;
            fastQFrame = static_cast<int32_t>(animState.frame * 64.0f + (animState.frame >= 0.0f ? 0.5f : -0.5f));
            uint8_t glowEarly = actor::AmbientGlow(actor);
            if (fc.gpuFastFrame != 0 && !fc.gpuFastProcedural && !fc.gpuFastGroups.empty() && glowEarly != 255
                && fc.gpuFastSeqIdx == animState.sequence.index() && fc.gpuFastQFrame == fastQFrame
                && fc.gpuFastSkin == actor::Skin(actor) && fc.gpuFastTex == actor::Texture(actor)
                && fc.gpuFastStyle == actor::Style(actor) && fc.gpuFastUnlit == unlitActorEarly) {
                Vector lightPosEarly = actor::Location(lightActor);
                bool nearDynEarly = nearDynamicLight(lightPosEarly);
                bool isStationary = (actor::bStatic(actor) != 0) || (actor::Physics(actor) == 0);
                uint64_t maxFastAge = nearDynEarly
                    ? (2u + (static_cast<uint64_t>(actor->handle) & 3u))
                    : (isStationary ? 90u : 24u);
                if ((sceneFrame - fc.gpuFastFrame < maxFastAge)
                    && (unlitActorEarly || (lightPosEarly - fc.lightLoc).sizeSquared() < 48.0f * 48.0f)) {
                    bool lightsValid = true;
                    if (!unlitActorEarly && renderMode != RenderMode::Unlit) {
                        for (size_t li = 0; li < fc.lights.actors.size(); li++) {
                            UObject* l = fc.lights.actors[li];
                            bool expired = !l || l->destroyed || actor::LightType(l) == 0 || actor::LightBrightness(l) == 0;
                            if (expired) {
                                if (li < 4) {
                                    fc.gpuFastUniforms.lightPos[li * 4 + 3] = 0.0f;
                                    fc.gpuFastUniforms.lightColor[li * 4 + 0] = 0.0f;
                                    fc.gpuFastUniforms.lightColor[li * 4 + 1] = 0.0f;
                                    fc.gpuFastUniforms.lightColor[li * 4 + 2] = 0.0f;
                                    fc.gpuFastUniforms.lightColor[li * 4 + 3] = 0.0f;
                                }
                                fc.lights.actors[li] = nullptr;
                                continue;
                            }
                            if (!actor::bStatic(l) || actor::bDynamicLight(l)) {
                                auto lit = lightIndex.find(l);
                                if (lit != lightIndex.end()) {
                                    const PreparedLight& p = lightPrepared[lit->second];
                                    const Vector& c = lightColors[lit->second];
                                    if (li < 4 && p.radius > 0.0f) {
                                        fc.gpuFastUniforms.lightPos[li * 4 + 0] = p.location.x;
                                        fc.gpuFastUniforms.lightPos[li * 4 + 1] = p.location.y;
                                        fc.gpuFastUniforms.lightPos[li * 4 + 2] = p.location.z;
                                        fc.gpuFastUniforms.lightPos[li * 4 + 3] = 1.0f / p.radius;
                                        fc.gpuFastUniforms.lightColor[li * 4 + 0] = c.x;
                                        fc.gpuFastUniforms.lightColor[li * 4 + 1] = c.y;
                                        fc.gpuFastUniforms.lightColor[li * 4 + 2] = c.z;
                                        fc.gpuFastUniforms.lightColor[li * 4 + 3] = p.radius * p.radius;
                                        fc.gpuFastUniforms.lightSpot[li * 4 + 0] = p.spotDirection.x;
                                        fc.gpuFastUniforms.lightSpot[li * 4 + 1] = p.spotDirection.y;
                                        fc.gpuFastUniforms.lightSpot[li * 4 + 2] = p.spotDirection.z;
                                        fc.gpuFastUniforms.lightSpot[li * 4 + 3] = p.outer;
                                    }
                                } else {
                                    if (li < 4) {
                                        fc.gpuFastUniforms.lightPos[li * 4 + 3] = 0.0f;
                                        fc.gpuFastUniforms.lightColor[li * 4 + 0] = 0.0f;
                                        fc.gpuFastUniforms.lightColor[li * 4 + 1] = 0.0f;
                                        fc.gpuFastUniforms.lightColor[li * 4 + 2] = 0.0f;
                                        fc.gpuFastUniforms.lightColor[li * 4 + 3] = 0.0f;
                                    }
                                    fc.lights.actors[li] = nullptr;
                                }
                            }
                        }
                    }
                    if (lightsValid) {
                        float scaleGlow = actor::ScaleGlow(actor);
                        float clampedGlow = std::clamp(0.5f * scaleGlow + static_cast<float>(glowEarly) / 256.0f, 0.0f, 1.0f);
                        GpuMeshUniforms u = fc.gpuFastUniforms;
                        u.origin[0] = transform.origin.x; u.origin[1] = transform.origin.y; u.origin[2] = transform.origin.z;
                        u.xAxis[0] = transform.x.x; u.xAxis[1] = transform.x.y; u.xAxis[2] = transform.x.z;
                        u.yAxis[0] = transform.y.x; u.yAxis[1] = transform.y.y; u.yAxis[2] = transform.y.z;
                        u.zAxis[0] = transform.z.x; u.zAxis[1] = transform.z.y; u.zAxis[2] = transform.z.z;
                        u.eye[0] = view.location.x; u.eye[1] = view.location.y; u.eye[2] = view.location.z;
                        u.params[0] = 1.4f * scaleGlow;
                        u.params[1] = clampedGlow;
                        for (const GpuStaticFastGroup& fg : fc.gpuFastGroups) {
                            u.params[2] = fg.param2;
                            u.params[3] = fg.param3;
                            if (fg.translucent) {
                                queueTranslucentGpuMesh(fg.drawFlags, fg.texId, fg.vao, fg.count, u, nullptr);
                            } else {
                                uint32_t mode = (fg.drawFlags & PF_Masked) ? 3u : 0u;
                                uint64_t drawKey = (static_cast<uint64_t>(fg.texId) << 8) | mode;
                                pushGpuMeshDraw(fg.vao, fg.count, nullptr, fg.drawFlags, fg.texId, drawKey, u);
                            }
                        }
                        vitaProf.meshFastHits++;
                        return true;
                    }
                }
            }
        }
#endif

        struct GroupBuild {
            size_t texSlot = 0;
            uint32_t baseFlags = 0;
            std::vector<GpuMeshVertex> verts;
        };
        struct LocalGroupRef {
            size_t texSlot = 0;
            uint32_t baseFlags = 0;
            uint32_t vao = 0;
            int32_t count = 0;
            const GpuMeshVertex* dynVerts = nullptr;
        };
        static std::vector<LocalGroupRef> localGroups;
        localGroups.clear();

        if (canCacheStatic) {
            int32_t qFrame = static_cast<int32_t>(std::lround(animState.frame * 64.0f));
            GpuMeshKey key { mesh, animState.sequence.index(), qFrame };
            auto it = gpuMeshCache.find(key);
            if (it == gpuMeshCache.end() && gpuMeshCache.size() < 1024) {
                std::vector<Vector>& pose = scratchPose;
                std::vector<Vector>& normals = scratchNormals;
                mesh->animatedPose(animState, poseCaches[{ animSource, mesh }], pose, mesh->frameVerts);
                const std::vector<MeshTriangle>& tris = meshTriangles(mesh);
                normals.assign(pose.size(), Vector {});
                for (const MeshTriangle& tri : tris) {
                    if (static_cast<size_t>(tri.vertex[0]) >= pose.size() || static_cast<size_t>(tri.vertex[1]) >= pose.size() || static_cast<size_t>(tri.vertex[2]) >= pose.size()) {
                        continue;
                    }
                    const Vector& a = pose[static_cast<size_t>(tri.vertex[0])];
                    const Vector& b = pose[static_cast<size_t>(tri.vertex[1])];
                    const Vector& c = pose[static_cast<size_t>(tri.vertex[2])];
                    Vector n = (b - a).cross(c - a);
                    normals[static_cast<size_t>(tri.vertex[0])] += n;
                    normals[static_cast<size_t>(tri.vertex[1])] += n;
                    normals[static_cast<size_t>(tri.vertex[2])] += n;
                }
                std::vector<GroupBuild> builds;
                for (const MeshTriangle& tri : tris) {
                    if (tri.polyFlags & PF_Invisible) {
                        continue;
                    }
                    if (tri.textureIndex < 0) {
                        continue;
                    }
                    size_t tSlot = static_cast<size_t>(tri.textureIndex);
                    uint32_t bFlags = tri.polyFlags & (PF_Translucent | PF_Modulated | PF_Masked | PF_Unlit | PF_Environment);
                    GroupBuild* dst = nullptr;
                    for (GroupBuild& gb : builds) {
                        if (gb.texSlot == tSlot && gb.baseFlags == bFlags) {
                            dst = &gb;
                            break;
                        }
                    }
                    if (!dst) {
                        builds.push_back({ tSlot, bFlags, {} });
                        dst = &builds.back();
                    }
                    for (int i = 0; i < 3; i++) {
                        size_t vi = static_cast<size_t>(tri.vertex[i]);
                        if (vi >= pose.size()) {
                            break;
                        }
                        GpuMeshVertex v;
                        v.x = pose[vi].x;
                        v.y = pose[vi].y;
                        v.z = pose[vi].z;
                        v.nx = normals[vi].x;
                        v.ny = normals[vi].y;
                        v.nz = normals[vi].z;
                        v.u = tri.u[i] / 256.0f;
                        v.v = tri.v[i] / 256.0f;
                        dst->verts.push_back(v);
                    }
                }
                GpuMeshAsset asset;
                asset.groups.reserve(builds.size());
                for (const GroupBuild& gb : builds) {
                    if (gb.verts.empty()) {
                        continue;
                    }
                    GpuMeshGroup g;
                    g.texSlot = gb.texSlot;
                    g.baseFlags = gb.baseFlags;
#ifdef DX_VITA_GXM
                    g.vao = device->createStaticGpuMesh(gb.verts);
#else
                    g.vao = 0;
#endif
                    g.count = static_cast<int32_t>(gb.verts.size());
                    asset.groups.push_back(g);
                }
                it = gpuMeshCache.emplace(key, std::move(asset)).first;
            }
            if (it != gpuMeshCache.end()) {
                for (const GpuMeshGroup& g : it->second.groups) {
                    localGroups.push_back({ g.texSlot, g.baseFlags, g.vao, g.count, nullptr });
                }
                if (localGroups.empty()) {
                    return true;
                }
            }
        }
#ifdef DX_VITA_GXM
        else if (!dx::gxm::inOffscreenScene()
            || (actor != lightActor && mesh->frameVerts <= 256)
            || mesh->frameVerts <= 64
            || ((actor::bUnlit(actor) != 0 || actor::Style(actor) == STY_Translucent || actor::Style(actor) == STY_Modulated) && mesh->frameVerts <= 160)) {
            // Animated first-person weapon overlay or animated NPC weapon/small mesh: pose in local space and stream
            // to GPU vitaMeshVert so world transform, 4-light shading, and envmap run in SGX543 hardware.
            std::vector<Vector>& pose = scratchPose;
            std::vector<Vector>& normals = scratchNormals;
            mesh->animatedPose(animState, poseCaches[{ animSource, mesh }], pose, mesh->frameVerts);
            const std::vector<MeshTriangle>& tris = meshTriangles(mesh);
            bool needDynNormals = !unlitActorEarly;
            if (needDynNormals) {
                normals.assign(pose.size(), Vector {});
                for (const MeshTriangle& tri : tris) {
                    if (static_cast<size_t>(tri.vertex[0]) >= pose.size() || static_cast<size_t>(tri.vertex[1]) >= pose.size() || static_cast<size_t>(tri.vertex[2]) >= pose.size()) {
                        continue;
                    }
                    const Vector& a = pose[static_cast<size_t>(tri.vertex[0])];
                    const Vector& b = pose[static_cast<size_t>(tri.vertex[1])];
                    const Vector& c = pose[static_cast<size_t>(tri.vertex[2])];
                    Vector n = (b - a).cross(c - a);
                    normals[static_cast<size_t>(tri.vertex[0])] += n;
                    normals[static_cast<size_t>(tri.vertex[1])] += n;
                    normals[static_cast<size_t>(tri.vertex[2])] += n;
                }
            }
            static std::vector<GroupBuild> dynBuilds;
            for (GroupBuild& gb : dynBuilds) {
                gb.verts.clear();
            }
            size_t dynCount = 0;
            for (const MeshTriangle& tri : tris) {
                if ((tri.polyFlags & PF_Invisible) || tri.textureIndex < 0) {
                    continue;
                }
                size_t tSlot = static_cast<size_t>(tri.textureIndex);
                uint32_t bFlags = tri.polyFlags & (PF_Translucent | PF_Modulated | PF_Masked | PF_Unlit | PF_Environment);
                GroupBuild* dst = nullptr;
                for (size_t gi = 0; gi < dynCount; gi++) {
                    if (dynBuilds[gi].texSlot == tSlot && dynBuilds[gi].baseFlags == bFlags) {
                        dst = &dynBuilds[gi];
                        break;
                    }
                }
                if (!dst) {
                    if (dynCount == dynBuilds.size()) {
                        dynBuilds.emplace_back();
                    }
                    dst = &dynBuilds[dynCount++];
                    dst->texSlot = tSlot;
                    dst->baseFlags = bFlags;
                }
                for (int i = 0; i < 3; i++) {
                    size_t vi = static_cast<size_t>(tri.vertex[i]);
                    if (vi >= pose.size()) {
                        break;
                    }
                    GpuMeshVertex v;
                    v.x = pose[vi].x;
                    v.y = pose[vi].y;
                    v.z = pose[vi].z;
                    v.nx = needDynNormals ? normals[vi].x : 0.0f;
                    v.ny = needDynNormals ? normals[vi].y : 0.0f;
                    v.nz = needDynNormals ? normals[vi].z : 1.0f;
                    v.u = tri.u[i] / 256.0f;
                    v.v = tri.v[i] / 256.0f;
                    dst->verts.push_back(v);
                }
            }
            for (size_t gi = 0; gi < dynCount; gi++) {
                const GroupBuild& gb = dynBuilds[gi];
                if (gb.verts.empty()) {
                    continue;
                }
                size_t bytes = gb.verts.size() * sizeof(GpuMeshVertex);
                GpuMeshVertex* gpuMem = static_cast<GpuMeshVertex*>(dx::gxm::allocFrameVertices(bytes));
                if (!gpuMem) {
                    localGroups.clear();
                    break;
                }
                std::memcpy(gpuMem, gb.verts.data(), bytes);
                localGroups.push_back({ gb.texSlot, gb.baseFlags, 0, static_cast<int32_t>(gb.verts.size()), gpuMem });
            }
        }
#endif

        if (localGroups.empty()) {
            return false;
        }

        UObject* zone = zoneForActor(lightActor);
        Vector ambient = zoneAmbient(zone);
        uint8_t glow = actor::AmbientGlow(actor);
        float glowAmount = glow == 255 ? static_cast<float>(0.25 + 0.2 * std::sin(8.0 * currentTime)) : static_cast<float>(glow) / 255.0f;
        ambient += Vector { glowAmount, glowAmount, glowAmount };
#ifdef DX_VITA_GXM
        // Minimum ambient floor only for non-pawn props (keypads, cans, bottles) and held first-person
        // weapons so recessed items stay visible at 0.5 brightness, while Pawns keep 1:1 PC silhouettes.
        if (!actor->isA(namePawn) || actor != lightActor) {
            ambient.x = std::max(ambient.x, 0.07f);
            ambient.y = std::max(ambient.y, 0.07f);
            ambient.z = std::max(ambient.z, 0.07f);
        }
#endif
        float scaleGlow = actor::ScaleGlow(actor);
        uint32_t actorFlags = styleFlags(actor);
        bool unlitActor = actor::bUnlit(actor) != 0;
        float clampedGlow = std::clamp(0.5f * scaleGlow + static_cast<float>(glow) / 256.0f, 0.0f, 1.0f);
#ifdef DX_VITA_GXM
        // First-person overlays render directly onto the display RT after blitOffscreenToDisplay() already applied gamma,
        // so lift overlay lighting by the same gamma curve so weapons match environmental brightness.
        if (!dx::gxm::inOffscreenScene() && gammaExponent > 0.01f && gammaExponent < 0.999f) {
            float gammaBoost = std::pow(0.35f, gammaExponent) / 0.35f;
            scaleGlow *= gammaBoost;
            clampedGlow = std::clamp(std::pow(std::max(clampedGlow, 0.0001f), gammaExponent), 0.0f, 1.0f);
            ambient.x = std::pow(std::max(ambient.x, 0.0f), gammaExponent);
            ambient.y = std::pow(std::max(ambient.y, 0.0f), gammaExponent);
            ambient.z = std::pow(std::max(ambient.z, 0.0f), gammaExponent);
        }
#endif

        GpuMeshUniforms u {};
        u.origin[0] = transform.origin.x; u.origin[1] = transform.origin.y; u.origin[2] = transform.origin.z;
        u.xAxis[0] = transform.x.x; u.xAxis[1] = transform.x.y; u.xAxis[2] = transform.x.z;
        u.yAxis[0] = transform.y.x; u.yAxis[1] = transform.y.y; u.yAxis[2] = transform.y.z;
        u.zAxis[0] = transform.z.x; u.zAxis[1] = transform.z.y; u.zAxis[2] = transform.z.z;
        u.eye[0] = view.location.x; u.eye[1] = view.location.y; u.eye[2] = view.location.z;
        u.ambient[0] = ambient.x; u.ambient[1] = ambient.y; u.ambient[2] = ambient.z;
        u.params[0] = 1.4f * scaleGlow;
        u.params[1] = clampedGlow;
        int32_t lc = 0;
        if (!unlitActor && renderMode != RenderMode::Unlit) {
            // Resolve cached actor lights (always live for 1st-person player weapon; short refresh cadence near dynamic lights + O(1) live refresh)
            MeshDrawCache& cache = meshDrawCaches[{ actor, mesh, lightActor }];
            Vector lightPos = actor::Location(lightActor);
            UObject* playerActor = World::current ? World::current->player() : nullptr;
            bool isPlayer = !dx::gxm::inOffscreenScene() || (lightActor == playerActor) || (playerActor && actor::Owner(lightActor) == playerActor);
            bool nearDyn = nearDynamicLight(lightPos);
            bool isStationaryLight = (actor::bStatic(actor) != 0) || (actor::Physics(actor) == 0);
            uint64_t maxLightAge = nearDyn
                ? (6u + (static_cast<uint64_t>(actor->handle) & 3u))
                : (isStationaryLight ? 90u : 24u);
            float maxMoveSq = 48.0f * 48.0f;
            bool lightCacheOk = !isPlayer && cache.lightFrame != 0 && (sceneFrame - cache.lightFrame < maxLightAge) && (lightPos - cache.lightLoc).sizeSquared() < maxMoveSq;
            if (lightCacheOk) {
                for (size_t li = 0; li < cache.lights.actors.size(); li++) {
                    UObject* l = cache.lights.actors[li];
                    if (!l || l->destroyed || actor::LightType(l) == 0 || actor::LightBrightness(l) == 0) {
                        lightCacheOk = false;
                        break;
                    }
                    if (!actor::bStatic(l) || actor::bDynamicLight(l)) {
                        auto lit = lightIndex.find(l);
                        if (lit != lightIndex.end()) {
                            cache.lights.prepared[li] = lightPrepared[lit->second];
                            cache.lights.colors[li] = lightColors[lit->second];
                        } else {
                            lightCacheOk = false;
                            break;
                        }
                    }
                }
            }
            if (lightCacheOk) {
                actorLights = cache.lights.actors;
                actorLightPrepared = cache.lights.prepared;
                actorLightColors = cache.lights.colors;
            } else {
                selectActorLights(lightActor);
                storeLights(cache.lights);
                cache.lightFrame = sceneFrame;
                cache.lightLoc = lightPos;
            }
            for (size_t i = 0; i < actorLights.size() && lc < 4; i++) {
                if (actorLights[i] == lightActor) {
                    continue;
                }
                const PreparedLight& p = actorLightPrepared[i];
                if (p.radius <= 0.0f) {
                    continue;
                }
                u.lightPos[lc * 4 + 0] = p.location.x;
                u.lightPos[lc * 4 + 1] = p.location.y;
                u.lightPos[lc * 4 + 2] = p.location.z;
                u.lightPos[lc * 4 + 3] = 1.0f / p.radius;
                u.lightColor[lc * 4 + 0] = actorLightColors[i].x;
                u.lightColor[lc * 4 + 1] = actorLightColors[i].y;
                u.lightColor[lc * 4 + 2] = actorLightColors[i].z;
                u.lightColor[lc * 4 + 3] = p.radius * p.radius;
                u.lightSpot[lc * 4 + 0] = p.spotDirection.x;
                u.lightSpot[lc * 4 + 1] = p.spotDirection.y;
                u.lightSpot[lc * 4 + 2] = p.spotDirection.z;
                u.lightSpot[lc * 4 + 3] = p.outer;
                lc++;
            }
        }
        u.lightCount = lc;

        size_t skinCount = std::max<size_t>(mesh->textures.size(), 8);
        size_t environmentSlot = skinCount;
        std::vector<UTexture*>& skins = scratchSkins;
        std::vector<const GLTextureInfo*>& slotInfo = scratchSlotInfo;
        std::vector<uint32_t>& slotFlags = scratchSlotFlags;
        skins.assign(skinCount + 1, nullptr);
        slotInfo.assign(skinCount + 1, nullptr);
        slotFlags.assign(skinCount + 1, 0);
        uint32_t resolvedMask = 0;
        UTexture* matrix = matrixTexture(World::current ? World::current->player() : nullptr);
        auto resolveSlot = [&](size_t s) {
            if (s < 32 && (resolvedMask & (1u << s))) {
                return;
            }
            if (s < 32) {
                resolvedMask |= (1u << s);
            }
            UTexture* raw = nullptr;
            if (s == environmentSlot) {
                raw = meshEnvironmentMap(actor, mesh, (actor == lightActor) ? zone : zoneForActor(actor), levelData.levelInfo, matrix);
            } else {
                raw = (matrix && s < mesh->textures.size()) ? matrix : meshSkin(actor, mesh, s);
            }
            skins[s] = raw;
            if (raw) {
                UTexture* texture = device->animated(raw);
                if (texture) {
                    slotInfo[s] = device->texture(texture);
                    slotFlags[s] = textureFlags(texture) & (PF_Masked | PF_Unlit);
                }
            }
        };

        bool recordProxyCache = canCacheStatic && actor == lightActor && dx::gxm::inOffscreenScene();
        if (recordProxyCache) {
            proxyCache.frame = sceneFrame;
            proxyCache.actor = actor;
            proxyCache.mesh = mesh;
            proxyCache.skin = actor::Skin(actor);
            proxyCache.tex = actor::Texture(actor);
            proxyCache.style = actor::Style(actor);
            proxyCache.unlit = unlitActor;
            proxyCache.seqIdx = animState.sequence.index();
            proxyCache.qFrame = static_cast<int32_t>(std::lround(animState.frame * 64.0f));
            proxyCache.baseUniforms = u;
            proxyCache.groups.clear();
        }
#ifdef DX_VITA_GXM
        bool recordActorFast = fastCachePtr != nullptr && glow != 255;
        if (recordActorFast) {
            fastCachePtr->gpuFastFrame = sceneFrame;
            fastCachePtr->gpuFastSeqIdx = animState.sequence.index();
            fastCachePtr->gpuFastQFrame = fastQFrame;
            fastCachePtr->gpuFastSkin = actor::Skin(actor);
            fastCachePtr->gpuFastTex = actor::Texture(actor);
            fastCachePtr->gpuFastStyle = actor::Style(actor);
            fastCachePtr->gpuFastUnlit = unlitActor;
            fastCachePtr->gpuFastProcedural = false;
            fastCachePtr->gpuFastUniforms = u;
            fastCachePtr->gpuFastGroups.clear();
        }
#endif
        for (const LocalGroupRef& g : localGroups) {
            if (g.texSlot >= environmentSlot) {
                continue;
            }
            uint32_t flags = g.baseFlags | actorFlags;
            size_t slot = g.texSlot;
            if (flags & PF_Environment) {
                slot = environmentSlot;
                resolveSlot(slot);
            } else {
                resolveSlot(slot);
                if (!skins[slot]) {
                    slot = environmentSlot;
                    resolveSlot(slot);
                }
            }
            const GLTextureInfo* info = slotInfo[slot];
            if (!info) {
                continue;
            }
            flags |= slotFlags[slot];
            if ((flags & PF_Masked) && !info->masked && skins[slot]) {
                if (UTexture* animTex = device->animated(skins[slot])) {
                    if (const GLTextureInfo* mInfo = device->maskedTexture(animTex)) {
                        info = mInfo;
                    }
                }
            }
            bool translucent = isTranslucentFlags(flags);
            bool unlit = unlitActor || (flags & PF_Unlit) || renderMode == RenderMode::Unlit;
            bool modulated = (flags & PF_Modulated) != 0;
            u.params[2] = modulated ? 2.0f : (unlit ? 1.0f : 0.0f);
            u.params[3] = (flags & PF_Environment) ? 1.0f : 0.0f;
            uint32_t drawFlags = flags & (PF_Translucent | PF_Modulated | PF_Masked);
            if (recordProxyCache && !g.dynVerts) {
                proxyCache.groups.push_back({ g.vao, g.count, drawFlags, info->id, translucent, u.params[2], u.params[3] });
            }
#ifdef DX_VITA_GXM
            if (recordActorFast && !g.dynVerts) {
                if (info->procedural || (skins[slot] && texture::AnimNext(skins[slot]))) {
                    fastCachePtr->gpuFastProcedural = true;
                }
                fastCachePtr->gpuFastGroups.push_back({ g.vao, g.count, drawFlags, info->id, translucent, u.params[2], u.params[3] });
            }
#endif
            if (translucent) {
                queueTranslucentGpuMesh(drawFlags, info->id, g.vao, g.count, u, g.dynVerts);
            } else {
                uint32_t mode = (flags & PF_Masked) ? 3u : 0u;
                uint64_t drawKey = (static_cast<uint64_t>(info->id) << 8) | mode;
                pushGpuMeshDraw(g.vao, g.count, g.dynVerts, drawFlags, info->id, drawKey, u);
            }
        }
        vitaProf.meshFastHits++;
        return true;
    }
#endif

    void SceneRenderer::appendGroups(const std::vector<EmittedGroup>& groups, std::unordered_map<uint64_t, std::vector<GLVertex>>& opaque)
    {
        for (const EmittedGroup& group : groups) {
#ifdef __vita__
            if (group.staticVao && group.staticCount > 0) {
                staticMeshDraws.push_back({ group.staticVao, group.staticCount, group.flags, group.texture, group.key });
                continue;
            }
#endif
            if (group.vertices.empty()) {
                continue;
            }
            if (group.translucent) {
                queueTranslucent(group.flags, group.texture, { group.lightmap, group.lightMask, group.cull }, group.vertices);
                continue;
            }
            meshBatchFlags[group.key] = group.flags;
            meshBatchTextures[group.key] = group.texture;
            meshBatchExtras[group.key] = { group.lightmap, group.lightMask, group.cull };
            std::vector<GLVertex>& out = opaque[group.key];
            out.insert(out.end(), group.vertices.begin(), group.vertices.end());
        }
    }

    void SceneRenderer::drawMesh(UObject* actor, const View& view)
    {
        UObject* meshObject = actor::Mesh(actor);
        if (!meshObject) {
            return;
        }
        objects::ensureLoaded(meshObject);
        UMesh* mesh = cast<UMesh>(meshObject);
        if (!mesh || mesh->frameVerts <= 0) {
            return;
        }
        UObject* animSource = actor;
        UObject* owner = actor::Owner(actor);
        if (actor::bAnimByOwner(actor) && owner && owner->data) {
            animSource = owner;
        }
        Coords rotation = rotationAxes(actor::Rotation(actor));
        float drawScale = actor::DrawScale(actor);
        MeshTransform transform;
        transform.origin = actor::Location(actor) + actor::PrePivot(actor);
#ifdef DX_VITA_GXM
        if (vitaIterCaptured && !vitaPawnSnaps.empty()) {
            auto pit = vitaPawnSnaps.find(actor);
            if (pit != vitaPawnSnaps.end()) {
                rotation = rotationAxes(pit->second.rotation);
                drawScale = pit->second.drawScale;
                transform.origin = pit->second.location + pit->second.prePivot;
            }
        }
#endif
        transform.x = rotation.xAxis * drawScale;
        transform.y = rotation.yAxis * drawScale;
        transform.z = rotation.zAxis * drawScale;
        ULodMesh* lodMesh = cast<ULodMesh>(mesh);
        UObject* weapon = (lodMesh && !lodMesh->specialFaces.empty() && actor->isA(namePawn)) ? pawn::Weapon(actor) : nullptr;
        bool needWorld = weapon && weapon->data && !weapon->destroyed;
        Vector corners[3] {};
        bool hasCorners = false;
        drawMeshWith(actor, actor, mesh, animSource, transform, view, needWorld ? corners : nullptr, needWorld ? &hasCorners : nullptr);

        if (!needWorld || !hasCorners) {
            return;
        }
        UObject* weaponMeshObject = inventory::ThirdPersonMesh(weapon);
        if (!weaponMeshObject) {
            return;
        }
        objects::ensureLoaded(weaponMeshObject);
        UMesh* weaponMesh = cast<UMesh>(weaponMeshObject);
        if (!weaponMesh || weaponMesh->frameVerts <= 0) {
            return;
        }
        float scale = inventory::ThirdPersonScale(weapon);
        if (scale <= 0) {
            scale = 1;
        }
        Vector axisX = (corners[1] - corners[0]).normal();
        Vector axisY = axisX.cross(corners[2] - corners[0]).normal();
        Vector axisZ = axisX.cross(axisY).normal();
        MeshTransform attach;
        attach.origin = (corners[0] + corners[2]) * 0.5f;
        attach.x = axisX * scale;
        attach.y = axisY * scale;
        attach.z = axisZ * scale;
        drawMeshWith(weapon, actor, weaponMesh, weapon, attach, view, nullptr, nullptr);
    }

    void SceneRenderer::drawMeshWith(UObject* actor, UObject* lightActor, UMesh* mesh, UObject* animSource, const MeshTransform& transform, const View& view, Vector* specialCornersOut, bool* hasSpecialCornersOut)
    {
        MeshAnimState animState;
#ifdef DX_VITA_GXM
        bool usedPawnSnapAnim = false;
        if (vitaIterCaptured && !vitaPawnSnaps.empty()) {
            auto pit = vitaPawnSnaps.find(animSource);
            if (pit != vitaPawnSnaps.end()) {
                animState = pit->second.animState;
                usedPawnSnapAnim = true;
            }
        }
        if (!usedPawnSnapAnim)
#endif
        {
            animState.sequence = actor::AnimSequence(animSource);
            animState.frame = actor::AnimFrame(animSource);
            for (int slot = 0; slot < 4; slot++) {
                animState.blendSequences[slot] = actor::BlendAnimSequence(animSource, slot);
                animState.blendFrames[slot] = actor::BlendAnimFrame(animSource, slot);
            }
        }
        MeshDrawCache& cache = meshDrawCaches[{ actor, mesh, lightActor }];
#ifdef DX_VITA_GXM
        // If beginPreposeActorsVita/finishPreposeActorsVita already posed this exact actor in THIS sceneFrame,
        // trust that freshly preposed cache directly so Core 0's pipelined World::tick(N+1) advancing AnimFrame
        // or Location does not invalidate Frame N's preposed geometry (prevents 14ms miss storms & NPC flicker).
        const bool preposedThisFrame = cache.valid && cache.cachedFrame == sceneFrame && cache.gpuLocal && !cache.groups.empty();
#endif
#ifdef __vita__
#ifdef DX_VITA_GXM
        if (!preposedThisFrame)
#endif
        {
            uint64_t tg0 = (view.recursion == 0) ? sceKernelGetSystemTimeWide() : 0;
            if (!specialCornersOut && drawMeshGpuStatic(actor, lightActor, mesh, animSource, transform, view, animState, false, 0, mesh->frameVerts, &cache)) {
                if (tg0) {
                    vitaProf.drawGpuStaticMs += static_cast<double>(sceKernelGetSystemTimeWide() - tg0) * 0.001;
                }
                return;
            }
        }
#endif
        bool sameAnim = cache.valid && cache.sequence == animState.sequence && cache.frame == animState.frame;
        for (int slot = 0; slot < 4 && sameAnim; slot++) {
            sameAnim = cache.blendSequences[slot] == animState.blendSequences[slot] && cache.blendFrames[slot] == animState.blendFrames[slot];
        }
        bool sameGeometry = sameAnim && sameVector(cache.transform.origin, transform.origin) && sameVector(cache.transform.x, transform.x) && sameVector(cache.transform.y, transform.y) && sameVector(cache.transform.z, transform.z);
#ifdef DX_VITA_GXM
        if (preposedThisFrame) {
            sameGeometry = true;
        }
#endif

        ULodMesh* lodMesh = cast<ULodMesh>(mesh);
        bool doLod = lodMesh && lodMesh->lodStrength != 0.0f && !lodMesh->collapsePointThus.empty();
        bool doMorph = false;
        float targetSubset = -1;
        int32_t vertexSubset = 0;
        int32_t nonMorph = 0;
        if (doLod) {
            int32_t modelVerts = static_cast<int32_t>(lodMesh->modelVerts);
            doMorph = lodMesh->lodMorph > 0.0f;
            float fovBias = static_cast<float>(std::tan(static_cast<double>(view.fov) * 0.008726646259971648));
            float meshVertLod = static_cast<float>(lodMesh->modelVerts) * 0.003f + 0.25f;
            float resFactor = static_cast<float>(static_cast<double>(frameWidth) * 0.00109375 + 0.3);
#ifdef __vita__
            resFactor *= 0.65f;
#endif
            float z = (actor::Location(actor) - view.location).dot(view.axes.xAxis);
            float dist = std::max(z - lodMesh->lodZDisplace, 1.0f);
            float den = 0.25f * lodMesh->lodStrength * dist * meshVertLod * fovBias;
            float num = lodMesh->meshScaleMax * actor::DrawScale(actor) * actor::LODBias(actor) * resFactor * 430.0f;
            float target = num / den * static_cast<float>(modelVerts);
            targetSubset = std::max(static_cast<float>(lodMesh->lodMinVerts), target);
            vertexSubset = std::min(static_cast<int32_t>(std::nearbyint(targetSubset)), modelVerts);
            if (doMorph) {
                nonMorph = static_cast<int32_t>(std::nearbyint((1.0f - lodMesh->lodMorph) * targetSubset));
                if (nonMorph >= vertexSubset) {
                    doMorph = false;
                }
            }
            if (!doMorph && vertexSubset >= modelVerts) {
                targetSubset = -1;
            }
        }
#ifdef __vita__
        uint64_t tmw0 = (view.recursion == 0) ? sceKernelGetSystemTimeWide() : 0;
        bool mwWasMiss = false;
        struct ScopedMeshWithTimer {
            uint64_t t0;
            bool& isMiss;
            UObject* act;
            ~ScopedMeshWithTimer()
            {
                if (t0) {
                    double ms = static_cast<double>(sceKernelGetSystemTimeWide() - t0) * 0.001;
                    vitaProf.drawMeshWithMs += ms;
                    if (isMiss) {
                        vitaProf.drawMeshWithMissMs += ms;
                    } else {
                        vitaProf.drawMeshWithHitMs += ms;
                    }
                    if (ms > vitaProf.mwMaxSingleMs) {
                        vitaProf.mwMaxSingleMs = ms;
                        vitaProf.mwMaxClass = (act && act->cls) ? act->cls->name.c_str() : "?";
                    }
                }
            }
        } scopedMeshWithTimer { tmw0, mwWasMiss, actor };
#ifdef DX_VITA_GXM
        if (sameGeometry && !preposedThisFrame) {
#else
        if (sameGeometry) {
#endif
            if ((cache.lodTarget < 0.0f) != (targetSubset < 0.0f)
                || (targetSubset >= 0.0f && std::abs(cache.lodTarget - targetSubset) > std::max(12.0f, targetSubset * 0.2f))) {
                sameGeometry = false;
            }
            if (sameGeometry && !cache.gpuLocal && cache.worldNormals.size() != cache.world.size()) {
                bool isGameplay = levelData.model && levelData.model->nodes.size() > 200;
                bool wantFlat = isGameplay && !actor::bUnlit(actor) && (transform.origin - view.location).sizeSquared() > 500.0f * 500.0f;
                if (!wantFlat || cache.hasEnv) {
                    sameGeometry = false;
                }
            }
        }
#else
        if (cache.lodTarget != targetSubset) {
            sameGeometry = false;
        }
#endif
        const std::vector<MeshTriangle>* triangleSource = &meshTriangles(mesh);
        std::vector<MeshTriangle>& lodTriangles = scratchLodTriangles;
        std::vector<float>& lodAlphas = scratchLodAlphas;
        std::vector<Vector>& pose = scratchPose;
        std::vector<Vector>& normals = scratchNormals;
        std::vector<Vector>& world = scratchWorld;
        std::vector<Vector>& worldNormals = scratchWorldNormals;
        auto computeGeometry = [&](bool skipWorldTransform) {
            int32_t requested = lodMesh && doLod ? vertexSubset + static_cast<int32_t>(lodMesh->specialVerts) : mesh->frameVerts;
            int32_t returned = mesh->animatedPose(animState, poseCaches[{ animSource, mesh }], pose, requested);
            if (lodMesh && doLod) {
                vertexSubset = std::max(returned - static_cast<int32_t>(lodMesh->specialVerts), 0);
                if (doMorph && nonMorph >= vertexSubset) {
                    doMorph = false;
                }
                if (!doMorph && vertexSubset >= static_cast<int32_t>(lodMesh->modelVerts)) {
                    doLod = false;
                }
            }
            if (doLod) {
                lodAlphas.assign(lodMesh->modelVerts, 0.0f);
                if (doMorph) {
                    float inverse = 1.0f / (targetSubset * lodMesh->lodMorph);
                    for (int32_t i = vertexSubset - 1; i > nonMorph; i--) {
                        float alpha = std::min(1.0f, static_cast<float>(i - nonMorph) * inverse);
                        int32_t target = static_cast<size_t>(i) < lodMesh->collapsePointThus.size() ? lodMesh->collapsePointThus[static_cast<size_t>(i)] : 0;
                        size_t from = static_cast<size_t>(lodMesh->poseVertex(i));
                        size_t to = static_cast<size_t>(lodMesh->poseVertex(target));
                        if (target > 0 && from < pose.size() && to < pose.size()) {
                            pose[from] += (pose[to] - pose[from]) * alpha;
                        } else {
                            alpha = 0.0f;
                        }
                        lodAlphas[static_cast<size_t>(i)] = alpha;
                    }
                }
                lodMesh->lodTriangles(vertexSubset, doMorph, nonMorph, lodAlphas, lodTriangles);
                triangleSource = &lodTriangles;
            }
            normals.assign(pose.size(), Vector {});
            for (const MeshTriangle& triangle : *triangleSource) {
                if (static_cast<size_t>(triangle.vertex[0]) >= pose.size() || static_cast<size_t>(triangle.vertex[1]) >= pose.size() || static_cast<size_t>(triangle.vertex[2]) >= pose.size()) {
                    continue;
                }
                const Vector& a = pose[static_cast<size_t>(triangle.vertex[0])];
                const Vector& b = pose[static_cast<size_t>(triangle.vertex[1])];
                const Vector& c = pose[static_cast<size_t>(triangle.vertex[2])];
                Vector normal = (b - a).cross(c - a);
#ifndef __vita__
                normal = normal * (1.0f / std::sqrt(normal.sizeSquared() + 0.001f));
#endif
                for (int i = 0; i < 3; i++) {
                    normals[static_cast<size_t>(triangle.vertex[i])] += normal;
                }
            }
            if (skipWorldTransform) {
                return;
            }
#ifdef __vita__
            transformPoseNeon(transform.origin, transform.x, transform.y, transform.z, pose, normals, world, worldNormals);
#else
            world.resize(pose.size());
            worldNormals.resize(pose.size());
            for (size_t i = 0; i < pose.size(); i++) {
                world[i] = transform.origin + transform.x * pose[i].x + transform.y * pose[i].y + transform.z * pose[i].z;
                worldNormals[i] = (transform.x * normals[i].x + transform.y * normals[i].y + transform.z * normals[i].z).normal();
            }
#endif
        };
#ifdef DX_VITA_GXM
        const bool canGpuLocalMiss = (!view.fog || volumetrics.empty())
            && (renderMode == RenderMode::Textured || renderMode == RenderMode::Unlit || renderMode == RenderMode::LightingOnly);
#endif
        if (!sameGeometry) {
#ifdef DX_VITA_GXM
            bool lodOk = (cache.lodTarget < 0.0f) == (targetSubset < 0.0f)
                && (targetSubset < 0.0f || std::abs(cache.lodTarget - targetSubset) <= std::max(12.0f, targetSubset * 0.2f));
            if (sameAnim && lodOk && !cache.localPose.empty() && cache.localNormals.size() == cache.localPose.size()) {
                cache.transform = transform;
                if (!canGpuLocalMiss) {
                    cache.gpuLocal = false;
                    transformPoseNeon(transform.origin, transform.x, transform.y, transform.z, cache.localPose, cache.localNormals, world, worldNormals);
                    boundingSphere(world, cache.sphereCenter, cache.sphereRadius);
                    cache.world.swap(world);
                    cache.worldNormals.swap(worldNormals);
                }
            } else {
                cache.gpuLocal = false;
                computeGeometry(canGpuLocalMiss);
                if (!canGpuLocalMiss) {
                    boundingSphere(world, cache.sphereCenter, cache.sphereRadius);
                    cache.world.swap(world);
                    cache.worldNormals.swap(worldNormals);
                }
                cache.valid = true;
                cache.transform = transform;
                cache.sequence = animState.sequence;
                cache.frame = animState.frame;
                for (int slot = 0; slot < 4; slot++) {
                    cache.blendSequences[slot] = animState.blendSequences[slot];
                    cache.blendFrames[slot] = animState.blendFrames[slot];
                }
                cache.lodTarget = targetSubset;
                cache.localPose.swap(pose);
                cache.localNormals.swap(normals);
                cache.lodTriangles = triangleSource == &lodTriangles;
                if (cache.lodTriangles) {
                    cache.triangles.swap(lodTriangles);
                }
            }
#else
            computeGeometry(false);
            boundingSphere(world, cache.sphereCenter, cache.sphereRadius);
            cache.valid = true;
            cache.transform = transform;
            cache.sequence = animState.sequence;
            cache.frame = animState.frame;
            for (int slot = 0; slot < 4; slot++) {
                cache.blendSequences[slot] = animState.blendSequences[slot];
                cache.blendFrames[slot] = animState.blendFrames[slot];
            }
            cache.lodTarget = targetSubset;
            cache.world.swap(world);
            cache.worldNormals.swap(worldNormals);
            cache.lodTriangles = triangleSource == &lodTriangles;
            if (cache.lodTriangles) {
                cache.triangles.swap(lodTriangles);
            }
#endif
        }
        triangleSource = cache.lodTriangles ? &cache.triangles : &meshTriangles(mesh);
        const std::vector<Vector>& meshWorld = cache.world;
        const std::vector<Vector>& meshNormals = cache.worldNormals;
#ifdef __vita__
        bool envCacheOk = !cache.hasEnv || (view.location - cache.eye).sizeSquared() < 64.0f || (sceneFrame - cache.cachedFrame < 4);
        uint64_t maxCacheAge = cache.staticHits >= 2 ? 300 : 30;
        auto extractSpecialCorners = [&](const std::vector<Vector>& mw, const std::vector<Vector>& lp) {
            if (!specialCornersOut || !lodMesh || lodMesh->specialFaces.empty()) {
                return;
            }
            const MeshFace& face = lodMesh->specialFaces.front();
            for (int i = 0; i < 3; i++) {
                size_t idx = face.wedge[i];
                if (!lodMesh->remapAnimVerts.empty() && idx < lodMesh->remapAnimVerts.size()) {
                    idx = lodMesh->remapAnimVerts[idx];
                }
                if (idx < mw.size()) {
                    specialCornersOut[i] = mw[idx];
                } else if (idx < lp.size()) {
                    const Vector& p = lp[idx];
                    specialCornersOut[i] = transform.origin + transform.x * p.x + transform.y * p.y + transform.z * p.z;
                } else {
                    return;
                }
            }
            if (hasSpecialCornersOut) {
                *hasSpecialCornersOut = true;
            }
        };
        if (sameGeometry && (cache.cachedFrame == sceneFrame || (cache.cacheable && envCacheOk && (sceneFrame - cache.cachedFrame < (nearDynamicLight(actor::Location(actor)) ? 4u : maxCacheAge))))) {
            vitaProf.meshFastHits++;
            if (cache.cachedFrame != sceneFrame && cache.cacheable && (cache.gpuLocal || !cache.hasEnv)) {
                if (cache.staticHits < 2) {
                    cache.staticHits++;
                    if (cache.staticHits == 2) {
                        for (EmittedGroup& g : cache.groups) {
#ifdef DX_VITA_GXM
                            if (cache.gpuLocal) {
                                if (!g.lightmap && !g.gpuVertices.empty() && !g.staticVao) {
                                    g.staticVao = device->createStaticGpuMesh(g.gpuVertices);
                                    g.staticCount = static_cast<int32_t>(g.gpuVertices.size());
                                    g.gpuVertices.clear();
                                    g.gpuVertices.shrink_to_fit();
                                }
                            } else
#endif
                            if (!g.translucent && !g.lightmap && !g.vertices.empty() && !g.staticVao) {
                                g.staticVao = device->createStatic(g.vertices);
                                g.staticCount = static_cast<int32_t>(g.vertices.size());
                                g.vertices.clear();
                                g.vertices.shrink_to_fit();
                            }
                        }
                    }
                }
            }
            extractSpecialCorners(meshWorld, cache.localPose);
#ifdef DX_VITA_GXM
            if (cache.gpuLocal) {
                GpuMeshUniforms u = cache.gpuUniforms;
                const MeshTransform& drawTf = preposedThisFrame ? cache.transform : transform;
                u.origin[0] = drawTf.origin.x; u.origin[1] = drawTf.origin.y; u.origin[2] = drawTf.origin.z;
                u.xAxis[0] = drawTf.x.x; u.xAxis[1] = drawTf.x.y; u.xAxis[2] = drawTf.x.z;
                u.yAxis[0] = drawTf.y.x; u.yAxis[1] = drawTf.y.y; u.yAxis[2] = drawTf.y.z;
                u.zAxis[0] = drawTf.z.x; u.zAxis[1] = drawTf.z.y; u.zAxis[2] = drawTf.z.z;
                u.eye[0] = view.location.x; u.eye[1] = view.location.y; u.eye[2] = view.location.z;
                for (EmittedGroup& g : cache.groups) {
                    u.params[2] = g.gpuParam2;
                    u.params[3] = g.gpuParam3;
                    if (g.staticVao && g.staticCount > 0) {
                        if (g.translucent) {
                            queueTranslucentGpuMesh(g.flags, g.texture, g.staticVao, g.staticCount, u, nullptr);
                        } else {
                            pushGpuMeshDraw(g.staticVao, g.staticCount, nullptr, g.flags, g.texture, g.key, u);
                        }
                    } else if (g.dynVerts && g.dynFrame == sceneFrame && g.dynCount > 0) {
                        if (g.translucent) {
                            queueTranslucentGpuMesh(g.flags, g.texture, 0, g.dynCount, u, g.dynVerts);
                        } else {
                            pushGpuMeshDraw(0, g.dynCount, g.dynVerts, g.flags, g.texture, g.key, u);
                        }
                    } else if (!g.gpuVertices.empty()) {
                        size_t bytes = g.gpuVertices.size() * sizeof(GpuMeshVertex);
                        GpuMeshVertex* gpuMem = static_cast<GpuMeshVertex*>(dx::gxm::allocFrameVertices(bytes));
                        if (gpuMem) {
                            std::memcpy(gpuMem, g.gpuVertices.data(), bytes);
                            int32_t count = static_cast<int32_t>(g.gpuVertices.size());
                            if (g.translucent) {
                                queueTranslucentGpuMesh(g.flags, g.texture, 0, count, u, gpuMem);
                            } else {
                                pushGpuMeshDraw(0, count, gpuMem, g.flags, g.texture, g.key, u);
                            }
                        }
                    }
                }
                return;
            }
#endif
            appendGroups(cache.groups, meshBatches);
            return;
        }
        vitaProf.meshMisses++;
        mwWasMiss = true;
        {
            Vector lightPos = actor::Location(lightActor);
            UObject* playerActor = World::current ? World::current->player() : nullptr;
            bool isPlayer = !dx::gxm::inOffscreenScene() || (lightActor == playerActor) || (playerActor && actor::Owner(lightActor) == playerActor);
            bool nearDyn = nearDynamicLight(lightPos);
            bool isStationaryLight = (actor::bStatic(actor) != 0) || (actor::Physics(actor) == 0);
            uint64_t maxLightAge = nearDyn
                ? (6u + (static_cast<uint64_t>(actor->handle) & 3u))
                : (isStationaryLight ? 90u : 24u);
            bool lightCacheOk = !isPlayer && cache.lightFrame != 0 && (sceneFrame - cache.lightFrame < maxLightAge) && (lightPos - cache.lightLoc).sizeSquared() < 48.0f * 48.0f;
            if (lightCacheOk) {
                for (size_t li = 0; li < cache.lights.actors.size(); li++) {
                    UObject* l = cache.lights.actors[li];
                    if (!l || l->destroyed || actor::LightType(l) == 0 || actor::LightBrightness(l) == 0) {
                        lightCacheOk = false;
                        break;
                    }
                    if (!actor::bStatic(l) || actor::bDynamicLight(l)) {
                        auto lit = lightIndex.find(l);
                        if (lit != lightIndex.end()) {
                            cache.lights.prepared[li] = lightPrepared[lit->second];
                            cache.lights.colors[li] = lightColors[lit->second];
                        } else {
                            lightCacheOk = false;
                            break;
                        }
                    }
                }
            }
            if (lightCacheOk) {
                actorLights = cache.lights.actors;
                actorLightPrepared = cache.lights.prepared;
                actorLightColors = cache.lights.colors;
            } else {
                selectActorLights(lightActor);
                storeLights(cache.lights);
                cache.lightFrame = sceneFrame;
                cache.lightLoc = lightPos;
            }
        }
#else
        selectActorLights(lightActor);
#endif
        UObject* zone = zoneForActor(lightActor);
        Vector ambient = zoneAmbient(zone);
        uint8_t glow = actor::AmbientGlow(actor);
        float glowAmount = glow == 255 ? static_cast<float>(0.25 + 0.2 * std::sin(8.0 * currentTime)) : static_cast<float>(glow) / 255.0f;
        ambient += Vector { glowAmount, glowAmount, glowAmount };
#ifdef DX_VITA_GXM
        if (!actor->isA(namePawn) || actor != lightActor) {
            ambient.x = std::max(ambient.x, 0.07f);
            ambient.y = std::max(ambient.y, 0.07f);
            ambient.z = std::max(ambient.z, 0.07f);
        }
#endif
        float scaleGlow = actor::ScaleGlow(actor);
        uint32_t actorFlags = styleFlags(actor);
        bool unlitActor = actor::bUnlit(actor) != 0;
        float clampedGlow = std::clamp(0.5f * actor::ScaleGlow(actor) + static_cast<float>(glow) / 256.0f, 0.0f, 1.0f);

        std::vector<UTexture*>& skins = scratchSkins;
        skins.assign(std::max<size_t>(mesh->textures.size(), 8), nullptr);
        UTexture* matrix = matrixTexture(World::current ? World::current->player() : nullptr);
        for (size_t i = 0; i < skins.size(); i++) {
            skins[i] = matrix && i < mesh->textures.size() ? matrix : meshSkin(actor, mesh, i);
        }
        size_t environmentSlot = skins.size();
        skins.push_back(meshEnvironmentMap(actor, mesh, zoneForActor(actor), levelData.levelInfo, matrix));

        std::vector<const GLTextureInfo*>& slotInfo = scratchSlotInfo;
        std::vector<uint32_t>& slotFlags = scratchSlotFlags;
        slotInfo.assign(skins.size(), nullptr);
        slotFlags.assign(skins.size(), 0);
        for (size_t i = 0; i < skins.size(); i++) {
            UTexture* texture = device->animated(skins[i]);
            if (texture) {
                slotInfo[i] = device->texture(texture);
                slotFlags[i] = textureFlags(texture) & (PF_Masked | PF_Unlit);
            }
        }

#ifdef __vita__
        bool eyeOk = !cache.hasEnv || sameVector(cache.eye, view.location);
        bool fogOk = !(view.fog && !volumetrics.empty()) || (sceneFrame - cache.cachedFrame < 10);
        bool cacheHit = sameGeometry && cache.cacheable && eyeOk && fogOk && cache.slotInfo == slotInfo && cache.slotFlags == slotFlags && cache.actorFlags == actorFlags && cache.unlitActor == unlitActor && cache.scaleGlow == scaleGlow && cache.glowScale == clampedGlow && sameVector(cache.ambient, ambient) && sameLights(cache.lights);
#else
        bool cacheHit = sameGeometry && cache.cacheable && sameVector(cache.eye, view.location) && cache.slotInfo == slotInfo && cache.slotFlags == slotFlags && cache.actorFlags == actorFlags && cache.unlitActor == unlitActor && cache.scaleGlow == scaleGlow && cache.glowScale == clampedGlow && sameVector(cache.ambient, ambient) && sameLights(cache.lights);
#endif
        if (cacheHit) {
            extractSpecialCorners(meshWorld, cache.localPose);
#ifdef DX_VITA_GXM
            if (cache.gpuLocal) {
                GpuMeshUniforms u = cache.gpuUniforms;
                const MeshTransform& drawTf = preposedThisFrame ? cache.transform : transform;
                u.origin[0] = drawTf.origin.x; u.origin[1] = drawTf.origin.y; u.origin[2] = drawTf.origin.z;
                u.xAxis[0] = drawTf.x.x; u.xAxis[1] = drawTf.x.y; u.xAxis[2] = drawTf.x.z;
                u.yAxis[0] = drawTf.y.x; u.yAxis[1] = drawTf.y.y; u.yAxis[2] = drawTf.y.z;
                u.zAxis[0] = drawTf.z.x; u.zAxis[1] = drawTf.z.y; u.zAxis[2] = drawTf.z.z;
                u.eye[0] = view.location.x; u.eye[1] = view.location.y; u.eye[2] = view.location.z;
                for (EmittedGroup& g : cache.groups) {
                    u.params[2] = g.gpuParam2;
                    u.params[3] = g.gpuParam3;
                    if (g.staticVao && g.staticCount > 0) {
                        if (g.translucent) {
                            queueTranslucentGpuMesh(g.flags, g.texture, g.staticVao, g.staticCount, u, nullptr);
                        } else {
                            pushGpuMeshDraw(g.staticVao, g.staticCount, nullptr, g.flags, g.texture, g.key, u);
                        }
                    } else if (g.dynVerts && g.dynFrame == sceneFrame && g.dynCount > 0) {
                        if (g.translucent) {
                            queueTranslucentGpuMesh(g.flags, g.texture, 0, g.dynCount, u, g.dynVerts);
                        } else {
                            pushGpuMeshDraw(0, g.dynCount, g.dynVerts, g.flags, g.texture, g.key, u);
                        }
                    } else if (!g.gpuVertices.empty()) {
                        size_t bytes = g.gpuVertices.size() * sizeof(GpuMeshVertex);
                        GpuMeshVertex* gpuMem = static_cast<GpuMeshVertex*>(dx::gxm::allocFrameVertices(bytes));
                        if (gpuMem) {
                            std::memcpy(gpuMem, g.gpuVertices.data(), bytes);
                            int32_t count = static_cast<int32_t>(g.gpuVertices.size());
                            if (g.translucent) {
                                queueTranslucentGpuMesh(g.flags, g.texture, 0, count, u, gpuMem);
                            } else {
                                pushGpuMeshDraw(0, count, gpuMem, g.flags, g.texture, g.key, u);
                            }
                        }
                    }
                }
                return;
            }
#endif
            appendGroups(cache.groups, meshBatches);
            return;
        }
#ifdef DX_VITA_GXM
        if (canGpuLocalMiss && !cache.localPose.empty()) {
            bool cacheableGpu = glow != 255;
            for (const GLTextureInfo* info : slotInfo) {
                if (info && info->procedural) {
                    cacheableGpu = false;
                    break;
                }
            }
            GpuMeshUniforms u {};
            u.origin[0] = transform.origin.x; u.origin[1] = transform.origin.y; u.origin[2] = transform.origin.z;
            u.xAxis[0] = transform.x.x; u.xAxis[1] = transform.x.y; u.xAxis[2] = transform.x.z;
            u.yAxis[0] = transform.y.x; u.yAxis[1] = transform.y.y; u.yAxis[2] = transform.y.z;
            u.zAxis[0] = transform.z.x; u.zAxis[1] = transform.z.y; u.zAxis[2] = transform.z.z;
            u.eye[0] = view.location.x; u.eye[1] = view.location.y; u.eye[2] = view.location.z;
            float gpuScaleGlow = scaleGlow;
            float gpuClampedGlow = clampedGlow;
            Vector gpuAmbient = ambient;
            if (!dx::gxm::inOffscreenScene() && gammaExponent > 0.01f && gammaExponent < 0.999f) {
                float gammaBoost = std::pow(0.35f, gammaExponent) / 0.35f;
                gpuScaleGlow *= gammaBoost;
                gpuClampedGlow = std::clamp(std::pow(std::max(gpuClampedGlow, 0.0001f), gammaExponent), 0.0f, 1.0f);
                gpuAmbient.x = std::pow(std::max(gpuAmbient.x, 0.0f), gammaExponent);
                gpuAmbient.y = std::pow(std::max(gpuAmbient.y, 0.0f), gammaExponent);
                gpuAmbient.z = std::pow(std::max(gpuAmbient.z, 0.0f), gammaExponent);
            }
            u.ambient[0] = gpuAmbient.x; u.ambient[1] = gpuAmbient.y; u.ambient[2] = gpuAmbient.z;
            u.params[0] = 1.4f * gpuScaleGlow;
            u.params[1] = gpuClampedGlow;
            int32_t lc = 0;
            if (!unlitActor && renderMode != RenderMode::Unlit) {
                for (size_t i = 0; i < actorLights.size() && lc < 4; i++) {
                    if (actorLights[i] == lightActor) {
                        continue;
                    }
                    const PreparedLight& p = actorLightPrepared[i];
                    if (p.radius <= 0.0f) {
                        continue;
                    }
                    u.lightPos[lc * 4 + 0] = p.location.x;
                    u.lightPos[lc * 4 + 1] = p.location.y;
                    u.lightPos[lc * 4 + 2] = p.location.z;
                    u.lightPos[lc * 4 + 3] = 1.0f / p.radius;
                    u.lightColor[lc * 4 + 0] = actorLightColors[i].x;
                    u.lightColor[lc * 4 + 1] = actorLightColors[i].y;
                    u.lightColor[lc * 4 + 2] = actorLightColors[i].z;
                    u.lightColor[lc * 4 + 3] = p.radius * p.radius;
                    u.lightSpot[lc * 4 + 0] = p.spotDirection.x;
                    u.lightSpot[lc * 4 + 1] = p.spotDirection.y;
                    u.lightSpot[lc * 4 + 2] = p.spotDirection.z;
                    u.lightSpot[lc * 4 + 3] = p.outer;
                    lc++;
                }
            }
            u.lightCount = lc;

            releaseMeshCacheVbos(cache);
            cache.slotInfo = slotInfo;
            cache.slotFlags = slotFlags;
            cache.actorFlags = actorFlags;
            cache.unlitActor = unlitActor;
            cache.scaleGlow = scaleGlow;
            cache.glowScale = clampedGlow;
            cache.ambient = ambient;
            cache.eye = view.location;
            storeLights(cache.lights);

            for (EmittedGroup& g : cache.groups) {
                g.gpuVertices.clear();
            }
            size_t usedGroups = 0;
            std::vector<size_t>& slotGroupsGpu = scratchSlotGroups;
            slotGroupsGpu.assign(skins.size() * 4, 0);
            bool usedEnvGpu = false;
            const Vector* lpData = cache.localPose.data();
            const Vector* lnData = cache.localNormals.data();
            const size_t lpSize = cache.localPose.size();
            const size_t lnSize = cache.localNormals.size();
            const size_t reserveVerts = triangleSource->size() * 3;
            constexpr float inv256 = 1.0f / 256.0f;
            for (const MeshTriangle& triangle : *triangleSource) {
                uint32_t flags = triangle.polyFlags | actorFlags;
                if (flags & PF_Invisible) {
                    continue;
                }
                if (triangle.textureIndex < 0 || static_cast<size_t>(triangle.textureIndex) >= environmentSlot) {
                    continue;
                }
                size_t slot = static_cast<size_t>(triangle.textureIndex);
                if ((flags & PF_Environment) || !skins[slot]) {
                    slot = environmentSlot;
                }
                const GLTextureInfo* info = slotInfo[slot];
                if (!info) {
                    continue;
                }
                flags |= slotFlags[slot];
                if ((flags & PF_Masked) && !info->masked && skins[slot]) {
                    if (UTexture* animTex = device->animated(skins[slot])) {
                        if (const GLTextureInfo* mInfo = device->maskedTexture(animTex)) {
                            info = mInfo;
                        }
                    }
                }
                if (flags & PF_Environment) {
                    usedEnvGpu = true;
                }
                bool translucent = isTranslucentFlags(flags);
                bool unlit = unlitActor || (flags & PF_Unlit);
                bool modulated = (flags & PF_Modulated) != 0;
                uint32_t mode = (flags & PF_Translucent) ? 1u : (modulated ? 2u : ((flags & PF_Masked) ? 3u : 0u));
                size_t& groupNumber = slotGroupsGpu[slot * 4 + mode];
                if (!groupNumber) {
                    if (usedGroups >= cache.groups.size()) {
                        cache.groups.emplace_back();
                    }
                    EmittedGroup& group = cache.groups[usedGroups++];
                    group.key = (static_cast<uint64_t>(info->id) << 8) | mode;
                    group.flags = flags & (PF_Translucent | PF_Modulated | PF_Masked);
                    group.texture = info->id;
                    group.translucent = translucent;
                    group.lightmap = 0;
                    group.lightMask = 0;
                    group.cull = false;
                    group.gpuParam2 = modulated ? 2.0f : (unlit ? 1.0f : 0.0f);
                    group.gpuParam3 = (flags & PF_Environment) ? 1.0f : 0.0f;
                    if (group.gpuVertices.capacity() < reserveVerts) {
                        group.gpuVertices.reserve(reserveVerts);
                    }
                    groupNumber = usedGroups;
                }
                std::vector<GpuMeshVertex>& out = cache.groups[groupNumber - 1].gpuVertices;
                size_t i0 = static_cast<size_t>(triangle.vertex[0]);
                size_t i1 = static_cast<size_t>(triangle.vertex[1]);
                size_t i2 = static_cast<size_t>(triangle.vertex[2]);
                if (i0 >= lpSize || i1 >= lpSize || i2 >= lpSize) {
                    continue;
                }
                size_t base = out.size();
                out.resize(base + 3);
                GpuMeshVertex* dst = out.data() + base;
                const size_t idxs[3] = { i0, i1, i2 };
                for (int i = 0; i < 3; i++) {
                    size_t idx = idxs[i];
                    GpuMeshVertex& v = dst[i];
                    v.x = lpData[idx].x;
                    v.y = lpData[idx].y;
                    v.z = lpData[idx].z;
                    if (idx < lnSize) {
                        v.nx = lnData[idx].x;
                        v.ny = lnData[idx].y;
                        v.nz = lnData[idx].z;
                    } else {
                        v.nx = 0.0f; v.ny = 0.0f; v.nz = 1.0f;
                    }
                    v.u = static_cast<float>(triangle.u[i]) * inv256;
                    v.v = static_cast<float>(triangle.v[i]) * inv256;
                }
            }
            cache.groups.resize(usedGroups);
            cache.gpuLocal = true;
            cache.gpuUniforms = u;
            cache.cacheable = cacheableGpu;
            cache.hasEnv = usedEnvGpu;
            cache.cachedFrame = sceneFrame;
            extractSpecialCorners(meshWorld, cache.localPose);
            for (EmittedGroup& g : cache.groups) {
                g.dynVerts = nullptr;
                g.dynCount = 0;
                g.dynFrame = 0;
                if (!g.gpuVertices.empty()) {
                    size_t bytes = g.gpuVertices.size() * sizeof(GpuMeshVertex);
                    GpuMeshVertex* gpuMem = static_cast<GpuMeshVertex*>(dx::gxm::allocFrameVertices(bytes));
                    if (gpuMem) {
                        std::memcpy(gpuMem, g.gpuVertices.data(), bytes);
                        int32_t count = static_cast<int32_t>(g.gpuVertices.size());
                        g.dynVerts = gpuMem;
                        g.dynCount = count;
                        g.dynFrame = sceneFrame;
                        u.params[2] = g.gpuParam2;
                        u.params[3] = g.gpuParam3;
                        if (g.translucent) {
                            queueTranslucentGpuMesh(g.flags, g.texture, 0, count, u, gpuMem);
                        } else {
                            pushGpuMeshDraw(0, count, gpuMem, g.flags, g.texture, g.key, u);
                        }
                    }
                }
            }
            return;
        }
        if (cache.gpuLocal) {
            if (!cache.localPose.empty() && cache.localNormals.size() == cache.localPose.size()) {
                transformPoseNeon(transform.origin, transform.x, transform.y, transform.z, cache.localPose, cache.localNormals, world, worldNormals);
                boundingSphere(world, cache.sphereCenter, cache.sphereRadius);
                cache.world.swap(world);
                cache.worldNormals.swap(worldNormals);
            } else {
                computeGeometry(false);
                boundingSphere(world, cache.sphereCenter, cache.sphereRadius);
                cache.world.swap(world);
                cache.worldNormals.swap(worldNormals);
                cache.localPose = pose;
                cache.localNormals = normals;
            }
            cache.gpuLocal = false;
        }
#endif
        extractSpecialCorners(meshWorld, cache.localPose);

        bool cacheable = glow != 255;
        for (const GLTextureInfo* info : slotInfo) {
            if (info && info->procedural) {
                cacheable = false;
                break;
            }
        }
#ifndef __vita__
        for (const PreparedLight& prepared : actorLightPrepared) {
            if (timeDependentEffect(prepared.effect)) {
                cacheable = false;
            }
        }
#endif
        bool fogged = view.fog && !volumetrics.empty();
#ifndef __vita__
        if (fogged) {
            cacheable = false;
        }
#else
        bool usedEnv = false;
#endif
        cache.slotInfo = slotInfo;
        cache.slotFlags = slotFlags;
        cache.actorFlags = actorFlags;
        cache.unlitActor = unlitActor;
        cache.scaleGlow = scaleGlow;
        cache.glowScale = clampedGlow;
        cache.ambient = ambient;
        cache.eye = view.location;
        storeLights(cache.lights);
#ifdef __vita__
        releaseMeshCacheVbos(cache);
#endif
        cache.groups.clear();

        std::vector<size_t>& slotGroups = scratchSlotGroups;
        slotGroups.assign(skins.size() * 4, 0);
        std::vector<Vector>& lit = scratchLit;
        std::vector<uint8_t>& litDone = scratchLitDone;
#ifdef __vita__
        if (!unlitActor) {
            lightVerticesNeon(meshWorld, meshNormals, view.location, ambient, scaleGlow,
                lightActor, actorLights.data(), actorLightPrepared.data(), actorLightColors.data(), actorLights.size(), lit);
        }
#else
        lit.resize(meshWorld.size());
        litDone.assign(meshWorld.size(), 0);
#endif
        std::vector<Vector>& fogAt = scratchFogLit;
        if (fogged) {
            int32_t leaf = *reinterpret_cast<int32_t*>(actor::Region(lightActor) + sizeof(UObject*));
            if (leaf < 0) {
                leaf = pointLeaf(actor::Location(lightActor));
            }
            size_t count = leaf >= 0 && static_cast<size_t>(leaf) < levelData.leafVolumetrics.size() && levelData.leafStamp[static_cast<size_t>(leaf)] == visibleStamp ? static_cast<size_t>(levelData.leafVolumetrics[static_cast<size_t>(leaf)]) : volumetrics.size();
            fogAt.resize(meshWorld.size());
            for (size_t i = 0; i < meshWorld.size(); i++) {
                fogAt[i] = meshFog(meshWorld[i], view, count);
            }
        }
        for (const MeshTriangle& triangle : *triangleSource) {
            uint32_t flags = triangle.polyFlags | actorFlags;
            if (flags & PF_Invisible) {
                continue;
            }
            if (triangle.textureIndex < 0 || static_cast<size_t>(triangle.textureIndex) >= environmentSlot) {
                continue;
            }
            size_t slot = static_cast<size_t>(triangle.textureIndex);
            if ((flags & PF_Environment) || !skins[slot]) {
                slot = environmentSlot;
            }
            const GLTextureInfo* info = slotInfo[slot];
            if (!info) {
                continue;
            }
            flags |= slotFlags[slot];
            if ((flags & PF_Masked) && !info->masked && skins[slot]) {
                if (UTexture* animTex = device->animated(skins[slot])) {
                    if (const GLTextureInfo* mInfo = device->maskedTexture(animTex)) {
                        info = mInfo;
                    }
                }
            }
            if (flags & PF_Environment) {
#ifdef __vita__
                usedEnv = true;
#else
                cacheable = false;
#endif
            }
            bool translucent = isTranslucentFlags(flags);
            bool unlit = unlitActor || (flags & PF_Unlit);
            uint32_t mode = (flags & PF_Translucent) ? 1u : ((flags & PF_Modulated) ? 2u : ((flags & PF_Masked) ? 3u : 0u));
            size_t& groupNumber = slotGroups[slot * 4 + mode];
            if (!groupNumber) {
                EmittedGroup group;
                group.key = (static_cast<uint64_t>(info->id) << 8) | mode;
                group.flags = flags & (PF_Translucent | PF_Modulated | PF_Masked);
                group.texture = info->id;
                group.translucent = translucent;
                cache.groups.push_back(std::move(group));
                groupNumber = cache.groups.size();
            }
            std::vector<GLVertex>& out = cache.groups[groupNumber - 1].vertices;
            for (int i = 0; i < 3; i++) {
                size_t index = static_cast<size_t>(triangle.vertex[i]);
                if (index >= meshWorld.size()) {
                    break;
                }
#ifdef __vita__
                Vector color = unlit ? Vector { clampedGlow, clampedGlow, clampedGlow } : lit[index];
#else
                if (!litDone[index]) {
                    Vector nrm = index < meshNormals.size() ? meshNormals[index] : Vector { 0, 0, 1 };
                    lit[index] = actorLight(lightActor, meshWorld[index], nrm, ambient, scaleGlow, unlit, &view.location);
                    litDone[index] = 1;
                }
                Vector color = unlit ? Vector { clampedGlow, clampedGlow, clampedGlow } : lit[index];
#endif
                GLVertex vertex;
                vertex.x = meshWorld[index].x;
                vertex.y = meshWorld[index].y;
                vertex.z = meshWorld[index].z;
                vertex.u = triangle.u[i] / 256.0f;
                vertex.v = triangle.v[i] / 256.0f;
                if (flags & PF_Environment) {
                    Vector envNormal = index < meshNormals.size() ? meshNormals[index] : Vector { 0, 0, 1 };
                    environmentCoords(meshWorld[index] - view.location, envNormal, vertex.u, vertex.v);
                }
                if (flags & PF_Modulated) {
                    color = { 1, 1, 1 };
                }
#ifdef DX_VITA_GXM
                if (!dx::gxm::inOffscreenScene() && gammaExponent > 0.01f && gammaExponent < 0.999f && !(flags & PF_Modulated)) {
                    color.x = color.x > 0.0f ? std::pow(std::min(color.x, 1.0f), gammaExponent) : 0.0f;
                    color.y = color.y > 0.0f ? std::pow(std::min(color.y, 1.0f), gammaExponent) : 0.0f;
                    color.z = color.z > 0.0f ? std::pow(std::min(color.z, 1.0f), gammaExponent) : 0.0f;
                }
#endif
                vertex.r = std::min(color.x, 1.0f);
                vertex.g = std::min(color.y, 1.0f);
                vertex.b = std::min(color.z, 1.0f);
                vertex.a = 1;
                if (fogged) {
                    vertex.fogR = fogAt[index].x;
                    vertex.fogG = fogAt[index].y;
                    vertex.fogB = fogAt[index].z;
                }
                out.push_back(vertex);
            }
        }
        cache.cacheable = cacheable;
#ifdef __vita__
        cache.hasEnv = usedEnv;
        cache.cachedFrame = sceneFrame;
#endif
        appendGroups(cache.groups, meshBatches);
    }

    void SceneRenderer::drawSprite(UObject* actor, const View& view)
    {
        UTexture* texture = asTexture(actor::Texture(actor));
        if (!texture) {
            return;
        }
        texture = actor::DrawType(actor) == DT_SpriteAnimOnce ? spriteAnimOnceFrame(actor, texture) : device->animated(texture);
        if (!texture || actor::Style(actor) == STY_None) {
            return;
        }
        UTexture* matrix = matrixTexture(World::current ? World::current->player() : nullptr);
        UTexture* drawn = matrix ? device->animated(matrix) : texture;
        uint32_t flags = styleFlags(actor) | (textureFlags(drawn) & (PF_Masked | PF_Translucent | PF_Modulated));
        const GLTextureInfo* info = device->texture(drawn);
        if (!info) {
            return;
        }
        float drawScale = actor::DrawScale(actor);
        float halfWidth = static_cast<float>(texture->width()) * drawScale * 0.5f;
        float halfHeight = static_cast<float>(texture->height()) * drawScale * 0.5f;
        Vector center = actor::Location(actor) + actor::PrePivot(actor);
        Vector right = view.axes.yAxis;
        Vector up = view.axes.zAxis;
        float glow = std::min(actor::ScaleGlow(actor), 1.0f);
        Vector corners[4] = {
            center - right * halfWidth + up * halfHeight,
            center + right * halfWidth + up * halfHeight,
            center + right * halfWidth - up * halfHeight,
            center - right * halfWidth - up * halfHeight,
        };
        float us[4] = { 0, 1, 1, 0 };
        float vs[4] = { 0, 0, 1, 1 };
        static std::vector<GLVertex> vertices;
        vertices.clear();
        const int order[6] = { 0, 1, 2, 0, 2, 3 };
        for (int index : order) {
            GLVertex vertex;
            vertex.x = corners[index].x;
            vertex.y = corners[index].y;
            vertex.z = corners[index].z;
            vertex.u = us[index];
            vertex.v = vs[index];
            vertex.r = glow;
            vertex.g = glow;
            vertex.b = glow;
            vertices.push_back(vertex);
        }
        if (isTranslucentFlags(flags)) {
            queueTranslucent(flags & (PF_Translucent | PF_Modulated | PF_Masked), info->id, {}, vertices);
            return;
        }
        device->setOcclusionSource(OcclusionSource::None);
        applyBlend(flags, 0);
        device->setCulling(false);
        device->bindTexture(info->id);
        device->draw(vertices, Primitive::Triangles);
        device->setBlend(BlendMode::Opaque);
    }

    void SceneRenderer::drawMoverSurfaces(UObject* actor, UModel* brush)
    {
        if (!actor || !actor->data || !brush || !brush->polys) {
            return;
        }
        BrushDrawCache& cache = brushDrawCaches[actor];
        if (!cache.frameModel || cache.brush != brush) {
            cache.frameModel = std::make_shared<UModel>();
            UModel& frame = *cache.frameModel;
            frame.lightMaps = brush->lightMaps;
            frame.lightBits = brush->lightBits;
            frame.lights = brush->lights;
            for (const Poly& poly : brush->polys->polys) {
                BspSurf surf;
                surf.pBase = static_cast<int32_t>(frame.points.size());
                frame.points.push_back(poly.base);
                surf.vNormal = static_cast<int32_t>(frame.vectors.size());
                frame.vectors.push_back(poly.normal);
                surf.vTextureU = static_cast<int32_t>(frame.vectors.size());
                frame.vectors.push_back(poly.textureU);
                surf.vTextureV = static_cast<int32_t>(frame.vectors.size());
                frame.vectors.push_back(poly.textureV);
                surf.lightMap = poly.brushPoly >= 0 && static_cast<size_t>(poly.brushPoly) < brush->lightMaps.size() ? poly.brushPoly : -1;
                surf.texture = poly.texture;
                surf.polyFlags = poly.polyFlags;
                surf.panU = poly.panU;
                surf.panV = poly.panV;
                frame.surfs.push_back(surf);
            }
            cache.atlas.reset();
            cache.valid = false;
        }
        UModel* frame = cache.frameModel.get();
        LightmapTransform transform;
        transform.identity = false;
        transform.location = actor::Location(actor);
        transform.rotation = rotationAxes(actor::Rotation(actor));
        transform.scale = scaleOf(brush::MainScale(actor));
        transform.prePivot = actor::PrePivot(actor);
        Rotator actorRotation = actor::Rotation(actor);
        UTexture* matrix = matrixTexture(World::current ? World::current->player() : nullptr);
        bool moved = cache.textureOverride != matrix || !cache.valid || cache.brush != brush || !sameVector(cache.location, transform.location) || cache.rotation.pitch != actorRotation.pitch || cache.rotation.yaw != actorRotation.yaw || cache.rotation.roll != actorRotation.roll || !sameVector(cache.scale, transform.scale) || !sameVector(cache.prePivot, transform.prePivot);
        bool dynamicMover = actor->isA(nameMover) && mover::bDynamicLightMover(actor);
        const std::vector<Poly>& polys = brush->polys->polys;
        if (!cache.atlas) {
            cache.atlas = std::make_shared<LightmapAtlas>(*device, 256);
        }
        std::vector<Vector> surfAmbient;
        if (moved || !cache.atlas->built()) {
            surfAmbient.resize(polys.size());
            for (size_t i = 0; i < polys.size(); i++) {
                if (polys[i].vertices.empty()) {
                    continue;
                }
                Vector center;
                for (const Vector& point : polys[i].vertices) {
                    center += point;
                }
                center = transform.point(center / static_cast<float>(polys[i].vertices.size()));
                surfAmbient[i] = zoneAmbient(zoneActor(pointZone(center + transform.direction(polys[i].normal) * 2.0f)));
            }
        }
        if (!cache.atlas->built() || (dynamicMover && moved) || (dynamicMover != cache.wasDynamicMover)) {
            cache.wasDynamicMover = dynamicMover;
            if (dynamicMover) {
                std::vector<UObject*> moverLights;
                UModel* model = levelData.model;
                if (model && !model->leaves.empty()) {
                    int32_t leaves[8];
                    int leafCount = 0;
                    auto addLeaf = [&](int32_t lf) {
                        if (lf < 0 || static_cast<size_t>(lf) >= model->leaves.size()) {
                            return;
                        }
                        for (int k = 0; k < leafCount; k++) {
                            if (leaves[k] == lf) {
                                return;
                            }
                        }
                        if (leafCount < 8) {
                            leaves[leafCount++] = lf;
                        }
                    };
                    int32_t baseLeaf = *reinterpret_cast<int32_t*>(actor::Region(actor) + sizeof(UObject*));
                    if (baseLeaf < 0) {
                        baseLeaf = pointLeaf(transform.location);
                    }
                    addLeaf(baseLeaf);
                    // Also sample leaves on both sides of the mover's faces so doors/hatches
                    // spanning two rooms/zones receive lights on their inner side as well.
                    for (size_t i = 0; i < polys.size() && leafCount < 8; i++) {
                        if (polys[i].vertices.empty()) {
                            continue;
                        }
                        Vector center;
                        for (const Vector& point : polys[i].vertices) {
                            center += point;
                        }
                        center = transform.point(center / static_cast<float>(polys[i].vertices.size()));
                        addLeaf(pointLeaf(center + transform.direction(polys[i].normal) * 8.0f));
                    }
                    bool wantSpecial = actor::bSpecialLit(actor) != 0;
                    for (int k = 0; k < leafCount; k++) {
                        int32_t perm = model->leaves[static_cast<size_t>(leaves[k])].permeating;
                        if (perm < 0) {
                            continue;
                        }
                        for (size_t i = static_cast<size_t>(perm); i < model->lights.size() && model->lights[i]; i++) {
                            UObject* light = model->lights[i];
                            if (light->data && (actor::bSpecialLit(light) != 0) == wantSpecial
                                && std::find(moverLights.begin(), moverLights.end(), light) == moverLights.end()) {
                                moverLights.push_back(light);
                            }
                        }
                    }
                }
                cache.atlas->build(frame, surfAmbient, static_cast<float>(time), transform, &moverLights);
            } else {
                cache.atlas->build(frame, surfAmbient, static_cast<float>(time), transform, nullptr);
            }
            moved = true;
        }
        if (cache.litFrame != static_cast<uint64_t>(lightFrameCount)) {
            cache.litFrame = static_cast<uint64_t>(lightFrameCount);
            cache.atlas->animate(frame, static_cast<float>(time), static_cast<uint64_t>(lightFrameCount), [](size_t, uint64_t) {
                return true;
            });
        }
        if (moved) {
            cache.valid = true;
            cache.textureOverride = matrix;
            cache.brush = brush;
            cache.location = transform.location;
            cache.rotation = actorRotation;
            cache.scale = transform.scale;
            cache.prePivot = transform.prePivot;
            cache.groups.clear();
            std::unordered_map<uint64_t, size_t> groupIndex;
            std::vector<GLVertex> polygon;
            for (size_t polyNumber = 0; polyNumber < polys.size(); polyNumber++) {
                const Poly& poly = polys[polyNumber];
                const BspSurf& surf = frame->surfs[polyNumber];
                if (poly.vertices.size() < 3) {
                    continue;
                }
                UTexture* texture = matrix ? matrix : asTexture(poly.texture);
                uint32_t flags = poly.polyFlags | textureFlags(texture);
                if (flags & PF_Invisible) {
                    continue;
                }
                const GLTextureInfo* info = device->texture(device->animated(texture));
                float texWidth = texture && texture->width() ? static_cast<float>(texture->width()) : 64.0f;
                float texHeight = texture && texture->height() ? static_cast<float>(texture->height()) : 64.0f;
                float drawScale = texture && texture->data && texture::DrawScale(texture) > 0 ? texture::DrawScale(texture) : 1.0f;
                Vector normal = transform.direction(poly.normal);
                bool unlit = (flags & (PF_Unlit | PF_Modulated)) != 0;
                int32_t page = -1;
                polygon.clear();
                for (const Vector& point : poly.vertices) {
                    Vector world = transform.point(point);
                    GLVertex vertex;
                    vertex.x = world.x;
                    vertex.y = world.y;
                    vertex.z = world.z;
                    vertex.nx = normal.x;
                    vertex.ny = normal.y;
                    vertex.nz = normal.z;
                    vertex.u = ((point - poly.base).dot(poly.textureU) + static_cast<float>(poly.panU)) / (texWidth * drawScale);
                    vertex.v = ((point - poly.base).dot(poly.textureV) + static_cast<float>(poly.panV)) / (texHeight * drawScale);
                    if (!unlit) {
                        int32_t vertexPage = -1;
                        if (cache.atlas->texCoord(frame, surf, point, vertex.lu, vertex.lv, vertexPage)) {
                            page = vertexPage;
                        } else {
                            const Vector& surfaceAmbient = surfAmbient[polyNumber];
                            Vector level = Vector { std::floor(surfaceAmbient.x * 64.0f), std::floor(surfaceAmbient.y * 64.0f), std::floor(surfaceAmbient.z * 64.0f) } * (2.0f / 127.5f);
#ifdef __vita__
                            level.x = std::max(level.x, 0.094f);
                            level.y = std::max(level.y, 0.094f);
                            level.z = std::max(level.z, 0.094f);
#endif
                            vertex.r = std::min(level.x, 1.0f);
                            vertex.g = std::min(level.y, 1.0f);
                            vertex.b = std::min(level.z, 1.0f);
                        }
                    }
                    polygon.push_back(vertex);
                }
                uint32_t textureId = info ? info->id : device->whiteTexture();
                uint32_t lightmapId = page >= 0 ? cache.atlas->texture(page) : 0;
                bool translucent = isTranslucentFlags(flags);
                uint32_t mode = translucent ? ((flags & PF_Translucent) ? 1u : 2u) : ((flags & PF_Masked) ? 3u : 0u);
                uint64_t key = (1ull << 63) | (static_cast<uint64_t>(textureId) << 32) | (static_cast<uint64_t>(lightmapId) << 8) | mode | ((flags & PF_TwoSided) ? 4u : 0u) | ((flags & PF_SpecialLit) ? 8u : 0u);
                auto found = groupIndex.find(key);
                if (found == groupIndex.end()) {
                    EmittedGroup group;
                    group.key = key;
                    group.flags = flags & (PF_Translucent | PF_Modulated | PF_Masked | PF_SpecialLit);
                    group.texture = textureId;
                    group.source = texture;
                    group.translucent = translucent;
                    group.lightmap = lightmapId;
                    group.cull = !(flags & PF_TwoSided);
                    cache.groups.push_back(std::move(group));
                    found = groupIndex.emplace(key, cache.groups.size() - 1).first;
                }
                std::vector<GLVertex>& out = cache.groups[found->second].vertices;
                for (size_t i = 1; i + 1 < polygon.size(); i++) {
                    out.push_back(polygon[0]);
                    out.push_back(polygon[i]);
                    out.push_back(polygon[i + 1]);
                }
            }
            for (EmittedGroup& group : cache.groups) {
                group.low = { group.vertices[0].x, group.vertices[0].y, group.vertices[0].z };
                group.high = group.low;
                for (const GLVertex& vertex : group.vertices) {
                    group.low = { std::min(group.low.x, vertex.x), std::min(group.low.y, vertex.y), std::min(group.low.z, vertex.z) };
                    group.high = { std::max(group.high.x, vertex.x), std::max(group.high.y, vertex.y), std::max(group.high.z, vertex.z) };
                }
            }
        }
        for (EmittedGroup& group : cache.groups) {
            group.lightMask = group.lightmap ? litMask(group.low, group.high, (group.flags & PF_SpecialLit) != 0) : 0;
            const GLTextureInfo* frameInfo = group.source ? device->texture(device->animated(group.source)) : nullptr;
            if (frameInfo) {
                group.texture = frameInfo->id;
            }
        }
        appendGroups(cache.groups, brushBatches);
    }

    void SceneRenderer::drawBrush(UObject* actor, const View&)
    {
        UObject* brushObject = actor::Brush(actor);
        if (!brushObject) {
            return;
        }
        objects::ensureLoaded(brushObject);
        UModel* brush = cast<UModel>(brushObject);
        if (!brush) {
            return;
        }
        if (!brush->polys) {
            return;
        }
        objects::ensureLoaded(brush->polys);
        if (!brush->lightMaps.empty()) {
            drawMoverSurfaces(actor, brush);
            return;
        }
        objects::ensureLoaded(brush->polys);
        Rotator actorRotation = actor::Rotation(actor);
        Vector scale = scaleOf(brush::MainScale(actor));
        Vector location = actor::Location(actor);
        Vector prePivot = actor::PrePivot(actor);
        BrushDrawCache& cache = brushDrawCaches[actor];
        bool sameGeometry = cache.valid && cache.brush == brush && sameVector(cache.location, location) && cache.rotation.pitch == actorRotation.pitch && cache.rotation.yaw == actorRotation.yaw && cache.rotation.roll == actorRotation.roll && sameVector(cache.scale, scale) && sameVector(cache.prePivot, prePivot);
        Coords rotation = rotationAxes(actorRotation);
        std::vector<Vector>& world = scratchWorld;
        auto computePoints = [&]() {
            world.clear();
            for (const Poly& poly : brush->polys->polys) {
                for (const Vector& point : poly.vertices) {
                    world.push_back(location + untransformVector(rotation, (point - prePivot) * scale));
                }
            }
        };
        Vector sphereCenter = cache.sphereCenter;
        float sphereRadius = cache.sphereRadius;
        if (!sameGeometry) {
            computePoints();
            boundingSphere(world, sphereCenter, sphereRadius);
        }
        selectLights(sphereCenter, sphereRadius);
        UObject* zone = zoneForActor(actor);
        Vector ambient = zoneAmbient(zone);

        UTexture* matrix = matrixTexture(World::current ? World::current->player() : nullptr);
        std::vector<const GLTextureInfo*>& polyInfo = scratchSlotInfo;
        std::vector<uint32_t>& polyFlags = scratchSlotFlags;
        polyInfo.assign(brush->polys->polys.size(), nullptr);
        polyFlags.assign(brush->polys->polys.size(), 0);
        for (size_t i = 0; i < brush->polys->polys.size(); i++) {
            const Poly& poly = brush->polys->polys[i];
            if (poly.vertices.size() < 3) {
                continue;
            }
            UTexture* texture = device->animated(matrix ? matrix : asTexture(poly.texture));
            polyFlags[i] = poly.polyFlags | textureFlags(texture);
            if (polyFlags[i] & PF_Invisible) {
                continue;
            }
            polyInfo[i] = device->texture(texture);
        }

        bool cacheable = true;
        for (const PreparedLight& prepared : actorLightPrepared) {
            if (timeDependentEffect(prepared.effect)) {
                cacheable = false;
            }
        }
        if (cacheable && sameGeometry && cache.polyInfo == polyInfo && cache.polyFlags == polyFlags && sameVector(cache.ambient, ambient) && sameLights(cache.lights)) {
            appendGroups(cache.groups, brushBatches);
            return;
        }
        if (sameGeometry) {
            computePoints();
        }
        cache.valid = cacheable;
        cache.location = location;
        cache.rotation = actorRotation;
        cache.scale = scale;
        cache.prePivot = prePivot;
        cache.brush = brush;
        cache.sphereCenter = sphereCenter;
        cache.sphereRadius = sphereRadius;
        cache.polyInfo = polyInfo;
        cache.polyFlags = polyFlags;
        cache.ambient = ambient;
        storeLights(cache.lights);
        cache.groups.clear();
        std::unordered_map<uint64_t, size_t> groupIndex;

        size_t pointIndex = 0;
        std::vector<GLVertex> polygon;
        for (size_t polyNumber = 0; polyNumber < brush->polys->polys.size(); polyNumber++) {
            const Poly& poly = brush->polys->polys[polyNumber];
            size_t firstPoint = pointIndex;
            pointIndex += poly.vertices.size();
            if (poly.vertices.size() < 3) {
                continue;
            }
            uint32_t flags = polyFlags[polyNumber];
            if (flags & PF_Invisible) {
                continue;
            }
            const GLTextureInfo* info = polyInfo[polyNumber];
            float width = info ? static_cast<float>(info->width) : 64.0f;
            float height = info ? static_cast<float>(info->height) : 64.0f;
            UTexture* texture = device->animated(matrix ? matrix : asTexture(poly.texture));
            float drawScale = texture && texture->data ? std::max(texture::DrawScale(texture), 0.01f) : 1.0f;
            Vector normal = untransformVector(rotation, poly.normal * Vector { 1.0f / scale.x, 1.0f / scale.y, 1.0f / scale.z }).normal();
            bool translucent = isTranslucentFlags(flags);
            bool unlit = (flags & PF_Unlit) || translucent;
            polygon.clear();
            for (size_t i = 0; i < poly.vertices.size(); i++) {
                const Vector& point = poly.vertices[i];
                const Vector& worldPoint = world[firstPoint + i];
                GLVertex vertex;
                vertex.x = worldPoint.x;
                vertex.y = worldPoint.y;
                vertex.z = worldPoint.z;
                vertex.u = ((point - poly.base).dot(poly.textureU) + static_cast<float>(poly.panU)) / (width * drawScale);
                vertex.v = ((point - poly.base).dot(poly.textureV) + static_cast<float>(poly.panV)) / (height * drawScale);
                Vector color = actorLight(actor, worldPoint, normal, ambient, 1.0f, unlit, nullptr);
                vertex.r = color.x;
                vertex.g = color.y;
                vertex.b = color.z;
                polygon.push_back(vertex);
            }
            uint32_t textureId = info ? info->id : device->whiteTexture();
            uint32_t mode = translucent ? ((flags & PF_Translucent) ? 1u : 2u) : ((flags & PF_Masked) ? 3u : 0u);
            uint64_t key = (static_cast<uint64_t>(textureId) << 8) | mode;
            auto found = groupIndex.find(key);
            if (found == groupIndex.end()) {
                EmittedGroup group;
                group.key = key;
                group.flags = flags & (PF_Translucent | PF_Modulated | PF_Masked);
                group.texture = textureId;
                group.translucent = translucent;
                cache.groups.push_back(std::move(group));
                found = groupIndex.emplace(key, cache.groups.size() - 1).first;
            }
            std::vector<GLVertex>& out = cache.groups[found->second].vertices;
            for (size_t i = 1; i + 1 < polygon.size(); i++) {
                out.push_back(polygon[0]);
                out.push_back(polygon[i]);
                out.push_back(polygon[i + 1]);
            }
        }
        appendGroups(cache.groups, brushBatches);
    }

#ifdef __vita__
    namespace {
        struct VitaDecalBatch {
            uint32_t texId = 0;
            std::vector<GLVertex> verts;
        };
        bool vitaBatchingDecals = false;
        std::vector<VitaDecalBatch> vitaDecalBatches;
    }
#endif

    void SceneRenderer::drawDecal(UObject* actor, const View& view)
    {
        World* world = World::current;
        UModel* model = levelData.model;
        if (!world || !model || world->level != levelData.level) {
            return;
        }
#ifdef __vita__
        static const Name nameShadow("Shadow");
        if (actor->isA(nameShadow)) {
            UObject* owner = actor::Owner(actor);
            if (!owner || owner->destroyed || !owner->data || actor::bHidden(owner)) {
                return;
            }
            if (owner == world->player() && !pawn::bBehindView(owner)) {
                return;
            }
            Vector start = actor::Location(owner);
            if ((start - view.location).sizeSquared() > 1200.0f * 1200.0f) {
                return;
            }
            UTexture* texture = asTexture(actor::Texture(actor));
            if (!texture && levelData.levelInfo) {
                texture = asTexture(levelinfo::DefaultTexture(levelData.levelInfo));
            }
            if (UTexture* matrix = matrixTexture(world->player())) {
                texture = matrix;
            }
            texture = device->animated(texture);
            const GLTextureInfo* info = device->texture(texture);
            if (!info) {
                return;
            }
            DecalMeshCache& dcache = decalCaches[actor];
            dcache.lastFrame = sceneFrame;
            if (dcache.texId != info->id || (start - dcache.firstPt).sizeSquared() > 0.0625f) {
                dcache.texId = info->id;
                dcache.firstPt = start;
                dcache.verts.clear();
                CheckResult hit;
                if (world->bspLineCheck(hit, start, start - Vector { 0, 0, 256.0f }, {}) && hit.normal.z > 0.2f) {
                    float radius = std::max(actor::CollisionRadius(owner), 16.0f);
                    float heightAbove = std::max(0.0f, (start.z - actor::CollisionHeight(owner)) - hit.location.z);
                    float scale = std::clamp(1.0f - heightAbove / 200.0f, 0.25f, 1.0f);
                    float half = radius * 1.15f * scale;
                    Vector n = hit.normal.normal();
                    Vector uAxis = (std::abs(n.x) < 0.9f ? Vector { 1, 0, 0 } : Vector { 0, 1, 0 }).cross(n).normal();
                    Vector vAxis = n.cross(uAxis);
                    Vector c = hit.location + n * 0.75f;
                    Vector p0 = c - uAxis * half - vAxis * half;
                    Vector p1 = c + uAxis * half - vAxis * half;
                    Vector p2 = c + uAxis * half + vAxis * half;
                    Vector p3 = c - uAxis * half + vAxis * half;
                    auto pushV = [&](const Vector& pt, float u, float v) {
                        GLVertex gv;
                        gv.x = pt.x; gv.y = pt.y; gv.z = pt.z;
                        gv.u = u; gv.v = v;
                        gv.r = 1.0f; gv.g = 1.0f; gv.b = 1.0f;
                        dcache.verts.push_back(gv);
                    };
                    dcache.verts.reserve(6);
                    pushV(p0, 0.0f, 0.0f); pushV(p1, 1.0f, 0.0f); pushV(p2, 1.0f, 1.0f);
                    pushV(p0, 0.0f, 0.0f); pushV(p2, 1.0f, 1.0f); pushV(p3, 0.0f, 1.0f);
                }
            }
            if (dcache.verts.empty()) {
                return;
            }
            if (vitaBatchingDecals) {
                VitaDecalBatch* dst = nullptr;
                for (VitaDecalBatch& b : vitaDecalBatches) {
                    if (b.texId == info->id) {
                        dst = &b;
                        break;
                    }
                }
                if (!dst) {
                    vitaDecalBatches.push_back({ info->id, {} });
                    dst = &vitaDecalBatches.back();
                }
                dst->verts.insert(dst->verts.end(), dcache.verts.begin(), dcache.verts.end());
                return;
            }
            applyBlend(PF_Modulated, 0);
            device->setCulling(false);
            device->setDepthWrite(false);
            device->bindTexture(info->id);
            device->draw(dcache.verts, Primitive::Triangles);
            device->setDepthWrite(true);
            device->setBlend(BlendMode::Opaque);
            return;
        }
#endif
#ifdef __vita__
        if ((actor::Location(actor) - view.location).sizeSquared() > 1200.0f * 1200.0f) {
            return;
        }
        size_t pieceCount = 0;
        Vector firstPt {};
        Vector lastPt {};
        {
            std::lock_guard<std::mutex> lock(world->decals.mutex);
            auto found = world->decals.pieces.find(actor);
            if (found == world->decals.pieces.end() || found->second.empty()) {
                return;
            }
            pieceCount = found->second.size();
            firstPt = found->second.front().vertices[0];
            lastPt = found->second.back().vertices[2];
        }
#else
        std::vector<DecalPiece> piecesCopy;
        {
            std::lock_guard<std::mutex> lock(world->decals.mutex);
            auto found = world->decals.pieces.find(actor);
            if (found == world->decals.pieces.end() || found->second.empty()) {
                return;
            }
            piecesCopy = found->second;
        }
#endif
        UTexture* texture = asTexture(actor::Texture(actor));
        if (!texture && levelData.levelInfo) {
            texture = asTexture(levelinfo::DefaultTexture(levelData.levelInfo));
        }
        if (UTexture* matrix = matrixTexture(world->player())) {
            texture = matrix;
        }
        texture = device->animated(texture);
        const GLTextureInfo* info = device->texture(texture);
        if (!info) {
            return;
        }
        float drawScale = actor::DrawScale(actor);
#ifdef __vita__
        DecalMeshCache& dcache = decalCaches[actor];
        bool hit = (dcache.pieceCount == pieceCount
            && dcache.texId == info->id
            && dcache.drawScale == drawScale
            && sameVector(dcache.firstPt, firstPt)
            && sameVector(dcache.lastPt, lastPt));
        dcache.lastFrame = sceneFrame;
        if (!hit) {
            std::vector<DecalPiece> pieces;
            {
                std::lock_guard<std::mutex> lock(world->decals.mutex);
                auto found = world->decals.pieces.find(actor);
                if (found == world->decals.pieces.end() || found->second.empty()) {
                    return;
                }
                pieces = found->second;
            }
            dcache.pieceCount = pieces.size();
            dcache.texId = info->id;
            dcache.drawScale = drawScale;
            dcache.firstPt = pieces.front().vertices[0];
            dcache.lastPt = pieces.back().vertices[2];
            dcache.verts.clear();
            float textureScale = texture->data && texture::DrawScale(texture) > 0 ? texture::DrawScale(texture) : 1.0f;
            float uSize = static_cast<float>(info->width) * textureScale * drawScale;
            float vSize = static_cast<float>(info->height) * textureScale * drawScale;
            thread_local std::vector<Vector> polygon;
            for (const DecalPiece& piece : pieces) {
                if (piece.surf < 0 || static_cast<size_t>(piece.surf) >= model->surfs.size()) {
                    continue;
                }
                const BspSurf& surf = model->surfs[static_cast<size_t>(piece.surf)];
                Vector lift = model->vectors[static_cast<size_t>(surf.vNormal)].normal() * 0.75f;
                Vector uAxis = (piece.vertices[1] - piece.vertices[0]).normal();
                Vector vAxis = (piece.vertices[3] - piece.vertices[0]).normal();
                const std::vector<int32_t>& nodes = piece.nodes.empty() ? levelData.surfNodes[static_cast<size_t>(piece.surf)] : piece.nodes;
                for (int32_t node : nodes) {
                    const BspNode& bspNode = model->nodes[static_cast<size_t>(node)];
                    if (bspNode.numVertices < 3) {
                        continue;
                    }
                    polygon.assign(piece.vertices.begin(), piece.vertices.end());
                    clipDecalToNode(model, node, polygon);
                    if (polygon.size() < 3) {
                        continue;
                    }
                    for (size_t i = 1; i + 1 < polygon.size(); i++) {
                        for (size_t corner : { size_t { 0 }, i, i + 1 }) {
                            const Vector& point = polygon[corner];
                            GLVertex vertex;
                            vertex.x = point.x + lift.x;
                            vertex.y = point.y + lift.y;
                            vertex.z = point.z + lift.z;
                            vertex.u = (point - piece.vertices[0]).dot(uAxis) / uSize;
                            vertex.v = (point - piece.vertices[0]).dot(vAxis) / vSize;
                            vertex.r = 1.0f;
                            vertex.g = 1.0f;
                            vertex.b = 1.0f;
                            dcache.verts.push_back(vertex);
                        }
                    }
                }
            }
        }
        const std::vector<GLVertex>& vertices = dcache.verts;
#else
        float textureScale = texture->data && texture::DrawScale(texture) > 0 ? texture::DrawScale(texture) : 1.0f;
        float uSize = static_cast<float>(info->width) * textureScale * drawScale;
        float vSize = static_cast<float>(info->height) * textureScale * drawScale;
        std::vector<GLVertex> vertices;
        std::vector<Vector> polygon;
        for (const DecalPiece& piece : piecesCopy) {
            if (piece.surf < 0 || static_cast<size_t>(piece.surf) >= model->surfs.size()) {
                continue;
            }
            const BspSurf& surf = model->surfs[static_cast<size_t>(piece.surf)];
            Vector lift = model->vectors[static_cast<size_t>(surf.vNormal)].normal() * 0.75f;
            Vector uAxis = (piece.vertices[1] - piece.vertices[0]).normal();
            Vector vAxis = (piece.vertices[3] - piece.vertices[0]).normal();
            const std::vector<int32_t>& nodes = piece.nodes.empty() ? levelData.surfNodes[static_cast<size_t>(piece.surf)] : piece.nodes;
            for (int32_t node : nodes) {
                const BspNode& bspNode = model->nodes[static_cast<size_t>(node)];
                if (bspNode.numVertices < 3 || !(view.zoneMask & (1ull << (bspNode.zone[1] & 63)))) {
                    continue;
                }
                polygon.assign(piece.vertices.begin(), piece.vertices.end());
                clipDecalToNode(model, node, polygon);
                if (polygon.size() < 3) {
                    continue;
                }
                for (size_t i = 1; i + 1 < polygon.size(); i++) {
                    for (size_t corner : { size_t { 0 }, i, i + 1 }) {
                        const Vector& point = polygon[corner];
                        GLVertex vertex;
                        vertex.x = point.x + lift.x;
                        vertex.y = point.y + lift.y;
                        vertex.z = point.z + lift.z;
                        vertex.u = (point - piece.vertices[0]).dot(uAxis) / uSize;
                        vertex.v = (point - piece.vertices[0]).dot(vAxis) / vSize;
                        vertex.r = 1.0f;
                        vertex.g = 1.0f;
                        vertex.b = 1.0f;
                        vertices.push_back(vertex);
                    }
                }
            }
        }
#endif
        if (vertices.empty()) {
            return;
        }
        if (levelData.levelInfo) {
            decal::LastRenderedTime(actor) = levelinfo::TimeSeconds(levelData.levelInfo);
        }
#ifdef __vita__
        if (vitaBatchingDecals) {
            VitaDecalBatch* dst = nullptr;
            for (VitaDecalBatch& b : vitaDecalBatches) {
                if (b.texId == info->id) {
                    dst = &b;
                    break;
                }
            }
            if (!dst) {
                vitaDecalBatches.push_back({ info->id, {} });
                dst = &vitaDecalBatches.back();
            }
            dst->verts.insert(dst->verts.end(), vertices.begin(), vertices.end());
            return;
        }
#endif
        applyBlend(PF_Modulated, 0);
        device->setCulling(false);
        device->setDepthWrite(false);
        device->bindTexture(info->id);
        device->draw(vertices, Primitive::Triangles);
        device->setDepthWrite(true);
        device->setBlend(BlendMode::Opaque);
    }

    void SceneRenderer::drawActor(UObject* actor, const View& view)
    {
        if (actor->isA(nameDecal)) {
            drawDecal(actor, view);
            return;
        }
        switch (actor::DrawType(actor)) {
        case DT_Mesh:
            drawMesh(actor, view);
            break;
        case DT_Brush:
            if (actor->isA(nameMover)) {
#ifdef __vita__
                uint64_t tb0 = (view.recursion == 0) ? sceKernelGetSystemTimeWide() : 0;
                drawBrush(actor, view);
                if (tb0) {
                    vitaProf.drawBrushMs += static_cast<double>(sceKernelGetSystemTimeWide() - tb0) * 0.001;
                }
#else
                drawBrush(actor, view);
#endif
            }
            break;
        default:
            if (drawnAsSprite(actor::DrawType(actor))) {
#ifdef __vita__
                uint64_t ts0 = (view.recursion == 0) ? sceKernelGetSystemTimeWide() : 0;
                drawSprite(actor, view);
                if (ts0) {
                    vitaProf.drawSpriteMs += static_cast<double>(sceKernelGetSystemTimeWide() - ts0) * 0.001;
                }
#else
                drawSprite(actor, view);
#endif
            }
            break;
        }
    }

    void SceneRenderer::applyView(const View& view)
    {
        device->useShader();
        device->setViewProj(view.viewProj);
        device->setPan(0, 0);
        device->setTint(1, 1, 1, 1);
        device->setDepthTest(true);
        device->setDepthFunc(DepthFunc::LessEqual);
        device->setFrontFace(!view.mirrored);
    }

    bool SceneRenderer::actorBounds(UObject* actor, Vector& center, float& radius) const
    {
        UObject* meshObject = actor::Mesh(actor);
        if (!meshObject) {
            return false;
        }
        UMesh* mesh = cast<UMesh>(meshObject);
        auto found = meshDrawCaches.find({ actor, mesh, actor });
        if (found == meshDrawCaches.end() || !found->second.valid) {
            return false;
        }
        const MeshDrawCache& cache = found->second;
        if (cache.world.size() < 64) {
            return false;
        }
        float scale = std::abs(actor::DrawScale(actor));
        float cachedScale = cache.transform.x.size();
        if (cachedScale <= 0 || std::abs(scale - cachedScale) > cachedScale * 0.01f) {
            return false;
        }
        center = actor::Location(actor) + actor::PrePivot(actor);
        radius = cache.sphereRadius + (cache.sphereCenter - cache.transform.origin).size();
        return true;
    }

    void SceneRenderer::cullOccluded(std::vector<UObject*>& candidates, const View& view)
    {
#ifdef __vita__
        static_cast<void>(candidates);
        static_cast<void>(view);
        return;
#endif
        occlusionBoxes.clear();
        occlusionIssued.clear();
        occlusionUnconfirmed.clear();
        size_t kept = 0;
        for (UObject* actor : candidates) {
            bool keep = true;
            Vector center;
            float radius = 0;
            if (actor::DrawType(actor) == DT_Mesh && !actorBounds(actor, center, radius)) {
                occlusionUnconfirmed.insert(actor);
            } else if (actor::DrawType(actor) == DT_Mesh) {
                float extent = radius + 48.0f;
                Vector delta = view.location - center;
                float near = extent + 32.0f;
                bool inside = std::abs(delta.x) < near && std::abs(delta.y) < near && std::abs(delta.z) < near;
                if (!inside) {
                    OcclusionState& state = occlusion[actor];
                    if (state.pending) {
                        bool visible = false;
                        if (device->queryResult(state.query, visible)) {
                            state.pending = false;
                            state.known = true;
                            state.visible = visible;
                            state.resultFrame = state.issuedFrame;
                        }
                    }
                    keep = !state.known || state.visible || sceneFrame - state.resultFrame > 2;
                    if (keep && !(state.known && state.visible)) {
                        occlusionUnconfirmed.insert(actor);
                    }
                    if (!state.pending) {
                        if (!state.query) {
                            state.query = device->createQuery();
                        }
                        Vector low = center - Vector { extent, extent, extent };
                        Vector high = center + Vector { extent, extent, extent };
                        Vector corners[8];
                        for (int c = 0; c < 8; c++) {
                            corners[c] = { (c & 1) ? high.x : low.x, (c & 2) ? high.y : low.y, (c & 4) ? high.z : low.z };
                        }
                        static const int faces[36] = { 0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5, 0, 4, 5, 0, 5, 1, 2, 3, 7, 2, 7, 6, 0, 2, 6, 0, 6, 4, 1, 5, 7, 1, 7, 3 };
                        for (int index : faces) {
                            GLVertex vertex;
                            vertex.x = corners[index].x;
                            vertex.y = corners[index].y;
                            vertex.z = corners[index].z;
                            occlusionBoxes.push_back(vertex);
                        }
                        state.issuedFrame = sceneFrame;
                        state.pending = true;
                        occlusionIssued.push_back(&state);
                    }
                }
            }
            if (keep) {
                candidates[kept++] = actor;
            }
        }
        candidates.resize(kept);
        if (occlusionIssued.empty()) {
            return;
        }
        device->setBlend(BlendMode::Opaque);
        device->setFlags(0);
        device->setDepthWrite(false);
        device->setColorWrite(false);
        device->setCulling(false);
        device->upload(occlusionBoxes);
        for (size_t i = 0; i < occlusionIssued.size(); i++) {
            device->beginQuery(occlusionIssued[i]->query);
            device->drawRange(static_cast<int32_t>(i * 36), 36);
            device->endQuery();
        }
        device->setColorWrite(true);
        device->setDepthWrite(true);
    }

#ifdef __vita__
    void SceneRenderer::prewarmTextures(const std::vector<UObject*>& actors)
    {
        auto warmTex = [&](UObject* obj) {
            if (!obj || obj->destroyed) {
                return;
            }
            objects::ensureLoaded(obj);
            if (UTexture* tex = asTexture(obj)) {
                device->texture(tex);
            }
        };
        for (UObject* actor : actors) {
            if (!actor || actor->destroyed) {
                continue;
            }
            objects::ensureLoaded(actor);
            if (!actor->data || !actor->isA(nameActor)) {
                continue;
            }
            warmTex(actor::Texture(actor));
            warmTex(actor::Skin(actor));
            for (int i = 0; i < 8; i++) {
                warmTex(actor::MultiSkins(actor, i));
            }
            if (UObject* meshObj = actor::Mesh(actor)) {
                objects::ensureLoaded(meshObj);
                if (UMesh* mesh = cast<UMesh>(meshObj)) {
                    for (UObject* t : mesh->textures) {
                        warmTex(t);
                    }
                }
            }
        }
    }

    void SceneRenderer::prewarmWeaponOverlays(const std::vector<UObject*>& actors, UObject* localPlayer)
    {
        auto t0 = std::chrono::steady_clock::now();
        static const Name nameInventory("Inventory");
        static const Name nameWeapon("Weapon");
        std::unordered_set<UObject*> warmedMeshes;
        std::unordered_set<UObject*> warmedTextures;
        std::unordered_set<UObject*> warmedActors;
        size_t meshCount = 0;
        size_t texCount = 0;

        auto warmTex = [&](UObject* obj, bool masked) {
            if (!obj || obj->destroyed) {
                return;
            }
            objects::ensureLoaded(obj);
            if (UTexture* tex = asTexture(obj)) {
                if (warmedTextures.insert(tex).second) {
                    device->texture(tex);
                    texCount++;
                }
                if (masked) {
                    device->maskedTexture(tex);
                }
            }
        };

        auto warmMesh = [&](UObject* meshObj) {
            if (!meshObj || meshObj->destroyed || !warmedMeshes.insert(meshObj).second) {
                return;
            }
            objects::ensureLoaded(meshObj);
            if (UMesh* mesh = cast<UMesh>(meshObj)) {
                meshCount++;
                const auto& tris = meshTriangles(mesh);
                uint32_t maskedSlotMask = 0;
                for (const MeshTriangle& tri : tris) {
                    if ((tri.polyFlags & PF_Masked) && tri.textureIndex >= 0 && tri.textureIndex < 32) {
                        maskedSlotMask |= (1u << static_cast<uint32_t>(tri.textureIndex));
                    }
                }
                for (size_t i = 0; i < mesh->textures.size(); i++) {
                    bool masked = (i < 32) && ((maskedSlotMask & (1u << i)) != 0);
                    warmTex(mesh->textures[i], masked);
                }
            }
        };

        auto warmInventoryActor = [&](UObject* actor) {
            if (!actor || actor->destroyed || !warmedActors.insert(actor).second) {
                return;
            }
            objects::ensureLoaded(actor);
            if (!actor->data || !actor->isA(nameActor)) {
                return;
            }
            warmTex(actor::Texture(actor), false);
            warmTex(actor::Skin(actor), false);
            for (int i = 0; i < 8; i++) {
                warmTex(actor::MultiSkins(actor, i), false);
            }
            warmMesh(actor::Mesh(actor));
            if (actor->isA(nameInventory)) {
                warmMesh(inventory::PlayerViewMesh(actor));
                warmMesh(inventory::PickupViewMesh(actor));
                warmMesh(inventory::ThirdPersonMesh(actor));
                warmMesh(inventory::MuzzleFlashMesh(actor));
            }
        };

        if (localPlayer && !localPlayer->destroyed && localPlayer->data) {
            UObject* inv = actor::Inventory(localPlayer);
            int guard = 0;
            while (inv && !inv->destroyed && guard++ < 256) {
                warmInventoryActor(inv);
                inv = inv->data ? actor::Inventory(inv) : nullptr;
            }
        }
        for (UObject* actor : actors) {
            if (!actor || actor->destroyed || !actor->data) {
                continue;
            }
            if (actor->isA(nameWeapon) || (localPlayer && actor->isA(nameInventory) && actor::Owner(actor) == localPlayer)) {
                warmInventoryActor(actor);
            }
        }
        double elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        vitaRenderLog("[vita-prewarm] weapons=%u meshes=%u textures=%u time=%.1fms\n",
            static_cast<unsigned>(warmedActors.size()), static_cast<unsigned>(meshCount), static_cast<unsigned>(texCount), elapsedMs);
    }

    struct SceneRenderer::VitaPreposeState {
        static constexpr size_t MaxVitaSlots = 16;
        static constexpr size_t MaxVitaLights = 4;
        struct VitaPoseJob {
            UObject* actor;
            UMesh* mesh;
            ULodMesh* lodMesh;
            const std::vector<MeshTriangle>* baseTriangles;
            MeshAnimState animState;
            MeshTransform transform;
            bool needPose;
            bool doLod;
            bool doMorph;
            float targetSubset;
            int32_t vertexSubset;
            int32_t nonMorph;
            SceneRenderer::MeshDrawCache* cache;
            MeshPoseCaches* poseCache;
            // Lighting & emission inputs (fixed inline arrays: zero heap allocs)
            Vector viewLocation;
            Vector ambient;
            float scaleGlow;
            float clampedGlow;
            uint32_t actorFlags;
            bool unlitActor;
            bool cacheable;
            bool flatDistantLit;
            uint64_t sceneFrame;
            size_t environmentSlot;
            size_t slotCount;
            uint8_t hasSkin[MaxVitaSlots];
            const GLTextureInfo* slotInfo[MaxVitaSlots];
            const GLTextureInfo* maskedSlotInfo[MaxVitaSlots];
            uint32_t slotFlags[MaxVitaSlots];
            size_t lightCount;
            UObject* lightActors[MaxVitaLights];
            PreparedLight lightPrepared[MaxVitaLights];
            Vector lightColors[MaxVitaLights];
#ifdef DX_VITA_GXM
            bool useGpuLocal = false;
            bool needSpecialWorld = false;
            bool skipEmit = false;
            GpuMeshUniforms gpuUniforms {};
#endif
        };

        static void runVitaPoseJob(const VitaPoseJob& job,
            std::vector<MeshTriangle>& lodTriangles,
            std::vector<float>& lodAlphas,
            std::vector<Vector>& pose,
            std::vector<Vector>& normals,
            std::vector<Vector>& world,
            std::vector<Vector>& worldNormals,
            std::vector<size_t>& slotGroups,
            std::vector<Vector>& lit,
            std::vector<uint8_t>& litDone)
        {
            SceneRenderer::MeshDrawCache& cache = *job.cache;
#ifdef DX_VITA_GXM
            if (job.useGpuLocal) {
                if (job.needPose) {
                    bool doLod = job.doLod;
                    bool doMorph = job.doMorph;
                    int32_t vertexSubset = job.vertexSubset;
                    int32_t nonMorph = job.nonMorph;
                    int32_t requested = job.lodMesh && doLod ? vertexSubset + static_cast<int32_t>(job.lodMesh->specialVerts) : job.mesh->frameVerts;
                    int32_t returned = job.mesh->animatedPose(job.animState, *job.poseCache, pose, requested);
                    if (job.lodMesh && doLod) {
                        vertexSubset = std::max(returned - static_cast<int32_t>(job.lodMesh->specialVerts), 0);
                        if (doMorph && nonMorph >= vertexSubset) {
                            doMorph = false;
                        }
                        if (!doMorph && vertexSubset >= static_cast<int32_t>(job.lodMesh->modelVerts)) {
                            doLod = false;
                        }
                    }
                    const std::vector<MeshTriangle>* triangleSource = job.baseTriangles;
                    bool reusedLodTris = false;
                    if (doLod) {
                        bool canReuseLodTris = cache.lodTriangles && !cache.triangles.empty()
                            && cache.lodTarget >= 0.0f && std::abs(cache.lodTarget - job.targetSubset) <= 12.0f;
                        if (doMorph) {
                            lodAlphas.assign(job.lodMesh->modelVerts, 0.0f);
                            float inverse = 1.0f / (job.targetSubset * job.lodMesh->lodMorph);
                            for (int32_t i = vertexSubset - 1; i > nonMorph; i--) {
                                float alpha = std::min(1.0f, static_cast<float>(i - nonMorph) * inverse);
                                int32_t target = static_cast<size_t>(i) < job.lodMesh->collapsePointThus.size() ? job.lodMesh->collapsePointThus[static_cast<size_t>(i)] : 0;
                                size_t from = static_cast<size_t>(job.lodMesh->poseVertex(i));
                                size_t to = static_cast<size_t>(job.lodMesh->poseVertex(target));
                                if (target > 0 && from < pose.size() && to < pose.size()) {
                                    pose[from] += (pose[to] - pose[from]) * alpha;
                                } else {
                                    alpha = 0.0f;
                                }
                                lodAlphas[static_cast<size_t>(i)] = alpha;
                            }
                        } else if (!canReuseLodTris) {
                            lodAlphas.assign(job.lodMesh->modelVerts, 0.0f);
                        }
                        if (canReuseLodTris) {
                            triangleSource = &cache.triangles;
                            reusedLodTris = true;
                        } else {
                            job.lodMesh->lodTriangles(vertexSubset, doMorph, nonMorph, lodAlphas, lodTriangles);
                            triangleSource = &lodTriangles;
                        }
                    }
                    bool needNormals = !job.unlitActor || cache.hasEnv;
                    if (needNormals) {
                        const size_t pSize = pose.size();
                        normals.assign(pSize, Vector {});
                        const Vector* pData = pose.data();
                        Vector* nData = normals.data();
                        for (const MeshTriangle& triangle : *triangleSource) {
                            size_t i0 = static_cast<size_t>(triangle.vertex[0]);
                            size_t i1 = static_cast<size_t>(triangle.vertex[1]);
                            size_t i2 = static_cast<size_t>(triangle.vertex[2]);
                            if (i0 >= pSize || i1 >= pSize || i2 >= pSize) {
                                continue;
                            }
                            const Vector& a = pData[i0];
                            const Vector& b = pData[i1];
                            const Vector& c = pData[i2];
                            float bx = b.x - a.x, by = b.y - a.y, bz = b.z - a.z;
                            float cx = c.x - a.x, cy = c.y - a.y, cz = c.z - a.z;
                            float nx = by * cz - bz * cy;
                            float ny = bz * cx - bx * cz;
                            float nz = bx * cy - by * cx;
                            nData[i0].x += nx; nData[i0].y += ny; nData[i0].z += nz;
                            nData[i1].x += nx; nData[i1].y += ny; nData[i1].z += nz;
                            nData[i2].x += nx; nData[i2].y += ny; nData[i2].z += nz;
                        }
                    } else {
                        normals.clear();
                    }
                    if (job.needSpecialWorld && job.lodMesh && !job.lodMesh->specialFaces.empty()) {
                        if (cache.world.size() < pose.size()) {
                            cache.world.resize(pose.size());
                        }
                        const MeshFace& face = job.lodMesh->specialFaces.front();
                        for (int i = 0; i < 3; i++) {
                            size_t vi = face.wedge[i];
                            if (!job.lodMesh->remapAnimVerts.empty() && vi < job.lodMesh->remapAnimVerts.size()) {
                                vi = job.lodMesh->remapAnimVerts[vi];
                            }
                            if (vi < pose.size()) {
                                const Vector& p = pose[vi];
                                cache.world[vi] = job.transform.origin + job.transform.x * p.x + job.transform.y * p.y + job.transform.z * p.z;
                            }
                        }
                    }
                    cache.valid = true;
                    cache.transform = job.transform;
                    cache.sequence = job.animState.sequence;
                    cache.frame = job.animState.frame;
                    for (int slot = 0; slot < 4; slot++) {
                        cache.blendSequences[slot] = job.animState.blendSequences[slot];
                        cache.blendFrames[slot] = job.animState.blendFrames[slot];
                    }
                    if (!reusedLodTris) {
                        cache.lodTarget = job.targetSubset;
                        cache.lodTriangles = (triangleSource == &lodTriangles);
                        if (cache.lodTriangles) {
                            cache.triangles.swap(lodTriangles);
                        }
                    }
                    cache.localPose.swap(pose);
                    cache.localNormals.swap(normals);
                } else {
                    cache.transform = job.transform;
                    if (job.needSpecialWorld && job.lodMesh && !job.lodMesh->specialFaces.empty()) {
                        const std::vector<Vector>& lpCur = cache.localPose;
                        if (cache.world.size() < lpCur.size()) {
                            cache.world.resize(lpCur.size());
                        }
                        const MeshFace& face = job.lodMesh->specialFaces.front();
                        for (int i = 0; i < 3; i++) {
                            size_t vi = face.wedge[i];
                            if (!job.lodMesh->remapAnimVerts.empty() && vi < job.lodMesh->remapAnimVerts.size()) {
                                vi = job.lodMesh->remapAnimVerts[vi];
                            }
                            if (vi < lpCur.size()) {
                                const Vector& p = lpCur[vi];
                                cache.world[vi] = job.transform.origin + job.transform.x * p.x + job.transform.y * p.y + job.transform.z * p.z;
                            }
                        }
                    }
                }
                if (job.skipEmit) {
                    for (SceneRenderer::EmittedGroup& g : cache.groups) {
                        g.dynVerts = nullptr;
                        g.dynCount = 0;
                        g.dynFrame = 0;
                        if (!g.staticVao && !g.gpuVertices.empty()) {
                            size_t bytes = g.gpuVertices.size() * sizeof(GpuMeshVertex);
                            GpuMeshVertex* gpuMem = static_cast<GpuMeshVertex*>(dx::gxm::allocFrameVertices(bytes));
                            if (gpuMem) {
                                std::memcpy(gpuMem, g.gpuVertices.data(), bytes);
                                g.dynVerts = gpuMem;
                                g.dynCount = static_cast<int32_t>(g.gpuVertices.size());
                                g.dynFrame = job.sceneFrame;
                            }
                        }
                    }
                    cache.gpuLocal = true;
                    cache.gpuUniforms = job.gpuUniforms;
                    cache.sequence = job.animState.sequence;
                    cache.frame = job.animState.frame;
                    for (int slot = 0; slot < 4; slot++) {
                        cache.blendSequences[slot] = job.animState.blendSequences[slot];
                        cache.blendFrames[slot] = job.animState.blendFrames[slot];
                    }
                    cache.cacheable = job.cacheable;
                    cache.cachedFrame = job.sceneFrame;
                    return;
                }
                const std::vector<MeshTriangle>* triangleSource = cache.lodTriangles ? &cache.triangles : job.baseTriangles;
                const std::vector<Vector>& lp = cache.localPose;
                const std::vector<Vector>& ln = cache.localNormals;
                const Vector* lpData = lp.data();
                const Vector* lnData = ln.data();
                const size_t lpSize = lp.size();
                const size_t lnSize = ln.size();
                for (SceneRenderer::EmittedGroup& g : cache.groups) {
                    g.gpuVertices.clear();
                }
                size_t usedGroups = 0;
                slotGroups.assign(job.slotCount * 4, 0);
                bool usedEnv = false;
                const size_t reserveVerts = triangleSource->size() * 3;
                for (const MeshTriangle& triangle : *triangleSource) {
                    uint32_t flags = triangle.polyFlags | job.actorFlags;
                    if (flags & PF_Invisible) {
                        continue;
                    }
                    if (triangle.textureIndex < 0 || static_cast<size_t>(triangle.textureIndex) >= job.environmentSlot) {
                        continue;
                    }
                    size_t slot = static_cast<size_t>(triangle.textureIndex);
                    if ((flags & PF_Environment) || !job.hasSkin[slot]) {
                        slot = job.environmentSlot;
                    }
                    const GLTextureInfo* info = job.slotInfo[slot];
                    if (!info) {
                        continue;
                    }
                    flags |= job.slotFlags[slot];
                    if ((flags & PF_Masked) && !info->masked && job.maskedSlotInfo[slot]) {
                        info = job.maskedSlotInfo[slot];
                    }
                    if (flags & PF_Environment) {
                        usedEnv = true;
                    }
                    bool translucent = isTranslucentFlags(flags);
                    bool unlit = job.unlitActor || (flags & PF_Unlit);
                    bool modulated = (flags & PF_Modulated) != 0;
                    uint32_t mode = (flags & PF_Translucent) ? 1u : (modulated ? 2u : ((flags & PF_Masked) ? 3u : 0u));
                    size_t& groupNumber = slotGroups[slot * 4 + mode];
                    if (!groupNumber) {
                        if (usedGroups >= cache.groups.size()) {
                            cache.groups.emplace_back();
                        }
                        SceneRenderer::EmittedGroup& group = cache.groups[usedGroups++];
                        group.key = (static_cast<uint64_t>(info->id) << 8) | mode;
                        group.flags = flags & (PF_Translucent | PF_Modulated | PF_Masked);
                        group.texture = info->id;
                        group.translucent = translucent;
                        group.lightmap = 0;
                        group.lightMask = 0;
                        group.cull = false;
                        group.gpuParam2 = modulated ? 2.0f : (unlit ? 1.0f : 0.0f);
                        group.gpuParam3 = (flags & PF_Environment) ? 1.0f : 0.0f;
                        if (group.gpuVertices.capacity() < reserveVerts) {
                            group.gpuVertices.reserve(reserveVerts);
                        }
                        groupNumber = usedGroups;
                    }
                    std::vector<GpuMeshVertex>& out = cache.groups[groupNumber - 1].gpuVertices;
                    size_t i0 = static_cast<size_t>(triangle.vertex[0]);
                    size_t i1 = static_cast<size_t>(triangle.vertex[1]);
                    size_t i2 = static_cast<size_t>(triangle.vertex[2]);
                    if (i0 >= lpSize || i1 >= lpSize || i2 >= lpSize) {
                        continue;
                    }
                    const size_t idxs[3] = { i0, i1, i2 };
                    constexpr float inv256 = 1.0f / 256.0f;
                    for (int i = 0; i < 3; i++) {
                        size_t idx = idxs[i];
                        const Vector& p = lpData[idx];
                        float nx = 0.0f, ny = 0.0f, nz = 1.0f;
                        if (idx < lnSize) {
                            nx = lnData[idx].x;
                            ny = lnData[idx].y;
                            nz = lnData[idx].z;
                        }
                        out.push_back(GpuMeshVertex {
                            p.x, p.y, p.z,
                            nx, ny, nz,
                            static_cast<float>(triangle.u[i]) * inv256,
                            static_cast<float>(triangle.v[i]) * inv256
                        });
                    }
                }
                for (size_t gi = 0; gi < usedGroups; gi++) {
                    SceneRenderer::EmittedGroup& g = cache.groups[gi];
                    g.dynVerts = nullptr;
                    g.dynCount = 0;
                    g.dynFrame = 0;
                    if (!g.gpuVertices.empty()) {
                        size_t bytes = g.gpuVertices.size() * sizeof(GpuMeshVertex);
                        GpuMeshVertex* gpuMem = static_cast<GpuMeshVertex*>(dx::gxm::allocFrameVertices(bytes));
                        if (gpuMem) {
                            std::memcpy(gpuMem, g.gpuVertices.data(), bytes);
                            g.dynVerts = gpuMem;
                            g.dynCount = static_cast<int32_t>(g.gpuVertices.size());
                            g.dynFrame = job.sceneFrame;
                        }
                    }
                }
                for (size_t gi = usedGroups; gi < cache.groups.size(); gi++) {
                    cache.groups[gi].dynVerts = nullptr;
                    cache.groups[gi].dynCount = 0;
                    cache.groups[gi].dynFrame = 0;
                }
                cache.gpuLocal = true;
                cache.gpuUniforms = job.gpuUniforms;
                cache.cacheable = job.cacheable;
                cache.hasEnv = usedEnv;
                cache.cachedFrame = job.sceneFrame;
                return;
            }
            cache.gpuLocal = false;
#endif
            if (job.needPose) {
                bool doLod = job.doLod;
                bool doMorph = job.doMorph;
                int32_t vertexSubset = job.vertexSubset;
                int32_t nonMorph = job.nonMorph;
                int32_t requested = job.lodMesh && doLod ? vertexSubset + static_cast<int32_t>(job.lodMesh->specialVerts) : job.mesh->frameVerts;
                int32_t returned = job.mesh->animatedPose(job.animState, *job.poseCache, pose, requested);
                if (job.lodMesh && doLod) {
                    vertexSubset = std::max(returned - static_cast<int32_t>(job.lodMesh->specialVerts), 0);
                    if (doMorph && nonMorph >= vertexSubset) {
                        doMorph = false;
                    }
                    if (!doMorph && vertexSubset >= static_cast<int32_t>(job.lodMesh->modelVerts)) {
                        doLod = false;
                    }
                }
                const std::vector<MeshTriangle>* triangleSource = job.baseTriangles;
                if (doLod) {
                    lodAlphas.assign(job.lodMesh->modelVerts, 0.0f);
                    if (doMorph) {
                        float inverse = 1.0f / (job.targetSubset * job.lodMesh->lodMorph);
                        for (int32_t i = vertexSubset - 1; i > nonMorph; i--) {
                            float alpha = std::min(1.0f, static_cast<float>(i - nonMorph) * inverse);
                            int32_t target = static_cast<size_t>(i) < job.lodMesh->collapsePointThus.size() ? job.lodMesh->collapsePointThus[static_cast<size_t>(i)] : 0;
                            size_t from = static_cast<size_t>(job.lodMesh->poseVertex(i));
                            size_t to = static_cast<size_t>(job.lodMesh->poseVertex(target));
                            if (target > 0 && from < pose.size() && to < pose.size()) {
                                pose[from] += (pose[to] - pose[from]) * alpha;
                            } else {
                                alpha = 0.0f;
                            }
                            lodAlphas[static_cast<size_t>(i)] = alpha;
                        }
                    }
                    job.lodMesh->lodTriangles(vertexSubset, doMorph, nonMorph, lodAlphas, lodTriangles);
                    triangleSource = &lodTriangles;
                }
                bool needNormals = (!job.flatDistantLit && !job.unlitActor) || cache.hasEnv;
                world.resize(pose.size());
                if (needNormals) {
                    normals.assign(pose.size(), Vector {});
                    for (const MeshTriangle& triangle : *triangleSource) {
                        if (static_cast<size_t>(triangle.vertex[0]) >= pose.size() || static_cast<size_t>(triangle.vertex[1]) >= pose.size() || static_cast<size_t>(triangle.vertex[2]) >= pose.size()) {
                            continue;
                        }
                        const Vector& a = pose[static_cast<size_t>(triangle.vertex[0])];
                        const Vector& b = pose[static_cast<size_t>(triangle.vertex[1])];
                        const Vector& c = pose[static_cast<size_t>(triangle.vertex[2])];
                        Vector normal = (b - a).cross(c - a);
                        for (int i = 0; i < 3; i++) {
                            normals[static_cast<size_t>(triangle.vertex[i])] += normal;
                        }
                    }
                    transformPoseNeon(job.transform.origin, job.transform.x, job.transform.y, job.transform.z, pose, normals, world, worldNormals);
                } else {
                    worldNormals.clear();
                    for (size_t i = 0; i < pose.size(); i++) {
                        world[i] = job.transform.origin + job.transform.x * pose[i].x + job.transform.y * pose[i].y + job.transform.z * pose[i].z;
                    }
                }
                boundingSphere(world, cache.sphereCenter, cache.sphereRadius);
                cache.valid = true;
                cache.transform = job.transform;
                cache.sequence = job.animState.sequence;
                cache.frame = job.animState.frame;
                for (int slot = 0; slot < 4; slot++) {
                    cache.blendSequences[slot] = job.animState.blendSequences[slot];
                    cache.blendFrames[slot] = job.animState.blendFrames[slot];
                }
                cache.lodTarget = job.targetSubset;
                cache.world.swap(world);
                cache.worldNormals.swap(worldNormals);
                cache.lodTriangles = (triangleSource == &lodTriangles);
                if (cache.lodTriangles) {
                    cache.triangles.swap(lodTriangles);
                }
            }

            // Parallel vertex lighting & triangle group emission (reuse existing group capacities to avoid malloc lock contention)
            const std::vector<MeshTriangle>* triangleSource = cache.lodTriangles ? &cache.triangles : job.baseTriangles;
            const std::vector<Vector>& meshWorld = cache.world;
            const std::vector<Vector>& meshNormals = cache.worldNormals;

            for (SceneRenderer::EmittedGroup& g : cache.groups) {
                g.vertices.clear();
            }
            size_t usedGroups = 0;
            slotGroups.assign(job.slotCount * 4, 0);
            Vector flatColor {};
            if (job.flatDistantLit) {
                Vector acc;
                for (size_t i = 0; i < job.lightCount; i++) {
                    if (job.lightActors[i] == job.actor) {
                        continue;
                    }
                    const PreparedLight& prepared = job.lightPrepared[i];
                    float distance = (prepared.location - cache.sphereCenter).size();
                    if (distance < prepared.radius) {
                        acc += job.lightColors[i] * (0.75f * (1.0f - distance / prepared.radius));
                    }
                }
                Vector c = acc * (1.4f * job.scaleGlow) + job.ambient;
                flatColor = { std::min(c.x, 1.0f), std::min(c.y, 1.0f), std::min(c.z, 1.0f) };
            } else if (!job.unlitActor) {
                lightVerticesNeon(meshWorld, meshNormals, job.viewLocation, job.ambient, job.scaleGlow,
                    job.actor, job.lightActors, job.lightPrepared, job.lightColors, job.lightCount, lit);
            }
            bool usedEnv = false;
            for (const MeshTriangle& triangle : *triangleSource) {
                uint32_t flags = triangle.polyFlags | job.actorFlags;
                if (flags & PF_Invisible) {
                    continue;
                }
                if (triangle.textureIndex < 0 || static_cast<size_t>(triangle.textureIndex) >= job.environmentSlot) {
                    continue;
                }
                size_t slot = static_cast<size_t>(triangle.textureIndex);
                if ((flags & PF_Environment) || !job.hasSkin[slot]) {
                    slot = job.environmentSlot;
                }
                const GLTextureInfo* info = job.slotInfo[slot];
                if (!info) {
                    continue;
                }
                flags |= job.slotFlags[slot];
                if ((flags & PF_Masked) && !info->masked && job.maskedSlotInfo[slot]) {
                    info = job.maskedSlotInfo[slot];
                }
                if (flags & PF_Environment) {
                    usedEnv = true;
                }
                bool translucent = isTranslucentFlags(flags);
                bool unlit = job.unlitActor || (flags & PF_Unlit);
                uint32_t mode = (flags & PF_Translucent) ? 1u : ((flags & PF_Modulated) ? 2u : ((flags & PF_Masked) ? 3u : 0u));
                size_t& groupNumber = slotGroups[slot * 4 + mode];
                if (!groupNumber) {
                    if (usedGroups >= cache.groups.size()) {
                        cache.groups.emplace_back();
                    }
                    SceneRenderer::EmittedGroup& group = cache.groups[usedGroups++];
                    group.key = (static_cast<uint64_t>(info->id) << 8) | mode;
                    group.flags = flags & (PF_Translucent | PF_Modulated | PF_Masked);
                    group.texture = info->id;
                    group.translucent = translucent;
                    group.lightmap = 0;
                    group.lightMask = 0;
                    group.cull = false;
                    groupNumber = usedGroups;
                }
                std::vector<GLVertex>& out = cache.groups[groupNumber - 1].vertices;
                for (int i = 0; i < 3; i++) {
                    size_t index = static_cast<size_t>(triangle.vertex[i]);
                    if (index >= meshWorld.size()) {
                        break;
                    }
                    Vector color;
                    if (unlit) {
                        color = { job.clampedGlow, job.clampedGlow, job.clampedGlow };
                    } else if (job.flatDistantLit) {
                        color = flatColor;
                    } else {
                        color = lit[index];
                    }
                    GLVertex vertex;
                    vertex.x = meshWorld[index].x;
                    vertex.y = meshWorld[index].y;
                    vertex.z = meshWorld[index].z;
                    vertex.u = triangle.u[i] / 256.0f;
                    vertex.v = triangle.v[i] / 256.0f;
                    if (flags & PF_Environment) {
                        Vector envNormal = index < meshNormals.size() ? meshNormals[index] : Vector { 0, 0, 1 };
                        environmentCoords(meshWorld[index] - job.viewLocation, envNormal, vertex.u, vertex.v);
                    }
                    if (flags & PF_Modulated) {
                        color = { 1, 1, 1 };
                    }
                    vertex.r = std::min(color.x, 1.0f);
                    vertex.g = std::min(color.y, 1.0f);
                    vertex.b = std::min(color.z, 1.0f);
                    vertex.a = 1;
                    out.push_back(vertex);
                }
            }
            cache.cacheable = job.cacheable;
            cache.hasEnv = usedEnv;
            cache.cachedFrame = job.sceneFrame;
        }

        struct VitaPreposePool {
            struct Worker {
                SDL_Thread* thread = nullptr;
                SDL_sem* startSem = nullptr;
                SDL_sem* doneSem = nullptr;
                int coreMask = 0x10000;
                const std::vector<VitaPoseJob>* jobs = nullptr;
                std::atomic<size_t>* nextJob = nullptr;
            };
            Worker workers[3];
            bool hasCore3 = false;
            bool init = false;
            std::atomic<size_t> sharedNextJob { 0 };
            std::vector<VitaPoseJob> jobs;
            bool launched[3] = { false, false, false };
            bool active = false;
            std::chrono::steady_clock::time_point workStart {};

            void ensureInit()
            {
                if (init) {
                    return;
                }
                init = true;
                auto entry = [](void* arg) -> int {
                    Worker* w = static_cast<Worker*>(arg);
                    if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, w->coreMask) < 0 && w->coreMask == 0x80000) {
                        sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, 0x40000);
                    }
                    std::vector<MeshTriangle> lodTriangles;
                    std::vector<float> lodAlphas;
                    std::vector<Vector> pose;
                    std::vector<Vector> normals;
                    std::vector<Vector> world;
                    std::vector<Vector> worldNormals;
                    std::vector<size_t> slotGroups;
                    std::vector<Vector> lit;
                    std::vector<uint8_t> litDone;
                    while (true) {
                        SDL_SemWait(w->startSem);
                        const auto& list = *w->jobs;
                        const size_t total = list.size();
                        while (true) {
                            size_t i = w->nextJob->fetch_add(1, std::memory_order_relaxed);
                            if (i >= total) {
                                break;
                            }
                            runVitaPoseJob(list[i], lodTriangles, lodAlphas, pose, normals, world, worldNormals, slotGroups, lit, litDone);
                        }
                        SDL_SemPost(w->doneSem);
                    }
                    return 0;
                };
                // Core 0 runs World::tick (pinned), Core 2 runs VitaRenderThread (pinned),
                // Core 3 (0x80000 via CapUnlocker) runs non-blocking AsyncVisThread + Vita OS/GXM driver.
                // Never place a synchronous-join pose worker on Core 3 or finishPreposeActorsVita() stalls
                // 30-43ms waiting behind OS/AsyncVisThread preemption on Core 3.
                hasCore3 = false;
#ifdef DX_VITA_GXM
                int numWorkers = 1;
                const int masks[1] = { 0x20000 };
                const char* names[1] = { "pose_w0" };
#else
                int numWorkers = 2;
                const int masks[3] = { 0x20000, 0x40000, 0x80000 };
                const char* names[3] = { "pose_w0", "pose_w1", "pose_w2" };
#endif
                for (int k = 0; k < numWorkers; k++) {
                    workers[k].coreMask = masks[k];
                    workers[k].startSem = SDL_CreateSemaphore(0);
                    workers[k].doneSem = SDL_CreateSemaphore(0);
                    workers[k].thread = SDL_CreateThread(entry, names[k], &workers[k]);
                }
            }
        };
        static VitaPreposePool& pool()
        {
            static VitaPreposePool instance;
            return instance;
        }
    };

    void SceneRenderer::beginPreposeActorsVita(const std::vector<UObject*>& candidates, const View& view)
    {
        auto tpSetup0 = std::chrono::steady_clock::now();
        using VitaPoseJob = VitaPreposeState::VitaPoseJob;
        auto& vitaPreposePool = VitaPreposeState::pool();
        static constexpr size_t MaxVitaSlots = VitaPreposeState::MaxVitaSlots;
        static constexpr size_t MaxVitaLights = VitaPreposeState::MaxVitaLights;
        std::vector<VitaPoseJob>& jobs = vitaPreposePool.jobs;
        static std::vector<MeshPoseCaches*> usedPoseCaches;
        static std::vector<MeshDrawCache*> usedDrawCaches;
        jobs.clear();
        usedPoseCaches.clear();
        usedDrawCaches.clear();
        vitaPreposePool.active = false;
        float fovBias = static_cast<float>(std::tan(static_cast<double>(view.fov) * 0.008726646259971648));
        float resFactor = static_cast<float>(static_cast<double>(frameWidth) * 0.00109375 + 0.3) * 0.65f;
        UTexture* matrix = matrixTexture(World::current ? World::current->player() : nullptr);

        for (UObject* actor : candidates) {
            if (actor::DrawType(actor) != DT_Mesh || actor->isA(nameDecal)) {
                continue;
            }
            UObject* meshObject = actor::Mesh(actor);
            if (!meshObject) {
                continue;
            }
            objects::ensureLoaded(meshObject);
            UMesh* mesh = cast<UMesh>(meshObject);
            if (!mesh || mesh->frameVerts <= 0) {
                continue;
            }
            size_t skinCount = std::max<size_t>(mesh->textures.size(), 8);
            if (skinCount + 1 > MaxVitaSlots) {
                continue;
            }
            UObject* animSource = actor;
            UObject* owner = actor::Owner(actor);
            if (actor::bAnimByOwner(actor) && owner && owner->data) {
                animSource = owner;
            }
            Coords rotation = rotationAxes(actor::Rotation(actor));
            float drawScale = actor::DrawScale(actor);
            MeshTransform transform;
            transform.origin = actor::Location(actor) + actor::PrePivot(actor);

            MeshAnimState animState;
            bool hasBlend = false;
#ifdef DX_VITA_GXM
            bool usedPawnSnap = false;
            if (vitaIterCaptured && !vitaPawnSnaps.empty()) {
                auto pit = vitaPawnSnaps.find(actor);
                if (pit != vitaPawnSnaps.end()) {
                    rotation = rotationAxes(pit->second.rotation);
                    drawScale = pit->second.drawScale;
                    transform.origin = pit->second.location + pit->second.prePivot;
                    if (animSource == actor) {
                        animState = pit->second.animState;
                        for (int slot = 0; slot < 4; slot++) {
                            if (!animState.blendSequences[slot].none() && animState.blendFrames[slot] != 0.0f) {
                                hasBlend = true;
                            }
                        }
                        usedPawnSnap = true;
                    }
                }
            }
            if (!usedPawnSnap)
#endif
            {
                animState.sequence = actor::AnimSequence(animSource);
                animState.frame = actor::AnimFrame(animSource);
                for (int slot = 0; slot < 4; slot++) {
                    animState.blendSequences[slot] = actor::BlendAnimSequence(animSource, slot);
                    animState.blendFrames[slot] = actor::BlendAnimFrame(animSource, slot);
                    if (!animState.blendSequences[slot].none() && animState.blendFrames[slot] != 0.0f) {
                        hasBlend = true;
                    }
                }
            }
            transform.x = rotation.xAxis * drawScale;
            transform.y = rotation.yAxis * drawScale;
            transform.z = rotation.zAxis * drawScale;
            MeshDrawCache& cache = meshDrawCaches[{ actor, mesh, actor }];
            bool sameAnim = cache.valid && cache.sequence == animState.sequence && cache.frame == animState.frame;
            for (int slot = 0; slot < 4 && sameAnim; slot++) {
                sameAnim = cache.blendSequences[slot] == animState.blendSequences[slot] && cache.blendFrames[slot] == animState.blendFrames[slot];
            }
            bool sameGeometry = sameAnim && sameVector(cache.transform.origin, transform.origin) && sameVector(cache.transform.x, transform.x) && sameVector(cache.transform.y, transform.y) && sameVector(cache.transform.z, transform.z);
            ULodMesh* lodMesh = cast<ULodMesh>(mesh);
            bool doLod = lodMesh && lodMesh->lodStrength != 0.0f && !lodMesh->collapsePointThus.empty();
            bool doMorph = false;
            float targetSubset = -1;
            int32_t vertexSubset = 0;
            int32_t nonMorph = 0;
            if (doLod) {
                int32_t modelVerts = static_cast<int32_t>(lodMesh->modelVerts);
                doMorph = lodMesh->lodMorph > 0.0f;
                float meshVertLod = static_cast<float>(lodMesh->modelVerts) * 0.003f + 0.25f;
                float z = (actor::Location(actor) - view.location).dot(view.axes.xAxis);
                float dist = std::max(z - lodMesh->lodZDisplace, 1.0f);
                float den = 0.25f * lodMesh->lodStrength * dist * meshVertLod * fovBias;
                float num = lodMesh->meshScaleMax * actor::DrawScale(actor) * actor::LODBias(actor) * resFactor * 430.0f;
                float target = num / den * static_cast<float>(modelVerts);
                targetSubset = std::max(static_cast<float>(lodMesh->lodMinVerts), target);
                vertexSubset = std::min(static_cast<int32_t>(std::nearbyint(targetSubset)), modelVerts);
                if (doMorph) {
                    nonMorph = static_cast<int32_t>(std::nearbyint((1.0f - lodMesh->lodMorph) * targetSubset));
                    if (nonMorph >= vertexSubset) {
                        doMorph = false;
                    }
                }
                if (!doMorph && vertexSubset >= modelVerts) {
                    targetSubset = -1;
                }
            }
            // Skip CPU prepose for meshes handled by GPU static VBO shader (vitaMeshVert)
            {
                bool hasBlends = false;
                for (int slot = 0; slot < 4; slot++) {
                    if (!animState.blendSequences[slot].none() && animState.blendFrames[slot] != 0.0f) {
                        hasBlends = true;
                        break;
                    }
                }
                UObject* weap = (lodMesh && !lodMesh->specialFaces.empty() && actor->isA(namePawn)) ? pawn::Weapon(actor) : nullptr;
                bool needWorld = weap && weap->data && !weap->destroyed;
                bool staticPose = (actor::AnimRate(animSource) == 0.0f && animState.frame >= 0.0f && !animSource->isA(namePawn)) || mesh->frameVerts <= 64;
                bool skipFog = (!view.fog || volumetrics.empty())
                    || (actor::bUnlit(actor) != 0)
                    || (actor::Style(actor) == STY_Translucent)
                    || (actor::Style(actor) == STY_Modulated)
                    || (mesh->frameVerts <= 64)
                    || (actor::AnimRate(animSource) == 0.0f && !actor->isA(namePawn));
                if (staticPose && !needWorld && !hasBlends && skipFog) {
                    continue;
                }
            }
            bool lodOk = (cache.lodTarget < 0.0f) == (targetSubset < 0.0f)
                && (targetSubset < 0.0f || std::abs(cache.lodTarget - targetSubset) <= std::max(12.0f, targetSubset * 0.2f));
            if (sameGeometry && !lodOk) {
                sameGeometry = false;
            }
            bool envCacheOk = !cache.hasEnv || (view.location - cache.eye).sizeSquared() < 64.0f || (sceneFrame - cache.cachedFrame < 4);
            uint64_t maxCacheAge = cache.staticHits >= 2 ? 300 : 30;
            if (sameGeometry && cache.cacheable && envCacheOk && (sceneFrame - cache.cachedFrame < (nearDynamicLight(actor::Location(actor)) ? 4u : maxCacheAge))) {
#ifdef DX_VITA_GXM
                // Stamp cachedFrame so drawMeshWith() trusts this verified cache even if Core 0's pipelined
                // World::tick(N+1) advances AnimFrame/Location before drawMeshWith() runs 2ms later.
                if (cache.gpuLocal && !cache.groups.empty()) {
                    cache.cachedFrame = sceneFrame;
                }
#endif
                continue;
            }
            bool reuseGpuLocalPose = false;
#ifdef DX_VITA_GXM
            reuseGpuLocalPose = cache.gpuLocal && sameAnim && lodOk && !cache.localPose.empty();
#endif
            if (std::find(usedDrawCaches.begin(), usedDrawCaches.end(), &cache) != usedDrawCaches.end()) {
                continue;
            }
            MeshPoseCaches* pc = nullptr;
            if (!sameGeometry && !reuseGpuLocalPose) {
                pc = &poseCaches[{ animSource, mesh }];
                if (std::find(usedPoseCaches.begin(), usedPoseCaches.end(), pc) != usedPoseCaches.end()) {
                    continue;
                }
                usedPoseCaches.push_back(pc);
            }
            usedDrawCaches.push_back(&cache);

            // Resolve cached actor lights on Core 1 (short refresh cadence near dynamic lights + O(1) live refresh of cached dynamic lights)
            Vector lightPos = actor::Location(actor);
            bool nearDyn = nearDynamicLight(lightPos);
            bool isStationaryLight = (actor::bStatic(actor) != 0) || (actor::Physics(actor) == 0);
            uint64_t maxLightAge = nearDyn
                ? (6u + (static_cast<uint64_t>(actor->handle) & 3u))
                : (isStationaryLight ? 90u : 24u);
            bool lightCacheOk = cache.lightFrame != 0 && (sceneFrame - cache.lightFrame < maxLightAge) && (lightPos - cache.lightLoc).sizeSquared() < 48.0f * 48.0f;
            if (lightCacheOk) {
                for (size_t li = 0; li < cache.lights.actors.size(); li++) {
                    UObject* l = cache.lights.actors[li];
                    if (!l || l->destroyed || actor::LightType(l) == 0 || actor::LightBrightness(l) == 0) {
                        lightCacheOk = false;
                        break;
                    }
                    if (!actor::bStatic(l) || actor::bDynamicLight(l)) {
                        auto lit = lightIndex.find(l);
                        if (lit != lightIndex.end()) {
                            cache.lights.prepared[li] = lightPrepared[lit->second];
                            cache.lights.colors[li] = lightColors[lit->second];
                        } else {
                            lightCacheOk = false;
                            break;
                        }
                    }
                }
            }
            if (!lightCacheOk) {
                selectActorLights(actor);
                storeLights(cache.lights);
                cache.lightFrame = sceneFrame;
                cache.lightLoc = lightPos;
            }

            UObject* zone = zoneForActor(actor);
            Vector ambient = zoneAmbient(zone);
            uint8_t glow = actor::AmbientGlow(actor);
            float glowAmount = glow == 255 ? static_cast<float>(0.25 + 0.2 * std::sin(8.0 * currentTime)) : static_cast<float>(glow) / 255.0f;
            ambient += Vector { glowAmount, glowAmount, glowAmount };
            if (!actor->isA(namePawn)) {
                ambient.x = std::max(ambient.x, 0.07f);
                ambient.y = std::max(ambient.y, 0.07f);
                ambient.z = std::max(ambient.z, 0.07f);
            }
            float scaleGlow = actor::ScaleGlow(actor);
            uint32_t actorFlags = styleFlags(actor);
            bool unlitActor = actor::bUnlit(actor) != 0;
            float clampedGlow = std::clamp(0.5f * scaleGlow + static_cast<float>(glow) / 256.0f, 0.0f, 1.0f);

            jobs.emplace_back();
            VitaPoseJob& job = jobs.back();
            job.actor = actor;
            job.mesh = mesh;
            job.lodMesh = lodMesh;
            job.baseTriangles = &meshTriangles(mesh);
            job.animState = animState;
            job.transform = transform;
            job.needPose = !sameGeometry && !reuseGpuLocalPose;
            job.doLod = doLod;
            job.doMorph = doMorph;
            job.targetSubset = targetSubset;
            job.vertexSubset = vertexSubset;
            job.nonMorph = nonMorph;
            job.cache = &cache;
            job.poseCache = pc;
            job.viewLocation = view.location;
            job.ambient = ambient;
            job.scaleGlow = scaleGlow;
            job.clampedGlow = clampedGlow;
            job.actorFlags = actorFlags;
            job.unlitActor = unlitActor;
            job.cacheable = (glow != 255);
            job.flatDistantLit = false;
            job.sceneFrame = sceneFrame;

            job.environmentSlot = skinCount;
            job.slotCount = skinCount + 1;
            uint32_t maskedSlotMask = 0;
            if (job.baseTriangles) {
                auto mit = meshMaskedSlotCache.find(mesh);
                if (mit != meshMaskedSlotCache.end()) {
                    maskedSlotMask = mit->second;
                } else {
                    for (const MeshTriangle& t : *job.baseTriangles) {
                        if ((t.polyFlags & PF_Masked) && t.textureIndex >= 0 && t.textureIndex < 16) {
                            maskedSlotMask |= (1u << static_cast<uint32_t>(t.textureIndex));
                        }
                    }
                    meshMaskedSlotCache.emplace(mesh, maskedSlotMask);
                }
            }
            for (size_t i = 0; i < job.slotCount; i++) {
                job.hasSkin[i] = 0;
                job.slotInfo[i] = nullptr;
                job.maskedSlotInfo[i] = nullptr;
                job.slotFlags[i] = 0;
            }
            for (size_t i = 0; i < skinCount; i++) {
                UTexture* s = matrix && i < mesh->textures.size() ? matrix : meshSkin(actor, mesh, i);
                if (s) {
                    job.hasSkin[i] = 1;
                    UTexture* tex = device->animated(s);
                    if (tex) {
                        job.slotInfo[i] = device->texture(tex);
                        job.slotFlags[i] = textureFlags(tex) & (PF_Masked | PF_Unlit);
                        if (((maskedSlotMask & (1u << i)) || (actorFlags & PF_Masked)) && job.slotInfo[i] && !job.slotInfo[i]->masked) {
                            job.maskedSlotInfo[i] = device->maskedTexture(tex);
                        }
                    }
                }
            }
            if (UTexture* env = meshEnvironmentMap(actor, mesh, zone, levelData.levelInfo, matrix)) {
                job.hasSkin[skinCount] = 1;
                UTexture* tex = device->animated(env);
                if (tex) {
                    job.slotInfo[skinCount] = device->texture(tex);
                    job.slotFlags[skinCount] = textureFlags(tex) & (PF_Masked | PF_Unlit);
                }
            }
            job.lightCount = std::min<size_t>(cache.lights.actors.size(), MaxVitaLights);
            for (size_t i = 0; i < job.lightCount; i++) {
                job.lightActors[i] = cache.lights.actors[i];
                job.lightPrepared[i] = cache.lights.prepared[i];
                job.lightColors[i] = cache.lights.colors[i];
            }
#ifdef DX_VITA_GXM
            if ((!view.fog || volumetrics.empty())
                && (renderMode == RenderMode::Textured || renderMode == RenderMode::Unlit || renderMode == RenderMode::LightingOnly)) {
                job.useGpuLocal = true;
                UObject* weap = (lodMesh && !lodMesh->specialFaces.empty() && actor->isA(namePawn)) ? pawn::Weapon(actor) : nullptr;
                job.needSpecialWorld = (weap && weap->data && !weap->destroyed);
                GpuMeshUniforms& u = job.gpuUniforms;
                u = {};
                u.origin[0] = transform.origin.x; u.origin[1] = transform.origin.y; u.origin[2] = transform.origin.z;
                u.xAxis[0] = transform.x.x; u.xAxis[1] = transform.x.y; u.xAxis[2] = transform.x.z;
                u.yAxis[0] = transform.y.x; u.yAxis[1] = transform.y.y; u.yAxis[2] = transform.y.z;
                u.zAxis[0] = transform.z.x; u.zAxis[1] = transform.z.y; u.zAxis[2] = transform.z.z;
                u.eye[0] = view.location.x; u.eye[1] = view.location.y; u.eye[2] = view.location.z;
                u.ambient[0] = ambient.x; u.ambient[1] = ambient.y; u.ambient[2] = ambient.z;
                u.params[0] = 1.4f * scaleGlow;
                u.params[1] = clampedGlow;
                int32_t lc = 0;
                if (!unlitActor && renderMode != RenderMode::Unlit) {
                    for (size_t i = 0; i < job.lightCount && lc < 4; i++) {
                        if (job.lightActors[i] == actor) {
                            continue;
                        }
                        const PreparedLight& p = job.lightPrepared[i];
                        if (p.radius <= 0.0f) {
                            continue;
                        }
                        u.lightPos[lc * 4 + 0] = p.location.x;
                        u.lightPos[lc * 4 + 1] = p.location.y;
                        u.lightPos[lc * 4 + 2] = p.location.z;
                        u.lightPos[lc * 4 + 3] = 1.0f / p.radius;
                        u.lightColor[lc * 4 + 0] = job.lightColors[i].x;
                        u.lightColor[lc * 4 + 1] = job.lightColors[i].y;
                        u.lightColor[lc * 4 + 2] = job.lightColors[i].z;
                        u.lightColor[lc * 4 + 3] = p.radius * p.radius;
                        u.lightSpot[lc * 4 + 0] = p.spotDirection.x;
                        u.lightSpot[lc * 4 + 1] = p.spotDirection.y;
                        u.lightSpot[lc * 4 + 2] = p.spotDirection.z;
                        u.lightSpot[lc * 4 + 3] = p.outer;
                        lc++;
                    }
                }
                u.lightCount = lc;

                // Preserve existing GPU-local groups & VRAM VBOs when animation frame, LOD, and skins haven't changed!
                bool sameGroups = reuseGpuLocalPose && !cache.groups.empty()
                    && cache.actorFlags == actorFlags && cache.unlitActor == unlitActor
                    && cache.slotInfo.size() == job.slotCount && cache.slotFlags.size() == job.slotCount;
                if (sameGroups) {
                    for (size_t si = 0; si < job.slotCount; si++) {
                        if (cache.slotInfo[si] != job.slotInfo[si] || cache.slotFlags[si] != job.slotFlags[si]) {
                            sameGroups = false;
                            break;
                        }
                    }
                }
                if (sameGroups) {
                    bool hasAnyStaticVao = false;
                    bool hasAnyDynamic = false;
                    bool hasEmptyGroup = false;
                    for (const EmittedGroup& g : cache.groups) {
                        if (g.staticVao && g.staticCount > 0) {
                            hasAnyStaticVao = true;
                        } else if (!g.gpuVertices.empty()) {
                            hasAnyDynamic = true;
                        } else {
                            hasEmptyGroup = true;
                        }
                    }
                    if (hasAnyStaticVao && !hasAnyDynamic && !hasEmptyGroup) {
                        cache.transform = transform;
                        cache.gpuUniforms = u;
                        cache.sequence = animState.sequence;
                        cache.frame = animState.frame;
                        for (int slot = 0; slot < 4; slot++) {
                            cache.blendSequences[slot] = animState.blendSequences[slot];
                            cache.blendFrames[slot] = animState.blendFrames[slot];
                        }
                        cache.actorFlags = actorFlags;
                        cache.unlitActor = unlitActor;
                        cache.scaleGlow = scaleGlow;
                        cache.glowScale = clampedGlow;
                        cache.ambient = ambient;
                        cache.eye = view.location;
                        cache.cacheable = job.cacheable;
                        cache.cachedFrame = sceneFrame;
                        if (job.needSpecialWorld && lodMesh && !lodMesh->specialFaces.empty()) {
                            const std::vector<Vector>& lpCur = cache.localPose;
                            if (cache.world.size() < lpCur.size()) {
                                cache.world.resize(lpCur.size());
                            }
                            const MeshFace& face = lodMesh->specialFaces.front();
                            for (int i = 0; i < 3; i++) {
                                size_t vi = face.wedge[i];
                                if (!lodMesh->remapAnimVerts.empty() && vi < lodMesh->remapAnimVerts.size()) {
                                    vi = lodMesh->remapAnimVerts[vi];
                                }
                                if (vi < lpCur.size()) {
                                    const Vector& p = lpCur[vi];
                                    cache.world[vi] = transform.origin + transform.x * p.x + transform.y * p.y + transform.z * p.z;
                                }
                            }
                        }
                        jobs.pop_back();
                        continue;
                    }
                    if (hasAnyDynamic && !hasEmptyGroup) {
                        job.skipEmit = true;
                    } else {
                        releaseMeshCacheVbos(cache);
                    }
                } else {
                    releaseMeshCacheVbos(cache);
                }
            } else {
                releaseMeshCacheVbos(cache);
            }
#else
            releaseMeshCacheVbos(cache);
#endif

            cache.slotInfo.assign(job.slotInfo, job.slotInfo + job.slotCount);
            cache.slotFlags.assign(job.slotFlags, job.slotFlags + job.slotCount);
            cache.actorFlags = actorFlags;
            cache.unlitActor = unlitActor;
            cache.scaleGlow = scaleGlow;
            cache.glowScale = clampedGlow;
            cache.ambient = ambient;
            cache.eye = view.location;
        }
        auto tpSetup1 = std::chrono::steady_clock::now();
        vitaProf.preposeSetupMs += std::chrono::duration<double, std::milli>(tpSetup1 - tpSetup0).count();

        if (jobs.empty()) {
            return;
        }

        vitaPreposePool.ensureInit();
        size_t n = jobs.size();
        vitaPreposePool.sharedNextJob.store(0, std::memory_order_relaxed);
        vitaPreposePool.launched[0] = vitaPreposePool.launched[1] = vitaPreposePool.launched[2] = false;
        // Never wake pose_w1 (Core 3) while AsyncVisThread is actively running on Core 3,
        // otherwise finishPreposeActorsVita() blocks 30-43ms waiting for pose_w1 behind AsyncVisThread!
        int maxLaunch = (vitaPreposePool.hasCore3 && !asyncVis.active) ? 3 : 1;
        for (int k = 0; k < maxLaunch; k++) {
            if (vitaPreposePool.workers[k].thread && n >= static_cast<size_t>(k + 1)) {
                vitaPreposePool.workers[k].jobs = &jobs;
                vitaPreposePool.workers[k].nextJob = &vitaPreposePool.sharedNextJob;
                SDL_SemPost(vitaPreposePool.workers[k].startSem);
                vitaPreposePool.launched[k] = true;
            }
        }
        vitaPreposePool.active = true;
        vitaPreposePool.workStart = tpSetup1;
    }

    void SceneRenderer::finishPreposeActorsVita()
    {
        auto& vitaPreposePool = VitaPreposeState::pool();
        if (!vitaPreposePool.active) {
            return;
        }
        auto tJoin0 = std::chrono::steady_clock::now();
        const auto& jobs = vitaPreposePool.jobs;
        const size_t n = jobs.size();
        while (true) {
            size_t i = vitaPreposePool.sharedNextJob.fetch_add(1, std::memory_order_relaxed);
            if (i >= n) {
                break;
            }
            VitaPreposeState::runVitaPoseJob(jobs[i], scratchLodTriangles, scratchLodAlphas, scratchPose, scratchNormals, scratchWorld, scratchWorldNormals, scratchSlotGroups, scratchLit, scratchLitDone);
        }
        for (int k = 0; k < 3; k++) {
            if (vitaPreposePool.launched[k]) {
                SDL_SemWait(vitaPreposePool.workers[k].doneSem);
                vitaPreposePool.launched[k] = false;
            }
        }
        vitaPreposePool.active = false;
        vitaProf.preposeWorkMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tJoin0).count();
    }

    void SceneRenderer::preposeActorsVita(const std::vector<UObject*>& candidates, const View& view)
    {
        beginPreposeActorsVita(candidates, view);
        finishPreposeActorsVita();
    }

    void SceneRenderer::cullActorsVita(const std::vector<UObject*>& actors, const View& view, UObject* viewActor)
    {
        bool behindView = false;
        if (viewActor && viewActor->data && viewActor->isA(namePawn)) {
            behindView = pawn::bBehindView(viewActor) != 0;
        }
        std::vector<UObject*>& candidates = scratchCandidates;
        candidates.clear();
        scratchIterActors.clear();
        // Incremental renderable actor cache:
        // - Static actors are scanned ONCE per level (eliminates 16ms full-level rescans every 60f and every combat spawn/destroy!).
        // - Newly spawned dynamic actors are appended incrementally; destroyed ones are pruned in place.
        auto addVitaRenderable = [&](UObject* a) {
            if (!a || a->destroyed) {
                return;
            }
            if (!a->data) {
                objects::ensureLoaded(a);
                if (!a->data) {
                    return;
                }
            }
            if (!a->isA(nameActor)) {
                return;
            }
            if (actor::bStatic(a) && actor::bHidden(a)) {
                return;
            }
            uint8_t dt = actor::DrawType(a);
            bool hasIter = actor::RenderIteratorClass(a) != nullptr;
            static const Name nameLaserEmitter("LaserEmitter");
            static const Name nameParticleGen("ParticleGenerator");
            bool isIterActor = hasIter || a->isA(nameLaserEmitter) || a->isA(nameParticleGen);
            // Skip invisible gameplay-logic actor hierarchies (PathNode, Trigger, InterpolationPoint, Skill, Augmentation, ZoneInfo, etc.),
            // but NEVER skip RenderIteratorClass / LaserEmitter / ElectricityEmitter / ParticleGenerator (which extend Keypoint/Triggers!).
            static const Name nameNavPoint("NavigationPoint");
            static const Name nameTriggers("Triggers");
            static const Name nameKeypoint("Keypoint");
            static const Name nameInfo("Info");
            if (!isIterActor && (a->isA(nameNavPoint) || a->isA(nameTriggers) || a->isA(nameKeypoint) || a->isA(nameInfo))) {
                return;
            }
            bool isDecal = a->isA(nameDecal);
            if (dt != 0 || isIterActor || isDecal) {
                if (!vitaRenderableSet.insert(a).second) {
                    return;
                }
                uint8_t rf = 0;
                if (a->isA(nameMover)) rf |= 1;
                if (a->isA(namePawn)) rf |= 2;
                if (actor::bStatic(a) && !(rf & 1) && !isIterActor && !actor::bOnlyOwnerSee(a) && !actor::bOwnerNoSee(a)) rf |= 4;
                if (isIterActor) rf |= 8;
                VitaRenderable r;
                r.actor = a;
                r.flags = rf;
                if (rf & 4) {
                    r.lastLoc = actor::Location(a);
                    r.cachedZone = actorZone(a);
                    r.cachedLeaf = pointLeaf(r.lastLoc);
                    r.cachedDrawType = dt;
                    r.cachedDrawScale = actor::DrawScale(a);
                    r.cachedRadius = actorRadius(a);
                }
                vitaRenderables.push_back(r);
            }
        };
        if (view.recursion > 0) {
            // Skybox / mirror sub-pass passes a small filtered actor list (e.g. cachedSkyActors);
            // iterate it directly so we NEVER clobber vitaScannedActors / vitaRenderables!
            for (UObject* actor : actors) {
                if (!actor || actor->destroyed || !actor->data || actor::bHidden(actor) || actor::bDeleteMe(actor)) {
                    continue;
                }
                if (actor == viewActor && !behindView) {
                    continue;
                }
                uint8_t zone = actorZone(actor);
                if (zone != 0 && !(view.zoneMask & (1ull << (zone & 63)))) {
                    continue;
                }
                float radius = actorRadius(actor);
                Vector loc = actor::Location(actor);
                if (!inFrustum(view, loc, radius) || !sphereReachesVisible(view, loc, radius)) {
                    continue;
                }
                candidates.push_back(actor);
            }
        } else {
        extern void drainVitaRendererSpawns(std::vector<UObject*>& out, uint32_t& compactionOut);
        extern void resetVitaRendererSpawns(uint32_t& compactionOut);
        static uint32_t vitaLastCompaction = 0;
        if (vitaRenderablesLevel != levelData.level) {
            vitaRenderables.clear();
            vitaRenderableSet.clear();
            vitaRenderables.reserve(512);
            vitaRenderableSet.reserve(1024);
            for (UObject* a : actors) {
                addVitaRenderable(a);
            }
            vitaRenderablesLevel = levelData.level;
            vitaScannedActors = actors.size();
            vitaLastActor = actors.empty() ? nullptr : actors.back();
            resetVitaRendererSpawns(vitaLastCompaction);
        } else {
            static std::vector<UObject*> pendingSpawns;
            pendingSpawns.clear();
            uint32_t curCompaction = vitaLastCompaction;
            drainVitaRendererSpawns(pendingSpawns, curCompaction);
            if (curCompaction != vitaLastCompaction) {
                size_t writeIdx = 0;
                for (size_t i = 0; i < vitaRenderables.size(); i++) {
                    UObject* a = vitaRenderables[i].actor;
                    if (a && !a->destroyed) {
                        if (writeIdx != i) {
                            vitaRenderables[writeIdx] = vitaRenderables[i];
                        }
                        writeIdx++;
                    } else if (a) {
                        vitaRenderableSet.erase(a);
                    }
                }
                vitaRenderables.resize(writeIdx);
                vitaLastCompaction = curCompaction;
            }
            for (UObject* a : pendingSpawns) {
                if (a && !a->destroyed) {
                    addVitaRenderable(a);
                }
            }
            vitaScannedActors = actors.size();
            vitaLastActor = actors.empty() ? nullptr : actors.back();
        }
        const bool isGameplayMap = levelData.model && levelData.model->nodes.size() > 200;
        const bool isPortal = view.isPortal;
        const uint32_t* leafSt = levelData.leafStamp.data();
        const size_t leafCount = levelData.leafStamp.size();
        const uint32_t curStamp = visibleStamp;
        for (VitaRenderable& entry : vitaRenderables) {
            UObject* actor = entry.actor;
            uint8_t rflags = entry.flags;
            if (rflags & 4) {
                // Fast L1-resident path for bStatic actors: no actor->data reads until it passes all culling
                if (entry.cachedZone != 0 && !(view.zoneMask & (1ull << (entry.cachedZone & 63)))) {
                    continue;
                }
                const Vector& loc = entry.lastLoc;
                Vector rel = loc - view.location;
                float fwd = rel.dot(view.axes.xAxis);
                float radius = entry.cachedRadius;
                if (fwd < -radius) {
                    continue;
                }
                float distSq = rel.sizeSquared();
                if (isPortal && distSq > 1200.0f * 1200.0f) {
                    continue;
                }
                if (isGameplayMap) {
                    if (distSq > 900.0f * 900.0f && radius * radius < distSq * (0.014f * 0.014f)) {
                        continue;
                    }
                }
                if (!inFrustum(view, loc, radius)) {
                    continue;
                }
                // O(1) leaf visibility test for small/medium distant props avoids 32-node BSP walks behind walls (~4ms saved!)
                if (entry.cachedLeaf >= 0 && static_cast<size_t>(entry.cachedLeaf) < leafCount) {
                    if (leafSt[static_cast<size_t>(entry.cachedLeaf)] != curStamp) {
                        if ((radius <= 96.0f && distSq >= 400.0f * 400.0f) || isPortal) {
                            continue;
                        }
                        if (!sphereReachesVisible(view, loc, radius, entry.cachedLeaf)) {
                            continue;
                        }
                    }
                } else if (!sphereReachesVisible(view, loc, radius, entry.cachedLeaf)) {
                    continue;
                }
                if (!actor || actor->destroyed || !actor->data || actor::bHidden(actor)) {
                    continue;
                }
                candidates.push_back(actor);
                continue;
            }
            if (!actor || actor->destroyed) {
                continue;
            }
            if (!actor->data) {
                continue;
            }
            if (actor::bHidden(actor) || actor::bDeleteMe(actor)) {
                continue;
            }
            if (actor == viewActor && !behindView) {
                continue;
            }
            if ((rflags & 8) && actor::RenderIteratorClass(actor) != nullptr && iteratorHook) {
                if (isPortal) {
                    continue;
                }
                static const Name nameLaserEmitter("LaserEmitter");
                bool isLaser = actor->isA(nameLaserEmitter);
                Vector ownerLoc = actor::Location(actor);
                float ownerDistSq = (ownerLoc - view.location).sizeSquared();
                if (ownerDistSq > 1400.0f * 1400.0f) {
                    continue;
                }
                bool closeFx = ownerDistSq < 400.0f * 400.0f;
                if (!closeFx && !inFrustum(view, ownerLoc, isLaser ? 640.0f : 256.0f)) {
                    continue;
                }
                uint8_t ownerZone = actorZone(actor);
                if (ownerZone != 0 && !(view.zoneMask & (1ull << (ownerZone & 63)))) {
                    continue;
                }
                if (!closeFx && !sphereReachesVisible(view, ownerLoc, isLaser ? 640.0f : 256.0f)) {
                    continue;
                }
                scratchIterActors.push_back(actor);
                continue;
            }
            Vector loc = actor::Location(actor);
            Vector rel = loc - view.location;
            float fwd = rel.dot(view.axes.xAxis);
            if (fwd < -256.0f && !(rflags & 1)) {
                continue;
            }
            uint8_t zone = actorZone(actor);
            if (zone != 0 && !(view.zoneMask & (1ull << (zone & 63)))) {
                continue;
            }
            UObject* owner = actor::Owner(actor);
            if (actor::bOnlyOwnerSee(actor) && (owner != viewActor || behindView)) {
                continue;
            }
            if (actor::bOwnerNoSee(actor) && owner == viewActor && viewActor && !behindView) {
                continue;
            }
            uint8_t drawType = actor::DrawType(actor);
            float drawScale = actor::DrawScale(actor);
            UObject* asset = (drawType == DT_Mesh) ? actor::Mesh(actor) : ((drawType == DT_Brush) ? actor::Brush(actor) : nullptr);
            if (entry.cachedDrawType != drawType || entry.cachedDrawScale != drawScale || entry.cachedAsset != asset) {
                entry.cachedDrawType = drawType;
                entry.cachedDrawScale = drawScale;
                entry.cachedAsset = asset;
                entry.cachedRadius = actorRadius(actor);
            }
            float radius = entry.cachedRadius;
            if (fwd < -radius) {
                continue;
            }
            // Screen-space projected-size culling: skip only sub-9px distant props across the island (zero visible pop-in!)
            float distSq = rel.sizeSquared();
            if (isPortal && distSq > 1200.0f * 1200.0f && !(rflags & 1)) {
                continue;
            }
            if (isGameplayMap) {
                if (distSq > 900.0f * 900.0f && !(rflags & 1)) {
                    if (rflags & 2) {
                        if (distSq > 3200.0f * 3200.0f) {
                            continue;
                        }
                    } else if (radius * radius < distSq * (0.014f * 0.014f)) {
                        continue;
                    }
                }
            }
            if (!inFrustum(view, loc, radius)) {
                continue;
            }
            // Bypass 1-frame-lagged BSP leaf occlusion for nearby actors (already zone + frustum culled)
            // so meshes never pop in when sprinting around boxes, staircases, or wall corners.
            if (view.recursion == 0 && (isPortal || distSq >= 450.0f * 450.0f)) {
                if (entry.cachedLeaf == -2 || loc.x != entry.lastLoc.x || loc.y != entry.lastLoc.y || loc.z != entry.lastLoc.z) {
                    entry.lastLoc = loc;
                    entry.cachedLeaf = pointLeaf(loc);
                }
                if (entry.cachedLeaf >= 0 && static_cast<size_t>(entry.cachedLeaf) < leafCount) {
                    if (leafSt[static_cast<size_t>(entry.cachedLeaf)] != curStamp) {
                        if ((!(rflags & (1 | 2)) && radius <= 96.0f && distSq >= 450.0f * 450.0f) || (isPortal && !(rflags & 1))) {
                            continue;
                        }
                        if (!sphereReachesVisible(view, loc, radius + 32.0f, entry.cachedLeaf)) {
                            continue;
                        }
                    }
                } else if (!sphereReachesVisible(view, loc, radius + 32.0f, entry.cachedLeaf)) {
                    continue;
                }
            }
            candidates.push_back(actor);
        }
        }
    }
#endif

    void SceneRenderer::drawActors(const std::vector<UObject*>& actors, const View& view, UObject* viewActor, bool occlude, bool preculled)
    {
        device->useShader();
        device->setViewProj(view.viewProj);
        device->setPan(0, 0);
        device->setTint(1, 1, 1, 1);
        device->setDepthTest(true);
        device->setDepthFunc(DepthFunc::LessEqual);
        device->setFrontFace(!view.mirrored);
        std::vector<UObject*>& candidates = scratchCandidates;
#ifdef __vita__
        bool profActors = (view.recursion == 0);
        auto ta0 = profActors ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
        if (!preculled) {
            cullActorsVita(actors, view, viewActor);
        }
        auto ta1 = profActors ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
        bool overlapPrepose = false;
        if (profActors && !view.isPortal) {
            if (preculled) {
                overlapPrepose = VitaPreposeState::pool().active;
            } else {
                vitaProf.actorDrawn += static_cast<int>(candidates.size());
                preposeActorsVita(candidates, view);
            }
        }
#else
        (void)preculled;
        bool behindView = false;
        if (viewActor && viewActor->data && viewActor->isA(namePawn)) {
            behindView = pawn::bBehindView(viewActor) != 0;
        }
        candidates.clear();
        for (UObject* actor : actors) {
            if (!actor || actor->destroyed) {
                continue;
            }
            objects::ensureLoaded(actor);
            if (!actor->data || !actor->isA(nameActor)) {
                continue;
            }
            if (actor::bHidden(actor) || actor::bDeleteMe(actor)) {
                continue;
            }
            if (actor == viewActor && !behindView) {
                continue;
            }
            UObject* owner = actor::Owner(actor);
            if (actor::bOnlyOwnerSee(actor) && (owner != viewActor || behindView)) {
                continue;
            }
            if (actor::bOwnerNoSee(actor) && owner == viewActor && viewActor && !behindView) {
                continue;
            }
            bool iterated = iteratorHook && iteratorHook(actor, [&](UObject* item) {
                uint8_t itemZone = actorZone(item);
                if (itemZone != 0 && !(view.zoneMask & (1ull << (itemZone & 63)))) {
                    return;
                }
                float radius = actorRadius(item);
                if (!inFrustum(view, actor::Location(item), radius) || !sphereReachesVisible(view, actor::Location(item), radius)) {
                    return;
                }
                if (levelData.levelInfo) {
                    actor::LastRenderTime(item) = levelinfo::TimeSeconds(levelData.levelInfo);
                }
                setActorOrder(item, view);
                drawActor(item, view);
            });
            if (iterated) {
                continue;
            }
            uint8_t zone = actorZone(actor);
            if (zone != 0 && !(view.zoneMask & (1ull << (zone & 63)))) {
                continue;
            }
            float radius = actorRadius(actor);
            Vector loc = actor::Location(actor);
            if (!inFrustum(view, loc, radius) || !sphereReachesVisible(view, loc, radius, knownLeaf)) {
                continue;
            }
            candidates.push_back(actor);
        }
#endif
        if (occlude) {
            cullOccluded(candidates, view);
        }
        std::vector<UObject*>& decals = scratchDecals;
        decals.clear();
#ifdef __vita__
        static std::vector<UObject*> deferredPreposed;
        deferredPreposed.clear();
        if (overlapPrepose) {
            const auto& jobs = VitaPreposeState::pool().jobs;
            auto isJobActor = [&](UObject* a) {
                for (const auto& j : jobs) {
                    if (j.actor == a) {
                        return true;
                    }
                }
                return false;
            };
            for (UObject* actor : candidates) {
                if (actor->isA(nameDecal)) {
                    if (!view.isPortal && view.recursion == 0) {
                        decals.push_back(actor);
                    }
                    continue;
                }
                UObject* owner = actor::Owner(actor);
                if (isJobActor(actor) || (owner && isJobActor(owner))) {
                    deferredPreposed.push_back(actor);
                    continue;
                }
                if (levelData.levelInfo && !(occlude && occlusionUnconfirmed.count(actor))) {
                    actor::LastRenderTime(actor) = levelinfo::TimeSeconds(levelData.levelInfo);
                }
                setActorOrder(actor, view);
                drawActor(actor, view);
            }
        } else {
            for (UObject* actor : candidates) {
                if (actor->isA(nameDecal)) {
                    if (!view.isPortal && view.recursion == 0) {
                        decals.push_back(actor);
                    }
                    continue;
                }
                if (levelData.levelInfo && !(occlude && occlusionUnconfirmed.count(actor))) {
                    actor::LastRenderTime(actor) = levelinfo::TimeSeconds(levelData.levelInfo);
                }
                setActorOrder(actor, view);
                drawActor(actor, view);
            }
        }
#ifdef DX_VITA_GXM
        if (vitaIterCaptured) {
            for (const VitaIterItem& snap : vitaIterItems) {
                UObject* owner = snap.owner;
                UObject* item = snap.proxy;
                if (!owner || owner->destroyed || !owner->data || !item || item->destroyed || !item->data) {
                    continue;
                }
                Vector ownerLoc = actor::Location(owner);
                bool closeFx = (ownerLoc - view.location).sizeSquared() < 400.0f * 400.0f;
                if (!closeFx && !snap.isLaser) {
                    if (!inFrustum(view, snap.location, actorRadius(item))) {
                        continue;
                    }
                }
                actor::Location(item) = snap.location;
                actor::Rotation(item) = snap.rotation;
                actor::DrawScale(item) = snap.drawScale;
                actor::ScaleGlow(item) = snap.scaleGlow;
                actor::Fatness(item) = snap.fatness;
                actor::Style(item) = snap.style;
                actor::DrawType(item) = snap.drawType;
                actor::bUnlit(item) = snap.bUnlit;
                actor::bMeshEnviroMap(item) = snap.bMeshEnviroMap;
                actor::Texture(item) = snap.texture;
                actor::Skin(item) = snap.skin;
                actor::Mesh(item) = snap.mesh;
                setActorOrder(owner, view);
                currentDistance = (snap.location - view.location).sizeSquared();
                drawActor(item, view);
            }
        } else
#endif
        if (!scratchIterActors.empty() && iteratorHook) {
            static const Name nameLaserEmitter("LaserEmitter");
            for (UObject* actor : scratchIterActors) {
                if (!actor || actor->destroyed || !actor->data) {
                    continue;
                }
                bool isLaser = actor->isA(nameLaserEmitter);
                Vector ownerLoc = actor::Location(actor);
                float ownerDistSq = (ownerLoc - view.location).sizeSquared();
                bool closeFx = ownerDistSq < 400.0f * 400.0f;
                setActorOrder(actor, view);
                iteratorHook(actor, [&](UObject* item) {
                    if (!closeFx && !isLaser) {
                        if (!inFrustum(view, actor::Location(item), actorRadius(item))) {
                            return;
                        }
                    }
                    if (levelData.levelInfo) {
                        actor::LastRenderTime(item) = levelinfo::TimeSeconds(levelData.levelInfo);
                    }
                    currentDistance = (actor::Location(item) - view.location).sizeSquared();
                    drawActor(item, view);
                });
            }
        }
        if (overlapPrepose) {
            finishPreposeActorsVita();
            for (UObject* actor : deferredPreposed) {
                if (levelData.levelInfo && !(occlude && occlusionUnconfirmed.count(actor))) {
                    actor::LastRenderTime(actor) = levelinfo::TimeSeconds(levelData.levelInfo);
                }
                setActorOrder(actor, view);
                drawActor(actor, view);
            }
        }
#else
        for (UObject* actor : candidates) {
            if (actor->isA(nameDecal)) {
                decals.push_back(actor);
                continue;
            }
            if (levelData.levelInfo && !(occlude && occlusionUnconfirmed.count(actor))) {
                actor::LastRenderTime(actor) = levelinfo::TimeSeconds(levelData.levelInfo);
            }
            setActorOrder(actor, view);
            drawActor(actor, view);
        }
#endif
#ifdef __vita__
        auto ta2 = profActors ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
#endif
        device->setOcclusionSource(OcclusionSource::World);
        flushBatches(brushBatches);
#ifdef __vita__
        uint64_t td0 = profActors ? sceKernelGetSystemTimeWide() : 0;
        if (!decals.empty()) {
            for (VitaDecalBatch& b : vitaDecalBatches) {
                b.verts.clear();
            }
            vitaBatchingDecals = true;
            for (UObject* actor : decals) {
                drawDecal(actor, view);
            }
            vitaBatchingDecals = false;
            bool drewAny = false;
            for (const VitaDecalBatch& b : vitaDecalBatches) {
                if (b.verts.empty()) {
                    continue;
                }
                if (!drewAny) {
                    applyBlend(PF_Modulated, 0);
                    device->setCulling(false);
                    device->setDepthWrite(false);
                    drewAny = true;
                }
                device->bindTexture(b.texId);
                device->draw(b.verts, Primitive::Triangles);
            }
            if (drewAny) {
                device->setDepthWrite(true);
                device->setBlend(BlendMode::Opaque);
            }
        }
        if (td0) {
            vitaProf.drawDecalMs += static_cast<double>(sceKernelGetSystemTimeWide() - td0) * 0.001;
        }
#else
        for (UObject* actor : decals) {
            drawDecal(actor, view);
        }
#endif
        device->setOcclusionSource(OcclusionSource::Mesh);
        flushMeshBatches();
#ifdef __vita__
        if (profActors) {
            auto ta3 = std::chrono::steady_clock::now();
            if (!preculled) {
                vitaProf.actorCullMs += std::chrono::duration<double, std::milli>(ta1 - ta0).count();
            }
            vitaProf.actorDrawMs += std::chrono::duration<double, std::milli>(ta2 - ta1).count();
            vitaProf.actorFlushMs += std::chrono::duration<double, std::milli>(ta3 - ta2).count();
        }
#endif
    }

#ifdef __vita__
    namespace {
        struct AsyncVisThread {
            SDL_Thread* thread = nullptr;
            SDL_sem* startSem = nullptr;
            SDL_sem* doneSem = nullptr;
            SceneRenderer* renderer = nullptr;
        };
        AsyncVisThread asyncVisThread;
    }

    void SceneRenderer::beginAsyncOcclusion(ULevel* level, const Vector& location, const Rotator& rotation, float fov)
    {
        if (!level || levelData.level != level || !levelData.model || levelData.model->nodes.empty() || frameWidth <= 0 || frameHeight <= 0 || renderMode == RenderMode::Wireframe) {
            return;
        }
        if (asyncVis.active) {
            if (SDL_SemTryWait(asyncVisThread.doneSem) != 0) {
                // Worker is still computing a recent frame; do not block Core 0!
                return;
            }
            asyncVis.active = false;
        }
        viewAspect = static_cast<float>(frameWidth) / static_cast<float>(frameHeight);
        // Use a +16 deg guard-band FOV (on top of asyncVisThread's 1.25x frustum margin) to prevent pop-in during turning
        View view = makeView(location, rotation, std::min(fov + 16.0f, 122.0f), sceneNearPlane);
        view.zoneMask = visibleZones(pointZone(location));
        if (asyncVis.ready && asyncVis.result && asyncVis.model == levelData.model && asyncVis.zoneMask == view.zoneMask) {
            float movedSq = (view.location - asyncVis.eye).sizeSquared();
            float dotFwd = view.axes.xAxis.dot(asyncVis.fwd);
            // Only skip async recompute when camera is essentially stationary
            if (movedSq < 3.0f * 3.0f && dotFwd > 0.999f) {
                return;
            }
        }
        asyncVis.model = levelData.model;
        asyncVis.zoneMask = view.zoneMask;
        asyncVis.eye = view.location;
        asyncVis.fwd = view.axes.xAxis;
        asyncVis.view = view;
        asyncVis.vpW = frameWidth;
        asyncVis.vpH = frameHeight;
        asyncVis.ready = false;

        if (!asyncVisThread.thread) {
            asyncVisThread.startSem = SDL_CreateSemaphore(0);
            asyncVisThread.doneSem = SDL_CreateSemaphore(0);
            asyncVisThread.renderer = this;
            auto entry = [](void* arg) -> int {
                AsyncVisThread* ctx = static_cast<AsyncVisThread*>(arg);
                // Prefer 4th core (0x80000 via CapUnlocker) so asyncVis never contends with main thread (Core 0); fall back to Core 2 (0x40000)
                if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, 0x80000) < 0) {
                    sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, 0x40000);
                }
                std::vector<ScreenPoint> pendingPts;
                std::vector<int32_t> pendingCnts;
                std::vector<std::pair<int32_t, int32_t>> stack;
                std::vector<std::vector<std::array<int32_t, 4>>> asyncBatchRanges;
                std::vector<int32_t> asyncTouched;
                pendingPts.reserve(256);
                pendingCnts.reserve(32);
                stack.reserve(256);
                asyncTouched.reserve(256);
                while (true) {
                    SDL_SemWait(ctx->startSem);
                    SceneRenderer* self = ctx->renderer;
                    AsyncVisState& st = self->asyncVis;
                    UModel* model = st.model;
                    const View& v = st.view;
                    static std::shared_ptr<ViewVisibility> pool[3];
                    static int poolIdx = 0;
                    int chosen = -1;
                    for (int attempt = 0; attempt < 3; attempt++) {
                        int idx = (poolIdx + attempt) % 3;
                        if (!pool[idx] || pool[idx].use_count() <= 1) {
                            chosen = idx;
                            break;
                        }
                    }
                    if (chosen < 0) {
                        chosen = poolIdx;
                        pool[chosen].reset();
                    }
                    poolIdx = (chosen + 1) % 3;
                    if (!pool[chosen]) {
                        pool[chosen] = std::make_shared<ViewVisibility>();
                        pool[chosen]->nodes.reserve(4096);
                        pool[chosen]->nodeSurfs.reserve(4096);
                        pool[chosen]->nodeSequence.reserve(4096);
                        pool[chosen]->leaves.reserve(1024);
                        pool[chosen]->culled.reserve(1024);
                        pool[chosen]->backdropSpans.reserve(256);
                        pool[chosen]->opaqueBatches.reserve(256);
                        pool[chosen]->opaqueFirsts.reserve(1024);
                        pool[chosen]->opaqueCounts.reserve(1024);
                        pool[chosen]->translucentSurfaces.reserve(64);
                    }
                    std::shared_ptr<ViewVisibility>& vis = pool[chosen];
                    vis->nodes.clear();
                    vis->nodeSurfs.clear();
                    vis->nodeSequence.clear();
                    vis->leaves.clear();
                    vis->culled.clear();
                    vis->backdropSpans.clear();
                    vis->prebuiltValid = false;
                    vis->opaqueBatches.clear();
                    vis->opaqueFirsts.clear();
                    vis->opaqueCounts.clear();
                    vis->translucentSurfaces.clear();
                    vis->mirrorSpans.resize(self->levelData.mirrors.size());
                    for (auto& ms : vis->mirrorSpans) {
                        ms.clear();
                    }
                    int32_t spanW = std::max(st.vpW / 12, 1);
                    int32_t spanH = std::max(st.vpH / 12, 1);
                    st.spans.reset(spanW, spanH);
                    const Vector& eye = v.location;
                    const Coords& axes = v.axes;
                    float halfW = static_cast<float>(spanW) * 0.5f;
                    float halfH = static_cast<float>(spanH) * 0.5f;
                    // Wider frustum (25% guard) to absorb 1-2 frames of camera movement/turning without pop-in
                    float tanW = v.tanHalfWidth * 1.25f;
                    float tanH = v.tanHalfHeight * 1.25f;
                    float scaleX = halfW / tanW;
                    float scaleY = halfH / tanH;
                    std::array<Plane, 5> planes;
                    planes[0] = { axes.xAxis.x, axes.xAxis.y, axes.xAxis.z, -axes.xAxis.dot(eye + axes.xAxis * sceneNearPlane) };
                    Vector n1 = axes.xAxis * tanW - axes.yAxis;
                    planes[1] = { n1.x, n1.y, n1.z, -n1.dot(eye) };
                    Vector n2 = axes.xAxis * tanW + axes.yAxis;
                    planes[2] = { n2.x, n2.y, n2.z, -n2.dot(eye) };
                    Vector n3 = axes.xAxis * tanH - axes.zAxis;
                    planes[3] = { n3.x, n3.y, n3.z, -n3.dot(eye) };
                    Vector n4 = axes.xAxis * tanH + axes.zAxis;
                    planes[4] = { n4.x, n4.y, n4.z, -n4.dot(eye) };
                    auto distP = [](const Plane& pl, const Vector& pt) {
                        return pl.x * pt.x + pl.y * pt.y + pl.z * pt.z + pl.w;
                    };
                    auto proj = [&](const Vector& pt) {
                        Vector d = pt - eye;
                        float invF = 1.0f / d.dot(axes.xAxis);
                        return ScreenPoint { halfW + d.dot(axes.yAxis) * invF * scaleX, halfH - d.dot(axes.zAxis) * invF * scaleY };
                    };
                    int32_t occPolys = 0;
                    auto boxVis = [&](const BoundingBox& box, bool testSpans) {
                        for (int32_t p = 0; p < 5; p++) {
                            const Plane& pl = planes[static_cast<size_t>(p)];
                            float px = pl.x >= 0.0f ? box.max.x : box.min.x;
                            float py = pl.y >= 0.0f ? box.max.y : box.min.y;
                            float pz = pl.z >= 0.0f ? box.max.z : box.min.z;
                            if (pl.x * px + pl.y * py + pl.z * pz + pl.w < 0.0f) {
                                return false;
                            }
                        }
                        if (!testSpans || occPolys == 0) {
                            return true;
                        }
                        float left = std::numeric_limits<float>::max();
                        float right = std::numeric_limits<float>::lowest();
                        float top = std::numeric_limits<float>::max();
                        float bottom = std::numeric_limits<float>::lowest();
                        for (int32_t c = 0; c < 8; c++) {
                            Vector corner { (c & 1) ? box.max.x : box.min.x, (c & 2) ? box.max.y : box.min.y, (c & 4) ? box.max.z : box.min.z };
                            Vector d = corner - eye;
                            float fwd = d.dot(axes.xAxis);
                            if (fwd < sceneNearPlane) {
                                return st.spans.rectVisible(0, 0, spanW, spanH);
                            }
                            float invF = 1.0f / fwd;
                            float sx = halfW + d.dot(axes.yAxis) * invF * scaleX;
                            float sy = halfH - d.dot(axes.zAxis) * invF * scaleY;
                            left = std::min(left, sx);
                            right = std::max(right, sx);
                            top = std::min(top, sy);
                            bottom = std::max(bottom, sy);
                        }
                        left = std::clamp(left, -1.0f, static_cast<float>(spanW) + 1.0f);
                        right = std::clamp(right, -1.0f, static_cast<float>(spanW) + 1.0f);
                        top = std::clamp(top, -1.0f, static_cast<float>(spanH) + 1.0f);
                        bottom = std::clamp(bottom, -1.0f, static_cast<float>(spanH) + 1.0f);
                        return st.spans.rectVisible(static_cast<int32_t>(std::floor(left)) - 1, static_cast<int32_t>(std::floor(top)) - 1, static_cast<int32_t>(std::ceil(right)) + 1, static_cast<int32_t>(std::ceil(bottom)) + 1);
                    };
                    const std::vector<BspNode>& nodes = model->nodes;
                    int32_t sequence = 0;
                    Vector clipA[64], clipB[64];
                    ScreenPoint screen[64];
                    pendingPts.clear();
                    pendingCnts.clear();
                    stack.clear();
                    stack.emplace_back(0, 0);
                    while (!stack.empty() && !st.spans.full()) {
                        auto [index, stage] = stack.back();
                        stack.pop_back();
                        const BspNode& node = nodes[static_cast<size_t>(index)];
                        bool front = node.plane.x * eye.x + node.plane.y * eye.y + node.plane.z * eye.z - node.plane.w > 0;
                        if (stage == 0) {
                            bool zoneHidden = v.zoneMask != ~0ull && node.zoneMask && !(node.zoneMask & v.zoneMask);
                            bool hasChildren = (node.front > 0 || node.back > 0);
                            if (zoneHidden || (node.renderBound >= 0 && static_cast<size_t>(node.renderBound) < model->nodeBounds.size() && model->nodeBounds[static_cast<size_t>(node.renderBound)].valid && !boxVis(model->nodeBounds[static_cast<size_t>(node.renderBound)], hasChildren))) {
                                vis->culled.emplace_back(index, sequence++);
                                continue;
                            }
                            stack.emplace_back(index, 1);
                            int32_t nearChild = front ? node.front : node.back;
                            if (nearChild > 0) {
                                stack.emplace_back(nearChild, 0);
                            } else {
                                int32_t leaf = node.leaf[front ? 1 : 0];
                                if (leaf >= 0 && static_cast<size_t>(leaf) < model->leaves.size()) {
                                    vis->leaves.emplace_back(leaf, sequence);
                                }
                                sequence++;
                            }
                            continue;
                        }
                        pendingPts.clear();
                        pendingCnts.clear();
                        for (int32_t plane = index; plane >= 0 && static_cast<size_t>(plane) < nodes.size();) {
                            const BspNode& pn = nodes[static_cast<size_t>(plane)];
                            if (pn.numVertices >= 3 && pn.surf >= 0 && static_cast<size_t>(pn.surf) < self->levelData.surfFlags.size()) {
                                uint32_t flags = self->levelData.surfFlags[static_cast<size_t>(pn.surf)];
                                float side = pn.plane.x * eye.x + pn.plane.y * eye.y + pn.plane.z * eye.z - pn.plane.w;
                                bool twoSided = (flags & (PF_TwoSided | PF_Portal)) != 0;
                                if (side >= -1.0f || twoSided) {
                                    bool drawn = false;
                                    for (int32_t e = self->levelData.nodeEmitStart[static_cast<size_t>(plane)]; e < self->levelData.nodeEmitStart[static_cast<size_t>(plane) + 1]; e++) {
                                        if (v.zoneMask & (1ull << (self->levelData.batches[static_cast<size_t>(self->levelData.nodeEmits[static_cast<size_t>(e)].batch)].zone & 63))) {
                                            drawn = true;
                                            break;
                                        }
                                    }
                                    if (drawn) {
                                        int32_t mirror = (flags & PF_Mirrored) ? self->levelData.nodeMirror[static_cast<size_t>(plane)] : -1;
                                        bool backdrop = (flags & PF_FakeBackdrop) && self->levelData.hasBackdrop;
                                        bool occluder = backdrop || !(flags & (PF_Masked | PF_Translucent | PF_Modulated | PF_Invisible | PF_Portal));
                                        const Vector& firstPt = model->points[static_cast<size_t>(model->verts[static_cast<size_t>(pn.vertPool)].vertex)];
                                        bool tooFar = !backdrop && mirror < 0 && (firstPt - eye).sizeSquared() > 1200.0f * 1200.0f;
                                        // Parent BSP node AABB already passed frustum + SpanBuffer test; skip per-polygon clip/project for far or non-occluder polys
                                        if (!backdrop && mirror < 0 && (!occluder || tooFar || occPolys >= 128)) {
                                            vis->nodes.push_back(plane);
                                            vis->nodeSurfs.push_back(pn.surf);
                                            vis->nodeSequence.push_back(sequence++);
                                        } else {
                                            int32_t count = std::min<int32_t>(pn.numVertices, 32);
                                            bool needNear = false;
                                            bool allBehind = true;
                                            for (int32_t i = 0; i < count; i++) {
                                                const Vector& pt = model->points[static_cast<size_t>(model->verts[static_cast<size_t>(pn.vertPool + i)].vertex)];
                                                clipA[i] = pt;
                                                if (distP(planes[0], pt) < 0.0f) {
                                                    needNear = true;
                                                } else {
                                                    allBehind = false;
                                                }
                                            }
                                            if (!allBehind) {
                                                Vector* input = clipA;
                                                if (needNear) {
                                                    int32_t prod = 0;
                                                    for (int32_t i = 0; i < count; i++) {
                                                        const Vector& a = clipA[i];
                                                        const Vector& b = clipA[(i + 1) % count];
                                                        float da = distP(planes[0], a);
                                                        float db = distP(planes[0], b);
                                                        if (da >= 0.0f) {
                                                            clipB[prod++] = a;
                                                        }
                                                        if ((da >= 0.0f) != (db >= 0.0f) && prod < 63) {
                                                            clipB[prod++] = a + (b - a) * (da / (da - db));
                                                        }
                                                    }
                                                    input = clipB;
                                                    count = prod;
                                                }
                                                if (count >= 3) {
                                                    float minX = std::numeric_limits<float>::max();
                                                    float maxX = std::numeric_limits<float>::lowest();
                                                    float minY = std::numeric_limits<float>::max();
                                                    float maxY = std::numeric_limits<float>::lowest();
                                                    for (int32_t i = 0; i < count; i++) {
                                                        screen[i] = proj(input[i]);
                                                        minX = std::min(minX, screen[i].x);
                                                        maxX = std::max(maxX, screen[i].x);
                                                        minY = std::min(minY, screen[i].y);
                                                        maxY = std::max(maxY, screen[i].y);
                                                    }
                                                    if (!(maxX < 0.0f || minX > static_cast<float>(spanW) || maxY < 0.0f || minY > static_cast<float>(spanH))) {
                                                        bool visible = true;
                                                        if (mirror >= 0 || backdrop) {
                                                            st.scratchSpans.clear();
                                                            visible = st.spans.polygonVisible(screen, count, &st.scratchSpans);
                                                            if (visible) {
                                                                if (mirror >= 0 && static_cast<size_t>(mirror) < vis->mirrorSpans.size()) {
                                                                    auto& target = vis->mirrorSpans[static_cast<size_t>(mirror)];
                                                                    target.insert(target.end(), st.scratchSpans.begin(), st.scratchSpans.end());
                                                                } else if (backdrop) {
                                                                    vis->backdropSpans.insert(vis->backdropSpans.end(), st.scratchSpans.begin(), st.scratchSpans.end());
                                                                }
                                                            }
                                                        } else if (occPolys > 0) {
                                                            visible = st.spans.rectVisible(static_cast<int32_t>(std::floor(minX)) - 1, static_cast<int32_t>(std::floor(minY)) - 1, static_cast<int32_t>(std::ceil(maxX)) + 1, static_cast<int32_t>(std::ceil(maxY)) + 1);
                                                        }
                                                        if (visible) {
                                                            vis->nodes.push_back(plane);
                                                            vis->nodeSurfs.push_back(pn.surf);
                                                            vis->nodeSequence.push_back(sequence++);
                                                            if (occluder && !tooFar && (side > 0 || twoSided) && (maxY - minY >= 4.0f) && (maxX - minX >= 4.0f)) {
                                                                pendingCnts.push_back(count);
                                                                pendingPts.insert(pendingPts.end(), screen, screen + count);
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            int32_t next = pn.iPlane;
                            if (next == plane) {
                                break;
                            }
                            plane = next;
                        }
                        size_t offset = 0;
                        for (int32_t cnt : pendingCnts) {
                            st.spans.occlude(pendingPts.data() + offset, cnt);
                            occPolys++;
                            offset += static_cast<size_t>(cnt);
                        }
                        int32_t farChild = front ? node.back : node.front;
                        if (farChild > 0) {
                            stack.emplace_back(farChild, 0);
                        } else {
                            int32_t leaf = node.leaf[front ? 0 : 1];
                            if (leaf >= 0 && static_cast<size_t>(leaf) < model->leaves.size()) {
                                vis->leaves.emplace_back(leaf, sequence);
                            }
                            sequence++;
                        }
                    }
                    vis->endSequence = sequence;
                    // Build sorted & gap-merged BSP batch ranges + translucent surfaces on this worker core so Core 0 never sorts or gathers!
                    const size_t batchCount = self->levelData.batches.size();
                    if (asyncBatchRanges.size() < batchCount) {
                        asyncBatchRanges.resize(batchCount);
                    }
                    asyncTouched.clear();
                    for (size_t i = 0; i < vis->nodes.size(); i++) {
                        int32_t node = vis->nodes[i];
                        int32_t order = -vis->nodeSequence[i];
                        int32_t eEnd = self->levelData.nodeEmitStart[static_cast<size_t>(node) + 1];
                        for (int32_t e = self->levelData.nodeEmitStart[static_cast<size_t>(node)]; e < eEnd; e++) {
                            const NodeEmit& emit = self->levelData.nodeEmits[static_cast<size_t>(e)];
                            auto& ranges = asyncBatchRanges[static_cast<size_t>(emit.batch)];
                            if (ranges.empty()) {
                                asyncTouched.push_back(emit.batch);
                            }
                            ranges.push_back({ emit.first, emit.count, node, order });
                        }
                    }
                    const bool skyActive = self->levelData.hasBackdrop;
                    for (int32_t idx : asyncTouched) {
                        auto& ranges = asyncBatchRanges[static_cast<size_t>(idx)];
                        const Batch& batch = self->levelData.batches[static_cast<size_t>(idx)];
                        if (v.zoneMask & (1ull << (batch.zone & 63))) {
                            std::sort(ranges.begin(), ranges.end(), [](const std::array<int32_t, 4>& a, const std::array<int32_t, 4>& b) {
                                return a[0] < b[0];
                            });
                            if (isTranslucentFlags(batch.polyFlags)) {
                                if (!((batch.polyFlags & PF_FakeBackdrop) && skyActive)) {
                                    for (const auto& r : ranges) {
                                        vis->translucentSurfaces.push_back({ r[3], &batch, r[0], r[1], r[2] });
                                    }
                                }
                            } else {
                                bool isMirror = (batch.polyFlags & PF_Mirrored) != 0;
                                bool canMerge = !(batch.polyFlags & (PF_Mirrored | PF_FakeBackdrop));
                                int32_t maxGap = canMerge ? 512 : 0;
                                int32_t rangeOffset = static_cast<int32_t>(vis->opaqueFirsts.size());
                                for (const auto& r : ranges) {
                                    int32_t first = r[0];
                                    int32_t count = r[1];
                                    if (static_cast<int32_t>(vis->opaqueFirsts.size()) > rangeOffset) {
                                        int32_t prevEnd = vis->opaqueFirsts.back() + vis->opaqueCounts.back();
                                        if (first <= prevEnd + maxGap) {
                                            int32_t newEnd = std::max(prevEnd, first + count);
                                            vis->opaqueCounts.back() = newEnd - vis->opaqueFirsts.back();
                                            continue;
                                        }
                                    }
                                    vis->opaqueFirsts.push_back(first);
                                    vis->opaqueCounts.push_back(count);
                                }
                                int32_t rangeCount = static_cast<int32_t>(vis->opaqueFirsts.size()) - rangeOffset;
                                if (rangeCount > 0) {
                                    vis->opaqueBatches.push_back({ idx, rangeOffset, rangeCount, isMirror });
                                }
                            }
                        }
                        ranges.clear();
                    }
                    if (!vis->translucentSurfaces.empty()) {
                        std::stable_sort(vis->translucentSurfaces.begin(), vis->translucentSurfaces.end(), [](const TranslucentSurface& a, const TranslucentSurface& b) {
                            return a.order < b.order;
                        });
                    }
                    vis->prebuiltZoneMask = v.zoneMask;
                    vis->prebuiltValid = true;
                    static uint64_t nextVisGen = 1;
                    vis->generation = nextVisGen++;
                    st.result = vis;
                    st.ready = true;
                    SDL_SemPost(ctx->doneSem);
                }
                return 0;
            };
            asyncVisThread.thread = SDL_CreateThread(entry, "vis_core0", &asyncVisThread);
        }
        if (asyncVisThread.thread) {
            asyncVis.active = true;
            SDL_SemPost(asyncVisThread.startSem);
        }
    }

    void SceneRenderer::waitAsyncOcclusion()
    {
        if (asyncVis.active) {
            SDL_SemWait(asyncVisThread.doneSem);
            asyncVis.active = false;
        }
    }

    bool SceneRenderer::nearDynamicLight(const Vector& pos) const
    {
        for (const DynamicLight& dl : dynamicLights) {
            float r = dl.radius + 96.0f;
            if ((pos - dl.location).sizeSquared() <= r * r) {
                return true;
            }
        }
        return false;
    }

    void SceneRenderer::buildPrebuiltVisibility(ViewVisibility& vis, uint64_t zoneMask)
    {
        if (!levelData.model) {
            return;
        }
        vis.opaqueBatches.clear();
        vis.opaqueFirsts.clear();
        vis.opaqueCounts.clear();
        vis.translucentSurfaces.clear();
        const size_t batchCount = levelData.batches.size();
        static std::vector<std::vector<std::array<int32_t, 4>>> portalRanges;
        static std::vector<int32_t> portalTouched;
        if (portalRanges.size() < batchCount) {
            portalRanges.resize(batchCount);
        }
        portalTouched.clear();
        for (size_t i = 0; i < vis.nodes.size(); i++) {
            int32_t node = vis.nodes[i];
            int32_t order = -vis.nodeSequence[i];
            int32_t eEnd = levelData.nodeEmitStart[static_cast<size_t>(node) + 1];
            for (int32_t e = levelData.nodeEmitStart[static_cast<size_t>(node)]; e < eEnd; e++) {
                const NodeEmit& emit = levelData.nodeEmits[static_cast<size_t>(e)];
                auto& ranges = portalRanges[static_cast<size_t>(emit.batch)];
                if (ranges.empty()) {
                    portalTouched.push_back(emit.batch);
                }
                ranges.push_back({ emit.first, emit.count, node, order });
            }
        }
        const bool skyActive = levelData.hasBackdrop;
        for (int32_t idx : portalTouched) {
            auto& ranges = portalRanges[static_cast<size_t>(idx)];
            const Batch& batch = levelData.batches[static_cast<size_t>(idx)];
            if (zoneMask & (1ull << (batch.zone & 63))) {
                std::sort(ranges.begin(), ranges.end(), [](const std::array<int32_t, 4>& a, const std::array<int32_t, 4>& b) {
                    return a[0] < b[0];
                });
                if (isTranslucentFlags(batch.polyFlags)) {
                    if (!((batch.polyFlags & PF_FakeBackdrop) && skyActive)) {
                        for (const auto& r : ranges) {
                            vis.translucentSurfaces.push_back({ r[3], &batch, r[0], r[1], r[2] });
                        }
                    }
                } else {
                    bool isMirror = (batch.polyFlags & PF_Mirrored) != 0;
                    bool canMerge = !(batch.polyFlags & (PF_Mirrored | PF_FakeBackdrop));
                    int32_t maxGap = canMerge ? 512 : 0;
                    int32_t rangeOffset = static_cast<int32_t>(vis.opaqueFirsts.size());
                    for (const auto& r : ranges) {
                        int32_t first = r[0];
                        int32_t count = r[1];
                        if (static_cast<int32_t>(vis.opaqueFirsts.size()) > rangeOffset) {
                            int32_t prevEnd = vis.opaqueFirsts.back() + vis.opaqueCounts.back();
                            if (first <= prevEnd + maxGap) {
                                int32_t newEnd = std::max(prevEnd, first + count);
                                vis.opaqueCounts.back() = newEnd - vis.opaqueFirsts.back();
                                continue;
                            }
                        }
                        vis.opaqueFirsts.push_back(first);
                        vis.opaqueCounts.push_back(count);
                    }
                    int32_t rangeCount = static_cast<int32_t>(vis.opaqueFirsts.size()) - rangeOffset;
                    if (rangeCount > 0) {
                        vis.opaqueBatches.push_back({ idx, rangeOffset, rangeCount, isMirror });
                    }
                }
            }
            ranges.clear();
        }
        if (!vis.translucentSurfaces.empty()) {
            std::stable_sort(vis.translucentSurfaces.begin(), vis.translucentSurfaces.end(), [](const TranslucentSurface& a, const TranslucentSurface& b) {
                return a.order < b.order;
            });
        }
        vis.prebuiltZoneMask = zoneMask;
        vis.prebuiltValid = true;
    }
#endif

    void SceneRenderer::drawScene(ULevel* level, const std::vector<UObject*>& actors, const Vector& location, const Rotator& rotation, float fov, UObject* viewActor)
    {
        device->flushCanvas();
#ifdef __vita__
        auto tBeg0 = std::chrono::steady_clock::now();
#endif
        device->beginScene(frameWidth, frameHeight, options.multisample, renderMode == RenderMode::Textured ? options.ambientOcclusion : OcclusionQuality::Off);
#ifdef __vita__
        vitaProf.beginEndMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tBeg0).count();
#endif
        drawSceneRect(level, actors, location, rotation, fov, viewActor, 0, 0, frameWidth, frameHeight);
#ifdef __vita__
        auto tEnd0 = std::chrono::steady_clock::now();
#endif
        device->endScene(frameWidth, frameHeight, options.fxaa);
#ifdef __vita__
        vitaProf.beginEndMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tEnd0).count();
#endif
        device->setDepthWrite(true);
        device->clear(false, true, 1.0f);
        device->useShader();
    }

    void SceneRenderer::drawSceneRect(ULevel* level, const std::vector<UObject*>& actors, const Vector& location, const Rotator& rotation, float fov, UObject* viewActor, int x, int y, int width, int height)
    {
        device->flushCanvas();
        if (!level || width <= 0 || height <= 0) {
            return;
        }
        if (levelData.level != level) {
            buildLevel(level, actors);
        }
        bool fullFrame = x == 0 && y == 0 && width == frameWidth && height == frameHeight;
        sceneFrame++;
#ifdef __vita__
        if (fullFrame) {
            auto tLights0 = std::chrono::steady_clock::now();
            static size_t vitaLastLightsActorCount = 0;
            static ULevel* vitaLightsLevel = nullptr;
            if (lights.empty() || vitaLightsLevel != levelData.level || (sceneFrame & 63u) == 11u) {
                collectLights(actors);
                vitaLastLightsActorCount = actors.size();
                vitaLightsLevel = levelData.level;
            } else {
                // Prune any destroyed lights in O(|lights|) instead of rescanning all 2500 actors when compact() shrinks actors
                size_t write = 0;
                nonStaticLights.clear();
                for (size_t i = 0; i < lights.size(); i++) {
                    UObject* l = lights[i];
                    if (l && !l->destroyed) {
                        if (write != i) {
                            lights[write] = l;
                            lightPrepared[write] = lightPrepared[i];
                            lightColors[write] = lightColors[i];
                            lightIndex[l] = write;
                        }
                        // Keep moving/dynamic lights (e.g. player flashlight AugLight) live every frame!
                        if (l->data && (!actor::bStatic(l) || actor::bDynamicLight(l))) {
                            if (!actor::bStatic(l)) {
                                nonStaticLights.push_back(l);
                            }
                            lightPrepared[write] = prepareLight(l, actor::Location(l));
                            lightColors[write] = lightColor(l, static_cast<float>(time));
                        }
                        write++;
                    } else if (l) {
                        lightIndex.erase(l);
                    }
                }
                if (write != lights.size()) {
                    lights.resize(write);
                    lightPrepared.resize(write);
                    lightColors.resize(write);
                }
                size_t startScan = actors.size() > vitaLastLightsActorCount ? vitaLastLightsActorCount : (actors.size() > 32 ? actors.size() - 32 : 0);
                for (size_t i = startScan; i < actors.size(); i++) {
                    UObject* actor = actors[i];
                    if (isLightSource(actor) && lightIndex.find(actor) == lightIndex.end()) {
                        lightIndex[actor] = lights.size();
                        lights.push_back(actor);
                        if (!actor::bStatic(actor)) {
                            nonStaticLights.push_back(actor);
                        }
                        lightPrepared.push_back(prepareLight(actor, actor::Location(actor)));
                        lightColors.push_back(lightColor(actor, static_cast<float>(time)));
                    }
                }
                vitaLastLightsActorCount = actors.size();
            }
            collectDynamicLights(location);
            vitaProf.lightsMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tLights0).count();
        }
#else
        collectLights(actors);
        collectDynamicLights(location);
#endif
        int bottom = frameHeight - y - height;
        device->setViewport(x, bottom, width, height);
        viewAspect = static_cast<float>(width) / static_cast<float>(height);
        if (!fullFrame) {
            device->enableScissor(x, bottom, width, height);
            device->setDepthWrite(true);
            device->clear(true, true, 1.0f);
        }

        viewportWidth = width;
        viewportHeight = height;
        View view = makeView(location, rotation, fov, sceneNearPlane);
        bool wireframe = renderMode == RenderMode::Wireframe;
        view.zoneMask = wireframe ? ~0ull : visibleZones(pointZone(location));
        if (levelData.model && levelData.levelInfo) {
            for (size_t zone = 0; zone < levelData.model->zones.size(); zone++) {
                if (view.zoneMask & (1ull << (zone & 63))) {
                    levelData.model->zones[zone].lastRenderTime = levelinfo::TimeSeconds(levelData.levelInfo);
                }
            }
        }
        view.fog = true;
#ifdef __vita__
        view.isPortal = !fullFrame;
#endif
#ifndef __vita__
        collectMoverMirrors(actors);
#endif
        if (!wireframe) {
#ifdef __vita__
            auto tVis0 = fullFrame ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
            bool usedAsync = false;
            if (fullFrame) {
                // Non-blocking poll of asyncVisThread: if done, adopt fresh result; if still running, reuse previous frame's cache within guard band!
                if (asyncVis.active && SDL_SemTryWait(asyncVisThread.doneSem) == 0) {
                    asyncVis.active = false;
                }
                if (!asyncVis.active && asyncVis.ready && asyncVis.result && asyncVis.model == levelData.model && asyncVis.zoneMask == view.zoneMask
                    && (view.location - asyncVis.eye).sizeSquared() < 56.0f * 56.0f
                    && view.axes.xAxis.dot(asyncVis.fwd) > 0.91f) {
                    view.visibility = asyncVis.result;
                    vitaVisCache.model = levelData.model;
                    vitaVisCache.zoneMask = view.zoneMask;
                    vitaVisCache.eye = asyncVis.eye;
                    vitaVisCache.fwd = asyncVis.fwd;
                    vitaVisCache.right = view.axes.yAxis;
                    vitaVisCache.visibility = asyncVis.result;
                    usedAsync = true;
                } else if (asyncVis.active && vitaVisCache.visibility && vitaVisCache.model == levelData.model && vitaVisCache.zoneMask == view.zoneMask
                    && (view.location - vitaVisCache.eye).sizeSquared() < 72.0f * 72.0f
                    && view.axes.xAxis.dot(vitaVisCache.fwd) > 0.90f) {
                    view.visibility = vitaVisCache.visibility;
                    usedAsync = true;
                } else {
                    waitAsyncOcclusion();
                    if (asyncVis.ready && asyncVis.result && asyncVis.model == levelData.model && asyncVis.zoneMask == view.zoneMask
                        && (view.location - asyncVis.eye).sizeSquared() < 56.0f * 56.0f
                        && view.axes.xAxis.dot(asyncVis.fwd) > 0.91f) {
                        view.visibility = asyncVis.result;
                        vitaVisCache.model = levelData.model;
                        vitaVisCache.zoneMask = view.zoneMask;
                        vitaVisCache.eye = asyncVis.eye;
                        vitaVisCache.fwd = asyncVis.fwd;
                        vitaVisCache.right = view.axes.yAxis;
                        vitaVisCache.visibility = asyncVis.result;
                        usedAsync = true;
                    }
                }
            } else {
                // Security terminal / inset camera portal: reuse cached prebuilt visibility (cameras are static or slow-panning)
                for (int i = 0; i < 4; i++) {
                    VitaVisCache& pc = portalVisCache[i];
                    if (pc.visibility && pc.model == levelData.model && pc.zoneMask == view.zoneMask
                        && (view.location - pc.eye).sizeSquared() < 16.0f * 16.0f
                        && view.axes.xAxis.dot(pc.fwd) > 0.985f) {
                        view.visibility = pc.visibility;
                        usedAsync = true;
                        break;
                    }
                }
            }
            if (!usedAsync) {
                if (!fullFrame) {
                    // Use slightly wider FOV (+10 deg) so slow-panning security cameras hit the portal cache for many frames
                    View wideView = makeView(location, rotation, std::min(fov + 10.0f, 115.0f), sceneNearPlane);
                    wideView.zoneMask = view.zoneMask;
                    occludeView(wideView, nullptr);
                    if (wideView.visibility) {
                        static uint64_t nextPortalGen = 1000000;
                        wideView.visibility->generation = nextPortalGen++;
                        buildPrebuiltVisibility(*wideView.visibility, view.zoneMask);
                        view.visibility = wideView.visibility;
                        VitaVisCache& pc = portalVisCache[portalVisNext];
                        portalVisNext = (portalVisNext + 1) & 3;
                        pc.model = levelData.model;
                        pc.zoneMask = view.zoneMask;
                        pc.eye = view.location;
                        pc.fwd = view.axes.xAxis;
                        pc.visibility = view.visibility;
                    }
                } else {
                    occludeView(view, nullptr);
                }
            }
            if (fullFrame) {
                vitaProf.visMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tVis0).count();
            }
#else
            occludeView(view, nullptr);
#endif
        }
#ifdef __vita__
        auto tSky0 = fullFrame ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
        if (levelData.hasBackdrop && !wireframe && fullFrame) {
            drawSky(view, actors, viewActor);
            device->setDepthWrite(true);
            device->clear(false, true, 1.0f);
        }
        if (fullFrame) {
            vitaProf.skyMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tSky0).count();
            vitaMirrorsDrawnThisFrame = 0;
            auto tMir0 = std::chrono::steady_clock::now();
            if ((!levelData.mirrors.empty() || !moverMirrors.empty()) && !wireframe) {
                drawMirrors(view, actors);
                if (vitaMirrorsDrawnThisFrame > 0) {
                    device->setDepthWrite(true);
                    device->clear(false, true, 1.0f);
                }
            }
            vitaProf.mirrorsMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tMir0).count();
            collectVolumetrics(view);
        }
#else
        if (levelData.hasBackdrop && !wireframe) {
            drawSky(view, actors, viewActor);
            device->setDepthWrite(true);
            device->clear(false, true, 1.0f);
        }
        if ((!levelData.mirrors.empty() || !moverMirrors.empty()) && !wireframe) {
            drawMirrors(view, actors);
            device->setDepthWrite(true);
            device->clear(false, true, 1.0f);
        }
        collectVolumetrics(view);
#endif
        if (wireframe) {
            drawWireframe(view, actors, viewActor);
        } else {
            device->beginOcclusion();
            drawFrameContent(view, actors, viewActor, fullFrame);
#ifdef __vita__
            if (fullFrame) {
                auto tCor0 = std::chrono::steady_clock::now();
                drawCoronas(view, x, y, width, height);
                vitaProf.coronasMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tCor0).count();
            }
#else
            drawCoronas(view, x, y, width, height);
#endif
        }
#ifdef __vita__
        if (fullFrame) {
            if ((sceneFrame % 300) == 0 && sceneFrame > 0) {
                for (auto it = meshDrawCaches.begin(); it != meshDrawCaches.end();) {
                    UObject* a = std::get<0>(it->first);
                    if (!a || a->destroyed || (sceneFrame - it->second.cachedFrame > 300)) {
                        releaseMeshCacheVbos(it->second);
                        it = meshDrawCaches.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto it = poseCaches.begin(); it != poseCaches.end();) {
                    if (!it->first.first || it->first.first->destroyed) {
                        it = poseCaches.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto it = actorLightCache.begin(); it != actorLightCache.end();) {
                    if (!it->first || it->first->destroyed) {
                        it = actorLightCache.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto it = decalCaches.begin(); it != decalCaches.end();) {
                    if (!it->first || it->first->destroyed || (sceneFrame - it->second.lastFrame > 300)) {
                        it = decalCaches.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto it = brushDrawCaches.begin(); it != brushDrawCaches.end();) {
                    if (!it->first || it->first->destroyed) {
                        it = brushDrawCaches.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            vitaProf.frames++;
            if (vitaProf.frames >= 60) {
                double inv = 1.0 / static_cast<double>(vitaProf.frames);
                vitaRenderLog("[SceneRenderer] avg(60f): lights=%.1fms vis=%.1fms sky=%.1fms(a=%d) mir=%.1fms cor=%.1fms be=%.1fms world=%.1fms(g=%.1f) actors=%.1fms trans=%.1fms(s=%d i=%d fog=%.1f) (cull=%.1f setup=%.1f work=%.1f draw=%.1f[gpuS=%.1f mw=%.1f(h=%.1f m=%.1f max=%.1f:%s) br=%.1f sp=%.1f] flush=%.1f[dec=%.1f] n=%d hit=%d miss=%d)\n",
                    vitaProf.lightsMs * inv, vitaProf.visMs * inv, vitaProf.skyMs * inv, vitaProf.skyActorsCount / vitaProf.frames,
                    vitaProf.mirrorsMs * inv, vitaProf.coronasMs * inv, vitaProf.beginEndMs * inv,
                    vitaProf.worldMs * inv, vitaProf.worldGatherMs * inv, vitaProf.actorsMs * inv, vitaProf.transMs * inv,
                    vitaProf.transSurfs / vitaProf.frames, vitaProf.transItems / vitaProf.frames, vitaProf.fogMs * inv,
                    vitaProf.actorCullMs * inv, vitaProf.preposeSetupMs * inv, vitaProf.preposeWorkMs * inv,
                    vitaProf.actorDrawMs * inv, vitaProf.drawGpuStaticMs * inv, vitaProf.drawMeshWithMs * inv,
                    vitaProf.drawMeshWithHitMs * inv, vitaProf.drawMeshWithMissMs * inv, vitaProf.mwMaxSingleMs, vitaProf.mwMaxClass ? vitaProf.mwMaxClass : "",
                    vitaProf.drawBrushMs * inv, vitaProf.drawSpriteMs * inv,
                    vitaProf.actorFlushMs * inv, vitaProf.drawDecalMs * inv,
                    vitaProf.actorDrawn / vitaProf.frames, vitaProf.meshFastHits / vitaProf.frames, vitaProf.meshMisses / vitaProf.frames);
                vitaProf = {};
            }
        }
#endif
        if (renderMode == RenderMode::ZonePortal) {
            drawPortals(view);
        }
        device->setCulling(false);
        device->setDepthTest(false);
        if (!fullFrame) {
            device->disableScissor();
            device->setViewport(0, 0, frameWidth, frameHeight);
        }
        viewAspect = static_cast<float>(frameWidth) / static_cast<float>(frameHeight);
    }

    void SceneRenderer::drawActorOverlay(UObject* actor, const Vector& viewLocation, const Rotator& viewRotation, float fov, bool clearZ)
    {
        device->flushCanvas();
        if (!actor || !actor->data) {
            return;
        }
        device->setViewport(0, 0, frameWidth, frameHeight);
        device->setDepthWrite(true);
        if (clearZ) {
            device->clear(false, true, 1.0f);
        }
        View view = makeView(viewLocation, viewRotation, fov, clearZ ? overlayNearPlane : sceneNearPlane);
        device->useShader();
        device->setViewProj(view.viewProj);
        device->setPan(0, 0);
        device->setTint(1, 1, 1, 1);
        device->setDepthTest(true);
        device->setDepthFunc(DepthFunc::LessEqual);
        bool iterated = actor::RenderIteratorClass(actor) != nullptr && iteratorHook && iteratorHook(actor, [&](UObject* item) {
            drawActor(item, view);
        });
        if (!iterated) {
            drawActor(actor, view);
        }
        flushMeshBatches();
        flushTranslucent(view);
        device->setCulling(false);
        device->setDepthTest(false);
    }

    uint32_t SceneRenderer::flatVao()
    {
        size_t index = renderMode == RenderMode::ZonePortal ? 0 : 1;
        if (levelData.flatVaos[index] || levelData.vertices.empty()) {
            return levelData.flatVaos[index];
        }
        std::vector<GLVertex> vertices = levelData.vertices;
        for (const Batch& batch : levelData.batches) {
            Vector textureColor { 0.5f, 0.5f, 0.5f };
            if (batch.texture && batch.texture->data) {
                Color mip = bitmap::MipZero(batch.texture);
                if (mip.r || mip.g || mip.b) {
                    textureColor = Vector { static_cast<float>(mip.r), static_cast<float>(mip.g), static_cast<float>(mip.b) } / 255.0f;
                }
            }
            for (const auto& [first, count, node] : batch.nodePolys) {
                Vector color = index == 0 ? zoneColor(batch.zone, node, textureColor) : bspCutColor(node);
                for (int32_t i = first; i < first + count; i++) {
                    vertices[static_cast<size_t>(i)].r = color.x;
                    vertices[static_cast<size_t>(i)].g = color.y;
                    vertices[static_cast<size_t>(i)].b = color.z;
                }
            }
        }
        levelData.flatVaos[index] = device->createStatic(vertices);
        return levelData.flatVaos[index];
    }

    void SceneRenderer::drawWireframe(const View& view, const std::vector<UObject*>& actors, UObject* viewActor)
    {
        device->useShader();
        applyClip(view);
        applyView(view);
        device->setScale(1, 1);
        device->setTint(0.6f, 0.6f, 0.6f, 1);
        device->setBlend(BlendMode::Opaque);
        device->setFlags(0);
        device->setDepthTest(false);
        device->draw(levelData.wireVertices, Primitive::Lines);
        device->setTint(1, 1, 1, 1);
        device->setWireframe(true);
        drawActors(actors, view, viewActor, false);
        flushTranslucent(view);
        device->setWireframe(false);
    }

    void SceneRenderer::drawPortals(const View& view)
    {
        applyView(view);
        device->setScale(1, 1);
        device->setTint(1.0f, 0.25f, 0.9f, 0.45f);
        device->setBlend(BlendMode::Alpha);
        device->setFlags(0);
        device->setCulling(false);
        device->draw(levelData.portalVertices, Primitive::Triangles);
        device->setTint(1, 1, 1, 1);
        device->setBlend(BlendMode::Opaque);
    }
}
