#pragma once

#include "engine/canvas.h"
#include "engine/mesh.h"
#include "engine/resources.h"
#include "render/lighting.h"
#include "render/lightmap.h"
#include "render/render_device.h"
#include "render/span_buffer.h"
#include "render/view_modes.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dx {
    class UMesh;
    struct MeshTriangle;

    UTexture* meshSkin(UObject* actor, UMesh* mesh, size_t index);
    UTexture* meshEnvironmentMap(UObject* actor, UMesh* mesh, UObject* zone, UObject* levelInfo, UTexture* skinOverride);
    void environmentCoords(const Vector& eyeToPoint, const Vector& normal, float& u, float& v);
    UObject* frameSkyZone(UObject* zone);
    UTexture* matrixTexture(UObject* viewport);
    UTexture* spriteAnimOnceFrame(UObject* actor, UTexture* texture);
    bool drawnAsSprite(uint8_t drawType);

    struct RenderOptions {
        float anisotropy = 1;
        bool trilinear = false;
        int multisample = 0;
        bool fxaa = false;
        bool smoothLightmaps = false;
        float detailDistance = 380;
        float textureRate = 0;
        OcclusionQuality ambientOcclusion = OcclusionQuality::Off;
    };

    class SceneRenderer {
    public:
        SceneRenderer();
        ~SceneRenderer();
        SceneRenderer(const SceneRenderer&) = delete;
        SceneRenderer& operator=(const SceneRenderer&) = delete;

        void beginFrame(int width, int height);
        void drawScene(ULevel* level, const std::vector<UObject*>& actors, const Vector& location, const Rotator& rotation, float fov, UObject* viewActor);
        void drawSceneRect(ULevel* level, const std::vector<UObject*>& actors, const Vector& location, const Rotator& rotation, float fov, UObject* viewActor, int x, int y, int width, int height);
        void drawActorOverlay(UObject* actor, const Vector& viewLocation, const Rotator& viewRotation, float fov, bool clearZ);
        Canvas2D& canvas();
        void endFrame();
        void applyBrightness(float brightness);
        void setOptions(const RenderOptions& newOptions);
        void readPixels(std::vector<uint8_t>& rgba, int& width, int& height);
        void flushLevel();
#ifdef __vita__
        void beginAsyncOcclusion(ULevel* level, const Vector& location, const Rotator& rotation, float fov);
        void waitAsyncOcclusion();
        void prewarmTextures(const std::vector<UObject*>& actors);
        void prewarmWeaponOverlays(const std::vector<UObject*>& actors, UObject* localPlayer = nullptr);
#endif
        void setTime(double seconds);
        void setViewportTime(double seconds);
        void setRenderMode(RenderMode mode);
#ifdef DX_VITA_GXM
        void prepareLevel(ULevel* level, const std::vector<UObject*>& actors);
        void captureVitaIterators(ULevel* level, const std::vector<UObject*>& actors);
        void clearVitaIterators();
#endif

        std::function<bool(UObject* actor, const std::function<void(UObject* item)>& emit)> iteratorHook;

    private:
        struct Batch {
            UTexture* texture = nullptr;
            uint32_t polyFlags = 0;
            int32_t lightmapPage = -1;
            uint8_t zone = 0;
            float uSize = 64;
            float vSize = 64;
            UTexture* detail = nullptr;
            std::vector<std::array<int32_t, 4>> detailPolys;
            std::vector<std::array<int32_t, 6>> surfPolys;
            std::vector<std::array<int32_t, 3>> nodePolys;
            bool fogZone = false;
            int32_t first = 0;
            int32_t count = 0;
            Vector boundsMin;
            Vector boundsMax;
#ifdef __vita__
            mutable const GLTextureInfo* cachedTexInfo = nullptr;
            mutable int8_t texStaticState = 0; // 0=unknown, 1=static, -1=animated/procedural
#endif
        };

        struct MirrorSurface {
            Vector normal;
            float distance = 0;
            uint8_t zone = 0;
            uint32_t polyFlags = 0;
            int32_t first = 0;
            int32_t count = 0;
            std::vector<Vector> hull;
            std::vector<GLVertex> vertices;
            Vector center;
            float radius = 0;
        };

        struct NodeEmit {
            int32_t batch = 0;
            int32_t first = 0;
            int32_t count = 0;
        };

        struct TranslucentSurface {
            int32_t order = 0;
            const Batch* batch = nullptr;
            int32_t first = 0;
            int32_t count = 0;
            int32_t node = -1;
        };

#ifdef __vita__
        struct PrebuiltBatch {
            int32_t batchIndex = 0;
            int32_t rangeOffset = 0;
            int32_t rangeCount = 0;
            bool isMirror = false;
        };
#endif

        struct ViewVisibility {
            std::vector<int32_t> nodes;
            std::vector<int32_t> nodeSequence;
            std::vector<std::pair<int32_t, int32_t>> leaves;
            std::vector<std::pair<int32_t, int32_t>> culled;
            int32_t endSequence = 0;
            std::vector<std::vector<ScreenSpan>> mirrorSpans;
            std::vector<ScreenSpan> backdropSpans;
#ifdef __vita__
            uint64_t generation = 0;
            bool prebuiltValid = false;
            uint64_t prebuiltZoneMask = 0;
            std::vector<int32_t> nodeSurfs;
            std::vector<PrebuiltBatch> opaqueBatches;
            std::vector<int32_t> opaqueFirsts;
            std::vector<int32_t> opaqueCounts;
            std::vector<TranslucentSurface> translucentSurfaces;
#endif
        };
#ifdef __vita__
        struct VitaVisCache {
            UModel* model = nullptr;
            uint64_t zoneMask = 0;
            bool mirrored = false;
            Vector eye;
            Vector fwd;
            Vector right;
            std::shared_ptr<ViewVisibility> visibility;
        };
        VitaVisCache vitaVisCache;
        VitaVisCache portalVisCache[4];
        VitaVisCache skyVisCache;
        int portalVisNext = 0;
        int vitaMirrorsDrawnThisFrame = 0;
#endif

        struct FogCache {
            bool valid = false;
            bool fogged = false;
            uint64_t signature = 0;
            Vector eye;
            Vector center;
            float extent = -1;
            int32_t count = 0;
        };

        struct LevelData {
            ULevel* level = nullptr;
            UModel* model = nullptr;
            uint32_t vao = 0;
            uint32_t detailVao = 0;
            std::vector<Vector> detailPoints;
            std::vector<Batch> batches;
            bool hasBackdrop = false;
            uint32_t mirrorVao = 0;
            std::vector<MirrorSurface> mirrors;
            std::vector<std::vector<int32_t>> surfNodes;
            std::vector<int32_t> nodeVolumetrics;
            std::vector<int32_t> leafVolumetrics;
            bool anyVolumetric = false;
            std::vector<uint64_t> fogFrame;
            std::vector<FogCache> fogCache;
            std::vector<uint8_t> fogged;
            std::unordered_map<int32_t, std::vector<Vector>> fogPoints;
            std::vector<uint32_t> surfFlags;
            std::vector<int32_t> nodeMirror;
            std::vector<int32_t> nodeEmitStart;
            std::vector<NodeEmit> nodeEmits;
            std::vector<uint32_t> nodeStamp;
            std::vector<uint32_t> surfStamp;
            std::vector<uint32_t> leafStamp;
            std::vector<uint32_t> cullStamp;
            std::vector<int32_t> cullOrder;
            std::vector<std::vector<std::array<int32_t, 3>>> batchRanges;
            UObject* levelInfo = nullptr;
            std::vector<GLVertex> vertices;
            std::vector<GLVertex> wireVertices;
            std::vector<GLVertex> portalVertices;
            uint32_t flatVaos[2] = {};
        };

        struct GroupExtra {
            uint32_t lightmap = 0;
            uint32_t lightMask = 0;
            bool cull = false;
        };

        struct TranslucentItem {
            int32_t order = 0;
            float distance = 0;
            uint32_t flags = 0;
            uint32_t texture = 0;
            GroupExtra extra;
            std::vector<GLVertex> vertices;
#ifdef __vita__
            bool gpuMesh = false;
            uint32_t staticVao = 0;
            int32_t staticCount = 0;
            const GpuMeshVertex* dynVerts = nullptr;
            GpuMeshUniforms meshUniforms {};
#endif
        };

        struct MeshTransform {
            Vector origin;
            Vector x;
            Vector y;
            Vector z;
        };

        struct EmittedGroup {
            uint64_t key = 0;
            uint32_t flags = 0;
            uint32_t texture = 0;
            UTexture* source = nullptr;
            bool translucent = false;
            uint32_t lightmap = 0;
            uint32_t lightMask = 0;
            bool cull = false;
            Vector low;
            Vector high;
            std::vector<GLVertex> vertices;
#ifdef __vita__
            uint32_t staticVao = 0;
            int32_t staticCount = 0;
#ifdef DX_VITA_GXM
            float gpuParam2 = 0.0f;
            float gpuParam3 = 0.0f;
            std::vector<GpuMeshVertex> gpuVertices;
            const GpuMeshVertex* dynVerts = nullptr;
            int32_t dynCount = 0;
            uint64_t dynFrame = 0;
#endif
#endif
        };

        struct LightState {
            std::vector<UObject*> actors;
            std::vector<PreparedLight> prepared;
            std::vector<Vector> colors;
        };

#ifdef DX_VITA_GXM
        struct GpuStaticFastGroup {
            uint32_t vao = 0;
            int32_t count = 0;
            uint32_t drawFlags = 0;
            uint32_t texId = 0;
            bool translucent = false;
            float param2 = 0.0f;
            float param3 = 0.0f;
        };
#endif
        struct MeshDrawCache {
            bool valid = false;
            bool cacheable = false;
#ifdef __vita__
            bool hasEnv = false;
            uint64_t cachedFrame = 0;
            uint64_t lightFrame = 0;
            Vector lightLoc;
            uint32_t staticHits = 0;
#ifdef DX_VITA_GXM
            bool gpuLocal = false;
            GpuMeshUniforms gpuUniforms {};
#endif
#endif
            MeshTransform transform;
            Name sequence;
            float frame = 0;
            Name blendSequences[4];
            float blendFrames[4] = {};
            Vector sphereCenter;
            float sphereRadius = 0;
            float lodTarget = -1;
            std::vector<Vector> world;
            std::vector<Vector> worldNormals;
#ifdef __vita__
            std::vector<Vector> localPose;
            std::vector<Vector> localNormals;
#endif
            bool lodTriangles = false;
            std::vector<MeshTriangle> triangles;
            std::vector<const GLTextureInfo*> slotInfo;
            std::vector<uint32_t> slotFlags;
            uint32_t actorFlags = 0;
            bool unlitActor = false;
            float scaleGlow = 0;
            float glowScale = 0;
            Vector ambient;
            Vector eye;
            LightState lights;
            std::vector<EmittedGroup> groups;
#ifdef DX_VITA_GXM
            uint64_t gpuFastFrame = 0;
            uint32_t gpuFastSeqIdx = 0;
            int32_t gpuFastQFrame = 0;
            UObject* gpuFastSkin = nullptr;
            UObject* gpuFastTex = nullptr;
            uint8_t gpuFastStyle = 0;
            bool gpuFastUnlit = false;
            bool gpuFastProcedural = false;
            GpuMeshUniforms gpuFastUniforms {};
            std::vector<GpuStaticFastGroup> gpuFastGroups;
#endif
        };

        struct BrushDrawCache {
            bool valid = false;
            bool wasDynamicMover = false;
            Vector location;
            Rotator rotation;
            Vector scale;
            Vector prePivot;
            UModel* brush = nullptr;
            Vector sphereCenter;
            float sphereRadius = 0;
            std::vector<const GLTextureInfo*> polyInfo;
            std::vector<uint32_t> polyFlags;
            Vector ambient;
            LightState lights;
            std::vector<EmittedGroup> groups;
            std::shared_ptr<UModel> frameModel;
            std::shared_ptr<LightmapAtlas> atlas;
            LightmapTransform lightTransform;
            bool lightTransformValid = false;
            uint64_t litFrame = 0;
            UTexture* textureOverride = nullptr;
        };

        struct OcclusionState {
            uint32_t query = 0;
            bool pending = false;
            bool known = false;
            bool visible = true;
            uint64_t issuedFrame = 0;
            uint64_t resultFrame = 0;
        };

        struct View {
            Vector location;
            Rotator rotation;
            Mat4 viewProj {};
            Coords axes;
            float fov = 90;
            float tanHalfWidth = 1;
            float tanHalfHeight = 1;
            uint64_t zoneMask = ~0ull;
            int32_t recursion = 0;
            bool mirrored = false;
            int32_t clipCount = 0;
            std::array<Plane, 8> clipPlanes {};
            std::vector<Plane> cullPlanes;
            std::vector<Vector> portal;
            bool fog = false;
#ifdef __vita__
            bool isPortal = false;
#endif
            std::shared_ptr<ViewVisibility> visibility;
        };
#ifdef __vita__
        struct AsyncVisState {
            bool active = false;
            bool ready = false;
            UModel* model = nullptr;
            uint64_t zoneMask = 0;
            Vector eye;
            Vector fwd;
            View view;
            int32_t vpW = 0;
            int32_t vpH = 0;
            SpanBuffer spans;
            std::vector<ScreenSpan> scratchSpans;
            std::shared_ptr<ViewVisibility> result;
        };
        AsyncVisState asyncVis;
#endif

        void buildLevel(ULevel* level, const std::vector<UObject*>& actors);
        void drawLevelGeometry(const View& view, bool translucentPass);
        void drawDetail(const Batch& batch, const View& view, int32_t onlyNode);
        void drawBatch(const Batch& batch, const View& view, const int32_t* firsts, const int32_t* counts, int32_t ranges, int32_t onlyNode, uint32_t& uploadedLights);
        void occludeView(View& view, const std::vector<ScreenSpan>* open);
        void gatherVisible(const View& view);
        void drawMirrors(const View& view, const std::vector<UObject*>& actors);
        void drawFrameContent(const View& view, const std::vector<UObject*>& actors, UObject* viewActor, bool occlude);
        void applyClip(const View& view);
        void drawSky(const View& frame, const std::vector<UObject*>& actors, UObject* viewActor);
        void markMirror(const View& view, const MirrorSurface& mirror);
        void collectMoverMirrors(const std::vector<UObject*>& actors);
        void drawMoverMirrorDepth(const View& view);
        void collectVolumetrics(const View& view);
        bool surfaceFog(int32_t surfIndex, const View& view);
        void drawFog(const Batch& batch, const View& view, int32_t onlyNode);
        Vector meshFog(const Vector& point, const View& view, size_t count) const;
        void drawActors(const std::vector<UObject*>& actors, const View& view, UObject* viewActor, bool occlude, bool preculled = false);
#ifdef __vita__
        struct VitaPreposeState;
        void cullActorsVita(const std::vector<UObject*>& actors, const View& view, UObject* viewActor);
        void beginPreposeActorsVita(const std::vector<UObject*>& candidates, const View& view);
        void finishPreposeActorsVita();
        void preposeActorsVita(const std::vector<UObject*>& candidates, const View& view);
        bool nearDynamicLight(const Vector& pos) const;
        void buildPrebuiltVisibility(ViewVisibility& vis, uint64_t zoneMask);
#endif
        bool actorBounds(UObject* actor, Vector& center, float& radius) const;
        void cullOccluded(std::vector<UObject*>& candidates, const View& view);
        void applyView(const View& view);
        void drawActor(UObject* actor, const View& view);
        void drawMesh(UObject* actor, const View& view);
        void drawMeshWith(UObject* actor, UObject* lightActor, UMesh* mesh, UObject* animSource, const MeshTransform& transform, const View& view, Vector* specialCornersOut, bool* hasSpecialCornersOut = nullptr);
        void drawSprite(UObject* actor, const View& view);
        void drawBrush(UObject* actor, const View& view);
        void drawMoverSurfaces(UObject* actor, UModel* brush);
        void flushMeshBatches();
        void flushTranslucent(const View& view);
        void drawGroup(uint32_t flags, uint32_t texture, const GroupExtra& extra, const std::vector<GLVertex>& vertices);
        void setActorOrder(UObject* actor, const View& view);
        void queueTranslucent(uint32_t flags, uint32_t texture, const GroupExtra& extra, const std::vector<GLVertex>& vertices);
        void flushBatches(std::unordered_map<uint64_t, std::vector<GLVertex>>& batches);
        View makeView(const Vector& location, const Rotator& rotation, float fov, float nearPlane);
        View makeView(const Vector& location, const Coords& axes, float fov, float nearPlane);
        UObject* zoneActor(uint8_t zone) const;
        UObject* zoneForActor(UObject* actor);
        uint8_t pointZone(const Vector& location) const;
        int32_t pointLeaf(const Vector& location) const;
        uint8_t actorZone(UObject* actor) const;
        uint64_t visibleZones(uint8_t zone) const;
        bool inFrustum(const View& view, const Vector& center, float radius) const;
        bool sphereReachesVisible(const View& view, const Vector& center, float radius, int32_t knownLeaf = -2);
        uint32_t litMask(const Vector& low, const Vector& high, bool specialLit) const;
        void addCorona(UObject* light, const Vector& origin, float delta, size_t& free, UObject* viewportActor);
        void drawCoronas(const View& view, int x, int y, int width, int height);
        bool sphereOutsideView(const View& view, const Vector& location, float radius) const;
        bool sphereReachesLeaf(const Vector& center, float radius, int32_t leaf) const;
        float actorRadius(UObject* actor) const;
        Vector actorLight(UObject* actor, const Vector& point, const Vector& normal, const Vector& ambient, float scaleGlow, bool unlit, const Vector* eye);
        void collectLights(const std::vector<UObject*>& actors);
        void collectDynamicLights(const Vector& viewLocation);
        void drawDecal(UObject* actor, const View& view);
        bool sameLights(const LightState& state) const;
        void storeLights(LightState& state) const;
        void appendGroups(const std::vector<EmittedGroup>& groups, std::unordered_map<uint64_t, std::vector<GLVertex>>& opaque);
        void selectLights(const Vector& location, float extent);
        void selectActorLights(UObject* actor);
        void applyBlend(uint32_t polyFlags, int32_t extraFlags);
        const std::vector<MeshTriangle>& meshTriangles(UMesh* mesh);
        uint32_t flatVao();
        void drawWireframe(const View& view, const std::vector<UObject*>& actors, UObject* viewActor);
        void drawPortals(const View& view);

        std::unique_ptr<RenderDevice> device;
        LightmapAtlas lightmaps;
        LevelData levelData;
        std::vector<UObject*> lights;
        std::vector<PreparedLight> lightPrepared;
        std::vector<Vector> lightColors;
        std::vector<UObject*> actorLights;
        std::vector<DynamicLight> dynamicLights;
        std::vector<DynamicLight> batchLights;
        std::vector<PreparedLight> actorLightPrepared;
        std::vector<Vector> actorLightColors;

        struct LightSender {
            UObject* light = nullptr;
            int32_t factor = 0;
        };

        struct CoronaLight {
            UObject* actor = nullptr;
            float bright = 0;
        };

        std::unordered_map<UObject*, std::vector<LightSender>> actorLightCache;
        CoronaLight coronas[32];
        std::vector<VolumetricLight> volumetrics;
        std::vector<std::array<int64_t, 3>> volumetricPalettes;
        std::vector<Vector> volumetricColors;
        uint64_t volumetricSignature = 0;
        uint64_t fogStamp = 0;
        std::vector<uint8_t> scratchFog;
        std::vector<Vector> scratchFogLit;
        double coronaTime = -1;
        std::unordered_map<UObject*, size_t> lightIndex;
        std::vector<UObject*> nonStaticLights;
        std::vector<UObject*> lightConsider;
        std::vector<UObject*> scratchAcceptedLights;
        int32_t considerTag = 0;
        int32_t lightDelta = 0;
        int32_t lightFrameCount = 0;
        double lastFrameTime = -1;
        std::vector<Vector> scratchPose;
        std::vector<Vector> scratchNormals;
        std::vector<Vector> scratchWorld;
        std::vector<Vector> scratchWorldNormals;
        std::vector<MeshTriangle> scratchLodTriangles;
        std::vector<float> scratchLodAlphas;
        std::vector<Vector> scratchLit;
        std::vector<uint8_t> scratchLitDone;
        std::vector<UTexture*> scratchSkins;
        std::vector<const GLTextureInfo*> scratchSlotInfo;
        std::vector<uint32_t> scratchSlotFlags;
        std::vector<size_t> scratchSlotGroups;
        struct PoseCacheKeyHash {
            size_t operator()(const std::pair<UObject*, UMesh*>& k) const
            {
                return (reinterpret_cast<uintptr_t>(k.first) >> 4) ^ ((reinterpret_cast<uintptr_t>(k.second) >> 4) * 2654435761u);
            }
        };
        struct MeshDrawKeyHash {
            size_t operator()(const std::tuple<UObject*, UMesh*, UObject*>& k) const
            {
                return (reinterpret_cast<uintptr_t>(std::get<0>(k)) >> 4)
                    ^ ((reinterpret_cast<uintptr_t>(std::get<1>(k)) >> 4) * 2654435761u)
                    ^ ((reinterpret_cast<uintptr_t>(std::get<2>(k)) >> 4) * 40503u);
            }
        };
        std::unordered_map<UMesh*, std::vector<MeshTriangle>> triangleCache;
        std::unordered_map<std::pair<UObject*, UMesh*>, MeshPoseCaches, PoseCacheKeyHash> poseCaches;
        std::unordered_map<std::tuple<UObject*, UMesh*, UObject*>, MeshDrawCache, MeshDrawKeyHash> meshDrawCaches;
        struct DecalMeshCache {
            size_t pieceCount = 0;
            Vector firstPt {};
            Vector lastPt {};
            float drawScale = 0.0f;
            uint32_t texId = 0;
            uint64_t lastFrame = 0;
            std::vector<GLVertex> verts;
        };
        std::unordered_map<UObject*, BrushDrawCache> brushDrawCaches;
        std::unordered_map<UObject*, DecalMeshCache> decalCaches;
        std::vector<MirrorSurface> moverMirrors;
        std::unordered_map<UObject*, OcclusionState> occlusion;
        std::vector<UObject*> scratchCandidates;
        std::vector<UObject*> scratchDecals;
        std::vector<GLVertex> occlusionBoxes;
        SpanBuffer spans;
        std::vector<int32_t> touchedBatches;
        std::vector<int32_t> scratchNodes;
        std::vector<int32_t> scratchFirsts;
        std::vector<int32_t> scratchCounts;
        std::vector<ScreenSpan> scratchSpans;
        uint32_t visibleStamp = 0;
        int viewportWidth = 1;
        int viewportHeight = 1;
        std::vector<OcclusionState*> occlusionIssued;
        std::unordered_set<UObject*> occlusionUnconfirmed;
        uint64_t sceneFrame = 0;
        std::unordered_map<uint64_t, std::vector<GLVertex>> meshBatches;
        std::unordered_map<uint64_t, std::vector<GLVertex>> brushBatches;
#ifdef __vita__
        struct StaticMeshDraw {
            uint32_t vao = 0;
            int32_t count = 0;
            uint32_t flags = 0;
            uint32_t texture = 0;
            uint64_t key = 0;
        };
        std::vector<StaticMeshDraw> staticMeshDraws;
        void releaseMeshCacheVbos(MeshDrawCache& cache);

        struct GpuMeshGroup {
            size_t texSlot = 0;
            uint32_t baseFlags = 0;
            uint32_t vao = 0;
            int32_t count = 0;
        };
        struct GpuMeshAsset {
            std::vector<GpuMeshGroup> groups;
        };
        struct GpuMeshKey {
            UMesh* mesh = nullptr;
            uint32_t seqIdx = 0;
            int32_t qFrame = 0;
            bool operator==(const GpuMeshKey& o) const { return mesh == o.mesh && seqIdx == o.seqIdx && qFrame == o.qFrame; }
        };
        struct GpuMeshKeyHash {
            size_t operator()(const GpuMeshKey& k) const
            {
                return (reinterpret_cast<uintptr_t>(k.mesh) >> 4) ^ (static_cast<size_t>(k.seqIdx) * 2654435761u) ^ (static_cast<size_t>(k.qFrame) * 40503u);
            }
        };
        struct GpuMeshDraw {
            uint32_t vao = 0;
            int32_t count = 0;
            const GpuMeshVertex* dynVerts = nullptr;
            uint32_t flags = 0;
            uint32_t texture = 0;
            uint32_t uniformIdx = 0;
            uint64_t key = 0;
        };
        std::unordered_map<GpuMeshKey, GpuMeshAsset, GpuMeshKeyHash> gpuMeshCache;
        std::vector<GpuMeshDraw> gpuMeshDraws;
        std::vector<GpuMeshUniforms> gpuMeshUniformPool;
        std::vector<UObject*> scratchIterActors;
#ifdef DX_VITA_GXM
        struct VitaIterItem {
            UObject* owner = nullptr;
            UObject* proxy = nullptr;
            Vector location {};
            Rotator rotation {};
            float drawScale = 1.0f;
            float scaleGlow = 1.0f;
            uint8_t fatness = 128;
            uint8_t style = 1;
            uint8_t drawType = 0;
            uint32_t bUnlit = 0;
            uint32_t bMeshEnviroMap = 0;
            UObject* texture = nullptr;
            UObject* skin = nullptr;
            UObject* mesh = nullptr;
            bool isLaser = false;
        };
        std::vector<VitaIterItem> vitaIterItems;
        bool vitaIterCaptured = false;
        struct VitaPawnSnap {
            Vector location {};
            Vector prePivot {};
            Rotator rotation {};
            float drawScale = 1.0f;
            MeshAnimState animState {};
        };
        std::unordered_map<UObject*, VitaPawnSnap> vitaPawnSnaps;
#endif
        std::unordered_map<UMesh*, uint32_t> meshMaskedSlotCache;
        inline void pushGpuMeshDraw(uint32_t vao, int32_t count, const GpuMeshVertex* dynVerts, uint32_t flags, uint32_t texture, uint64_t key, const GpuMeshUniforms& u)
        {
            uint32_t idx = static_cast<uint32_t>(gpuMeshUniformPool.size());
            gpuMeshUniformPool.push_back(u);
            gpuMeshDraws.push_back({ vao, count, dynVerts, flags, texture, idx, key });
        }
        const ViewVisibility* cachedGatherVis = nullptr;
        uint64_t cachedGatherGen = 0;
        uint64_t cachedGatherZoneMask = 0;
        std::vector<std::vector<int32_t>> cachedBatchFirsts;
        std::vector<std::vector<int32_t>> cachedBatchCounts;
        ULevel* cachedSkyLevel = nullptr;
        uint8_t cachedSkyZone = 0;
        uint64_t cachedSkyFrame = 0;
        std::vector<UObject*> cachedSkyActors;
        void queueTranslucentGpuMesh(uint32_t flags, uint32_t texture, uint32_t vao, int32_t count, const GpuMeshUniforms& uniforms, const GpuMeshVertex* dynVerts = nullptr);
        bool drawMeshGpuStatic(UObject* actor, UObject* lightActor, UMesh* mesh, UObject* animSource, const MeshTransform& transform, const View& view, const MeshAnimState& animState, bool doLod, int32_t vertexSubset, int32_t modelVerts, MeshDrawCache* existingCache = nullptr);
#endif
        std::vector<TranslucentItem> translucentItems;
        size_t translucentCount = 0;
        std::vector<TranslucentSurface> scratchTranslucentSurfaces;
        std::vector<int32_t> nodeOrder;
        std::vector<int32_t> leafOrder;
        int32_t currentOrder = 0;
        int32_t fallbackOrder = 0;
        float currentDistance = 0;
        std::unordered_map<uint64_t, uint32_t> meshBatchFlags;
        std::unordered_map<uint64_t, uint32_t> meshBatchTextures;
        std::unordered_map<uint64_t, GroupExtra> meshBatchExtras;
        int frameWidth = 1;
        int frameHeight = 1;
        float viewAspect = 1;
        double time = 0;
        bool timeSet = false;
        double viewportTime = -1;
        double currentTime = 0;
        double startTime = 0;
        float gammaExponent = 1;
        bool offscreen = false;
        RenderOptions options;
        RenderMode renderMode = RenderMode::Textured;
    };
}
