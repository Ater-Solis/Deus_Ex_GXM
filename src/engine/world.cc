#include "engine/world.h"

#include "audio/audio.h"
#include "core/config.h"
#include "core/objects.h"
#include "core/url.h"
#include "core/vm.h"
#include "deusex/deusex.h"
#include "engine/ai.h"
#include "engine/actor.h"
#include "engine/anim.h"
#include "engine/ipdrv.h"
#include "engine/latent.h"
#include "engine/net.h"
#include "engine/props_deusex.h"
#include "engine/resources.h"
#include "engine/savegame.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <deque>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include <unistd.h>
#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
extern "C" void dxVitaLogAppend(const char* text, size_t len);
#endif

namespace dx {
    World* World::current = nullptr;

    namespace {
#ifdef __vita__
        struct VitaClassTime {
            const char* name = nullptr;
            double ms = 0.0;
            int count = 0;
        };
        struct VitaTickProf {
            double syncMs = 0.0;
            double distMs = 0.0;
            double actorsMs = 0.0;
            double aiMs = 0.0;
            double pawnTickMs = 0.0;
            double pawnStateMs = 0.0;
            double pawnPhysMs = 0.0;
            double pawnSenseMs = 0.0;
            int pawnCount = 0;
            int frames = 0;
            VitaClassTime nonPawnTop[32] = {};
            int nonPawnTopCount = 0;
            VitaClassTime pawnStateTop[16] = {};
            int pawnStateTopCount = 0;
        };
        void vitaWorldLog(const char* text, int len)
        {
            if (len <= 0) {
                return;
            }
            dxVitaLogAppend(text, static_cast<size_t>(len));
        }
        VitaTickProf vitaTickProf;
#endif
        EngineClasses classesInstance;

        struct ParsedUrl {
            std::string map;
            std::string portal;
            std::vector<std::string> options;
        };

        ParsedUrl parseUrl(const std::string& text)
        {
            ParsedUrl url;
            std::string rest = text;
            size_t hash = rest.find('#');
            if (hash != std::string::npos) {
                size_t end = rest.find('?', hash);
                url.portal = rest.substr(hash + 1, end == std::string::npos ? std::string::npos : end - hash - 1);
                rest.erase(hash, end == std::string::npos ? std::string::npos : end - hash);
            }
            size_t question = rest.find('?');
            url.map = rest.substr(0, question);
            while (question != std::string::npos) {
                size_t next = rest.find('?', question + 1);
                url.options.push_back(rest.substr(question + 1, next == std::string::npos ? std::string::npos : next - question - 1));
                question = next;
            }
            size_t dot = url.map.rfind('.');
            if (dot != std::string::npos) {
                url.map = url.map.substr(0, dot);
            }
            size_t slash = url.map.find_last_of("/\\");
            if (slash != std::string::npos) {
                url.map = url.map.substr(slash + 1);
            }
            return url;
        }

        std::string option(const ParsedUrl& url, std::string_view key)
        {
            for (const std::string& item : url.options) {
                size_t equals = item.find('=');
                std::string itemKey = item.substr(0, equals);
                if (iequals(itemKey, key)) {
                    return equals == std::string::npos ? std::string() : item.substr(equals + 1);
                }
            }
            return {};
        }

        std::string optionsString(const ParsedUrl& url)
        {
            std::string result;
            for (const std::string& item : url.options) {
                result += "?" + item;
            }
            return result;
        }

        std::unordered_map<UClass*, std::vector<size_t>>& referenceOffsets()
        {
            static std::unordered_map<UClass*, std::vector<size_t>> table;
            return table;
        }

        const std::vector<size_t>& objectReferences(UClass* cls)
        {
#ifdef __vita__
            struct RefCacheSlot {
                UClass* cls = nullptr;
                const std::vector<size_t>* refs = nullptr;
            };
            static RefCacheSlot refCache[256];
            size_t slot = (reinterpret_cast<uintptr_t>(cls) >> 4) & 255u;
            if (refCache[slot].cls == cls && refCache[slot].refs) {
                return *refCache[slot].refs;
            }
            auto& table = referenceOffsets();
            auto it = table.find(cls);
            if (it != table.end()) {
                refCache[slot] = { cls, &it->second };
                return it->second;
            }
#else
            auto& table = referenceOffsets();
            auto it = table.find(cls);
            if (it != table.end()) {
                return it->second;
            }
#endif
            std::vector<size_t> offsets;
            for (UProperty* property : cls->properties) {
                if (property->type != PropType::Object) {
                    continue;
                }
                if (property->name == Name("Outer") || property->name == Name("Class")) {
                    continue;
                }
                for (int32_t i = 0; i < property->arrayDim; i++) {
                    offsets.push_back(property->offset + static_cast<size_t>(i) * property->elementSize());
                }
            }
            return table.emplace(cls, std::move(offsets)).first->second;
        }
    }

    static std::mutex vitaRendererSpawnsMutex;
    static std::vector<UObject*> vitaRendererPendingSpawns;
    static uint32_t vitaRendererCompactionCount = 0;
    static void (*vitaBeforeCleanupCallback)() = nullptr;

    void setVitaBeforeCleanupHook(void (*cb)())
    {
        vitaBeforeCleanupCallback = cb;
    }

    void drainVitaRendererSpawns(std::vector<UObject*>& out, uint32_t& compactionOut)
    {
        std::lock_guard<std::mutex> lock(vitaRendererSpawnsMutex);
        out.swap(vitaRendererPendingSpawns);
        vitaRendererPendingSpawns.clear();
        compactionOut = vitaRendererCompactionCount;
    }

    void resetVitaRendererSpawns(uint32_t& compactionOut)
    {
        std::lock_guard<std::mutex> lock(vitaRendererSpawnsMutex);
        vitaRendererPendingSpawns.clear();
        compactionOut = vitaRendererCompactionCount;
    }

    EngineClasses& engineClasses()
    {
        return classesInstance;
    }

    void bindEngineClasses()
    {
        EngineClasses& c = classesInstance;
        c.actor = objects::findClass("Engine.Actor");
        c.pawn = objects::findClass("Engine.Pawn");
        c.playerPawn = objects::findClass("Engine.PlayerPawn");
        c.decoration = objects::findClass("Engine.Decoration");
        c.inventory = objects::findClass("Engine.Inventory");
        c.weapon = objects::findClass("Engine.Weapon");
        c.projectile = objects::findClass("Engine.Projectile");
        c.mover = objects::findClass("Engine.Mover");
        c.brush = objects::findClass("Engine.Brush");
        c.levelInfo = objects::findClass("Engine.LevelInfo");
        c.zoneInfo = objects::findClass("Engine.ZoneInfo");
        c.skyZoneInfo = objects::findClass("Engine.SkyZoneInfo");
        c.warpZoneInfo = objects::findClass("Engine.WarpZoneInfo");
        c.navigationPoint = objects::findClass("Engine.NavigationPoint");
        c.interpolationPoint = objects::findClass("Engine.InterpolationPoint");
        c.carcass = objects::findClass("Engine.Carcass");
        c.gameInfo = objects::findClass("Engine.GameInfo");
        c.camera = objects::findClass("Engine.Camera");
        c.light = objects::findClass("Engine.Light");
        c.viewport = objects::findClass("Engine.Viewport");
        if (!c.viewport) {
            c.viewport = objects::findClass("Engine.Player");
        }
        c.canvas = objects::findClass("Engine.Canvas");
        c.playerPawnExt = objects::findClass("Extension.PlayerPawnExt");
        c.scriptedPawn = objects::findClass("DeusEx.ScriptedPawn");
        c.deusExPlayer = objects::findClass("DeusEx.DeusExPlayer");
        objects::flushLoads();
    }

    UObject* playerPawnOf(UObject* a)
    {
        if (isPlayerPawn(a) && playerpawn::Player(a)) {
            return a;
        }
        return nullptr;
    }

    UObject* localPlayerPawnOf(UObject* a)
    {
        if (isPlayerPawn(a) && playerpawn::Player(a) && playerpawn::Player(a)->isA(engineClasses().viewport)) {
            return a;
        }
        return nullptr;
    }

    bool isBlockedBy(UObject* a, UObject* other)
    {
        World* world = World::current;
        if (world && other == world->levelInfo) {
            return actor::bCollideWorld(a) != 0;
        }
        bool aPlayer = playerPawnOf(a) != nullptr;
        bool otherPlayer = playerPawnOf(other) != nullptr;
        if (isBrush(other)) {
            return actor::bCollideWorld(a) && (aPlayer ? actor::bBlockPlayers(other) : actor::bBlockActors(other));
        }
        if (isBrush(a)) {
            return actor::bCollideWorld(other) && (otherPlayer ? actor::bBlockPlayers(a) : actor::bBlockActors(a));
        }
        bool aProjectile = a->isA(engineClasses().projectile);
        bool otherProjectile = other->isA(engineClasses().projectile);
        bool first = (aPlayer || aProjectile) ? actor::bBlockPlayers(other) != 0 : actor::bBlockActors(other) != 0;
        bool second = (otherPlayer || otherProjectile) ? actor::bBlockPlayers(a) != 0 : actor::bBlockActors(a) != 0;
        return first && second;
    }

    bool isBasedOn(UObject* a, UObject* other)
    {
        int guard = 0;
        for (UObject* test = a; test && guard < 64; test = actor::Base(test), guard++) {
            if (test == other) {
                return true;
            }
        }
        return false;
    }

    bool isOverlapping(UObject* a, UObject* other)
    {
        World* world = World::current;
        if (isBrush(a) || isBrush(other) || (world && other == world->levelInfo)) {
            return false;
        }
        Vector d = actor::Location(a) - actor::Location(other);
        float radius = actor::CollisionRadius(a) + actor::CollisionRadius(other);
        float height = actor::CollisionHeight(a) + actor::CollisionHeight(other);
        return d.x * d.x + d.y * d.y < radius * radius && d.z * d.z < height * height;
    }

    void setOwner(UObject* a, UObject* newOwner)
    {
        UObject* old = actor::Owner(a);
        if (old) {
            vm::Call(old, Name("LostChild")).obj(a).run();
        }
        actor::Owner(a) = newOwner;
        if (newOwner) {
            vm::Call(newOwner, Name("GainedChild")).obj(a).run();
        }
    }

    void setBase(UObject* a, UObject* newBase, bool notify)
    {
        int guard = 0;
        for (UObject* loop = newBase; loop && guard < 64; loop = actor::Base(loop), guard++) {
            if (loop == a) {
                return;
            }
        }
        UObject* base = actor::Base(a);
        if (newBase == base) {
            return;
        }
        UObject* level = World::current ? World::current->levelInfo : nullptr;
        if (base && base != level) {
            actor::StandingCount(base)--;
            vm::Call(base, Name("Detach")).obj(a).run();
        }
        actor::Base(a) = newBase;
        if (newBase && newBase != level) {
            actor::StandingCount(newBase)++;
            vm::Call(newBase, Name("Attach")).obj(a).run();
        }
        if (notify) {
            vm::event(a, Name("BaseChange"));
        }
    }

    namespace {
        bool touchTo(UObject* a, UObject* other)
        {
            int available = -1;
            for (int i = 0; i < 4; i++) {
                UObject* touching = actor::Touching(a, i);
                if (!touching) {
                    available = i;
                } else if (touching == other) {
                    return true;
                }
            }
            if (available == -1) {
                for (int i = 0; i < 4; i++) {
                    UObject* touching = actor::Touching(a, i);
                    if (touching && actor::Physics(touching) == PHYS_None) {
                        endTouch(a, touching, false);
                        available = i;
                    }
                }
            }
            if (available == -1 && isPawn(other)) {
                for (int i = 0; i < 4; i++) {
                    UObject* touching = actor::Touching(a, i);
                    if (touching && !isPawn(touching)) {
                        endTouch(a, touching, false);
                        available = i;
                        break;
                    }
                }
                if (available == -1 && pawn::bIsPlayer(other)) {
                    for (int i = 0; i < 4; i++) {
                        UObject* touching = actor::Touching(a, i);
                        if (touching && (!isPawn(touching) || !pawn::bIsPlayer(touching))) {
                            endTouch(a, touching, false);
                            available = i;
                            break;
                        }
                    }
                }
            }
            if (available >= 0) {
                actor::Touching(a, available) = other;
                vm::Call(a, Name("Touch")).obj(other).run();
                if (actor::Touching(a, available) != other) {
                    return false;
                }
            }
            return true;
        }
    }

    void beginTouch(UObject* a, UObject* other)
    {
        if (a == other || a->destroyed || other->destroyed) {
            return;
        }
        if (touchTo(a, other)) {
            touchTo(other, a);
        }
    }

    void endTouch(UObject* a, UObject* other, bool noNotifySelf)
    {
        for (int i = 0; i < 4; i++) {
            if (actor::Touching(a, i) == other) {
                actor::Touching(a, i) = nullptr;
                if (!noNotifySelf) {
                    vm::Call(a, Name("UnTouch")).obj(other).run();
                }
                break;
            }
        }
        for (int i = 0; i < 4; i++) {
            if (actor::Touching(other, i) == a) {
                actor::Touching(other, i) = nullptr;
                vm::Call(other, Name("UnTouch")).obj(a).run();
                break;
            }
        }
    }

    void setCollision(UObject* a, bool collideActors, bool blockActors, bool blockPlayers)
    {
        actor::bCollideActors(a) = collideActors ? 1 : 0;
        actor::bBlockActors(a) = blockActors ? 1 : 0;
        actor::bBlockPlayers(a) = blockPlayers ? 1 : 0;
        if (World::current) {
            World::current->collisionHash.update(a);
        }
    }

    void setPhysics(UObject* a, uint8_t newPhysics, UObject* newFloor)
    {
        if (actor::Physics(a) == newPhysics) {
            return;
        }
        actor::Physics(a) = newPhysics;
        if (newPhysics == PHYS_Walking || newPhysics == PHYS_None || newPhysics == PHYS_Rolling || newPhysics == PHYS_Rotating || newPhysics == PHYS_Spider) {
            if (newFloor) {
                if (actor::Base(a) != newFloor) {
                    setSupportBase(a, newFloor);
                }
            } else {
                findBase(a);
            }
        } else if (actor::Base(a)) {
            setBase(a, nullptr, true);
        }
        if (actor::Physics(a) == PHYS_None || actor::Physics(a) == PHYS_Rotating) {
            actor::Velocity(a) = {};
            actor::Acceleration(a) = {};
        }
    }

    void setSupportBase(UObject* a, UObject* newBase)
    {
        if (newBase) {
            vm::Call(newBase, Name("SupportActor")).obj(a).run();
        } else {
            setBase(a, nullptr, true);
        }
    }

    void findBase(UObject* a)
    {
        World* world = World::current;
        if (!world) {
            return;
        }
        CheckResult hit;
        Vector location = actor::Location(a);
        world->lineCheck(hit, location, location + Vector { 0, 0, -8 }, cylinderExtent(a), a, TRACE_AllColliding);
        if (actor::Base(a) != hit.actor && (!hit.actor || !isBasedOn(hit.actor, a))) {
            setSupportBase(a, hit.actor);
        }
    }

    World::World()
    {
        current = this;
    }

    World::~World()
    {
#ifdef __vita__
        extern void clearVitaAllActorsCache();
        clearVitaAllActorsCache();
#endif
        if (current == this) {
            current = nullptr;
        }
        closeLinks();
    }

    UObject* World::player() const
    {
        return localPlayer;
    }

    bool World::loadMap(const std::string& mapUrl)
    {
#ifdef __vita__
        uint64_t tMap0 = sceKernelGetProcessTimeWide();
        // Clear per-UClass, AllActors, and VM function caches across map transitions
        extern void clearVitaTickClassCache();
        extern void clearVitaAllActorsCache();
        clearVitaTickClassCache();
        clearVitaAllActorsCache();
        vm::clearVitaFunctionCache();
#endif
        ParsedUrl parsed = parseUrl(mapUrl);
        std::vector<std::string> defaults;
        for (const auto& [key, value] : config::user().section("DefaultPlayer")) {
            if (option(parsed, key).empty() && std::none_of(parsed.options.begin(), parsed.options.end(), [&](const std::string& item) { return iequals(item.substr(0, item.find('=')), key); })) {
                defaults.push_back(key + "=" + value);
            }
        }
        parsed.options.insert(parsed.options.begin(), defaults.begin(), defaults.end());
        Linker* linker = savegame::takePendingLevel(parsed.map);
        bool restored = linker != nullptr;
        if (!linker) {
            linker = objects::loadPackage(Name(parsed.map));
        }
#ifdef __vita__
        uint64_t tMapPkg = sceKernelGetProcessTimeWide();
#endif
        if (!linker) {
            std::fprintf(stderr, "map not found: %s\n", parsed.map.c_str());
            return false;
        }
        int32_t levelRef = linker->findExport(Name("MyLevel"), Name("Level"), "");
        if (levelRef == 0) {
            std::fprintf(stderr, "no level in %s\n", parsed.map.c_str());
            return false;
        }
        level = cast<ULevel>(linker->object(levelRef));
        objects::ensureLoaded(level);
#ifdef __vita__
        uint64_t tMapLevel = sceKernelGetProcessTimeWide();
#endif
        objects::flushLoads();
#ifdef __vita__
        uint64_t tMapFlush = sceKernelGetProcessTimeWide();
#endif
        if (replaceTravelInfo) {
            level->travelInfo = arrivalTravelInfo;
        }
        url = mapUrl;
        actors.clear();
        actorsVersion++;
        for (UObject* a : level->actors) {
            if (a || actors.size() < 2) {
                actors.push_back(a);
            }
        }
        level->actors = actors;
        collisionHash.clear();
        collisionHash.sync(actors);
        levelInfo = actors.empty() ? nullptr : actors[0];
        if (!levelInfo) {
            return false;
        }
        timeSeconds = 0;
        levelinfo::NetMode(levelInfo) = netMode;
        if (netMode == NM_Client) {
            for (size_t i = 1; i < actors.size(); i++) {
                UObject* a = actors[i];
                if (!a) {
                    continue;
                }
                if (actor::bStatic(a) || actor::bNoDelete(a)) {
                    std::swap(actor::Role(a), actor::RemoteRole(a));
                    continue;
                }
                actors[i] = nullptr;
                actor::bDeleteMe(a) = 1;
                a->destroyed = true;
                collisionHash.remove(a);
                destroyedActors.push_back(a);
                pendingCleanup = true;
            }
            std::swap(actor::Role(levelInfo), actor::RemoteRole(levelInfo));
            cleanupDestroyed();
        }
        for (UObject* a : actors) {
            if (!a) {
                continue;
            }
            actor::XLevel(a) = level;
            actor::Level(a) = levelInfo;
            if (!levelinfo::bBegunPlay(levelInfo)) {
                for (int i = 0; i < 4; i++) {
                    actor::Touching(a, i) = nullptr;
                }
            }
        }
        deusex::levelLoaded(*this);
        if (restored) {
            savegame::levelRestored(*this);
        }
        levelinfo::TimeSeconds(levelInfo) = timeSeconds;
        char host[256] = {};
#ifdef _WIN32
        if (const char* name = std::getenv("COMPUTERNAME")) {
            std::snprintf(host, sizeof(host), "%s", name);
        }
#elif defined(__vita__)
        std::snprintf(host, sizeof(host), "PSVITA");
#else
        gethostname(host, sizeof(host) - 1);
#endif
        std::string computerName(host);
        std::transform(computerName.begin(), computerName.end(), computerName.begin(), [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        });
        levelinfo::ComputerName(levelInfo) = computerName;
        levelinfo::EngineVersion(levelInfo) = "1100";
        levelinfo::MinNetVersion(levelInfo) = "1100";
        levelinfo::bHighDetailMode(levelInfo) = 1;

        UObject* game = levelinfo::Game(levelInfo);
        if (!game && netMode != NM_Client) {
            UClass* gameClass = nullptr;
            std::string gameName = option(parsed, "Game");
            if (!gameName.empty()) {
                gameClass = objects::findClass(gameName);
            }
            if (!gameClass) {
                gameClass = cast<UClass>(levelinfo::DefaultGameType(levelInfo));
            }
            if (!gameClass) {
                auto defaultGame = config::system().get("Engine.Engine", "DefaultGame");
                gameClass = objects::findClass(defaultGame ? *defaultGame : "DeusEx.DeusExGameInfo");
            }
            objects::flushLoads();
            game = spawn(gameClass, nullptr, Name(), {}, {}, nullptr, true);
            levelinfo::Game(levelInfo) = game;
        }
        gameInfo = game;
#ifdef __vita__
        uint64_t tMapPreBegin = sceKernelGetProcessTimeWide();
#endif

        if (!levelinfo::bBegunPlay(levelInfo)) {
            levelinfo::bBegunPlay(levelInfo) = 1;
            levelinfo::bStartup(levelInfo) = 1;
            std::string options = optionsString(parsed);
            if (gameInfo) {
                vm::Call(gameInfo, Name("InitGame")).s(options).s("").run();
            }
            auto forEachActor = [this](const std::function<void(UObject*)>& visit) {
                for (size_t i = 0; i < actors.size(); i++) {
                    UObject* a = actors[i];
                    if (a && !a->destroyed) {
                        visit(a);
                    }
                }
            };
            forEachActor([](UObject* a) {
                vm::event(a, Name("PreBeginPlay"));
            });
            forEachActor([](UObject* a) {
                vm::event(a, Name("BeginPlay"));
            });
            forEachActor([this](UObject* a) {
                region(a) = { levelInfo, -1, 0 };
                if (isPawn(a)) {
                    *reinterpret_cast<PointRegion*>(pawn::FootRegion(a)) = { levelInfo, -1, 0 };
                    *reinterpret_cast<PointRegion*>(pawn::HeadRegion(a)) = { levelInfo, -1, 0 };
                }
                setLocationZone(a, actor::Location(a), true);
            });
            forEachActor([](UObject* a) {
                actor::LastRenderTime(a) = -10.0f;
            });
            forEachActor([](UObject* a) {
                vm::event(a, Name("PostBeginPlay"));
            });
            forEachActor([](UObject* a) {
                vm::event(a, Name("SetInitialState"));
            });
            forEachActor([this](UObject* a) {
                Name attachTag = actor::AttachTag(a);
                if (!attachTag.none()) {
                    for (UObject* other : actors) {
                        if (other && !other->destroyed && actor::Tag(other) == attachTag) {
                            setBase(a, other, false);
                            break;
                        }
                    }
                    return;
                }
                if (actor::Base(a) || !actor::bCollideWorld(a)) {
                    return;
                }
                bool candidate = a->isA(engineClasses().decoration) || a->isA(engineClasses().inventory) || isPawn(a);
                uint8_t physics = actor::Physics(a);
                if (candidate && (physics == PHYS_None || physics == PHYS_Rotating)) {
                    findBase(a);
                    if (actor::Base(a) == levelInfo) {
                        setBase(a, nullptr, false);
                    }
                }
            });
            levelinfo::bStartup(levelInfo) = 0;
        }
        for (size_t i = 0; i < actors.size(); i++) {
            if (actors[i] && !actors[i]->destroyed) {
                vm::event(actors[i], Name("PostPostBeginPlay"));
            }
        }
        std::vector<UObject*> sorted(actors.begin(), actors.begin() + std::min<ptrdiff_t>(2, static_cast<ptrdiff_t>(actors.size())));
        for (size_t i = 2; i < actors.size(); i++) {
            if (actors[i] && actor::bStatic(actors[i])) {
                sorted.push_back(actors[i]);
            }
        }
        firstDynamicActor = sorted.size();
        for (size_t i = 2; i < actors.size(); i++) {
            if (actors[i] && !actor::bStatic(actors[i])) {
                sorted.push_back(actors[i]);
            }
        }
        actors = sorted;
        actorsVersion++;
#ifdef __vita__
        extern void clearVitaAllActorsCache();
        clearVitaAllActorsCache();
#endif
        level->actors = actors;
        collisionHash.sync(actors);
        if (gameInfo) {
            vm::event(gameInfo, Name("DetailChange"));
        }
#ifdef __vita__
        {
            uint64_t tMapEnd = sceKernelGetProcessTimeWide();
            char mbuf[256];
            int mn = std::snprintf(mbuf, sizeof(mbuf),
                "[World::loadMap] %s (restored=%d): total=%.1fms (pkg=%.1fms, level=%.1fms, flush=%.1fms, setup=%.1fms, beginPlay=%.1fms, actors=%u)\n",
                parsed.map.c_str(), restored ? 1 : 0,
                static_cast<double>(tMapEnd - tMap0) * 0.001,
                static_cast<double>(tMapPkg - tMap0) * 0.001,
                static_cast<double>(tMapLevel - tMapPkg) * 0.001,
                static_cast<double>(tMapFlush - tMapLevel) * 0.001,
                static_cast<double>(tMapPreBegin - tMapFlush) * 0.001,
                static_cast<double>(tMapEnd - tMapPreBegin) * 0.001,
                static_cast<unsigned>(actors.size()));
            vitaWorldLog(mbuf, std::min<int>(mn, static_cast<int>(sizeof(mbuf) - 1)));
        }
#endif
        runtimeStart = objects::all().size();
        if (netMode == NM_DedicatedServer || netMode == NM_ListenServer) {
            std::string section = config::system().get("Engine.Engine", "GameEngine").value_or("Engine.GameEngine");
            for (const std::string& entry : config::system().getAll(section, "ServerActors")) {
                std::istringstream words(entry);
                std::string className;
                words >> className;
                if (className.find("UdpServerUplink") != std::string::npos) {
                    continue;
                }
                UObject* serverActor = spawn(objects::findClass(className), nullptr, Name(), {}, {}, nullptr, true);
                for (std::string setting; serverActor && words >> setting;) {
                    size_t equals = setting.find('=');
                    UProperty* property = equals == std::string::npos ? nullptr : serverActor->cls->findProperty(Name(setting.substr(0, equals)));
                    if (property) {
                        property->fromText(serverActor->data + property->offset, setting.substr(equals + 1));
                    }
                }
            }
        }

        UClass* playerClass = nullptr;
        std::string className = option(parsed, "Class");
        if (!className.empty()) {
            playerClass = objects::findClass(className);
        }
        if (!playerClass) {
            auto defaultClass = config::user().get("DefaultPlayer", "Class");
            playerClass = objects::findClass(defaultClass ? *defaultClass : "DeusEx.JCDentonMale");
        }
        objects::flushLoads();
        if (netMode != NM_DedicatedServer && !viewport) {
            viewport = objects::newObject(engineClasses().viewport, objects::packageObject(Name("Transient")), Name("Viewport0"), 0);
            UClass* consoleClass = objects::findClass(config::system().get("Engine.Engine", "Console").value_or("Engine.Console"));
            if (consoleClass) {
                UObject* consoleObject = objects::newObject(consoleClass, objects::packageObject(Name("Transient")), Name(), 0);
                console::Viewport(consoleObject) = viewport;
                player::Console(viewport) = consoleObject;
            }
        }
        if (gameInfo && playerClass && netMode != NM_DedicatedServer) {
            vm::Call login(gameInfo, Name("Login"));
            login.s(parsed.portal).s(optionsString(parsed)).s("").obj(playerClass).run();
            UObject* pawn = login.returnValue() ? *reinterpret_cast<UObject**>(login.returnValue()) : nullptr;
            if (!pawn) {
                std::string error = login.parameter(2) ? *reinterpret_cast<std::string*>(login.parameter(2)) : std::string();
                std::fprintf(stderr, "login failed: %s\n", error.c_str());
                return false;
            }
            UObject* oldActor = player::Actor(viewport);
            if (oldActor) {
                playerpawn::Player(oldActor) = nullptr;
            }
            playerpawn::Player(pawn) = viewport;
            player::Actor(viewport) = pawn;
            localPlayer = pawn;
            vm::event(pawn, Name("Possess"));
            vm::event(pawn, Name("TravelPreAccept"));
            std::vector<UObject*> accepted = applyTravel(pawn);
            for (auto it = accepted.rbegin(); it != accepted.rend(); ++it) {
                vm::event(*it, Name("TravelPreAccept"));
            }
            vm::Call(gameInfo, Name("AcceptInventory")).obj(pawn).run();
            for (auto it = accepted.rbegin(); it != accepted.rend(); ++it) {
                vm::event(*it, Name("TravelPostAccept"));
            }
            vm::event(pawn, Name("TravelPostAccept"));
            vm::Call(gameInfo, Name("PostLogin")).obj(pawn).run();
        }
        return true;
    }

    std::string World::urlOption(std::string_view key) const
    {
        return option(parseUrl(url), key);
    }

    std::string World::travelString(UObject* player) const
    {
        std::string out;
        std::deque<UObject*> queue { player };
        std::unordered_set<UObject*> seen { player };
        while (!queue.empty()) {
            UObject* object = queue.front();
            queue.pop_front();
            char header[512];
            std::snprintf(header, sizeof(header), "Class=%s Name=%s Ptr=%08x\r\n{\r\n", object->cls->pathName().c_str(), object->name.c_str(), object->handle);
            out += header;
            for (UProperty* property : object->cls->properties) {
                if (!(property->propertyFlags & CPF_Travel)) {
                    continue;
                }
                for (int32_t i = 0; i < property->arrayDim; i++) {
                    size_t offset = property->offset + static_cast<size_t>(i) * property->elementSize();
                    if (object->cls->defaultObject && property->equals(object->data + offset, object->cls->defaultObject->data + offset)) {
                        continue;
                    }
                    std::string text;
                    if (property->type == PropType::Object) {
                        UObject* value = *reinterpret_cast<UObject**>(object->data + offset);
                        if (value) {
                            char pointer[16];
                            std::snprintf(pointer, sizeof(pointer), "%08x ", value->handle);
                            text = pointer + value->name.str();
                            if (seen.insert(value).second) {
                                queue.push_back(value);
                            }
                        } else {
                            text = "None";
                        }
                    } else {
                        text = property->toText(object->data + offset);
                        std::replace(text.begin(), text.end(), '\n', '\\');
                    }
                    out += property->name.str();
                    if (property->arrayDim > 1) {
                        out += "[" + std::to_string(i) + "]";
                    }
                    out += "=" + text + "\r\n";
                }
            }
            out += "}\r\n";
        }
        return out;
    }

    std::vector<TravelActor> World::collectTravel()
    {
        std::vector<TravelActor> result;
        UObject* player = localPlayer;
        if (!player || player->destroyed) {
            return result;
        }
        std::vector<UObject*> travellers;
        std::deque<UObject*> queue { player };
        std::unordered_set<UObject*> seen { player };
        while (!queue.empty()) {
            UObject* object = queue.front();
            queue.pop_front();
            bool isActor = object->isA(engineClasses().actor);
            if (isActor && !actor::bTravel(object)) {
                continue;
            }
            if (isActor && !object->destroyed) {
                travellers.push_back(object);
            }
            for (UProperty* property : object->cls->properties) {
                if (!(property->propertyFlags & CPF_Travel) || property->type != PropType::Object) {
                    continue;
                }
                for (int32_t i = 0; i < property->arrayDim; i++) {
                    size_t offset = property->offset + static_cast<size_t>(i) * property->elementSize();
                    if (object->cls->defaultObject && property->equals(object->data + offset, object->cls->defaultObject->data + offset)) {
                        continue;
                    }
                    UObject* value = *reinterpret_cast<UObject**>(object->data + offset);
                    if (value && seen.insert(value).second) {
                        queue.push_back(value);
                    }
                }
            }
        }
        std::unordered_set<UObject*> travellerSet(travellers.begin(), travellers.end());
        for (UObject* a : travellers) {
            TravelActor entry;
            entry.cls = a->cls;
            entry.original = a;
            entry.isPlayer = a == player;
            for (UProperty* property : a->cls->properties) {
                if (!(property->propertyFlags & CPF_Travel)) {
                    continue;
                }
                for (int32_t i = 0; i < property->arrayDim; i++) {
                    size_t offset = property->offset + static_cast<size_t>(i) * property->elementSize();
                    if (a->cls->defaultObject && property->equals(a->data + offset, a->cls->defaultObject->data + offset)) {
                        continue;
                    }
                    TravelValue value;
                    value.property = property;
                    value.index = i;
                    value.data.resize(property->elementSize() + 16);
                    property->construct(value.data.data());
                    property->copy(value.data.data(), a->data + offset);
                    if (property->type == PropType::Object) {
                        UObject* ref = *reinterpret_cast<UObject**>(value.data.data());
                        if (ref && ref->isA(engineClasses().actor) && travellerSet.find(ref) == travellerSet.end()) {
                            *reinterpret_cast<UObject**>(value.data.data()) = nullptr;
                        }
                    }
                    entry.values.push_back(std::move(value));
                }
            }
            result.push_back(std::move(entry));
        }
        return result;
    }

    void World::releaseTravel(std::vector<TravelActor>& travel)
    {
        for (TravelActor& entry : travel) {
            for (TravelValue& value : entry.values) {
                value.property->destroy(value.data.data());
            }
        }
        travel.clear();
    }

    void World::preserveTravelObjects(const std::vector<TravelActor>& travel, Name oldLevelPkg)
    {
        if (travel.empty() || oldLevelPkg.none()) {
            return;
        }
        Linker* oldLinker = objects::findLinker(oldLevelPkg);
        UObject* oldPkgObj = oldLinker ? oldLinker->packageObject : nullptr;
        if (!oldPkgObj) {
            return;
        }
        UObject* transientPkg = objects::packageObject(Name("Transient"));
        UClass* actorClass = engineClasses().actor;
        std::unordered_set<UObject*> liveObjects;
        const auto& allObjs = objects::all();
        liveObjects.reserve(allObjs.size());
        for (UObject* o : allObjs) {
            liveObjects.insert(o);
        }
        std::deque<UObject*> queue;
        std::unordered_set<UObject*> visited;
        auto enqueue = [&](UObject* obj) {
            if (!obj || !liveObjects.count(obj) || obj->destroyed || !obj->cls || obj->isA(actorClass)) {
                return;
            }
            if (visited.insert(obj).second) {
                queue.push_back(obj);
            }
        };
        for (const TravelActor& entry : travel) {
            for (const TravelValue& value : entry.values) {
                if (value.property && value.property->type == PropType::Object) {
                    enqueue(*reinterpret_cast<UObject* const*>(value.data.data()));
                }
            }
        }
        while (!queue.empty()) {
            UObject* obj = queue.front();
            queue.pop_front();
            objects::ensureLoaded(obj);
            bool fromOldPkg = (obj->linker == oldLinker) || (obj->outermost() == oldPkgObj);
            if (fromOldPkg) {
                obj->outer = transientPkg;
                if (obj->linker == oldLinker) {
                    obj->linker = nullptr;
                    obj->exportRef = 0;
                }
            }
            if (!obj->cls || !obj->data) {
                continue;
            }
            for (UProperty* property : obj->cls->properties) {
                if (property->type != PropType::Object) {
                    continue;
                }
                for (int32_t i = 0; i < property->arrayDim; i++) {
                    size_t offset = property->offset + static_cast<size_t>(i) * property->elementSize();
                    UObject*& child = *reinterpret_cast<UObject**>(obj->data + offset);
                    if (!child) {
                        continue;
                    }
                    if (!liveObjects.count(child) || child->destroyed || !child->cls) {
                        child = nullptr;
                        continue;
                    }
                    if (child->isA(actorClass)) {
                        if (child->linker == oldLinker || child->outermost() == oldPkgObj) {
                            child = nullptr;
                        }
                    } else if (child->linker == oldLinker || child->outermost() == oldPkgObj || child->outermost() == transientPkg) {
                        enqueue(child);
                    }
                }
            }
        }
    }

    std::vector<UObject*> World::applyTravel(UObject* player)
    {
        std::vector<UObject*> accepted;
        if (incomingTravel.empty()) {
            return accepted;
        }
        std::unordered_map<UObject*, UObject*> remap;
        std::vector<std::pair<TravelActor*, UObject*>> targets;
        for (TravelActor& entry : incomingTravel) {
            UObject* target = nullptr;
            if (entry.isPlayer) {
                target = player;
            } else {
                target = spawn(entry.cls, player, Name(), actor::Location(player), actor::Rotation(player), nullptr, true);
                if (target) {
                    accepted.push_back(target);
                }
            }
            if (target) {
                remap[entry.original] = target;
                targets.emplace_back(&entry, target);
            }
        }
        for (auto& [entry, target] : targets) {
            for (TravelValue& value : entry->values) {
                UProperty* property = value.property;
                if (!target->cls->isChildOf(cast<UStruct>(property->outer))) {
                    continue;
                }
                uint8_t* destination = target->data + property->offset + static_cast<size_t>(value.index) * property->elementSize();
                if (property->type == PropType::Object) {
                    UObject* reference = *reinterpret_cast<UObject**>(value.data.data());
                    auto mapped = remap.find(reference);
                    if (mapped != remap.end()) {
                        reference = mapped->second;
                    } else if (reference && reference->isA(engineClasses().actor)) {
                        reference = nullptr;
                    }
                    *reinterpret_cast<UObject**>(destination) = reference;
                } else {
                    property->copy(destination, value.data.data());
                }
            }
        }
        releaseTravel(incomingTravel);
        return accepted;
    }

    UObject* World::spawn(UClass* cls, UObject* owner, Name tag, const Vector& location, const Rotator& rotation, UObject* templateActor, bool noCollisionFail, UObject* instigator, bool remoteOwned)
    {
        if (!cls) {
            return nullptr;
        }
        objects::ensureLoaded(cls);
        cls->linkClass();
        if ((cls->classFlags & CLASS_Abstract) || !cls->isChildOf(engineClasses().actor)) {
            std::fprintf(stderr, "spawn failed: class %s is abstract or not an actor\n", cls->name.c_str());
            return nullptr;
        }
        UObject* defaults = cls->defaultObject;
        if (actor::bStatic(defaults) || actor::bNoDelete(defaults)) {
            std::fprintf(stderr, "spawn failed: class %s is static or nodelete\n", cls->name.c_str());
            return nullptr;
        }
#ifdef __vita__
        // O(1) per-category ring/cap tracking for transient combat VFX and dynamic decals (excluding Shadow)
        // so heavy firefights never balloon to 300+ actors or linearly scan actors[] on every bullet/hit.
        int vitaVfxBucketIdx = -1;
        static ULevel* vitaVfxCapLevel = nullptr;
        static std::vector<UObject*> vitaVfxBuckets[9];
        if (vitaVfxCapLevel != level) {
            vitaVfxCapLevel = level;
            for (auto& b : vitaVfxBuckets) {
                b.clear();
            }
        }
        {
            static const Name nameBd("BloodDrop");
            static const Name nameBs("BloodSpurt");
            static const Name nameSc("ShellCasing");
            static const Name nameFf("FleshFragment");
            static const Name nameFr("Fragment");
            static const Name nameSt("SmokeTrail");
            static const Name nameTr("Tracer");
            static const Name nameSp("Spark");
            static const Name nameMf("MuzzleFlash");
            static const Name nameDecal("Decal");
            static const Name nameShadow("Shadow");
            auto classIsOrChildOf = [](const UStruct* c, Name target) {
                for (const UStruct* cur = c; cur; cur = cur->superStruct()) {
                    if (cur->name == target) {
                        return true;
                    }
                }
                return false;
            };
            int cap = 0;
            bool recycleOldest = false;
            if (cls->name == nameBd) { vitaVfxBucketIdx = 0; cap = 4; }
            else if (cls->name == nameBs) { vitaVfxBucketIdx = 1; cap = 3; }
            else if (cls->name == nameSc) { vitaVfxBucketIdx = 2; cap = 4; }
            else if (cls->name == nameFf) { vitaVfxBucketIdx = 3; cap = 5; }
            else if (cls->name == nameSt) { vitaVfxBucketIdx = 4; cap = 5; }
            else if (cls->name == nameTr) { vitaVfxBucketIdx = 5; cap = 4; }
            else if (cls->name == nameSp) { vitaVfxBucketIdx = 6; cap = 4; }
            else if (cls->name == nameMf) { vitaVfxBucketIdx = 8; cap = 4; }
            else if (classIsOrChildOf(cls, nameFr)) { vitaVfxBucketIdx = 6; cap = 6; }
            else if (classIsOrChildOf(cls, nameDecal) && !classIsOrChildOf(cls, nameShadow)) {
                vitaVfxBucketIdx = 7;
                cap = 24;
                recycleOldest = true;
            }
            if (vitaVfxBucketIdx >= 0) {
                auto& bucket = vitaVfxBuckets[vitaVfxBucketIdx];
                size_t write = 0;
                for (size_t i = 0; i < bucket.size(); i++) {
                    UObject* ex = bucket[i];
                    if (ex && !ex->destroyed && !actor::bDeleteMe(ex)) {
                        bucket[write++] = ex;
                    }
                }
                bucket.resize(write);
                if (static_cast<int>(bucket.size()) >= cap) {
                    if (recycleOldest) {
                        UObject* oldest = bucket.front();
                        bucket.erase(bucket.begin());
                        destroy(oldest);
                    } else {
                        return nullptr;
                    }
                }
            }
        }
#endif
        UObject* source = templateActor ? templateActor : defaults;
        Vector spawnLocation = location;
        if ((actor::bCollideWorld(source) || actor::bCollideWhenPlacing(source)) && !noCollisionFail) {
            bool isCarcassClass = engineClasses().carcass && cls->isA(engineClasses().carcass);
            if (isCarcassClass) {
                // Carcasses have a wide 40u CollisionRadius and spawn at the dying pawn's exact location
                // (while the pawn still blocks actors). Try world-only findSpot first; if even that fails
                // in a tight corner/doorway, fall back to the dying pawn's location instead of vanishing.
                if (!findSpot(cylinderExtent(source), spawnLocation, false, false)) {
                    spawnLocation = location;
                }
            } else if (!findSpot(cylinderExtent(source), spawnLocation, false, true)) {
                return nullptr;
            }
        }
        UObject* a = objects::newObject(cls, level && level->outer ? level->outer : objects::packageObject(Name("Transient")), Name(), 0);
        if (templateActor) {
            cls->copyValue(a->data, templateActor->data);
            objects::syncObjectProperties(a);
        }
        actors.push_back(a);
        actorsVersion++;
#ifdef __vita__
        extern void notifyVitaAllActorsCacheSpawn(UObject*);
        notifyVitaAllActorsCacheSpawn(a);
        {
            std::lock_guard<std::mutex> lock(vitaRendererSpawnsMutex);
            vitaRendererPendingSpawns.push_back(a);
        }
#endif
        if (level) {
            level->actors.push_back(a);
        }
        actor::Tag(a) = tag.none() ? cls->name : tag;
        actor::Level(a) = levelInfo;
        actor::XLevel(a) = level;
        actor::bTicked(a) = tickParity ? 0 : 1;
        actor::Brush(a) = nullptr;
        actor::Location(a) = spawnLocation;
        actor::OldLocation(a) = spawnLocation;
        actor::Rotation(a) = rotation;
        if (remoteOwned) {
            std::swap(actor::Role(a), actor::RemoteRole(a));
        }
        collisionHash.update(a);
        region(a) = { levelInfo, -1, 0 };
        if (isPawn(a)) {
            *reinterpret_cast<PointRegion*>(pawn::FootRegion(a)) = { levelInfo, -1, 0 };
            *reinterpret_cast<PointRegion*>(pawn::HeadRegion(a)) = { levelInfo, -1, 0 };
        }
        if (engineClasses().playerPawnExt && a->isA(engineClasses().playerPawnExt)) {
            static const Name nameFlagBase("flagBase");
            static UClass* flagClass = nullptr;
            if (!flagClass) {
                flagClass = objects::findClass("Extension.FlagBase");
            }
            uint8_t* flagBase = a->propertyAddress(nameFlagBase);
            if (flagBase && flagClass && !*reinterpret_cast<UObject**>(flagBase)) {
                *reinterpret_cast<UObject**>(flagBase) = objects::newObject(flagClass, objects::packageObject(Name("Transient")), Name(), 0);
            }
        }
        if (owner) {
            setOwner(a, owner);
        }
        actor::Instigator(a) = instigator;
        static const Name nameSpawned("Spawned");
        static const Name namePreBeginPlay("PreBeginPlay");
        static const Name nameBeginPlay("BeginPlay");
        static const Name namePostBeginPlay("PostBeginPlay");
        static const Name nameSetInitialState("SetInitialState");
        static const Name namePostPostBeginPlay("PostPostBeginPlay");
        vm::event(a, nameSpawned);
        vm::event(a, namePreBeginPlay);
        vm::event(a, nameBeginPlay);
        if (a->destroyed || actor::bDeleteMe(a)) {
            return nullptr;
        }
        setLocationZone(a, actor::Location(a));
        actor::LastRenderTime(a) = -10.0f;
        vm::event(a, namePostBeginPlay);
        if (a->destroyed) {
            return nullptr;
        }
        if (!noCollisionFail && encroaches(a, actor::Location(a))) {
            destroy(a);
            return nullptr;
        }
        vm::event(a, nameSetInitialState);
        if (a->destroyed) {
            return nullptr;
        }
        if (!actor::Base(a) && actor::bCollideWorld(a) && (a->isA(engineClasses().decoration) || a->isA(engineClasses().inventory) || isPawn(a))) {
            uint8_t physics = actor::Physics(a);
            if (physics == PHYS_None || physics == PHYS_Rotating) {
                findBase(a);
            }
        }
        vm::event(a, namePostPostBeginPlay);
        if (a->destroyed) {
            return nullptr;
        }
        if (inTick) {
            newlySpawned.push_back(a);
        }
#ifdef __vita__
        if (vitaVfxBucketIdx >= 0 && !a->destroyed && !actor::bDeleteMe(a)) {
            vitaVfxBuckets[vitaVfxBucketIdx].push_back(a);
        }
#endif
        return a;
    }

    bool World::destroy(UObject* a)
    {
        if (!a) {
            return false;
        }
        if (actor::bStatic(a) || actor::bNoDelete(a)) {
            return false;
        }
        if (actor::bDeleteMe(a) || a->destroyed) {
            return true;
        }
        if (net && !net->canDestroy(a)) {
            return false;
        }
        if (a->stateFrame && a->stateFrame->state) {
            vm::event(a, Name("EndState"));
            if (a->destroyed) {
                return true;
            }
        }
        if (actor::Base(a)) {
            setBase(a, nullptr, true);
        }
        if (actor::StandingCount(a) > 0) {
            for (UObject* other : actors) {
                if (other && actor::Base(other) == a) {
                    setBase(other, nullptr, true);
                }
            }
        }
        collisionHash.remove(a);
        vm::event(a, Name("Destroyed"));
        if (a->destroyed) {
            return true;
        }
        for (UObject* other : actors) {
            if (!other || other == a || other->destroyed) {
                continue;
            }
            if (actor::Owner(other) == a) {
                setOwner(other, nullptr);
            } else {
                for (int i = 0; i < 4; i++) {
                    if (actor::Touching(other, i) == a) {
                        endTouch(a, other, true);
                    }
                }
            }
        }
        if (actor::Owner(a)) {
            vm::Call(actor::Owner(a), Name("LostChild")).obj(a).run();
        }
        auto it = std::find(actors.begin(), actors.end(), a);
        if (it != actors.end()) {
            *it = nullptr;
        }
        actorsVersion++;
        actor::bDeleteMe(a) = 1;
        if (UObject* iterator = actor::RenderInterface(a)) {
            actor::RenderInterface(a) = nullptr;
            if (!iterator->destroyed) {
                objects::destroyObject(iterator);
            }
        }
        a->destroyed = true;
        collisionHash.remove(a);
        if (net) {
            net->actorDestroyed(a);
        }
        audio::actorDestroyed(a);
        if (localPlayer == a) {
            localPlayer = nullptr;
        }
        destroyedActors.push_back(a);
        pendingCleanup = true;
        return true;
    }

    std::shared_ptr<const std::vector<UObject*>> World::liveActors()
    {
        uint64_t destroys = objects::destroyCount();
        if (!liveActorsCache || liveActorsVersion != actorsVersion || liveActorsDestroys != destroys) {
            auto list = std::make_shared<std::vector<UObject*>>();
            list->reserve(actors.size());
            for (UObject* a : actors) {
                if (a && !a->destroyed) {
                    list->push_back(a);
                }
            }
            liveActorsCache = list;
            liveActorsVersion = actorsVersion;
            liveActorsDestroys = destroys;
        }
        return liveActorsCache;
    }

    void World::cleanupDestroyed()
    {
        if (!pendingCleanup) {
            return;
        }
#ifdef __vita__
        static ULevel* lastCleanupLevel = nullptr;
        static uint64_t lastFullCleanupFrame = 0;
        static uint32_t deferredDestroyedCount = 0;
        if (lastCleanupLevel != level) {
            lastCleanupLevel = level;
            lastFullCleanupFrame = 0;
            deferredDestroyedCount = 0;
        }
        bool needImmediateScrub = (frame == 0);
        UEventManager* manager = levelInfo ? cast<UEventManager>(levelinfo::EventManager(levelInfo)) : nullptr;
        static const Name nameEf("Effects");
        static const Name nameFr("Fragment");
        static const Name nameDc("Decal");
        static const Name nameBd("BloodDrop");
        static const Name nameSc("ShellCasing");
        static const Name nameFf("FleshFragment");
        static const Name nameFc("FireComet");
        for (UObject* a : destroyedActors) {
            if (manager) {
                manager->destroyActor(a);
            }
            if (!needImmediateScrub && a && a->cls) {
                bool disposable = false;
                for (const UStruct* s = a->cls; s; s = s->superStruct()) {
                    if (s->name == nameEf || s->name == nameFr || s->name == nameDc
                        || s->name == nameBd || s->name == nameSc || s->name == nameFf || s->name == nameFc) {
                        disposable = true;
                        break;
                    }
                }
                if (!disposable) {
                    needImmediateScrub = true;
                }
            }
        }
        deferredDestroyedCount += static_cast<uint32_t>(destroyedActors.size());
        destroyedActors.clear();
        if (!needImmediateScrub && deferredDestroyedCount < 64 && frame >= lastFullCleanupFrame && (frame - lastFullCleanupFrame) < 30u) {
            return;
        }
        pendingCleanup = false;
        lastFullCleanupFrame = frame;
        deferredDestroyedCount = 0;
        auto scrub = [](UObject* object) {
            if (!object || object->destroyed || !object->data || !object->cls) {
                return;
            }
            for (size_t offset : objectReferences(object->cls)) {
                UObject*& reference = *reinterpret_cast<UObject**>(object->data + offset);
                if (reference && reference->destroyed) {
                    reference = nullptr;
                }
            }
        };
        for (size_t i = firstDynamicActor; i < actors.size(); i++) {
            UObject* a = actors[i];
            if (a && !a->destroyed && a->data && !actor::bStatic(a)) {
                scrub(a);
            }
        }
        const std::vector<UObject*>& all = objects::all();
        for (size_t i = runtimeStart; i < all.size(); i++) {
            UObject* obj = all[i];
            if (!obj || obj->destroyed || !obj->data || !obj->cls) {
                continue;
            }
            scrub(obj);
        }
        actors.erase(std::remove(actors.begin() + std::min<ptrdiff_t>(2, static_cast<ptrdiff_t>(actors.size())), actors.end(), nullptr), actors.end());
        actorsVersion++;
        {
            std::lock_guard<std::mutex> lock(vitaRendererSpawnsMutex);
            vitaRendererCompactionCount++;
        }
        if (level) {
            level->actors = actors;
        }
#else
        pendingCleanup = false;
        UEventManager* manager = levelInfo ? cast<UEventManager>(levelinfo::EventManager(levelInfo)) : nullptr;
        for (UObject* a : destroyedActors) {
            if (manager) {
                manager->destroyActor(a);
            }
        }
        destroyedActors.clear();
        auto scrub = [](UObject* object) {
            if (!object || object->destroyed || !object->data || !object->cls) {
                return;
            }
            for (size_t offset : objectReferences(object->cls)) {
                UObject*& reference = *reinterpret_cast<UObject**>(object->data + offset);
                if (reference && reference->destroyed) {
                    reference = nullptr;
                }
            }
        };
        for (UObject* a : actors) {
            scrub(a);
        }
        const std::vector<UObject*>& all = objects::all();
        for (size_t i = runtimeStart; i < all.size(); i++) {
            scrub(all[i]);
        }
        actors.erase(std::remove(actors.begin() + std::min<ptrdiff_t>(2, static_cast<ptrdiff_t>(actors.size())), actors.end(), nullptr), actors.end());
        actorsVersion++;
        {
            std::lock_guard<std::mutex> lock(vitaRendererSpawnsMutex);
            vitaRendererCompactionCount++;
        }
        if (level) {
            level->actors = actors;
        }
#endif
    }

    bool World::inStasis(UObject* a)
    {
        if (netMode != NM_Standalone || timeSeconds - actor::LastRenderTime(a) <= 5.0f || !actor::bStasis(a)) {
            return false;
        }
#ifdef __vita__
        if (localPlayer) {
            UObject* ow = actor::Owner(a);
            if (ow == localPlayer || (ow && !ow->destroyed && actor::Owner(ow) == localPlayer)) {
                return false;
            }
        }
#endif
        uint8_t physics = actor::Physics(a);
        if (!actor::bForceStasis(a) && physics != PHYS_None && physics != PHYS_Rotating) {
            return false;
        }
        uint8_t zone = region(a).zoneNumber;
        float zoneRenderTime = level && level->model && zone < level->model->zones.size() ? level->model->zones[zone].lastRenderTime : 0.0f;
        return timeSeconds - zoneRenderTime > 5.0f || actor::DistanceFromPlayer(a) > 1200.0f;
    }

    bool World::tickTimer(UObject* a, float deltaSeconds)
    {
        float timerRate = actor::TimerRate(a);
        if (timerRate > 0) {
            float& counter = actor::TimerCounter(a);
            counter += deltaSeconds;
            if (counter >= timerRate) {
                int passed = static_cast<int>(counter / timerRate);
                counter -= timerRate * static_cast<float>(passed);
                if (!actor::bTimerLoop(a)) {
                    actor::TimerRate(a) = 0;
                }
                static const Name nameTimer("Timer");
                vm::event(a, nameTimer);
                if (a->destroyed) {
                    return false;
                }
            }
        }

        return true;
    }

#ifdef __vita__
    namespace {
        struct VitaClassCacheEntry {
            UClass* cls = nullptr;
            UFunction* tickFn = nullptr;
            uint32_t flags = 0;
        };
        constexpr uint32_t VCF_ScriptedPawn = 1u << 0;
        constexpr uint32_t VCF_Shadow       = 1u << 1;
        constexpr uint32_t VCF_Mover        = 1u << 2;
        constexpr uint32_t VCF_ConPlay      = 1u << 3;
        constexpr uint32_t VCF_Pawn         = 1u << 4;
        constexpr uint32_t VCF_HasClassTick = 1u << 5;
        constexpr uint32_t VCF_Effect       = 1u << 6;
        constexpr uint32_t VCF_Decal        = 1u << 7;
        constexpr uint32_t VCF_Fragment     = 1u << 8;
        constexpr uint32_t VCF_Animal       = 1u << 9;
        constexpr uint32_t VCF_TinyDebris   = 1u << 10;
        constexpr uint32_t VCF_PureDeco     = 1u << 11;
        constexpr uint32_t VCF_BloodPool    = 1u << 12;
        constexpr uint32_t VCF_Inventory    = 1u << 13;
        constexpr uint32_t VCF_ChargedPick  = 1u << 14;
        constexpr uint32_t VCF_DeusExPlayer = 1u << 15;
        constexpr uint32_t VCF_PureDxMover  = 1u << 16;
        VitaClassCacheEntry vitaClassCache[256];

        inline bool isVitaEmptyTickFn(UFunction* fn)
        {
            return !fn || (fn->nativeIndex == 0 && (fn->outer == engineClasses().actor || fn->script.size() <= 3));
        }

        inline const VitaClassCacheEntry& getVitaClassEntry(UClass* cls)
        {
            static const VitaClassCacheEntry emptyEntry {};
            if (!cls) {
                return emptyEntry;
            }
            size_t slot = (reinterpret_cast<uintptr_t>(cls) >> 4) & 255u;
            VitaClassCacheEntry& e = vitaClassCache[slot];
            if (e.cls == cls) {
                return e;
            }
            static const Name nameSP("ScriptedPawn");
            static const Name nameAn("Animal");
            static const Name nameSh("Shadow");
            static const Name nameMv("Mover");
            static const Name nameCp("ConPlay");
            static const Name namePn("Pawn");
            static const Name nameEf("Effects");
            static const Name nameFr("Fragment");
            static const Name nameBd("BloodDrop");
            static const Name nameFf("FleshFragment");
            static const Name nameFc("FireComet");
            static const Name nameSc("ShellCasing");
            static const Name namePg("ParticleGenerator");
            static const Name namePi("ParticleIterator");
            static const Name nameDc("Decal");
            static const Name nameBp("BloodPool");
            static const Name nameDxDeco("DeusExDecoration");
            static const Name nameDeco("Decoration");
            static const Name nameDxMover("DeusExMover");
            static const Name nameInv("Inventory");
            static const Name nameChg("ChargedPickup");
            static const Name nameDxPl("DeusExPlayer");
            static const Name nameTk("Tick");
            uint32_t f = 0;
            bool isHeavyGib = false;
            bool isTinyDebris = false;
            bool isDxDeco = false;
            bool isDxMover = false;
            for (const UStruct* s = cls; s; s = s->superStruct()) {
                if (s->name == nameSP) f |= VCF_ScriptedPawn;
                else if (s->name == nameAn) f |= VCF_Animal;
                else if (s->name == nameSh) f |= VCF_Shadow;
                else if (s->name == nameMv) f |= VCF_Mover;
                else if (s->name == nameDxMover) isDxMover = true;
                else if (s->name == nameCp) f |= VCF_ConPlay;
                else if (s->name == namePn) f |= VCF_Pawn;
                else if (s->name == nameBd || s->name == nameFf || s->name == nameSc) { isHeavyGib = true; isTinyDebris = true; }
                else if (s->name == nameFc) isHeavyGib = true;
                else if (s->name == nameFr) f |= VCF_Fragment;
                else if (s->name == nameEf || s->name == namePg || s->name == namePi) f |= VCF_Effect;
                else if (s->name == nameBp) f |= VCF_BloodPool;
                else if (s->name == nameDc) f |= VCF_Decal;
                else if (s->name == nameDxDeco) isDxDeco = true;
                else if (s->name == nameInv) f |= VCF_Inventory;
                else if (s->name == nameChg) f |= VCF_ChargedPick;
                else if (s->name == nameDxPl) f |= VCF_DeusExPlayer;
            }
            if (isHeavyGib) {
                f &= ~VCF_Fragment;
                f |= VCF_Effect;
            }
            if (isTinyDebris) {
                f |= VCF_TinyDebris;
            }
            UFunction* tickFn = cls->findFunction(nameTk);
            if (isVitaEmptyTickFn(tickFn)) {
                tickFn = nullptr;
            } else {
                f |= VCF_HasClassTick;
                if (isDxDeco && tickFn->outer && (tickFn->outer->name == nameDxDeco || tickFn->outer->name == nameDeco)) {
                    f |= VCF_PureDeco;
                }
                if (isDxMover && tickFn->outer && tickFn->outer->name == nameDxMover) {
                    f |= VCF_PureDxMover;
                }
            }
            e.cls = cls;
            e.tickFn = tickFn;
            e.flags = f;
            return e;
        }
        inline uint32_t getVitaClassFlags(UClass* cls)
        {
            return getVitaClassEntry(cls).flags;
        }
        std::vector<size_t> vitaActiveTickIndices;
        UObject* vitaActiveTickLevel = nullptr;
        uint64_t vitaActiveTickVersion = ~uint64_t(0);
    }

    void clearVitaTickClassCache()
    {
        for (auto& e : vitaClassCache) {
            e.cls = nullptr;
            e.tickFn = nullptr;
            e.flags = 0;
        }
        vitaActiveTickIndices.clear();
        vitaActiveTickLevel = nullptr;
        vitaActiveTickVersion = ~uint64_t(0);
    }
#endif

    bool World::tickActor(UObject* a, float deltaSeconds)
    {
        if (!a || a->destroyed) {
            return true;
        }
        UObject* owner = actor::Owner(a);
        if (owner && !owner->destroyed && actor::bTicked(owner) != tickParity) {
            newlySpawned.push_back(a);
            return false;
        }
        actor::bTicked(a) = tickParity;
#ifdef __vita__
        const VitaClassCacheEntry& classEntry = getVitaClassEntry(a->cls);
        const uint32_t cf = classEntry.flags;
        bool isScriptedPawn = (cf & VCF_ScriptedPawn) != 0;
        bool isPawnActor = (cf & VCF_Pawn) != 0;
        bool profPawn = isScriptedPawn && ((frame & 7u) == 0u);
        if (isScriptedPawn) {
            vitaTickProf.pawnCount++;
        }
        auto tp0 = profPawn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
        if (isScriptedPawn && !deusex::scriptedPawnTick(*this, a, deltaSeconds)) {
            return true;
        }
#else
        static const Name nameScriptedPawn("ScriptedPawn");
        bool isPawnActor = isPawn(a);
        if (a->isA(nameScriptedPawn) && !deusex::scriptedPawnTick(*this, a, deltaSeconds)) {
            return true;
        }
#endif
        if (inStasis(a)) {
            if (actor::bTransient(a) && actor::Role(a) >= 2) {
                destroy(a);
            }
            return true;
        }

        updateAnimation(a, deltaSeconds);
        if (a->destroyed) {
            return true;
        }

        uint8_t role = actor::Role(a);
        if (isPawnActor && role == ROLE_SimulatedProxy) {
            if (pawn::bIsPlayer(a) && !pawn::bCanFly(a) && !zoneinfo::bWaterZone(zoneOf(a))) {
                CheckResult floor;
                Vector location = actor::Location(a);
                lineCheck(floor, location, location - Vector { 0, 0, 6 }, cylinderExtent(a), a, TRACE_AllColliding);
                if (floor.time == 1.0f || floor.normal.z < 0.7f) {
                    if (actor::Velocity(a).z == 0) {
                        actor::Velocity(a).z = -120.0f;
                    }
                    actor::Velocity(a) = actor::Velocity(a) + zoneinfo::ZoneGravity(zoneOf(a)) * (0.5f * deltaSeconds);
                }
            }
            moveSmooth(a, actor::Velocity(a) * deltaSeconds);
            static const Name nameSimulatedTick("Tick");
            vm::Call simulatedTick(a, nameSimulatedTick);
            if (simulatedTick.valid()) {
                simulatedTick.f(deltaSeconds).run();
            }
        } else if (actor::RemoteRole(a) == ROLE_AutonomousProxy) {
            if (role == ROLE_Authority && !tickTimer(a, deltaSeconds)) {
                return true;
            }
        } else if (role >= ROLE_SimulatedProxy) {
            bool local = (a == localPlayer) || (isPawnActor && localPlayerPawnOf(a) != nullptr);
            bool isPlayer = local || (isPawnActor && deusex::isBot(a));
            if (!isPlayer) {
                if (levelinfo::bPlayersOnly(levelInfo)) {
                    return true;
                }
#ifdef __vita__
                bool runTickEvent = true;
                float tickEventDelta = deltaSeconds;
                if ((cf & VCF_Inventory) && owner && !owner->destroyed && owner != localPlayer && owner->cls
                    && (getVitaClassFlags(owner->cls) & VCF_ScriptedPawn)
                    && pawn::Weapon(owner) == a) {
                    // NPC held weapons drive firing/reloading via stateFrame and Timer (still 100% 30Hz);
                    // stagger only DeusExWeapon.Tick() (which mostly handles player HUD/zoom/sway).
                    if (((frame + static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a) >> 4)) & 3u) != 0u) {
                        runTickEvent = false;
                    } else {
                        tickEventDelta = std::min(deltaSeconds * 4.0f, 0.20f);
                    }
                }
                if ((cf & VCF_PureDxMover) && !deusexmover::bPicking(a)) {
                    // DeusExMover.Tick() only updates lockpicking progress when bPicking != 0.
                    runTickEvent = false;
                }
                if (runTickEvent) {
                    if (!a->stateFrame) {
                        if (classEntry.tickFn) {
                            vm::Call tick(a, classEntry.tickFn);
                            tick.f(tickEventDelta).run();
                        }
                    } else {
                        static const Name nameTick("Tick");
                        UFunction* tickFn = vm::findEvent(a, nameTick);
                        if (!isVitaEmptyTickFn(tickFn)) {
                            vm::Call tick(a, tickFn);
                            tick.f(tickEventDelta).run();
                        }
                    }
                }
#else
                static const Name nameTick("Tick");
                vm::Call tick(a, nameTick);
                if (tick.valid()) {
                    tick.f(deltaSeconds).run();
                }
#endif
            } else {
                if (local && inputHook) {
                    inputHook(a, deltaSeconds);
                }
                static const Name namePlayerInput("PlayerInput");
                vm::Call playerInput(a, namePlayerInput);
                if (local && playerInput.valid()) {
                    playerInput.f(deltaSeconds).run();
                }
                static const Name namePlayerTick("PlayerTick");
                vm::Call playerTick(a, namePlayerTick);
                if (playerTick.valid()) {
                    playerTick.f(deltaSeconds).run();
                }
                if (local && inputHook) {
                    inputHook(a, -1.0f);
                }
            }
            if (a->destroyed) {
                return true;
            }

            if (role >= ROLE_Authority || (a->stateFrame && a->stateFrame->state && (a->stateFrame->state->stateFlags & STATE_Simulated))) {
#ifdef __vita__
                auto tpTickEnd = profPawn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
                if (profPawn) {
                    vitaTickProf.pawnTickMs += std::chrono::duration<double, std::milli>(tpTickEnd - tp0).count();
                }
#endif
#ifdef __vita__
                const char* stName = (profPawn && a->stateFrame && a->stateFrame->state) ? a->stateFrame->state->name.c_str() : nullptr;
#endif
                latent::poll(a, deltaSeconds);
                vm::runStateCode(a);
#ifdef __vita__
                if (profPawn) {
                    double stMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tpTickEnd).count();
                    vitaTickProf.pawnStateMs += stMs;
                    if (stMs > 0.05) {
                        const char* sname = stName ? stName : ((a->stateFrame && a->stateFrame->state) ? a->stateFrame->state->name.c_str() : "none");
                        bool found = false;
                        for (int k = 0; k < vitaTickProf.pawnStateTopCount; k++) {
                            if (vitaTickProf.pawnStateTop[k].name == sname) {
                                vitaTickProf.pawnStateTop[k].ms += stMs;
                                vitaTickProf.pawnStateTop[k].count++;
                                found = true;
                                break;
                            }
                        }
                        if (!found && vitaTickProf.pawnStateTopCount < 16) {
                            vitaTickProf.pawnStateTop[vitaTickProf.pawnStateTopCount++] = { sname, stMs, 1 };
                        }
                    }
                }
#endif
            }
            if (a->destroyed) {
                return true;
            }

            if (!tickTimer(a, deltaSeconds)) {
                return true;
            }

            float& lifeSpan = actor::LifeSpan(a);
            if (lifeSpan != 0) {
                lifeSpan -= deltaSeconds;
                if (lifeSpan <= 0.0001f) {
                    static const Name nameExpired("Expired");
                    vm::event(a, nameExpired);
                    destroy(a);
                    return true;
                }
            }

            if (actor::Physics(a) != PHYS_None && role != ROLE_AutonomousProxy) {
#ifdef __vita__
                auto tpPhys0 = profPawn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
#endif
                performPhysics(a, deltaSeconds);
#ifdef __vita__
                if (profPawn) {
                    vitaTickProf.pawnPhysMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tpPhys0).count();
                }
#endif
            }
            if (a->destroyed) {
                return true;
            }

        } else if (actor::Physics(a) == PHYS_Falling) {
            performPhysics(a, deltaSeconds);
        }
        if (a->destroyed) {
            return true;
        }

        if (isPawnActor) {
            if (pawn::bIsPlayer(a) && role >= ROLE_AutonomousProxy) {
                static const Name nameUpdateEyeHeight("UpdateEyeHeight");
                vm::Call eyeHeight(a, nameUpdateEyeHeight);
                if (eyeHeight.valid()) {
                    eyeHeight.f(deltaSeconds).run();
                }
            }
            if (role != ROLE_Authority) {
                return true;
            }
#ifdef __vita__
            auto tpSense0 = profPawn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
#endif
            tickPawnSenses(a, deltaSeconds);
#ifdef __vita__
            if (profPawn) {
                vitaTickProf.pawnSenseMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tpSense0).count();
            }
#endif
            float& painTime = pawn::PainTime(a);
            if (painTime > 0) {
                painTime -= deltaSeconds;
                if (painTime < 0.001f) {
                    painTime = 0;
                    static const Name namePainTimer("PainTimer");
                    vm::event(a, namePainTimer);
                }
            }
            float& speechTime = pawn::SpeechTime(a);
            if (speechTime > 0) {
                speechTime -= deltaSeconds;
                if (speechTime < 0.001f) {
                    speechTime = 0;
                    static const Name nameSpeechTimer("SpeechTimer");
                    vm::event(a, nameSpeechTimer);
                }
            }
        }
        return true;
    }

    void World::tick(float deltaSeconds)
    {
        if (!levelInfo) {
            return;
        }
        vm::resetRunaway();
        float dilation = levelinfo::TimeDilation(levelInfo);
        if (dilation <= 0) {
            dilation = 1;
        }
        float delta = deltaSeconds * dilation + pendingSeconds;
        if (delta < 0.005f) {
            pendingSeconds = delta;
            return;
        }
        pendingSeconds = 0;
        pollLinks();
        timeSeconds += delta;
        levelinfo::TimeSeconds(levelInfo) = timeSeconds;
#ifdef __vita__
        if ((frame % 20) == 0) {
            std::time_t now = std::time(nullptr);
            std::tm local = *std::localtime(&now);
            levelinfo::Year(levelInfo) = local.tm_year + 1900;
            levelinfo::Month(levelInfo) = local.tm_mon + 1;
            levelinfo::DayOfWeek(levelInfo) = local.tm_wday;
            levelinfo::Day(levelInfo) = local.tm_mday;
            levelinfo::Hour(levelInfo) = local.tm_hour;
            levelinfo::Minute(levelInfo) = local.tm_min;
            levelinfo::Second(levelInfo) = local.tm_sec;
        }
#else
        std::time_t now = std::time(nullptr);
        std::tm local = *std::localtime(&now);
        levelinfo::Year(levelInfo) = local.tm_year + 1900;
        levelinfo::Month(levelInfo) = local.tm_mon + 1;
        levelinfo::DayOfWeek(levelInfo) = local.tm_wday;
        levelinfo::Day(levelInfo) = local.tm_mday;
        levelinfo::Hour(levelInfo) = local.tm_hour;
        levelinfo::Minute(levelInfo) = local.tm_min;
        levelinfo::Second(levelInfo) = local.tm_sec;
#endif
        delta = std::clamp(delta, 0.005f, 0.4f);
        frame++;

        paused = !levelinfo::Pauser(levelInfo).empty();
#ifdef __vita__
        auto wt0 = std::chrono::steady_clock::now();
        if ((frame & 15) == 1) {
            collisionHash.sync(actors);
        } else if (localPlayer && !localPlayer->destroyed) {
            collisionHash.update(localPlayer);
        }
#else
        collisionHash.sync(actors);
#endif
#ifdef __vita__
        auto wt1 = std::chrono::steady_clock::now();
        if (localPlayer && !localPlayer->destroyed && (frame & 3) == 2) {
            Vector viewLocation = actor::Location(localPlayer);
            for (UObject* a : actors) {
                if (a && !a->destroyed && !actor::bStatic(a)) {
                    actor::DistanceFromPlayer(a) = (actor::Location(a) - viewLocation).size();
                }
            }
        }
        auto wt2 = std::chrono::steady_clock::now();
#else
        if (localPlayer && !localPlayer->destroyed) {
            Vector viewLocation = actor::Location(localPlayer);
            for (UObject* a : actors) {
                if (a && !a->destroyed && !actor::bStatic(a)) {
                    actor::DistanceFromPlayer(a) = (actor::Location(a) - viewLocation).size();
                }
            }
        }
#endif
        if (!paused) {
            deusex::tickBots(*this, delta);
            inTick = true;
            newlySpawned.clear();
            int updated = 0;
#ifdef __vita__
            const bool profFrame = (frame & 7u) == 0u;
            vm::setVitaProfEnabled(profFrame);
            const bool rebuildActive = (vitaActiveTickLevel != levelInfo) || (actorsVersion != vitaActiveTickVersion) || ((frame & 15u) == 5u);
            if (rebuildActive) {
                vitaActiveTickIndices.clear();
                vitaActiveTickIndices.reserve(512);
                vitaActiveTickLevel = levelInfo;
                vitaActiveTickVersion = actorsVersion;
            }
            const size_t loopCount = rebuildActive ? (actors.size() > firstDynamicActor ? actors.size() - firstDynamicActor : 0) : vitaActiveTickIndices.size();
            UObject* playerWeapon = (localPlayer && !localPlayer->destroyed) ? pawn::Weapon(localPlayer) : nullptr;
            UObject* playerInHand = (localPlayer && !localPlayer->destroyed && (getVitaClassFlags(localPlayer->cls) & VCF_DeusExPlayer))
                ? deusexplayer::inHand(localPlayer) : nullptr;
            int vitaGibTicked = 0;
            int vitaFragTicked = 0;
            for (size_t idx = 0; idx < loopCount; idx++) {
                size_t i = rebuildActive ? (firstDynamicActor + idx) : vitaActiveTickIndices[idx];
                if (i >= actors.size()) {
                    continue;
                }
                UObject* a = actors[i];
                if (!a || a->destroyed) {
                    continue;
                }
                float actorDelta = delta;
                bool keepActive = true;
                if (a != localPlayer) {
                    uint32_t cf = getVitaClassFlags(a->cls);
                    UObject* aOwner = actor::Owner(a);
                    if (cf & VCF_Shadow) {
                        // Native C++ character shadow replacement: bypass UnrealScript Shadow.Tick()
                        // (DetachDecal/Trace/AttachDecal). SceneRenderer::drawDecal() traces and batches
                        // a 1-quad floor shadow natively at 100% full 30Hz for every visible pawn.
                        if (!aOwner || aOwner->destroyed || actor::bDeleteMe(aOwner)) {
                            destroy(a);
                            continue;
                        }
                        actor::Location(a) = actor::Location(aOwner);
                        actor::bTicked(a) = tickParity;
                        if (rebuildActive) {
                            vitaActiveTickIndices.push_back(i);
                        }
                        continue;
                    } else if (cf & VCF_Decal) {
                        // Non-shadow decals (BloodPool, BloodSplat, BulletHole, ScorchMark):
                        // Growing BloodPools tick at 15Hz (visually identical smooth growth);
                        // settled BloodPools and static decals tick at 3.75Hz with full delta accumulation.
                        if ((cf & VCF_BloodPool) && actor::DrawScale(a) < 1.0f) {
                            if (((frame + static_cast<uint32_t>(i)) & 3u) != 0u) {
                                actor::bTicked(a) = tickParity;
                                if (rebuildActive) vitaActiveTickIndices.push_back(i);
                                continue;
                            }
                            actorDelta = std::min(delta * 4.0f, 0.20f);
                        } else {
                            if (((frame + static_cast<uint32_t>(i)) & 7u) != 0u) {
                                actor::bTicked(a) = tickParity;
                                if (rebuildActive) vitaActiveTickIndices.push_back(i);
                                continue;
                            }
                            actorDelta = std::min(delta * 8.0f, 0.30f);
                        }
                    } else if (cf & VCF_ScriptedPawn) {
                        // Every pawn ticks at full 30Hz (no staggering) so distant sniper aim is 100% smooth.
                    } else if (cf & VCF_TinyDebris) {
                        // Settled tiny debris (PHYS_None) staggers at 1/8 rate;
                        // active mid-air BloodDrop/ShellCasing/FleshFragment: 4 full-rate/frame, rest 1/4 rate.
                        if (actor::Physics(a) == PHYS_None) {
                            if (((frame + static_cast<uint32_t>(i)) & 7u) != 0u) {
                                actor::bTicked(a) = tickParity;
                                if (rebuildActive) vitaActiveTickIndices.push_back(i);
                                continue;
                            }
                            actorDelta = std::min(delta * 8.0f, 0.25f);
                        } else {
                            if (vitaGibTicked >= 4 && ((frame + static_cast<uint32_t>(i)) & 3u) != 0u) {
                                actor::bTicked(a) = tickParity;
                                if (rebuildActive) vitaActiveTickIndices.push_back(i);
                                continue;
                            }
                            if (vitaGibTicked >= 4) {
                                actorDelta = std::min(delta * 4.0f, 0.16f);
                            }
                            vitaGibTicked++;
                        }
                    } else if (cf & VCF_Fragment) {
                        // Full 30Hz in normal combat; cap simultaneous crate explosion bursts (>6/frame)
                        if (vitaFragTicked >= 6 && ((frame + static_cast<uint32_t>(i)) & 3u) != 0u) {
                            actor::bTicked(a) = tickParity;
                            if (rebuildActive) vitaActiveTickIndices.push_back(i);
                            continue;
                        }
                        if (vitaFragTicked >= 6) {
                            actorDelta = std::min(delta * 4.0f, 0.20f);
                        }
                        vitaFragTicked++;
                    } else if (cf & VCF_PureDeco) {
                        // Stationary DeusExDecoration whose Tick() is literally DeusExDecoration.Tick
                        // (no subclass override): skip UnrealScript Tick() when idle (zero behavioral change).
                        if (actor::Physics(a) == PHYS_None
                            && actor::Velocity(a).zero()
                            && actor::TimerRate(a) == 0.0f
                            && actor::LifeSpan(a) == 0.0f
                            && actor::AnimRate(a) == 0.0f
                            && deusexdecoration::pushSoundId(a) == 0
                            && deusexdecoration::gradualHurtSteps(a) == 0
                            && !deusexdecoration::bFloating(a)
                            && (!deusexdecoration::bGenerateFlies(a) || deusexdecoration::flyGen(a) != nullptr)
                            && (!a->stateFrame || (!a->stateFrame->code && !a->stateFrame->latentAction))) {
                            actor::bTicked(a) = tickParity;
                            if (actor::DistanceFromPlayer(a) > 600.0f) {
                                keepActive = false;
                            }
                            if (rebuildActive && keepActive) {
                                vitaActiveTickIndices.push_back(i);
                            }
                            continue;
                        }
                    } else if (!(cf & (VCF_Mover | VCF_ConPlay | VCF_Pawn | VCF_Effect))) {
                        // Provably dormant non-pawn actor fast skip (zero behavioral change)
                        if (!(cf & VCF_HasClassTick)
                            && actor::Physics(a) == PHYS_None
                            && actor::TimerRate(a) == 0.0f
                            && actor::LifeSpan(a) == 0.0f
                            && actor::AnimRate(a) == 0.0f
                            && !actor::bAnimByOwner(a)
                            && (!a->stateFrame || (!a->stateFrame->state && !a->stateFrame->code && !a->stateFrame->latentAction))) {
                            actor::bTicked(a) = tickParity;
                            if (actor::DistanceFromPlayer(a) > 600.0f) {
                                keepActive = false;
                            }
                            if (rebuildActive && keepActive) {
                                vitaActiveTickIndices.push_back(i);
                            }
                            continue;
                        }
                        // Holstered invisible NPC inventory items (not currently held or switching weapon)
                        if (aOwner && !aOwner->destroyed && aOwner != localPlayer && aOwner->cls
                            && (getVitaClassFlags(aOwner->cls) & VCF_ScriptedPawn)
                            && pawn::Weapon(aOwner) != a
                            && pawn::PendingWeapon(aOwner) != a
                            && actor::Physics(a) == PHYS_None
                            && actor::TimerRate(a) == 0.0f
                            && (!a->stateFrame || (!a->stateFrame->code && !a->stateFrame->latentAction))) {
                            if (((frame + static_cast<uint32_t>(i)) & 7u) != 0u) {
                                if (rebuildActive) vitaActiveTickIndices.push_back(i);
                                continue;
                            }
                            actorDelta = std::min(delta * 8.0f, 0.25f);
                        } else if (aOwner == localPlayer && (cf & VCF_Inventory) && !(cf & VCF_ChargedPick)
                            && a != playerWeapon && a != playerInHand
                            && actor::Physics(a) == PHYS_None
                            && actor::TimerRate(a) == 0.0f
                            && (!a->stateFrame || (!a->stateFrame->code && !a->stateFrame->latentAction))) {
                            // Holstered non-charged player inventory items (spare weapons, ammo, etc.)
                            if (((frame + static_cast<uint32_t>(i)) & 7u) != 0u) {
                                if (rebuildActive) vitaActiveTickIndices.push_back(i);
                                continue;
                            }
                            actorDelta = std::min(delta * 8.0f, 0.25f);
                        }
                    }
                }
                if (rebuildActive && keepActive) {
                    vitaActiveTickIndices.push_back(i);
                }
                if (profFrame) {
                    uint64_t tAct0 = sceKernelGetProcessTimeWide();
                    updated += tickActor(a, actorDelta) ? 1 : 0;
                    uint64_t tActUs = sceKernelGetProcessTimeWide() - tAct0;
                    if (tActUs > 80000ULL) {
                        char sbuf[192];
                        int sn = std::snprintf(sbuf, sizeof(sbuf), "[TICK_SPIKE] actor=%s cls=%s state=%s ms=%.1f\n",
                            a->name.c_str(), a->cls ? a->cls->name.c_str() : "?",
                            (a->stateFrame && a->stateFrame->state) ? a->stateFrame->state->name.c_str() : "none",
                            static_cast<double>(tActUs) * 0.001);
                        vitaWorldLog(sbuf, std::min<int>(sn, static_cast<int>(sizeof(sbuf) - 1)));
                    }
                    if (tActUs > 20ULL && a->cls && !(getVitaClassFlags(a->cls) & VCF_ScriptedPawn)) {
                        const char* cname = a->cls->name.c_str();
                        double ms = static_cast<double>(tActUs) * 0.001;
                        bool found = false;
                        for (int k = 0; k < vitaTickProf.nonPawnTopCount; k++) {
                            if (vitaTickProf.nonPawnTop[k].name == cname) {
                                vitaTickProf.nonPawnTop[k].ms += ms;
                                vitaTickProf.nonPawnTop[k].count++;
                                found = true;
                                break;
                            }
                        }
                        if (!found && vitaTickProf.nonPawnTopCount < 32) {
                            vitaTickProf.nonPawnTop[vitaTickProf.nonPawnTopCount++] = { cname, ms, 1 };
                        }
                    }
                } else {
                    updated += tickActor(a, actorDelta) ? 1 : 0;
                }
            }
#else
            for (size_t i = firstDynamicActor; i < actors.size(); i++) {
                UObject* a = actors[i];
                if (!a || a->destroyed) {
                    continue;
                }
                updated += tickActor(a, delta) ? 1 : 0;
            }
#endif
            while (!newlySpawned.empty() && updated) {
                std::vector<UObject*> pending;
                pending.swap(newlySpawned);
                updated = 0;
                for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
                    UObject* a = *it;
                    if (!a->destroyed && actor::bTicked(a) != tickParity) {
#ifdef __vita__
                        uint32_t ncf = getVitaClassFlags(a->cls);
                        if ((ncf & VCF_TinyDebris) && vitaGibTicked >= 4) {
                            actor::bTicked(a) = tickParity;
                            continue;
                        }
                        if ((ncf & VCF_Fragment) && vitaFragTicked >= 6) {
                            actor::bTicked(a) = tickParity;
                            continue;
                        }
                        if (ncf & VCF_TinyDebris) vitaGibTicked++;
                        if (ncf & VCF_Fragment) vitaFragTicked++;
#endif
                        updated += tickActor(a, delta) ? 1 : 0;
                    }
                }
            }
            inTick = false;
#ifdef __vita__
            vm::setVitaProfEnabled(false);
            auto wt3 = std::chrono::steady_clock::now();
            if (!levelinfo::bPlayersOnly(levelInfo) && (frame & 1u) == 0u) {
                aiEvents();
            }
            auto wt4 = std::chrono::steady_clock::now();
            vitaTickProf.syncMs += std::chrono::duration<double, std::milli>(wt1 - wt0).count();
            vitaTickProf.distMs += std::chrono::duration<double, std::milli>(wt2 - wt1).count();
            vitaTickProf.actorsMs += std::chrono::duration<double, std::milli>(wt3 - wt2).count();
            vitaTickProf.aiMs += std::chrono::duration<double, std::milli>(wt4 - wt3).count();
            vitaTickProf.frames++;
            if (vitaTickProf.frames >= 60) {
                std::sort(vitaTickProf.nonPawnTop, vitaTickProf.nonPawnTop + vitaTickProf.nonPawnTopCount,
                    [](const VitaClassTime& a, const VitaClassTime& b) { return a.ms > b.ms; });
                char buf[640];
                double inv = 1.0 / static_cast<double>(vitaTickProf.frames);
                int n = std::snprintf(buf, sizeof(buf), "[World::tick] avg(60f): sync=%.1fms dist=%.1fms actors=%.1fms ai=%.1fms | pawn(n=%d): tick=%.1f state=%.1f phys=%.1f sense=%.1f",
                    vitaTickProf.syncMs * inv, vitaTickProf.distMs * inv, vitaTickProf.actorsMs * inv, vitaTickProf.aiMs * inv,
                    vitaTickProf.pawnCount / vitaTickProf.frames,
                    vitaTickProf.pawnTickMs * inv * 8.0, vitaTickProf.pawnStateMs * inv * 8.0, vitaTickProf.pawnPhysMs * inv * 8.0, vitaTickProf.pawnSenseMs * inv * 8.0);
                if (n > 0 && vitaTickProf.pawnStateTopCount > 0) {
                    std::sort(vitaTickProf.pawnStateTop, vitaTickProf.pawnStateTop + vitaTickProf.pawnStateTopCount,
                        [](const VitaClassTime& a, const VitaClassTime& b) { return a.ms > b.ms; });
                    int lim = std::min(vitaTickProf.pawnStateTopCount, 3);
                    n += std::snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n), " | st:");
                    for (int k = 0; k < lim && n < static_cast<int>(sizeof(buf)) - 48; k++) {
                        n += std::snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n), " %s=%.1f",
                            vitaTickProf.pawnStateTop[k].name, vitaTickProf.pawnStateTop[k].ms * inv * 8.0);
                    }
                }
                if (n > 0 && vitaTickProf.nonPawnTopCount > 0) {
                    int lim = std::min(vitaTickProf.nonPawnTopCount, 4);
                    n += std::snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n), " | top:");
                    for (int k = 0; k < lim && n < static_cast<int>(sizeof(buf)) - 48; k++) {
                        n += std::snprintf(buf + n, sizeof(buf) - static_cast<size_t>(n), " %s=%.1f",
                            vitaTickProf.nonPawnTop[k].name, vitaTickProf.nonPawnTop[k].ms * inv * 8.0);
                    }
                }
                if (n > 0 && n < static_cast<int>(sizeof(buf)) - 64) {
                    extern int vitaFormatPawnNativeProf(char* buf, size_t cap, int frames);
                    n += vitaFormatPawnNativeProf(buf + n, sizeof(buf) - static_cast<size_t>(n) - 2, vitaTickProf.frames);
                }
                if (n > 0 && n < static_cast<int>(sizeof(buf)) - 2) {
                    buf[n++] = '\n';
                    buf[n] = '\0';
                }
                vitaWorldLog(buf, std::min<int>(n, static_cast<int>(sizeof(buf) - 1)));
                char vmBuf[512];
                int vn = vm::formatVitaProf(vmBuf, sizeof(vmBuf), std::max(vitaTickProf.frames / 8, 1));
                if (vn > 0) {
                    vitaWorldLog(vmBuf, std::min<int>(vn, static_cast<int>(sizeof(vmBuf) - 1)));
                }
                vitaTickProf = {};
            }
#else
            if (!levelinfo::bPlayersOnly(levelInfo)) {
                aiEvents();
            }
#endif
        } else {
            for (size_t i = firstDynamicActor; i < actors.size(); i++) {
                UObject* a = actors[i];
                if (!a || a->destroyed) {
                    continue;
                }
                if (localPlayerPawnOf(a)) {
                    if (inputHook) {
                        inputHook(a, delta);
                    }
                    static const Name namePlayerInput("PlayerInput");
                    vm::Call playerInput(a, namePlayerInput);
                    if (playerInput.valid()) {
                        playerInput.f(delta).run();
                    }
                    for (UProperty* property : a->cls->properties) {
                        if ((property->propertyFlags & CPF_Input) && property->type == PropType::Float) {
                            *reinterpret_cast<float*>(a->data + property->offset) = 0;
                        }
                    }
                } else if (actor::bAlwaysTick(a)) {
                    tickActor(a, delta);
                }
            }
        }
        tickParity = tickParity ? 0 : 1;
#ifdef __vita__
        if (vitaBeforeCleanupCallback) {
            vitaBeforeCleanupCallback();
        }
        {
            uint64_t tc0 = sceKernelGetProcessTimeWide();
            cleanupDestroyed();
            uint64_t tcUs = sceKernelGetProcessTimeWide() - tc0;
            if (tcUs > 40000ULL) {
                char cbuf[128];
                int cn = std::snprintf(cbuf, sizeof(cbuf), "[CLEANUP_SPIKE] ms=%.1f\n", static_cast<double>(tcUs) * 0.001);
                vitaWorldLog(cbuf, std::min<int>(cn, static_cast<int>(sizeof(cbuf) - 1)));
            }
        }
#else
        cleanupDestroyed();
#endif
        if (netMode != NM_Standalone && netMode != NM_Client && !levelinfo::NextURL(levelInfo).empty()) {
            levelinfo::NextSwitchCountdown(levelInfo) -= deltaSeconds;
            if (levelinfo::NextSwitchCountdown(levelInfo) <= 0) {
                travelUrl = levelinfo::NextURL(levelInfo);
                travelType = TRAVEL_Relative;
                travelItems = levelinfo::bNextItems(levelInfo) != 0;
                travelPending = true;
                levelinfo::NextURL(levelInfo).clear();
            }
        }
    }

    bool World::calcView(Vector& location, Rotator& rotation, float& fov)
    {
        UObject* viewer = localPlayer;
        if (!viewer || viewer->destroyed) {
            return false;
        }
        location = actor::Location(viewer);
        rotation = actor::Rotation(viewer);
        fov = pawn::FovAngle(viewer);
        static const Name namePlayerCalcView("PlayerCalcView");
        vm::Call call(viewer, namePlayerCalcView);
        if (call.valid()) {
            call.obj(viewer).v(location).r(rotation).run();
            location = *reinterpret_cast<Vector*>(call.parameter(1));
            rotation = *reinterpret_cast<Rotator*>(call.parameter(2));
        }
        return true;
    }

}
