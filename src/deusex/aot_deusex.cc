#include "core/objects.h"
#include "core/vm.h"
#include "deusex/deusex.h"
#include "engine/actor.h"
#include "engine/ai.h"
#include "engine/path_builder.h"
#include "engine/props_consys.h"
#include "engine/props_deusex.h"
#include "engine/props_extension.h"
#include "engine/world.h"
#include "extension/internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace dx {
    namespace {
        inline World& world()
        {
            return *World::current;
        }

        inline float lastRendered(UObject* actor)
        {
            if (!actor || !World::current) {
                return 0.0f;
            }
            float last = world().timeSeconds - actor::LastRenderTime(actor);
            return last > 0.0f ? last : 0.0f;
        }

        inline UObject* getPlayerPawn()
        {
            return World::current ? world().localPlayer : nullptr;
        }

        inline UObject* dynCast(UObject* obj, UClass* cls)
        {
            return (obj && cls && obj->isA(cls)) ? obj : nullptr;
        }

        inline float fastRand01()
        {
            static uint32_t state = 0x12345678u;
            state = state * 1664525u + 1013904223u;
            return static_cast<float>(state >> 8) * (1.0f / 16777216.0f);
        }

        inline Vector fastVRand()
        {
            Vector v;
            float sq = 0.0f;
            for (int tries = 0; tries < 8; tries++) {
                v.x = fastRand01() * 2.0f - 1.0f;
                v.y = fastRand01() * 2.0f - 1.0f;
                v.z = fastRand01() * 2.0f - 1.0f;
                sq = v.sizeSquared();
                if (sq > 1e-6f && sq <= 1.0f) {
                    break;
                }
            }
            if (sq > 1e-6f) {
                float inv = 1.0f / std::sqrt(sq);
                v.x *= inv;
                v.y *= inv;
                v.z *= inv;
            }
            return v;
        }

        inline bool iequalsPrefixBark(std::string_view conName, std::string_view ownerName)
        {
            const size_t ownerLen = ownerName.size();
            const size_t targetLen = ownerLen + 5;
            if (conName.size() < targetLen) {
                return false;
            }
            for (size_t i = 0; i < ownerLen; i++) {
                if (std::tolower(static_cast<unsigned char>(conName[i]))
                    != std::tolower(static_cast<unsigned char>(ownerName[i]))) {
                    return false;
                }
            }
            static constexpr char suffix[5] = { '_', 'b', 'a', 'r', 'k' };
            for (size_t i = 0; i < 5; i++) {
                if (std::tolower(static_cast<unsigned char>(conName[ownerLen + i]))
                    != static_cast<unsigned char>(suffix[i])) {
                    return false;
                }
            }
            return true;
        }

        inline float callFloat0(UObject* self, Name fnName)
        {
            vm::Call c(self, fnName);
            c.run();
            uint8_t* ret = c.returnValue();
            return ret ? *reinterpret_cast<float*>(ret) : 0.0f;
        }

        inline float callFloatObj(UObject* self, Name fnName, UObject* arg0)
        {
            vm::Call c(self, fnName);
            c.obj(arg0).run();
            uint8_t* ret = c.returnValue();
            return ret ? *reinterpret_cast<float*>(ret) : 0.0f;
        }

        inline UObject* callObj0(UObject* self, Name fnName)
        {
            vm::Call c(self, fnName);
            c.run();
            uint8_t* ret = c.returnValue();
            return ret ? *reinterpret_cast<UObject**>(ret) : nullptr;
        }

        inline bool callBool0(UObject* self, Name fnName)
        {
            vm::Call c(self, fnName);
            c.run();
            uint8_t* ret = c.returnValue();
            return ret && (*reinterpret_cast<uint32_t*>(ret) != 0);
        }

        inline bool callBoolObj(UObject* self, Name fnName, UObject* arg0)
        {
            vm::Call c(self, fnName);
            c.obj(arg0).run();
            uint8_t* ret = c.returnValue();
            return ret && (*reinterpret_cast<uint32_t*>(ret) != 0);
        }

        inline bool callBoolObjObj(UObject* self, Name fnName, UObject* arg0, UObject* arg1)
        {
            vm::Call c(self, fnName);
            c.obj(arg0).obj(arg1).run();
            uint8_t* ret = c.returnValue();
            return ret && (*reinterpret_cast<uint32_t*>(ret) != 0);
        }

        inline bool callBoolObjInt(UObject* self, Name fnName, UObject* arg0, int32_t arg1)
        {
            vm::Call c(self, fnName);
            c.obj(arg0).i(arg1).run();
            uint8_t* ret = c.returnValue();
            return ret && (*reinterpret_cast<uint32_t*>(ret) != 0);
        }

        inline size_t propOffsetOrZero(UClass* cls, const char* propName)
        {
            if (!cls) {
                return 0;
            }
            UProperty* p = cls->findProperty(Name(propName));
            return p ? p->offset : 0;
        }

        inline bool canPossiblySee(UObject* self, UObject* other)
        {
            if (!other || !actor::bDetectable(other)) {
                return false;
            }
            Vector eye = actor::Location(self) + Vector { 0, 0, pawn::BaseEyeHeight(self) };
            Vector dir = actor::Location(other) - eye;
            double dx = static_cast<double>(dir.x);
            double dy = static_cast<double>(dir.y);
            double dz = static_cast<double>(dir.z);
            double distSq = dx * dx + dy * dy + dz * dz;
            if (distSq < 1.0) {
                distSq = 1.0;
            }
            double r = static_cast<double>(actor::CollisionRadius(other));
            double h = static_cast<double>(actor::CollisionHeight(other));
            double size = (h * h + r * r) / distSq;
            if (size <= static_cast<double>(pawn::MinAngularSize(self))) {
                return false;
            }
            float horizontalFov = pawn::AIHorizontalFov(self);
            if (horizontalFov <= 150.0f && distSq > 4.0 * r * r) {
                Rotator base = actor::Rotation(self);
                const Rotator& add = pawn::AIAddViewRotation(self);
                Rotator viewRot { base.pitch + add.pitch, base.yaw + add.yaw, base.roll + add.roll };
                Vector fwdAxis = rotationAxes(viewRot).xAxis;
                if (dir.dot(fwdAxis) < -actor::CollisionRadius(other)) {
                    return false;
                }
            }
            return true;
        }

        inline void updateReactionLevelNative(UObject* self, bool bRise, float deltaSeconds)
        {
            static bool offInit = false;
            static size_t offReactionLevel = 0;
            static size_t offSurprisePeriod = 0;
            if (__builtin_expect(!offInit, 0)) {
                UClass* spCls = engineClasses().scriptedPawn ? engineClasses().scriptedPawn : self->cls;
                offReactionLevel = propOffsetOrZero(spCls, "ReactionLevel");
                offSurprisePeriod = propOffsetOrZero(spCls, "SurprisePeriod");
                offInit = true;
            }
            if (!offReactionLevel) {
                return;
            }
            float& reactionLevel = *reinterpret_cast<float*>(self->data + offReactionLevel);
            if (bRise) {
                if (reactionLevel < 1.0f) {
                    float surpriseTime = offSurprisePeriod ? *reinterpret_cast<const float*>(self->data + offSurprisePeriod) : 0.0f;
                    if (surpriseTime <= 0.0f) {
                        surpriseTime = 1e-8f;
                    }
                    reactionLevel += deltaSeconds / surpriseTime;
                    if (reactionLevel > 1.0f) {
                        reactionLevel = 1.0f;
                    }
                }
            } else {
                if (reactionLevel > 0.0f) {
                    reactionLevel -= deltaSeconds / 7.0f;
                    if (reactionLevel < 0.0f) {
                        reactionLevel = 0.0f;
                    }
                }
            }
        }

        inline float computeActorVisibilityNative(UObject* self, UObject* seeActor)
        {
            if (seeActor && engineClasses().deusExPlayer && seeActor->isA(engineClasses().deusExPlayer)) {
                static const Name nameCalcPlayerVis("CalculatePlayerVisibility");
                return callFloatObj(seeActor, nameCalcPlayerVis, self);
            }
            return 1.0f;
        }

        struct EnemyLosCacheEntry {
            UObject* viewer = nullptr;
            UObject* target = nullptr;
            Vector viewerLoc {};
            Vector targetLoc {};
            float timeStamp = -100.0f;
            float visibility = 0.0f;
        };

        inline float cachedEnemyVisibility(UObject* self, UObject* candidate, bool bPlayer)
        {
            if (bPlayer || !World::current) {
                float visArg = computeActorVisibilityNative(self, candidate);
                return aiCanSee(self, candidate, visArg, true, true, true, true);
            }
            static EnemyLosCacheEntry cache[256];
            const float now = world().timeSeconds;
            const uintptr_t h = (reinterpret_cast<uintptr_t>(self) >> 4) * 2654435761u
                              ^ (reinterpret_cast<uintptr_t>(candidate) >> 4) * 2246822519u;
            EnemyLosCacheEntry& e = cache[h & 255u];
            const Vector selfLoc = actor::Location(self);
            const Vector candLoc = actor::Location(candidate);
            if (e.viewer == self && e.target == candidate
                && now >= e.timeStamp && (now - e.timeStamp) < 0.10f
                && (selfLoc - e.viewerLoc).sizeSquared() < 32.0f * 32.0f
                && (candLoc - e.targetLoc).sizeSquared() < 32.0f * 32.0f) {
                return e.visibility;
            }
            float vis = aiCanSee(self, candidate, 1.0f, true, true, true, true);
            e.viewer = self;
            e.target = candidate;
            e.viewerLoc = selfLoc;
            e.targetLoc = candLoc;
            e.timeStamp = now;
            e.visibility = vis;
            return vis;
        }

        // =========================================================================
        // 1. DeusEx.ScriptedPawn.CheckEnemyPresence (script=897, props=20)
        // =========================================================================
        void aotScriptedPawnCheckEnemyPresence(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offDelta = 0;
            static size_t offCheckPlayer = 0;
            static size_t offCheckOther = 0;
            static size_t offReturn = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offDelta = fn->params[0]->offset;
                offCheckPlayer = fn->params[1]->offset;
                offCheckOther = fn->params[2]->offset;
                offReturn = fn->returnParm->offset;
                layoutInit = true;
            }

            const float deltaSeconds = *reinterpret_cast<const float*>(locals + offDelta);
            const bool bCheckPlayer = *reinterpret_cast<const uint32_t*>(locals + offCheckPlayer) != 0;
            const bool bCheckOther = *reinterpret_cast<const uint32_t*>(locals + offCheckOther) != 0;

            bool bValid = false;
            bool bCanSee = false;

            if (scriptedpawn::bReactPresence(self) && scriptedpawn::bLookingForEnemy(self) && !scriptedpawn::bNoNegativeAlliances(self)) {
                bool bCheck = false;
                if (!scriptedpawn::PotentialEnemyAlliance(self).none()) {
                    bCheck = true;
                } else {
                    static UProperty* propAlliances = nullptr;
                    static size_t offLevel = 0;
                    static size_t offAgitation = 0;
                    static size_t elemSize = 0;
                    if (__builtin_expect(!propAlliances, 0)) {
                        propAlliances = self->cls->findProperty(Name("AlliancesEx"));
                        if (propAlliances && propAlliances->structType) {
                            elemSize = propAlliances->elementSize();
                            if (UProperty* p = propAlliances->structType->findProperty(Name("AllianceLevel"))) {
                                offLevel = p->offset;
                            }
                            if (UProperty* p = propAlliances->structType->findProperty(Name("AgitationLevel"))) {
                                offAgitation = p->offset;
                            }
                        }
                    }
                    if (propAlliances) {
                        const uint8_t* base = self->data + propAlliances->offset;
                        for (int32_t i = 0; i < 16; i++) {
                            const uint8_t* entry = base + static_cast<size_t>(i) * elemSize;
                            float level = *reinterpret_cast<const float*>(entry + offLevel);
                            float agitation = *reinterpret_cast<const float*>(entry + offAgitation);
                            if (level < 0.0f || agitation >= 1.0f) {
                                bCheck = true;
                                break;
                            }
                        }
                    }
                }

                if (bCheck) {
                    bValid = true;
                    scriptedpawn::CyclePeriod(self) += deltaSeconds;
                    int32_t count = 0;
                    int32_t checked = 0;
                    int32_t& cycleIdx = scriptedpawn::cycleIndex(self);
                    const int32_t lastCycle = cycleIdx;

                    auto pawns = engine::cachedActorsOfClass(engineClasses().pawn);
                    const size_t total = pawns ? pawns->size() : 0;
                    size_t slot = (cycleIdx >= 0 && static_cast<size_t>(cycleIdx) < total) ? static_cast<size_t>(cycleIdx) : 0;
                    size_t scanned = 0;

                    static const Name nameIncreaseAgit("IncreaseAgitation");

                    while (pawns && scanned < total) {
                        if (slot >= total) {
                            slot = 0;
                        }
                        UObject* candidate = (*pawns)[slot++];
                        scanned++;
                        if (!candidate || candidate->destroyed) {
                            continue;
                        }
                        cycleIdx = static_cast<int32_t>(slot);

                        bool bValidEnemy = deusex::isValidEnemy(self, candidate, true);
                        bool bPotentialEnemy = false;
                        if (!bValidEnemy && scriptedpawn::PotentialEnemyTimer(self) > 0.0f) {
                            if (scriptedpawn::PotentialEnemyAlliance(self) == pawn::Alliance(candidate)) {
                                bPotentialEnemy = true;
                            }
                        }

                        if (bValidEnemy || bPotentialEnemy) {
                            count++;
                            const bool bPlayer = isPlayerPawn(candidate);
                            if ((bPlayer && bCheckPlayer) || (!bPlayer && bCheckOther)) {
                                float visibility = 0.0f;
                                if (canPossiblySee(self, candidate)) {
                                    visibility = cachedEnemyVisibility(self, candidate, bPlayer);
                                }
                                if (visibility > 0.0f) {
                                    if (bPotentialEnemy) {
                                        vm::Call(self, nameIncreaseAgit).obj(candidate).f(1.0f).run();
                                        scriptedpawn::PotentialEnemyAlliance(self) = Name();
                                        scriptedpawn::PotentialEnemyTimer(self) = 0.0f;
                                        bValidEnemy = deusex::isValidEnemy(self, candidate, true);
                                    }
                                    if (bValidEnemy) {
                                        visibility += pawn::VisibilityThreshold(self);
                                        float candidateDist = (actor::Location(self) - actor::Location(candidate)).size();
                                        if (!scriptedpawn::CycleCandidate(self) || scriptedpawn::CycleDistance(self) > candidateDist) {
                                            scriptedpawn::CycleCandidate(self) = candidate;
                                            scriptedpawn::CycleDistance(self) = candidateDist;
                                        }
                                        if (!bPlayer) {
                                            scriptedpawn::CycleCumulative(self) += 100000.0f;
                                        } else {
                                            scriptedpawn::CycleCumulative(self) += visibility;
                                        }
                                    }
                                }
                            }
                            if (count >= 1) {
                                break;
                            }
                        }

                        checked++;
                        if (checked > 20) {
                            break;
                        }
                    }

                    if (lastCycle >= cycleIdx) {
                        static const Name nameCheckCycle("CheckCycle");
                        static const Name nameSetDistress("SetDistressTimer");
                        static const Name nameSetEnemy("SetEnemy");
                        UObject* cycleEnemy = callObj0(self, nameCheckCycle);
                        if (cycleEnemy) {
                            vm::Call(self, nameSetDistress).run();
                            vm::Call(self, nameSetEnemy).obj(cycleEnemy).f(0.0f).b(true).run();
                            bCanSee = true;
                        }
                    }
                } else {
                    scriptedpawn::bNoNegativeAlliances(self) = 1;
                }
            }

            static const Name nameSeeking("Seeking");
            bool bAlert = (scriptedpawn::EnemyReadiness(self) > 0.0f)
                || (vm::stateName(self) == nameSeeking)
                || (scriptedpawn::bDistressed(self) != 0);
            updateReactionLevelNative(self, bAlert, deltaSeconds);

            if (!bValid) {
                scriptedpawn::CycleCumulative(self) = 0.0f;
                scriptedpawn::CyclePeriod(self) = 0.0f;
                scriptedpawn::CycleCandidate(self) = nullptr;
                scriptedpawn::CycleDistance(self) = 0.0f;
                scriptedpawn::CycleTimer(self) = 0.0f;
            }

            *reinterpret_cast<uint32_t*>(locals + offReturn) = bCanSee ? 1u : 0u;
        }

        // =========================================================================
        // 2. DeusEx.ScriptedPawn.CheckCarcassPresence (script=868, props=16)
        // =========================================================================
        void aotScriptedPawnCheckCarcassPresence(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offReturn = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offReturn = fn->returnParm->offset;
                layoutInit = true;
            }
            *reinterpret_cast<uint32_t*>(locals + offReturn) = 0u;

            const bool bFear = scriptedpawn::bFearCarcass(self) != 0;
            const bool bHate = scriptedpawn::bHateCarcass(self) != 0;
            const bool bReact = scriptedpawn::bReactCarcass(self) != 0;
            const int32_t maxCarcassCount = (bFear && !bHate && !bReact) ? 1 : 4;

            if (!((bHate || bReact || bFear) && scriptedpawn::NumCarcasses(self) < maxCarcassCount)) {
                return;
            }
            if (!(scriptedpawn::CarcassCheckTimer(self) <= 0.0f)) {
                return;
            }

            constexpr float maxCarcassDist = 1200.0f;
            constexpr float maxCarcassDistSq = maxCarcassDist * maxCarcassDist;
            scriptedpawn::CarcassCheckTimer(self) = 0.1f;

            UObject* carcass = nullptr;
            Name killerAlliance;
            Name killedAlliance;
            Name carcassName;

            int32_t& bodyIdx = scriptedpawn::BodyIndex(self);
            const int32_t lastCycle = bodyIdx;

            static UClass* carcassClass = nullptr;
            if (__builtin_expect(!carcassClass, 0)) {
                carcassClass = objects::findClass("DeusEx.DeusExCarcass");
            }
            static const Name nameGetCarcassData("GetCarcassData");

            auto callGetCarcassData = [&](UObject* target) -> bool {
                vm::Call c(self, nameGetCarcassData);
                c.obj(target).n(killerAlliance).n(killedAlliance).n(carcassName).b(true).run();
                uint8_t* p1 = c.parameter(1);
                uint8_t* p2 = c.parameter(2);
                uint8_t* p3 = c.parameter(3);
                if (p1) killerAlliance = *reinterpret_cast<Name*>(p1);
                if (p2) killedAlliance = *reinterpret_cast<Name*>(p2);
                if (p3) carcassName = *reinterpret_cast<Name*>(p3);
                uint8_t* ret = c.returnValue();
                return ret && (*reinterpret_cast<uint32_t*>(ret) != 0);
            };

            auto bodies = carcassClass ? engine::cachedActorsOfClass(carcassClass) : nullptr;
            const size_t total = bodies ? bodies->size() : 0;
            size_t slot = (bodyIdx >= 0 && static_cast<size_t>(bodyIdx) < total) ? static_cast<size_t>(bodyIdx) : 0;
            size_t scanned = 0;

            while (bodies && scanned < total) {
                if (slot >= total) {
                    slot = 0;
                }
                UObject* body = (*bodies)[slot++];
                scanned++;
                if (!body || body->destroyed) {
                    continue;
                }
                bodyIdx = static_cast<int32_t>(slot);

                if (actor::Physics(body) == PHYS_Falling) {
                    continue;
                }
                if ((actor::Location(body) - actor::Location(self)).sizeSquared() >= maxCarcassDistSq) {
                    continue;
                }
                if (!callGetCarcassData(body)) {
                    continue;
                }
                if (canPossiblySee(self, body)) {
                    float visArg = computeActorVisibilityNative(self, body);
                    float visibility = aiCanSee(self, body, visArg, true, true, true, true);
                    if (visibility > 0.0f) {
                        carcass = body;
                    }
                }
                break;
            }

            if (lastCycle >= bodyIdx && !carcass) {
                UObject* player = dynCast(getPlayerPawn(), engineClasses().deusExPlayer);
                if (player) {
                    if ((actor::Location(player) - actor::Location(self)).sizeSquared() < maxCarcassDistSq) {
                        if (callGetCarcassData(player) && canPossiblySee(self, player)) {
                            float visArg = computeActorVisibilityNative(self, player);
                            float visibility = aiCanSee(self, player, visArg, true, true, true, true);
                            if (visibility > 0.0f) {
                                carcass = player;
                            }
                        }
                    }
                }
            }

            if (!carcass) {
                return;
            }

            scriptedpawn::CarcassTimer(self) = 120.0f;
            deusex::addCarcass(self, carcassName);

            if (!scriptedpawn::bLookingForCarcass(self)) {
                return;
            }

            UObject* killer = nullptr;
            static const Name namePlayer("Player");
            if (killerAlliance == namePlayer) {
                killer = getPlayerPawn();
            } else {
                UObject* bestKiller = nullptr;
                float bestDistSq = 0.0f;
                auto pawns = engine::cachedActorsOfClass(engineClasses().pawn);
                if (pawns) {
                    for (UObject* p : *pawns) {
                        if (!p || p->destroyed) {
                            continue;
                        }
                        if (pawn::Alliance(p) == killerAlliance) {
                            float distSq = (actor::Location(p) - actor::Location(self)).sizeSquared();
                            if (!bestKiller || bestDistSq > distSq) {
                                bestKiller = p;
                                bestDistSq = distSq;
                            }
                        }
                    }
                }
                killer = bestKiller;
            }

            if (bHate) {
                scriptedpawn::PotentialEnemyAlliance(self) = killerAlliance;
                scriptedpawn::PotentialEnemyTimer(self) = 15.0f;
                scriptedpawn::bNoNegativeAlliances(self) = 0;
            }
            if (bFear) {
                static const Name nameIncreaseFear("IncreaseFear");
                vm::Call(self, nameIncreaseFear).obj(killer).f(2.0f).run();
            }

            static const Name nameIsFearful("IsFearful");
            static const Name nameSetDistress("SetDistressTimer");
            if (bFear && callBool0(self, nameIsFearful) && !deusex::isValidEnemy(self, killer, true)) {
                static const Name nameSetEnemy("SetEnemy");
                static const Name nameFleeing("Fleeing");
                vm::Call(self, nameSetDistress).run();
                vm::Call(self, nameSetEnemy).obj(killer).skip().b(true).run();
                vm::gotoState(self, nameFleeing);
            } else {
                static const Name nameSetSeek("SetSeekLocation");
                static const Name nameHandleEnemy("HandleEnemy");
                vm::Call(self, nameSetDistress).run();
                vm::Call(self, nameSetSeek).obj(killer).v(actor::Location(carcass)).byte(4).run();
                vm::Call(self, nameHandleEnemy).run();
            }
        }

        // =========================================================================
        // 3. DeusEx.ScriptedPawn.CheckBeamPresence (script=371, props=5)
        // =========================================================================
        void aotScriptedPawnCheckBeamPresence(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offReturn = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offReturn = fn->returnParm->offset;
                layoutInit = true;
            }
            *reinterpret_cast<uint32_t*>(locals + offReturn) = 0u;

            if (!scriptedpawn::bReactPresence(self) || !scriptedpawn::bLookingForEnemy(self)) {
                return;
            }
            if (!(scriptedpawn::BeamCheckTimer(self) <= 0.0f)) {
                return;
            }
            if (!(lastRendered(self) < 5.0f)) {
                return;
            }

            scriptedpawn::BeamCheckTimer(self) = 1.0f;
            UObject* player = dynCast(getPlayerPawn(), engineClasses().deusExPlayer);
            if (!player) {
                return;
            }

            bool bReactToBeam = false;
            if (deusex::isValidEnemy(self, player, true)) {
                static UClass* beamClass = nullptr;
                if (__builtin_expect(!beamClass, 0)) {
                    beamClass = objects::findClass("DeusEx.Beam");
                }
                auto beams = beamClass ? engine::cachedActorsOfClass(beamClass) : nullptr;
                if (beams && !beams->empty()) {
                    const Vector selfLoc = actor::Location(self);
                    for (UObject* beamActor : *beams) {
                        if (!beamActor || beamActor->destroyed) {
                            continue;
                        }
                        const float reach = 1200.0f + actor::CollisionRadius(beamActor);
                        const Vector delta = actor::Location(beamActor) - selfLoc;
                        if (!(delta.sizeSquared() < reach * reach)) {
                            continue;
                        }
                        if (actor::Owner(beamActor) == player
                            && actor::LightType(beamActor) != 0
                            && actor::LightBrightness(beamActor) > 32) {
                            const float lightDist = static_cast<float>((static_cast<int32_t>(actor::LightRadius(beamActor)) + 1) * 25);
                            if (delta.sizeSquared() < lightDist * lightDist) {
                                bReactToBeam = true;
                            } else if (aiCanSee(self, beamActor, 1.0f, false, true, false, false) > 0.0f) {
                                Vector eyeLoc = selfLoc;
                                eyeLoc.z += pawn::BaseEyeHeight(self);
                                if (World::current && world().fastLineCheck(actor::Location(beamActor), eyeLoc)) {
                                    bReactToBeam = true;
                                }
                            }
                        }
                        if (bReactToBeam) {
                            break;
                        }
                    }
                }
            }

            if (bReactToBeam) {
                static const Name nameHandleSighting("HandleSighting");
                vm::Call(self, nameHandleSighting).obj(player).run();
            }
        }

        // =========================================================================
        // 4. DeusEx.ScriptedPawn.Tick (script=560, props=9)
        // =========================================================================
        void aotScriptedPawnTick(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offDelta = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offDelta = fn->params[0]->offset;
                layoutInit = true;
            }
            const float deltaTime = *reinterpret_cast<const float*>(locals + offDelta);

            UObject* player = dynCast(getPlayerPawn(), engineClasses().deusExPlayer);
            bool bDoLowPriority = true;
            bool bCheckPlayer = true;
            bool bCheckOther = true;

            if (scriptedpawn::bTickVisibleOnly(self)) {
                const float dist = actor::DistanceFromPlayer(self);
                if (dist > 1200.0f) {
                    bDoLowPriority = false;
                }
                if (dist > 2500.0f) {
                    bCheckPlayer = false;
                }
                if (dist > 600.0f && lastRendered(self) >= 5.0f) {
                    bCheckOther = false;
                }
            }

            if (scriptedpawn::bStandInterpolation(self)) {
                static const Name nameUpdateStanding("UpdateStanding");
                vm::Call(self, nameUpdateStanding).f(deltaTime).run();
            }

            if (pawn::bOnFire(self) && pawn::Health(self) > 0) {
                static const Name nameBurning("Burning");
                static const Name nameTakingHit("TakingHit");
                static const Name nameRubbingEyes("RubbingEyes");
                Name st = vm::stateName(self);
                if (st != nameBurning && st != nameTakingHit && st != nameRubbingEyes) {
                    vm::gotoState(self, nameBurning);
                }
            } else {
                if (bDoLowPriority && player) {
                    static const Name nameConv("Conversation");
                    static const Name nameFPConv("FirstPersonConversation");
                    Name st = vm::stateName(self);
                    if (st != nameConv && st != nameFPConv) {
                        static const Name nameStartConv("StartConversation");
                        vm::Call(player, nameStartConv).obj(self).byte(3).run();
                    }
                }

                static const Name nameCheckEnemy("CheckEnemyPresence");
                vm::Call checkEnemy(self, nameCheckEnemy);
                checkEnemy.f(deltaTime).b(bCheckPlayer).b(bCheckOther).run();
                uint8_t* enemyRet = checkEnemy.returnValue();
                if (enemyRet && *reinterpret_cast<uint32_t*>(enemyRet) != 0) {
                    static const Name nameHandleEnemy("HandleEnemy");
                    vm::Call(self, nameHandleEnemy).run();
                } else {
                    static const Name nameCheckBeam("CheckBeamPresence");
                    vm::Call(self, nameCheckBeam).f(deltaTime).run();
                    if (bDoLowPriority || lastRendered(self) < 5.0f) {
                        static const Name nameCheckCarcass("CheckCarcassPresence");
                        vm::Call(self, nameCheckCarcass).f(deltaTime).run();
                    }
                }
            }

            const PointRegion& headReg = *reinterpret_cast<const PointRegion*>(pawn::HeadRegion(self));
            if (headReg.zone && zoneinfo::bWaterZone(headReg.zone) && scriptedpawn::bSpawnBubbles(self) && bDoLowPriority) {
                scriptedpawn::swimBubbleTimer(self) += deltaTime;
                if (scriptedpawn::swimBubbleTimer(self) >= 0.2f) {
                    scriptedpawn::swimBubbleTimer(self) = 0.0f;
                    if (fastRand01() < 0.4f) {
                        Vector loc = actor::Location(self) + fastVRand() * 4.0f;
                        loc.z += actor::CollisionHeight(self) * 0.9f;
                        static UClass* bubbleClass = nullptr;
                        if (__builtin_expect(!bubbleClass, 0)) {
                            bubbleClass = objects::findClass("DeusEx.AirBubble");
                        }
                        if (bubbleClass && World::current) {
                            world().spawn(bubbleClass, self, Name(), loc, actor::Rotation(self), nullptr, false, actor::Instigator(self));
                        }
                    }
                }
            }

            static const Name nameUpdatePoison("UpdatePoison");
            vm::Call(self, nameUpdatePoison).f(deltaTime).run();
        }

        // =========================================================================
        // 5. DeusEx.DeusExPlayer.GetActiveConversation (script=889, props=7)
        // =========================================================================
        void aotDeusExPlayerGetActiveConversation(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offInvokeActor = 0;
            static size_t offInvokeMethod = 0;
            static size_t offReturn = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offInvokeActor = fn->params[0]->offset;
                offInvokeMethod = fn->params[1]->offset;
                offReturn = fn->returnParm->offset;
                layoutInit = true;
            }

            UObject* invokeActor = *reinterpret_cast<UObject**>(locals + offInvokeActor);
            const uint8_t invokeMethod = locals[offInvokeMethod];
            UObject*& retObj = *reinterpret_cast<UObject**>(locals + offReturn);

            UObject* flagBase = playerpawnext::FlagBase(self);
            if (!invokeActor || !flagBase) {
                retObj = nullptr;
                return;
            }

            UObject* level = actor::Level(self);
            const float timeSeconds = level ? levelinfo::TimeSeconds(level) : 0.0f;
            const float lastEndTime = actor::LastConEndTime(invokeActor);
            if (lastEndTime != 0.0f && (timeSeconds - lastEndTime) < 1.0f) {
                retObj = nullptr;
                return;
            }

            static UClass* conListItemClass = nullptr;
            if (__builtin_expect(!conListItemClass, 0)) {
                conListItemClass = objects::findClass("ConSys.ConListItem");
            }

            UObject* item = dynCast(actor::ConListItems(invokeActor), conListItemClass);
            UObject* con = nullptr;
            bool bAbort = true;

            static const Name nameCheckRadius("CheckConversationInvokeRadius");
            static const Name nameCheckHeight("CheckConversationHeightDifference");
            static const Name nameCanSee("CanActorSeePlayer");
            static const Name nameCheckFlags("CheckFlagRefs");

            while (item) {
                con = conlistitem::con(item);
                bAbort = false;

                if (!con) {
                    bAbort = true;
                } else {
                    const Name conName = conversation::conName(con);
                    const std::string& ownerName = conversation::conOwnerName(con);
                    if (iequalsPrefixBark(conName.str(), ownerName)) {
                        bAbort = true;
                    }

                    if (!bAbort) {
                        switch (invokeMethod) {
                        case 0:
                        case 1:
                            bAbort = !(conversation::bInvokeFrob(con) || conversation::bInvokeBump(con));
                            break;
                        case 2:
                            bAbort = !conversation::bInvokeSight(con);
                            break;
                        case 3:
                            if (conversation::bInvokeRadius(con)) {
                                bAbort = !callBoolObjObj(self, nameCheckRadius, invokeActor, con);
                                if (!bAbort
                                    && (timeSeconds - deusexplayer::lastThirdPersonConvoTime(self)) < 10.0f
                                    && deusexplayer::lastThirdPersonConvoActor(self) == invokeActor) {
                                    bAbort = true;
                                }
                                if (!bAbort && conversation::lastPlayedTime(con) > 0.0f) {
                                    bAbort = (timeSeconds - conversation::lastPlayedTime(con)) < 10.0f;
                                }
                                if (!bAbort
                                    && (timeSeconds - deusexplayer::lastFirstPersonConvoTime(self)) < 5.0f
                                    && deusexplayer::lastFirstPersonConvoActor(self) == invokeActor) {
                                    bAbort = true;
                                }
                            } else {
                                bAbort = true;
                            }
                            break;
                        case 5:
                        default:
                            break;
                        }
                    }

                    if (!bAbort) {
                        bAbort = !callBoolObjInt(self, nameCheckHeight, invokeActor, 20);
                        if (bAbort) {
                            bAbort = !callBoolObj(self, nameCanSee, invokeActor);
                        }
                    }

                    if (!bAbort && conversation::bDisplayOnce(con)) {
                        char flagBuf[256];
                        std::snprintf(flagBuf, sizeof(flagBuf), "%s_Played", conName.c_str());
                        bAbort = extension::flagGetBool(flagBase, Name(flagBuf));
                    }

                    if (!bAbort) {
                        bAbort = !callBoolObj(self, nameCheckFlags, conversation::flagRefList(con));
                    }
                }

                if (!bAbort) {
                    break;
                }
                item = conlistitem::Next(item);
            }

            retObj = bAbort ? nullptr : con;
        }

        // =========================================================================
        // 6. DeusEx.DeusExDecoration.Tick (script=380, props=4)
        // =========================================================================
        void aotDeusExDecorationTick(UObject* self, uint8_t* /*locals*/, Frame& /*frame*/)
        {
            UObject* level = actor::Level(self);
            if (deusexdecoration::bFloating(self)) {
                const float timeSec = level ? levelinfo::TimeSeconds(level) : 0.0f;
                const float ang = (2.0f * 3.142f * timeSec) / 4.0f;
                Rotator rot = deusexdecoration::origRot(self);
                rot.pitch += static_cast<int32_t>(std::sin(ang) * 512.0f);
                rot.roll += static_cast<int32_t>(std::cos(ang) * 512.0f);
                rot.yaw += static_cast<int32_t>(std::sin(ang) * 256.0f);
                if (World::current) {
                    CheckResult hit;
                    world().moveActor(self, {}, rot, hit, false, false, false, false);
                }
            }

            UObject* fly = deusexdecoration::flyGen(self);
            if (fly) {
                const Vector& loc = actor::Location(self);
                const Rotator& rot = actor::Rotation(self);
                const Vector& floc = actor::Location(fly);
                const Rotator& frot = actor::Rotation(fly);
                if (floc.x != loc.x || floc.y != loc.y || floc.z != loc.z
                    || frot.pitch != rot.pitch || frot.yaw != rot.yaw || frot.roll != rot.roll) {
                    if (World::current) {
                        world().farMoveActor(fly, loc, false, false);
                        CheckResult hit;
                        world().moveActor(fly, {}, rot, hit, false, false, false, false);
                    }
                }
            }

            if (actor::ConListItems(self)) {
                UObject* player = dynCast(getPlayerPawn(), engineClasses().deusExPlayer);
                if (player) {
                    static const Name nameStartConv("StartConversation");
                    vm::Call(player, nameStartConv).obj(self).byte(3).run();
                }
            }

            if (level && levelinfo::NetMode(level) != 0) {
                Vector& vel = actor::Velocity(self);
                const float spdSq = vel.sizeSquared();
                if (spdSq > 0.0f && spdSq < 25.0f) {
                    vel = {};
                }
            }
        }

        // =========================================================================
        // 7. DeusEx.PawnGenerator.Tick (script=267, props=2)
        // =========================================================================
        struct PawnGenOffsets {
            bool init = false;
            size_t StatusTimer = 0;
            size_t bDying = 0;
            size_t PawnCount = 0;
            size_t LastGenLocation = 0;
            size_t LastGenRotation = 0;
            size_t bActive = 0;
            size_t TryTimer = 0;
        };

        void aotPawnGeneratorTick(UObject* self, uint8_t* locals, Frame& frame)
        {
            static PawnGenOffsets off;
            static size_t offDelta = 0;
            if (__builtin_expect(!off.init, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offDelta = fn->params[0]->offset;
                UClass* cls = self->cls;
                off.StatusTimer = propOffsetOrZero(cls, "StatusTimer");
                off.bDying = propOffsetOrZero(cls, "bDying");
                off.PawnCount = propOffsetOrZero(cls, "PawnCount");
                off.LastGenLocation = propOffsetOrZero(cls, "LastGenLocation");
                off.LastGenRotation = propOffsetOrZero(cls, "LastGenRotation");
                off.bActive = propOffsetOrZero(cls, "bActive");
                off.TryTimer = propOffsetOrZero(cls, "TryTimer");
                off.init = true;
            }

            const float deltaTime = *reinterpret_cast<const float*>(locals + offDelta);

            static const Name nameSpawnScout("SpawnScout");
            if (!callBool0(self, nameSpawnScout)) {
                if (World::current) {
                    world().destroy(self);
                }
                return;
            }

            float& statusTimer = *reinterpret_cast<float*>(self->data + off.StatusTimer);
            statusTimer += deltaTime;
            if (statusTimer > 1.0f) {
                static const Name nameCheckPawnStatus("CheckPawnStatus");
                vm::Call(self, nameCheckPawnStatus).run();
                statusTimer = 0.0f;
            }

            const bool bDying = *reinterpret_cast<uint32_t*>(self->data + off.bDying) != 0;
            const int32_t pawnCount = *reinterpret_cast<int32_t*>(self->data + off.PawnCount);
            if (bDying && pawnCount <= 0) {
                if (World::current) {
                    world().destroy(self);
                }
                return;
            }

            if (pawnCount > 0) {
                static const Name nameUpdateSumVel("UpdateSumVelocities");
                vm::Call(self, nameUpdateSumVel).f(deltaTime).run();
            }

            const Vector& lastLoc = *reinterpret_cast<const Vector*>(self->data + off.LastGenLocation);
            const Rotator& lastRot = *reinterpret_cast<const Rotator*>(self->data + off.LastGenRotation);
            const Vector& curLoc = actor::Location(self);
            const Rotator& curRot = actor::Rotation(self);
            if (lastLoc.x != curLoc.x || lastLoc.y != curLoc.y || lastLoc.z != curLoc.z
                || lastRot.pitch != curRot.pitch || lastRot.yaw != curRot.yaw || lastRot.roll != curRot.roll) {
                static const Name nameComputeGround("ComputeGroundLocation");
                static const Name nameSetAllHome("SetAllHome");
                vm::Call(self, nameComputeGround).run();
                vm::Call(self, nameSetAllHome).run();
            }

            const bool bActive = *reinterpret_cast<uint32_t*>(self->data + off.bActive) != 0;
            if (bActive && !bDying) {
                float& tryTimer = *reinterpret_cast<float*>(self->data + off.TryTimer);
                if (tryTimer >= 0.0f) {
                    tryTimer -= deltaTime;
                }
                if (tryTimer < 0.0f) {
                    static const Name nameIsUnnecessary("IsActorUnnecessary");
                    if (!callBoolObj(self, nameIsUnnecessary, self)) {
                        static const Name nameGenPawn("GeneratePawn");
                        vm::Call(self, nameGenPawn).run();
                        tryTimer = 0.25f;
                    } else {
                        tryTimer = 0.0f;
                    }
                }
            }
        }

        // =========================================================================
        // 8. DeusEx.ParticleGenerator.Tick (script=571, props=2)
        // =========================================================================
        struct PartGenOffsets {
            bool init = false;
            size_t pLoc = 0;
            size_t pRot = 0;
            size_t proxy = 0;
            size_t bDying = 0;
            size_t bFrozen = 0;
            size_t particleTexture = 0;
            size_t RenderInterface = 0;
            size_t bSpewing = 0;
            size_t AttachTag = 0;
            size_t Time = 0;
            size_t checkTime = 0;
            size_t Frequency = 0;
            size_t SpawnSound = 0;
            size_t numPerSpawn = 0;
            UClass* particleIterClass = nullptr;
        };

        void aotParticleGeneratorTick(UObject* self, uint8_t* locals, Frame& frame)
        {
            static PartGenOffsets off;
            static size_t offDelta = 0;
            if (__builtin_expect(!off.init, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offDelta = fn->params[0]->offset;
                UClass* cls = self->cls;
                off.pLoc = propOffsetOrZero(cls, "pLoc");
                off.pRot = propOffsetOrZero(cls, "pRot");
                off.proxy = propOffsetOrZero(cls, "proxy");
                off.bDying = propOffsetOrZero(cls, "bDying");
                off.bFrozen = propOffsetOrZero(cls, "bFrozen");
                off.particleTexture = propOffsetOrZero(cls, "particleTexture");
                off.RenderInterface = propOffsetOrZero(cls, "RenderInterface");
                off.bSpewing = propOffsetOrZero(cls, "bSpewing");
                off.AttachTag = propOffsetOrZero(cls, "AttachTag");
                off.Time = propOffsetOrZero(cls, "Time");
                off.checkTime = propOffsetOrZero(cls, "checkTime");
                off.Frequency = propOffsetOrZero(cls, "Frequency");
                off.SpawnSound = propOffsetOrZero(cls, "SpawnSound");
                off.numPerSpawn = propOffsetOrZero(cls, "numPerSpawn");
                off.particleIterClass = objects::findClass("DeusEx.ParticleIterator");
                off.init = true;
            }

            const float deltaTime = *reinterpret_cast<const float*>(locals + offDelta);

            if (actor::Role(self) == 4) {
                *reinterpret_cast<Vector*>(self->data + off.pLoc) = actor::Location(self);
                *reinterpret_cast<Rotator*>(self->data + off.pRot) = actor::Rotation(self);
            }

            UObject* proxy = *reinterpret_cast<UObject**>(self->data + off.proxy);
            const bool bDying = *reinterpret_cast<uint32_t*>(self->data + off.bDying) != 0;
            uint32_t& bFrozen = *reinterpret_cast<uint32_t*>(self->data + off.bFrozen);

            if (proxy) {
                if (bDying) {
                    bFrozen = 0;
                } else if (actor::DistanceFromPlayer(proxy) < 320.0f) {
                    bFrozen = 0;
                } else if (lastRendered(proxy) <= 2.0f) {
                    bFrozen = 0;
                } else {
                    UObject* base = actor::Base(self);
                    if (base && base != actor::Level(self) && lastRendered(base) <= 2.0f) {
                        bFrozen = 0;
                    } else {
                        bFrozen = 1;
                    }
                }
            } else {
                bFrozen = 1;
            }

            float& lifeSpan = actor::LifeSpan(self);
            if (lifeSpan > 0.0f && lifeSpan <= 1.0f) {
                lifeSpan = 0.0f;
                static const Name nameDelayedDestroy("DelayedDestroy");
                vm::Call(self, nameDelayedDestroy).run();
            }

            if (bFrozen) {
                return;
            }

            if (proxy) {
                UObject* partTex = *reinterpret_cast<UObject**>(self->data + off.particleTexture);
                if (actor::Texture(proxy) != partTex) {
                    static const Name nameSetProxyData("SetProxyData");
                    vm::Call(self, nameSetProxyData).run();
                }
            }

            UObject* renderIface = dynCast(*reinterpret_cast<UObject**>(self->data + off.RenderInterface), off.particleIterClass);
            if (renderIface) {
                static const Name nameUpdate("Update");
                vm::Call(renderIface, nameUpdate).f(deltaTime).run();
            }

            const bool bSpewing = *reinterpret_cast<uint32_t*>(self->data + off.bSpewing) != 0;
            if (bDying || !bSpewing) {
                return;
            }

            const Name attachTag = *reinterpret_cast<Name*>(self->data + off.AttachTag);
            if (!attachTag.none() && !actor::Owner(self)) {
                if (World::current) {
                    world().destroy(self);
                }
            }

            float& timeVal = *reinterpret_cast<float*>(self->data + off.Time);
            const float checkTime = *reinterpret_cast<float*>(self->data + off.checkTime);
            timeVal += deltaTime;
            if (timeVal > checkTime) {
                timeVal = 0.0f;
                const float frequency = *reinterpret_cast<float*>(self->data + off.Frequency);
                if (fastRand01() <= frequency) {
                    UObject* spawnSound = *reinterpret_cast<UObject**>(self->data + off.SpawnSound);
                    if (spawnSound) {
                        static const Name namePlaySound("PlaySound");
                        vm::Call(self, namePlaySound).obj(spawnSound).byte(1).skip().skip().f(1024.0f).run();
                    }
                    const int32_t numPerSpawn = *reinterpret_cast<int32_t*>(self->data + off.numPerSpawn);
                    if (renderIface) {
                        static const Name nameAddParticle("AddParticle");
                        for (int32_t i = 0; i < numPerSpawn; i++) {
                            vm::Call(renderIface, nameAddParticle).run();
                        }
                    }
                }
            }
        }

        // =========================================================================
        // 9. Engine.Actor.SetInitialState (script=34, props=0)
        // =========================================================================
        void aotActorSetInitialState(UObject* self, uint8_t* /*locals*/, Frame& /*frame*/)
        {
            static const Name nameAuto("Auto");
            Name initState = actor::InitialState(self);
            vm::gotoState(self, !initState.none() ? initState : nameAuto);
        }

        // =========================================================================
        // 10. DeusEx.DeusExWeapon.Tick (script=2414, props=8)
        //     Fast-paths unequipped inventory weapons (95%+ of calls) in ~10ns;
        //     delegates active drawn weapon to bytecode for 100% exact lock/recoil.
        // =========================================================================
        void aotDeusExWeaponTick(UObject* self, uint8_t* /*locals*/, Frame& frame)
        {
            UObject* owner = actor::Owner(self);
            UObject* p = (owner && isPawn(owner)) ? owner : nullptr;
            if (!p || pawn::Weapon(p) != self) {
                deusexweapon::LockMode(self) = 0;
                deusexweapon::MaintainLockTimer(self) = 0.0f;
                deusexweapon::LockTarget(self) = nullptr;
                deusexweapon::LockTimer(self) = 0.0f;
                return;
            }
            frame.code = frame.node->script.data();
            vm::execute(frame);
        }

        // =========================================================================
        // 11. DeusEx.ScriptedPawn.AISafeToShoot (script=475, props=13)
        // =========================================================================
        bool aiSafeToShootImpl(UObject* self, UObject*& hitActorOut, const Vector& traceEnd, const Vector& traceStart, const Vector& extent, bool bIgnoreLevel)
        {
            static UClass* dxDecoClass = nullptr;
            static UClass* dxMoverClass = nullptr;
            if (__builtin_expect(!dxDecoClass, 0)) {
                dxDecoClass = objects::findClass("DeusEx.DeusExDecoration");
                dxMoverClass = objects::findClass("DeusEx.DeusExMover");
            }

            bool bSafe = true;
            hitActorOut = nullptr;

            if (World::current) {
                UObject* level = actor::Level(self);
                auto hits = world().multiLineCheck(traceStart, traceEnd, extent, nullptr, TRACE_AllColliding);
                for (const CheckResult& hit : hits) {
                    UObject* traceActor = hit.actor;
                    if (!traceActor) {
                        continue;
                    }
                    if (!hitActorOut) {
                        hitActorOut = traceActor;
                    }
                    if (traceActor == level) {
                        if (!bIgnoreLevel) {
                            bSafe = false;
                        }
                        break;
                    }
                    if (isPawn(traceActor)) {
                        if (traceActor != self) {
                            if (deusex::pawnAllianceType(self, traceActor) == 0) {
                                bSafe = false;
                            }
                            break;
                        }
                    }
                    if (dxDecoClass && traceActor->isA(dxDecoClass)) {
                        if (deusexdecoration::bExplosive(traceActor) || deusexdecoration::bInvincible(traceActor)) {
                            bSafe = false;
                            break;
                        }
                        if (deusexdecoration::HitPoints(traceActor) > 20 || deusexdecoration::minDamageThreshold(traceActor) > 4) {
                            bSafe = false;
                            break;
                        }
                    }
                    if (dxMoverClass && traceActor->isA(dxMoverClass)) {
                        if (!deusexmover::bBreakable(traceActor)) {
                            bSafe = false;
                            break;
                        }
                        if (deusexmover::doorStrength(traceActor) > 0.2f || deusexmover::minDamageThreshold(traceActor) > 8) {
                            bSafe = false;
                            break;
                        }
                        break;
                    }
                    if (engineClasses().inventory && traceActor->isA(engineClasses().inventory)) {
                        bSafe = false;
                        break;
                    }
                }
            }
            return bSafe;
        }

        void aotScriptedPawnAISafeToShoot(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offHitActor = 0;
            static size_t offTraceEnd = 0;
            static size_t offTraceStart = 0;
            static size_t offExtent = 0;
            static size_t offIgnoreLevel = 0;
            static size_t offReturn = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offHitActor = fn->params[0]->offset;
                offTraceEnd = fn->params[1]->offset;
                offTraceStart = fn->params[2]->offset;
                offExtent = fn->params[3]->offset;
                offIgnoreLevel = fn->params[4]->offset;
                offReturn = fn->returnParm->offset;
                layoutInit = true;
            }

            UObject*& hitActorOut = *reinterpret_cast<UObject**>(locals + offHitActor);
            const Vector& traceEnd = *reinterpret_cast<const Vector*>(locals + offTraceEnd);
            const Vector& traceStart = *reinterpret_cast<const Vector*>(locals + offTraceStart);
            const Vector& extent = *reinterpret_cast<const Vector*>(locals + offExtent);
            const bool bIgnoreLevel = *reinterpret_cast<const uint32_t*>(locals + offIgnoreLevel) != 0;

            bool bSafe = aiSafeToShootImpl(self, hitActorOut, traceEnd, traceStart, extent, bIgnoreLevel);
            *reinterpret_cast<uint32_t*>(locals + offReturn) = bSafe ? 1u : 0u;
        }

        // =========================================================================
        // 16. DeusEx.ScriptedPawn.AICanShoot (script=1177, props=24)
        // =========================================================================
        void aotScriptedPawnAICanShoot(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offTarget = 0;
            static size_t offLead = 0;
            static size_t offCheckReady = 0;
            static size_t offThrowAcc = 0;
            static size_t offDiscountMin = 0;
            static size_t offReturn = 0;
            static UClass* dxWeaponClass = nullptr;
            static size_t offFireElev = 0;
            static size_t offReloadCount = 0;
            static size_t offAmmoType = 0;
            static size_t offAmmoAmount = 0;
            static size_t offBReadyToFire = 0;
            static size_t offBInstantHit = 0;
            static size_t offProjSpeed = 0;
            static size_t offProjClass = 0;
            static size_t offBIgnore = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offTarget = fn->params[0]->offset;
                offLead = fn->params[1]->offset;
                offCheckReady = fn->params[2]->offset;
                offThrowAcc = fn->params[3]->offset;
                offDiscountMin = fn->params[4]->offset;
                offReturn = fn->returnParm->offset;
                dxWeaponClass = objects::findClass("DeusEx.DeusExWeapon");
                offFireElev = propOffsetOrZero(self->cls, "FireElevation");
                offBIgnore = propOffsetOrZero(objects::findClass("Engine.Actor"), "bIgnore");
                if (dxWeaponClass) {
                    offReloadCount = propOffsetOrZero(dxWeaponClass, "ReloadCount");
                    offAmmoType = propOffsetOrZero(dxWeaponClass, "AmmoType");
                    offBReadyToFire = propOffsetOrZero(dxWeaponClass, "bReadyToFire");
                    offBInstantHit = propOffsetOrZero(dxWeaponClass, "bInstantHit");
                    offProjSpeed = propOffsetOrZero(dxWeaponClass, "ProjectileSpeed");
                    offProjClass = propOffsetOrZero(dxWeaponClass, "ProjectileClass");
                }
                if (UClass* ammoCls = objects::findClass("Engine.Ammo")) {
                    offAmmoAmount = propOffsetOrZero(ammoCls, "AmmoAmount");
                }
                layoutInit = true;
            }

            auto retBool = [&](bool v) {
                *reinterpret_cast<uint32_t*>(locals + offReturn) = v ? 1u : 0u;
            };

            UObject* target = *reinterpret_cast<UObject**>(locals + offTarget);
            if (!target || target->destroyed || !target->data) {
                retBool(false);
                return;
            }
            if (offBIgnore && (*reinterpret_cast<const uint32_t*>(target->data + offBIgnore) != 0)) {
                retBool(false);
                return;
            }
            UObject* dxWeapon = dynCast(pawn::Weapon(self), dxWeaponClass);
            if (!dxWeapon || !dxWeapon->data) {
                retBool(false);
                return;
            }
            const bool bCheckReadiness = *reinterpret_cast<const uint32_t*>(locals + offCheckReady) != 0;
            if (bCheckReadiness && offBReadyToFire && (*reinterpret_cast<const uint32_t*>(dxWeapon->data + offBReadyToFire) == 0)) {
                retBool(false);
                return;
            }
            if (offReloadCount && dxWeapon->data[offReloadCount] > 0) {
                UObject* ammo = offAmmoType ? *reinterpret_cast<UObject**>(dxWeapon->data + offAmmoType) : nullptr;
                if (!ammo || ammo->destroyed || !ammo->data) {
                    retBool(false);
                    return;
                }
                if (offAmmoAmount && *reinterpret_cast<const int32_t*>(ammo->data + offAmmoAmount) <= 0) {
                    retBool(false);
                    return;
                }
            }
            const float fireElev = offFireElev ? *reinterpret_cast<const float*>(self->data + offFireElev) : 0.0f;
            if (fireElev > 0.0f) {
                float elevation = fireElev + actor::CollisionHeight(self) + actor::CollisionHeight(target);
                if (elevation < 10.0f) {
                    elevation = 10.0f;
                }
                if (std::fabs(actor::Location(self).z - actor::Location(target).z) > elevation) {
                    retBool(false);
                    return;
                }
            }

            static const Name nameIsThrown("IsThrownWeapon");
            static const Name nameGetRanges("GetPawnWeaponRanges");
            static const Name nameCompProjStart("ComputeProjectileStart");
            static const Name nameCompLead("ComputeTargetLead");
            static const Name nameAISafeThrow("AISafeToThrow");

            const bool bIsThrown = callBoolObj(self, nameIsThrown, dxWeapon);
            const float extraDist = actor::CollisionRadius(target);

            float tempMinRange = 0.0f;
            float tempMaxRange = 0.0f;
            float tempVal = 0.0f;
            {
                vm::Call c(self, nameGetRanges);
                c.obj(self).f(tempMinRange).f(tempMaxRange).f(tempVal).run();
                if (uint8_t* p1 = c.parameter(1)) tempMinRange = *reinterpret_cast<const float*>(p1);
                if (uint8_t* p2 = c.parameter(2)) tempMaxRange = *reinterpret_cast<const float*>(p2);
            }
            const bool bDiscountMinRange = *reinterpret_cast<const uint32_t*>(locals + offDiscountMin) != 0;
            if (bDiscountMinRange) {
                tempMinRange = 0.0f;
            }
            if (tempMinRange >= tempMaxRange) {
                retBool(false);
                return;
            }

            pawn::ViewRotation(self) = actor::Rotation(self);
            Coords axes = rotationAxes(pawn::ViewRotation(self));
            Vector projStart {};
            {
                vm::Call c(dxWeapon, nameCompProjStart);
                c.v(axes.xAxis).v(axes.yAxis).v(axes.zAxis).run();
                if (uint8_t* rv = c.returnValue()) {
                    projStart = *reinterpret_cast<const Vector*>(rv);
                }
            }

            const bool bLeadTarget = *reinterpret_cast<const uint32_t*>(locals + offLead) != 0;
            const bool bInstantHit = offBInstantHit && (*reinterpret_cast<const uint32_t*>(dxWeapon->data + offBInstantHit) != 0);
            const float projSpeed = offProjSpeed ? *reinterpret_cast<const float*>(dxWeapon->data + offProjSpeed) : 0.0f;
            Vector projEnd = actor::Location(target);
            if (bLeadTarget && !bInstantHit && projSpeed > 0.0f) {
                if (bIsThrown) {
                    projEnd = actor::Location(target) + actor::Velocity(target) * 1.5f;
                } else {
                    vm::Call c(self, nameCompLead);
                    c.obj(target).v(projStart).f(projSpeed).f(5.0f).v(projEnd).run();
                    uint8_t* rv = c.returnValue();
                    if (!rv || *reinterpret_cast<const uint32_t*>(rv) == 0) {
                        retBool(false);
                        return;
                    }
                    if (uint8_t* p4 = c.parameter(4)) {
                        projEnd = *reinterpret_cast<const Vector*>(p4);
                    }
                }
            }
            if (bIsThrown) {
                projEnd.z -= (actor::CollisionHeight(target) - 5.0f);
            }
            float dist = (projEnd - actor::Location(self)).size();
            if (dist < 0.0f) {
                dist = 0.0f;
            }
            if (dist < tempMinRange || (dist - extraDist) > tempMaxRange) {
                retBool(false);
                return;
            }

            if (!bIsThrown && World::current) {
                bool bSafe = world().fastLineCheck(actor::Location(target), projStart);
                if (!bSafe && isPawn(target) && pawn::bIsPlayer(target)) {
                    Vector eyePos = actor::Location(target) + Vector { 0.0f, 0.0f, pawn::BaseEyeHeight(target) };
                    projEnd.z += pawn::BaseEyeHeight(target);
                    bSafe = world().fastLineCheck(eyePos, projStart);
                }
                if (!bSafe) {
                    retBool(false);
                    return;
                }
            }

            UObject* hitActor = nullptr;
            if (bInstantHit) {
                retBool(aiSafeToShootImpl(self, hitActor, projEnd, projStart, Vector {}, true));
                return;
            }

            Vector extent {};
            UClass* projCls = offProjClass ? cast<UClass>(*reinterpret_cast<UObject**>(dxWeapon->data + offProjClass)) : nullptr;
            if (projCls) {
                objects::ensureLoaded(projCls);
                if (projCls->defaultObject && projCls->defaultObject->data) {
                    float cr = actor::CollisionRadius(projCls->defaultObject);
                    float ch = actor::CollisionHeight(projCls->defaultObject);
                    extent = { cr, cr, ch };
                }
            }
            const float throwAccuracy = *reinterpret_cast<const float*>(locals + offThrowAcc);
            if (bIsThrown && throwAccuracy > 0.0f) {
                vm::Call c(self, nameAISafeThrow);
                c.v(projEnd).v(projStart).f(throwAccuracy).v(extent).run();
                uint8_t* rv = c.returnValue();
                retBool(rv && *reinterpret_cast<const uint32_t*>(rv) != 0);
                return;
            }
            retBool(aiSafeToShootImpl(self, hitActor, projEnd, projStart, extent * 3.0f, false));
        }

        // =========================================================================
        // 17. DeusEx.ScriptedPawn.Attacking.PickDestination (script=508, props=9)
        // =========================================================================
        void aotScriptedPawnAttackingPickDestination(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offReturn = 0;
            static size_t offDestPoint = 0;
            static size_t offDestLoc = 0;
            static size_t offBCrouching = 0;
            static size_t offCrouchTimer = 0;
            static size_t offBDefendHome = 0;
            static size_t offBAvoidHarm = 0;
            static UClass* projClass = nullptr;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offReturn = fn->returnParm->offset;
                offDestPoint = propOffsetOrZero(self->cls, "destPoint");
                offDestLoc = propOffsetOrZero(self->cls, "destLoc");
                offBCrouching = propOffsetOrZero(self->cls, "bCrouching");
                offCrouchTimer = propOffsetOrZero(self->cls, "CrouchTimer");
                offBDefendHome = propOffsetOrZero(self->cls, "bDefendHome");
                offBAvoidHarm = propOffsetOrZero(self->cls, "bAvoidHarm");
                projClass = objects::findClass("Engine.Projectile");
                layoutInit = true;
            }

            // If bAvoidHarm is enabled and there is a nearby active projectile (<800 units),
            // delegate to bytecode so GetProjectileList / IsLocationDangerous run with exact layout.
            const bool bAvoidHarm = offBAvoidHarm && (*reinterpret_cast<const uint32_t*>(self->data + offBAvoidHarm) != 0);
            if (bAvoidHarm && projClass) {
                auto projs = engine::cachedActorsOfClass(projClass);
                if (projs && !projs->empty()) {
                    const Vector selfLoc = actor::Location(self);
                    for (UObject* pr : *projs) {
                        if (pr && !pr->destroyed && pr->data) {
                            if ((actor::Location(pr) - selfLoc).sizeSquared() < 800.0f * 800.0f) {
                                frame.code = frame.node->script.data();
                                vm::execute(frame);
                                return;
                            }
                        }
                    }
                }
            }

            if (offDestPoint) {
                *reinterpret_cast<UObject**>(self->data + offDestPoint) = nullptr;
            }
            if (offDestLoc) {
                *reinterpret_cast<Vector*>(self->data + offDestLoc) = Vector {};
            }
            uint8_t destType = 0;
            UObject* enemy = pawn::Enemy(self);
            if (!enemy || enemy->destroyed || !enemy->data) {
                locals[offReturn] = destType;
                return;
            }
            const bool bCrouching = offBCrouching && (*reinterpret_cast<const uint32_t*>(self->data + offBCrouching) != 0);
            const float crouchTimer = offCrouchTimer ? *reinterpret_cast<const float*>(self->data + offCrouchTimer) : 0.0f;
            if (bCrouching && crouchTimer > 0.0f) {
                destType = 2;
            }

            static const Name nameAICanShoot("AICanShoot");
            static const Name nameCompBestPos("ComputeBestFiringPosition");
            static const Name nameIsNearHome("IsNearHome");

            if (destType == 0) {
                bool canShoot = false;
                {
                    vm::Call c(self, nameAICanShoot);
                    c.obj(enemy).b(true).b(false).f(0.025f).run();
                    if (uint8_t* rv = c.returnValue()) {
                        canShoot = (*reinterpret_cast<const uint32_t*>(rv) != 0);
                    }
                }
                if (canShoot || pawnActorReachable(self, enemy)) {
                    Vector tempVect {};
                    vm::Call c(self, nameCompBestPos);
                    c.v(tempVect).run();
                    if (uint8_t* rv = c.returnValue()) {
                        destType = *rv;
                    }
                    if (destType == 1) {
                        if (uint8_t* p0 = c.parameter(0)) {
                            tempVect = *reinterpret_cast<const Vector*>(p0);
                        }
                        if (offDestLoc) {
                            *reinterpret_cast<Vector*>(self->data + offDestLoc) = tempVect;
                        }
                    }
                }
            }

            const bool bDefendHome = offBDefendHome && (*reinterpret_cast<const uint32_t*>(self->data + offBDefendHome) != 0);
            auto isNearHome = [&](const Vector& pt) -> bool {
                if (!bDefendHome) {
                    return true;
                }
                vm::Call c(self, nameIsNearHome);
                c.v(pt).run();
                uint8_t* rv = c.returnValue();
                return rv && (*reinterpret_cast<const uint32_t*>(rv) != 0);
            };

            if (destType == 0) {
                UObject* bestPath = nullptr;
                pawn::MoveTarget(self) = pawnFindPathToward(self, enemy, false, bestPath, true) ? bestPath : nullptr;
                UObject* mt = pawn::MoveTarget(self);
                if (mt && !mt->destroyed && mt->data) {
                    if (isNearHome(actor::Location(mt))) {
                        if (offDestPoint) {
                            *reinterpret_cast<UObject**>(self->data + offDestPoint) = mt;
                        }
                        destType = 1;
                    }
                }
            }

            if (destType == 0) {
                Rotator enemyDir = vectorRotation(actor::Location(enemy) - actor::Location(self));
                float frand = static_cast<float>(std::rand()) / static_cast<float>(RAND_MAX);
                float mult = frand * 0.4f + 0.35f;
                Vector tempVect {};
                if (pawnPickRandomDestination(self, 60.0f, 150.0f, enemyDir.yaw, 0.5f, enemyDir.pitch, 0.5f, 2, mult, tempVect)) {
                    if (isNearHome(tempVect)) {
                        destType = 1;
                        if (offDestLoc) {
                            *reinterpret_cast<Vector*>(self->data + offDestLoc) = tempVect;
                        }
                    }
                }
            }

            locals[offReturn] = destType;
        }

        // =========================================================================
        // 12. DeusEx.ScriptedPawn.Attacking.Tick (script=390, props=6)
        // =========================================================================
        void aotScriptedPawnAttackingTick(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offDelta = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offDelta = fn->params[0]->offset;
                layoutInit = true;
            }
            const float deltaSeconds = *reinterpret_cast<const float*>(locals + offDelta);

            // global:Tick(DeltaSeconds) -> DeusEx.ScriptedPawn.Tick
            static const Name nameTick("Tick");
            if (UFunction* globalTick = vm::findFunction(self, nameTick, true)) {
                vm::Call(self, globalTick).f(deltaSeconds).run();
            }

            float& crouchTimer = scriptedpawn::CrouchTimer(self);
            if (crouchTimer > 0.0f) {
                crouchTimer -= deltaSeconds;
                if (crouchTimer < 0.0f) {
                    crouchTimer = 0.0f;
                }
            }

            scriptedpawn::EnemyTimer(self) += deltaSeconds;

            static const Name nameUpdateVis("UpdateActorVisibility");
            vm::Call(self, nameUpdateVis).obj(pawn::Enemy(self)).f(deltaSeconds).f(1.0f).b(false).run();

            UObject* enemy = pawn::Enemy(self);
            static const Name nameHasTimedOut("HasEnemyTimedOut");
            if (enemy && callBool0(self, nameHasTimedOut)) {
                const Vector lastLocation = actor::Location(enemy);
                UObject* lastEnemy = enemy;
                static const Name nameFindBest("FindBestEnemy");
                vm::Call(self, nameFindBest).b(true).run();
                if (!pawn::Enemy(self)) {
                    static const Name nameSetSeek("SetSeekLocation");
                    static const Name nameSeeking("Seeking");
                    vm::Call(self, nameSetSeek).obj(lastEnemy).v(lastLocation).byte(3).b(true).run();
                    vm::gotoState(self, nameSeeking);
                }
            } else if (scriptedpawn::bCanFire(self) && enemy) {
                Rotator viewRot = vectorRotation(actor::Location(enemy) - actor::Location(self));
                pawn::ViewRotation(self) = viewRot;
                static const Name nameFireIfClear("FireIfClearShot");
                if (scriptedpawn::bFacingTarget(self)) {
                    vm::Call(self, nameFireIfClear).run();
                } else if (!scriptedpawn::bMustFaceTarget(self)) {
                    float yaw = static_cast<float>((viewRot.yaw - actor::Rotation(self).yaw) & 65535);
                    if (yaw >= 32768.0f) {
                        yaw -= 65536.0f;
                    }
                    yaw = (std::fabs(yaw) * 360.0f) / 32768.0f;
                    if (yaw <= scriptedpawn::FireAngle(self)) {
                        vm::Call(self, nameFireIfClear).run();
                    }
                }
            }
        }

        // =========================================================================
        // 13. DeusEx.ScriptedPawn.SwitchToBestWeapon (script=2343, props=29)
        // =========================================================================
        void aotScriptedPawnSwitchToBestWeapon(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offReturn = 0;
            static UClass* dxWeaponClass = nullptr;
            static UClass* robotClass = nullptr;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offReturn = fn->returnParm->offset;
                dxWeaponClass = objects::findClass("DeusEx.DeusExWeapon");
                robotClass = objects::findClass("DeusEx.Robot");
                layoutInit = true;
            }
            *reinterpret_cast<uint32_t*>(locals + offReturn) = 0u;

            static const Name nameShouldDrop("ShouldDropWeapon");
            if (callBool0(self, nameShouldDrop)) {
                static const Name nameDrop("DropWeapon");
                vm::Call(self, nameDrop).run();
                return;
            }

            bool bBlockSpecial = false;
            UObject* dxWeapon = dynCast(pawn::Weapon(self), dxWeaponClass);
            if (dxWeapon && deusexweapon::AITimeLimit(dxWeapon) > 0.0f && scriptedpawn::SpecialTimer(self) <= 0.0f) {
                bBlockSpecial = true;
                scriptedpawn::FireTimer(self) = deusexweapon::AIFireDelay(dxWeapon);
            }

            UObject* bestWeapon = nullptr;
            float bestScore = 0.0f;
            int32_t fallbackLevel = 0;

            bool bEnemySet = false;
            float minEnemy = 0.0f;
            float accEnemy = 0.0f;
            float enemyRange = 400.0f;
            float enemyRadius = 0.0f;
            UObject* enemyPawn = nullptr;
            UObject* enemyRobot = nullptr;
            UObject* enemyPlayer = nullptr;

            UObject* enemy = pawn::Enemy(self);
            if (enemy) {
                bEnemySet = true;
                enemyRange = (actor::Location(enemy) - actor::Location(self)).size();
                enemyRadius = actor::CollisionRadius(enemy);
                UObject* enemyWep = dynCast(pawn::Weapon(enemy), dxWeaponClass);
                if (enemyWep) {
                    static const Name nameGetWepRanges("GetWeaponRanges");
                    vm::Call c(enemyWep, nameGetWepRanges);
                    c.f(minEnemy).f(accEnemy).f(0.0f).run();
                    if (uint8_t* p0 = c.parameter(0)) minEnemy = *reinterpret_cast<float*>(p0);
                    if (uint8_t* p1 = c.parameter(1)) accEnemy = *reinterpret_cast<float*>(p1);
                }
                enemyPawn = dynCast(enemy, engineClasses().scriptedPawn);
                enemyRobot = dynCast(enemy, robotClass);
                enemyPlayer = dynCast(enemy, engineClasses().deusExPlayer);
            }

            static const Name nameGetBestRange("GetWeaponBestRange");
            static const Name nameWeaponDmgType("WeaponDamageType");
            static const Name nExploded("exploded");
            static const Name nStunned("Stunned");
            static const Name nTearGas("TearGas");
            static const Name nHalonGas("HalonGas");
            static const Name nPoisonGas("PoisonGas");
            static const Name nPoison("Poison");
            static const Name nPoisonEffect("PoisonEffect");
            static const Name nRadiation("Radiation");
            static const Name nBurned("Burned");
            static const Name nFlamed("Flamed");
            static const Name nShot("shot");
            static const Name nSabot("Sabot");
            static const Name nEMP("EMP");
            static const Name nNanoVirus("NanoVirus");

            const float selfRadius = actor::CollisionRadius(self);
            UObject* curSelfWeapon = pawn::Weapon(self);

            int32_t loopCount = 0;
            for (UObject* inv = actor::Inventory(self); inv; inv = actor::Inventory(inv)) {
                if (++loopCount >= 9999) {
                    break;
                }
                UObject* curWeapon = dynCast(inv, dxWeaponClass);
                if (!curWeapon) {
                    continue;
                }

                bool bValid = true;
                if (weapon::ReloadCount(curWeapon) > 0) {
                    UObject* ammo = weapon::AmmoType(curWeapon);
                    if (!ammo || ammo::AmmoAmount(ammo) < 1) {
                        bValid = false;
                    }
                }
                if (bValid) {
                    uint8_t env = deusexweapon::EnviroEffective(curWeapon);
                    if (env == 1 || env == 3 || env == 5) {
                        UObject* z = zoneOf(curWeapon);
                        if (z && zoneinfo::bWaterZone(z)) {
                            bValid = false;
                        }
                    }
                }
                if (!bValid) {
                    continue;
                }

                float minRange = 0.0f;
                float accRange = 0.0f;
                {
                    vm::Call c(self, nameGetBestRange);
                    c.obj(curWeapon).f(minRange).f(accRange).run();
                    if (uint8_t* p1 = c.parameter(1)) minRange = *reinterpret_cast<float*>(p1);
                    if (uint8_t* p2 = c.parameter(2)) accRange = *reinterpret_cast<float*>(p2);
                }

                const float cutoffRange = minRange + selfRadius + enemyRadius;
                float range = (accRange - minRange) * 0.5f;
                const float centerRange = minRange + range;
                if (range < 50.0f) {
                    range = 50.0f;
                }

                float score = (enemyRange < centerRange)
                    ? ((centerRange - enemyRange) / range)
                    : ((enemyRange - centerRange) / range);

                if (minRange >= minEnemy && accRange <= accEnemy) {
                    score += 0.5f;
                }
                if (cutoffRange >= (enemyRange - selfRadius) && cutoffRange >= 256.0f) {
                    score += 10000.0f;
                }

                int32_t curFallback = 3;
                if (deusexweapon::bFallbackWeapon(curWeapon) && !scriptedpawn::bUseFallbackWeapons(self)) {
                    curFallback = 2;
                }
                if (!bEnemySet && !deusexweapon::bUseAsDrawnWeapon(curWeapon)) {
                    curFallback = 1;
                }
                if (deusexweapon::AIFireDelay(curWeapon) > 0.0f && scriptedpawn::FireTimer(self) > 0.0f) {
                    curFallback = 0;
                }
                if (bBlockSpecial && deusexweapon::AITimeLimit(curWeapon) > 0.0f && scriptedpawn::SpecialTimer(self) <= 0.0f) {
                    curFallback = 0;
                }

                Name dmgType;
                {
                    vm::Call c(curWeapon, nameWeaponDmgType);
                    c.run();
                    if (uint8_t* ret = c.returnValue()) dmgType = *reinterpret_cast<Name*>(ret);
                }

                if (dmgType == nExploded) {
                    score -= 0.2f;
                } else if (dmgType == nStunned) {
                    if (enemyPawn) {
                        if (scriptedpawn::bStunned(enemyPawn)) {
                            score += 1000.0f;
                        } else {
                            score -= 1.5f;
                        }
                    }
                    if (enemyPlayer) {
                        score += 10.0f;
                    }
                } else if (dmgType == nTearGas) {
                    if (enemyPawn) {
                        if (scriptedpawn::bStunned(enemyPawn)) {
                            bValid = false;
                        } else {
                            score -= 5.0f;
                        }
                    }
                    if (enemyRobot) {
                        bValid = false;
                    }
                } else if (dmgType == nHalonGas) {
                    if (enemyPawn) {
                        if (scriptedpawn::bStunned(enemyPawn) || pawn::bOnFire(enemyPawn)) {
                            bValid = false;
                        } else {
                            score -= 3.0f;
                        }
                    }
                    if (enemyRobot) {
                        bValid = false;
                    }
                } else if (dmgType == nPoisonGas || dmgType == nPoison || dmgType == nPoisonEffect || dmgType == nRadiation) {
                    if (enemyRobot) {
                        bValid = false;
                    }
                } else if (dmgType == nBurned || dmgType == nFlamed || dmgType == nShot) {
                    if (enemyRobot) {
                        score += 0.5f;
                    }
                } else if (dmgType == nSabot) {
                    if (enemyRobot) {
                        score -= 0.5f;
                    }
                } else if (dmgType == nEMP || dmgType == nNanoVirus) {
                    if (enemyRobot) {
                        score -= 5.0f;
                    } else if (enemyPlayer) {
                        score += 5.0f;
                    } else {
                        bValid = false;
                    }
                }

                if (curWeapon == curSelfWeapon && scriptedpawn::WeaponTimer(self) < 10.0f) {
                    if (scriptedpawn::WeaponTimer(self) < 5.0f) {
                        score = -10.0f;
                    } else {
                        score -= (10.0f - scriptedpawn::WeaponTimer(self)) / 5.0f;
                    }
                } else {
                    score += fastRand01() * 0.1f - 0.05f;
                    if (score < 0.0f) {
                        score = 0.0f;
                    }
                }

                if (!bValid) {
                    continue;
                }

                bool bWinner = false;
                if (!bestWeapon) {
                    bWinner = true;
                } else if (curFallback > fallbackLevel) {
                    bWinner = true;
                } else if (curFallback < fallbackLevel) {
                    bWinner = false;
                } else {
                    bWinner = (bestScore > score);
                }

                if (bWinner) {
                    bestScore = score;
                    bestWeapon = curWeapon;
                    fallbackLevel = curFallback;
                }
            }

            if (curSelfWeapon != bestWeapon) {
                scriptedpawn::WeaponTimer(self) = !bEnemySet ? 10.0f : 0.0f;
                if (bestWeapon && deusexweapon::AITimeLimit(bestWeapon) > 0.0f) {
                    scriptedpawn::SpecialTimer(self) = deusexweapon::AITimeLimit(bestWeapon);
                }
                scriptedpawn::ReloadTimer(self) = 0.0f;
            }
            static const Name nameSetWeapon("SetWeapon");
            vm::Call(self, nameSetWeapon).obj(bestWeapon).run();
        }

        // =========================================================================
        // 14. DeusEx.LaserEmitter.Tick (script=212, props=2)
        // =========================================================================
        struct LaserEmitterOffsets {
            bool init = false;
            size_t bIsOn = 0;
            size_t bFrozen = 0;
            size_t proxy = 0;
            size_t HitActor = 0;
        };

        LaserEmitterOffsets& laserEmitterOffsets(UClass* cls)
        {
            static LaserEmitterOffsets off;
            if (__builtin_expect(!off.init && cls, 0)) {
                off.bIsOn = propOffsetOrZero(cls, "bIsOn");
                off.bFrozen = propOffsetOrZero(cls, "bFrozen");
                off.proxy = propOffsetOrZero(cls, "proxy");
                off.HitActor = propOffsetOrZero(cls, "HitActor");
                off.init = true;
            }
            return off;
        }

        void aotLaserEmitterTick(UObject* self, uint8_t* locals, Frame& frame)
        {
            static size_t offDelta = 0;
            static bool layoutInit = false;
            if (__builtin_expect(!layoutInit, 0)) {
                offDelta = static_cast<UFunction*>(frame.node)->params[0]->offset;
                layoutInit = true;
            }
            const float deltaTime = *reinterpret_cast<const float*>(locals + offDelta);
            auto& off = laserEmitterOffsets(self->cls);

            if (!*reinterpret_cast<uint32_t*>(self->data + off.bIsOn)) {
                return;
            }

            uint32_t& bFrozen = *reinterpret_cast<uint32_t*>(self->data + off.bFrozen);
            UObject* owner = actor::Owner(self);
            if (owner && ((engineClasses().weapon && owner->isA(engineClasses().weapon))
                || (engineClasses().scriptedPawn && owner->isA(engineClasses().scriptedPawn)))) {
                bFrozen = 0;
            } else {
                UObject* proxy = *reinterpret_cast<UObject**>(self->data + off.proxy);
                if (proxy) {
                    if (actor::DistanceFromPlayer(proxy) < 960.0f) {
                        bFrozen = 0;
                    } else if (lastRendered(proxy) <= 2.0f) {
                        bFrozen = 0;
                    } else {
                        bFrozen = 1;
                    }
                } else {
                    bFrozen = 1;
                }
            }

            if (bFrozen) {
                return;
            }

            static const Name nameCalcTrace("CalcTrace");
            vm::Call(self, nameCalcTrace).f(deltaTime).run();
        }

        // =========================================================================
        // 15. DeusEx.LaserTrigger.Tick (script=631, props=4)
        // =========================================================================
        struct LaserTriggerOffsets {
            bool init = false;
            size_t emitter = 0;
            size_t lastAlarmTime = 0;
            size_t alarmTimeout = 0;
            size_t bConfused = 0;
            size_t bIsOn = 0;
            size_t confusionTimer = 0;
            size_t confusionDuration = 0;
            size_t bNoAlarm = 0;
            size_t LastHitActor = 0;
            size_t TriggerType = 0;
            size_t TriggerActor = 0;
            size_t actorLocation = 0;
            UClass* adaptiveArmorClass = nullptr;
            size_t armorActive = 0;
        };

        void aotLaserTriggerTick(UObject* self, uint8_t* locals, Frame& frame)
        {
            static LaserTriggerOffsets off;
            static size_t offDelta = 0;
            if (__builtin_expect(!off.init, 0)) {
                offDelta = static_cast<UFunction*>(frame.node)->params[0]->offset;
                UClass* cls = self->cls;
                off.emitter = propOffsetOrZero(cls, "emitter");
                off.lastAlarmTime = propOffsetOrZero(cls, "lastAlarmTime");
                off.alarmTimeout = propOffsetOrZero(cls, "alarmTimeout");
                off.bConfused = propOffsetOrZero(cls, "bConfused");
                off.bIsOn = propOffsetOrZero(cls, "bIsOn");
                off.confusionTimer = propOffsetOrZero(cls, "confusionTimer");
                off.confusionDuration = propOffsetOrZero(cls, "confusionDuration");
                off.bNoAlarm = propOffsetOrZero(cls, "bNoAlarm");
                off.LastHitActor = propOffsetOrZero(cls, "LastHitActor");
                off.TriggerType = propOffsetOrZero(cls, "TriggerType");
                off.TriggerActor = propOffsetOrZero(cls, "TriggerActor");
                off.actorLocation = propOffsetOrZero(cls, "actorLocation");
                off.adaptiveArmorClass = objects::findClass("DeusEx.AdaptiveArmor");
                off.armorActive = propOffsetOrZero(off.adaptiveArmorClass, "bActive");
                off.init = true;
            }

            UObject* emitter = *reinterpret_cast<UObject**>(self->data + off.emitter);
            if (!emitter) {
                return;
            }
            const float deltaTime = *reinterpret_cast<const float*>(locals + offDelta);

            const float lastAlarm = *reinterpret_cast<float*>(self->data + off.lastAlarmTime);
            if (lastAlarm != 0.0f) {
                UObject* level = actor::Level(self);
                const float timeSec = level ? levelinfo::TimeSeconds(level) : 0.0f;
                const int32_t timeout = *reinterpret_cast<int32_t*>(self->data + off.alarmTimeout);
                if ((timeSec - lastAlarm) >= static_cast<float>(timeout)) {
                    static const Name nameEndAlarm("EndAlarm");
                    vm::Call(self, nameEndAlarm).run();
                }
            }

            uint32_t& bConfused = *reinterpret_cast<uint32_t*>(self->data + off.bConfused);
            if (bConfused && *reinterpret_cast<uint32_t*>(self->data + off.bIsOn)) {
                float& confTimer = *reinterpret_cast<float*>(self->data + off.confusionTimer);
                confTimer += deltaTime;
                static const Name nameTurnOn("TurnOn");
                static const Name nameTurnOff("TurnOff");
                if (fastRand01() > 0.95f) {
                    vm::Call(emitter, nameTurnOn).run();
                } else {
                    vm::Call(emitter, nameTurnOff).run();
                }
                if (confTimer > *reinterpret_cast<float*>(self->data + off.confusionDuration)) {
                    bConfused = 0;
                    confTimer = 0.0f;
                    vm::Call(emitter, nameTurnOn).run();
                }
                return;
            }

            const Vector& loc = actor::Location(self);
            const Rotator& rot = actor::Rotation(self);
            const Vector& eloc = actor::Location(emitter);
            const Rotator& erot = actor::Rotation(emitter);
            if (World::current) {
                if (eloc.x != loc.x || eloc.y != loc.y || eloc.z != loc.z) {
                    world().farMoveActor(emitter, loc, false, false);
                }
                if (erot.pitch != rot.pitch || erot.yaw != rot.yaw || erot.roll != rot.roll) {
                    CheckResult hit;
                    world().moveActor(emitter, {}, rot, hit, false, false, false, false);
                }
            }

            auto& emOff = laserEmitterOffsets(emitter->cls);
            UObject* hitActor = *reinterpret_cast<UObject**>(emitter->data + emOff.HitActor);
            UObject*& lastHitActor = *reinterpret_cast<UObject**>(self->data + off.LastHitActor);

            if (!*reinterpret_cast<uint32_t*>(self->data + off.bNoAlarm)) {
                if (hitActor && lastHitActor != hitActor) {
                    static const Name nameIsRelevant("IsRelevant");
                    const uint8_t trigType = self->data[off.TriggerType];
                    bool relevant = callBoolObj(self, nameIsRelevant, hitActor)
                        || (trigType == 0 && engineClasses().decoration && hitActor->isA(engineClasses().decoration));
                    if (relevant) {
                        bool bTrigger = true;
                        if (engineClasses().deusExPlayer && hitActor->isA(engineClasses().deusExPlayer) && off.adaptiveArmorClass) {
                            auto armors = engine::cachedActorsOfClass(off.adaptiveArmorClass);
                            if (armors) {
                                for (UObject* armor : *armors) {
                                    if (armor && !armor->destroyed && actor::Owner(armor) == hitActor
                                        && *reinterpret_cast<uint32_t*>(armor->data + off.armorActive)) {
                                        bTrigger = false;
                                        break;
                                    }
                                }
                            }
                        }
                        if (bTrigger) {
                            if (!actor::AmbientSound(self)) {
                                *reinterpret_cast<UObject**>(self->data + off.TriggerActor) = hitActor;
                                Vector aloc = actor::Location(hitActor);
                                aloc.z -= (actor::CollisionHeight(hitActor) - 1.0f);
                                *reinterpret_cast<Vector*>(self->data + off.actorLocation) = aloc;
                                static const Name nameBeginAlarm("BeginAlarm");
                                vm::Call(self, nameBeginAlarm).run();
                            }
                            static UObject* beepSound = nullptr;
                            if (__builtin_expect(!beepSound, 0)) {
                                beepSound = objects::loadObject("DeusExSounds.Generic.Beep2", nullptr);
                            }
                            if (beepSound) {
                                static const Name namePlaySound("PlaySound");
                                vm::Call(self, namePlaySound).obj(beepSound).skip().skip().skip().f(1280.0f).f(3.0f).run();
                            }
                        }
                    }
                }
            }

            lastHitActor = hitActor;
        }

        // =========================================================================
        // 18. DeusEx.ScriptedPawn.UpdateReactionLevel (script=179, props=3)
        // =========================================================================
        void aotScriptedPawnUpdateReactionLevel(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offRise = 0;
            static size_t offDelta = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offRise = fn->params[0]->offset;
                offDelta = fn->params[1]->offset;
                layoutInit = true;
            }
            const bool bRise = *reinterpret_cast<const uint32_t*>(locals + offRise) != 0;
            const float deltaSeconds = *reinterpret_cast<const float*>(locals + offDelta);
            updateReactionLevelNative(self, bRise, deltaSeconds);
        }

        // =========================================================================
        // 19. DeusEx.ScriptedPawn.ComputeActorVisibility (script=69, props=3)
        // =========================================================================
        void aotScriptedPawnComputeActorVisibility(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offSeeActor = 0;
            static size_t offReturn = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offSeeActor = fn->params[0]->offset;
                offReturn = fn->returnParm->offset;
                layoutInit = true;
            }
            UObject* seeActor = *reinterpret_cast<UObject**>(locals + offSeeActor);
            *reinterpret_cast<float*>(locals + offReturn) = computeActorVisibilityNative(self, seeActor);
        }

        // =========================================================================
        // 20. DeusEx.DeusExWeapon.CalculateAccuracy (script=901, props=13)
        // =========================================================================
        void aotDeusExWeaponCalculateAccuracy(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offReturn = 0;
            static size_t offWepBaseAcc = 0;
            static size_t offStandingTimer = 0;
            static size_t offMinWeaponAcc = 0;
            static size_t offSpBaseAcc = 0;
            static size_t offPlHealthArmRight = 0;
            static size_t offPlHealthArmLeft = 0;
            static size_t offPlHealthHead = 0;
            static size_t offSpHealthArmRight = 0;
            static size_t offSpHealthArmLeft = 0;
            static size_t offSpHealthHead = 0;
            static size_t offNetMode = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offReturn = fn->returnParm->offset;
                UClass* wepCls = objects::findClass("DeusEx.DeusExWeapon");
                UClass* plCls = engineClasses().deusExPlayer;
                UClass* spCls = engineClasses().scriptedPawn;
                UClass* liCls = engineClasses().levelInfo;
                offWepBaseAcc = propOffsetOrZero(wepCls ? wepCls : self->cls, "BaseAccuracy");
                offStandingTimer = propOffsetOrZero(wepCls ? wepCls : self->cls, "standingTimer");
                offMinWeaponAcc = propOffsetOrZero(wepCls ? wepCls : self->cls, "MinWeaponAcc");
                offSpBaseAcc = propOffsetOrZero(spCls, "BaseAccuracy");
                offPlHealthArmRight = propOffsetOrZero(plCls, "HealthArmRight");
                offPlHealthArmLeft = propOffsetOrZero(plCls, "HealthArmLeft");
                offPlHealthHead = propOffsetOrZero(plCls, "HealthHead");
                offSpHealthArmRight = propOffsetOrZero(spCls, "HealthArmRight");
                offSpHealthArmLeft = propOffsetOrZero(spCls, "HealthArmLeft");
                offSpHealthHead = propOffsetOrZero(spCls, "HealthHead");
                offNetMode = propOffsetOrZero(liCls, "NetMode");
                layoutInit = true;
            }

            float accuracy = offWepBaseAcc ? *reinterpret_cast<const float*>(self->data + offWepBaseAcc) : 0.0f;
            float weapSkill = 0.0f;
            UObject* owner = actor::Owner(self);
            UObject* player = dynCast(owner, engineClasses().deusExPlayer);
            UObject* spOwner = player ? nullptr : dynCast(owner, engineClasses().scriptedPawn);

            int32_t healthArmRight = 100, healthArmLeft = 100, healthHead = 100;
            int32_t bestArmRight = 100, bestArmLeft = 100, bestHead = 100;
            bool checkit = false;

            if (player && player->data) {
                static const Name nameGetWeaponSkill("GetWeaponSkill");
                weapSkill = callFloat0(self, nameGetWeaponSkill);
                accuracy += weapSkill;
                if (offPlHealthArmRight) {
                    healthArmRight = *reinterpret_cast<const int32_t*>(player->data + offPlHealthArmRight);
                    bestArmRight = (player->cls && player->cls->defaultObject && player->cls->defaultObject->data)
                        ? *reinterpret_cast<const int32_t*>(player->cls->defaultObject->data + offPlHealthArmRight) : 100;
                }
                if (offPlHealthArmLeft) {
                    healthArmLeft = *reinterpret_cast<const int32_t*>(player->data + offPlHealthArmLeft);
                    bestArmLeft = (player->cls && player->cls->defaultObject && player->cls->defaultObject->data)
                        ? *reinterpret_cast<const int32_t*>(player->cls->defaultObject->data + offPlHealthArmLeft) : 100;
                }
                if (offPlHealthHead) {
                    healthHead = *reinterpret_cast<const int32_t*>(player->data + offPlHealthHead);
                    bestHead = (player->cls && player->cls->defaultObject && player->cls->defaultObject->data)
                        ? *reinterpret_cast<const int32_t*>(player->cls->defaultObject->data + offPlHealthHead) : 100;
                }
                checkit = true;
            } else if (spOwner && spOwner->data) {
                if (offSpBaseAcc) {
                    accuracy += *reinterpret_cast<const float*>(spOwner->data + offSpBaseAcc);
                }
                if (offSpHealthArmRight) {
                    healthArmRight = *reinterpret_cast<const int32_t*>(spOwner->data + offSpHealthArmRight);
                    bestArmRight = (spOwner->cls && spOwner->cls->defaultObject && spOwner->cls->defaultObject->data)
                        ? *reinterpret_cast<const int32_t*>(spOwner->cls->defaultObject->data + offSpHealthArmRight) : 100;
                }
                if (offSpHealthArmLeft) {
                    healthArmLeft = *reinterpret_cast<const int32_t*>(spOwner->data + offSpHealthArmLeft);
                    bestArmLeft = (spOwner->cls && spOwner->cls->defaultObject && spOwner->cls->defaultObject->data)
                        ? *reinterpret_cast<const int32_t*>(spOwner->cls->defaultObject->data + offSpHealthArmLeft) : 100;
                }
                if (offSpHealthHead) {
                    healthHead = *reinterpret_cast<const int32_t*>(spOwner->data + offSpHealthHead);
                    bestHead = (spOwner->cls && spOwner->cls->defaultObject && spOwner->cls->defaultObject->data)
                        ? *reinterpret_cast<const int32_t*>(spOwner->cls->defaultObject->data + offSpHealthHead) : 100;
                }
                checkit = true;
            }

            UObject* level = actor::Level(self);
            const uint8_t netMode = (level && level->data && offNetMode) ? level->data[offNetMode] : 0;
            if (netMode != 0) {
                checkit = false;
            }

            if (checkit) {
                if (healthArmRight < 1) {
                    accuracy += 0.5f;
                } else if (static_cast<float>(healthArmRight) < static_cast<float>(bestArmRight) * 0.34f) {
                    accuracy += 0.2f;
                } else if (static_cast<float>(healthArmRight) < static_cast<float>(bestArmRight) * 0.67f) {
                    accuracy += 0.1f;
                }

                if (healthArmLeft < 1) {
                    accuracy += 0.5f;
                } else if (static_cast<float>(healthArmLeft) < static_cast<float>(bestArmLeft) * 0.34f) {
                    accuracy += 0.2f;
                } else if (static_cast<float>(healthArmLeft) < static_cast<float>(bestArmLeft) * 0.67f) {
                    accuracy += 0.1f;
                }

                if (static_cast<float>(healthHead) < static_cast<float>(bestHead) * 0.67f) {
                    accuracy += 0.1f;
                }
            }

            if (player) {
                const float tempacc = accuracy;
                const float standingTimer = offStandingTimer ? *reinterpret_cast<const float*>(self->data + offStandingTimer) : 0.0f;
                if (standingTimer > 0.0f) {
                    const int32_t divInt = std::max(static_cast<int32_t>(15.0f + 29.0f * weapSkill), 0);
                    const float div = static_cast<float>(divInt);
                    const float bonus = (div > 0.0f) ? std::clamp(standingTimer / div, 0.0f, 0.6f) : 0.6f;
                    accuracy -= bonus;
                    if (accuracy < 0.1f && tempacc > 0.1f) {
                        accuracy = 0.1f;
                    }
                }
            }

            if (accuracy < 0.0f) {
                accuracy = 0.0f;
            }
            if (netMode != 0 && offMinWeaponAcc) {
                const float minAcc = *reinterpret_cast<const float*>(self->data + offMinWeaponAcc);
                if (accuracy < minAcc) {
                    accuracy = minAcc;
                }
            }

            *reinterpret_cast<float*>(locals + offReturn) = accuracy;
        }

        // =========================================================================
        // 21. DeusEx.DeusExPlayer.CanStartConversation (script=230, props=1)
        // =========================================================================
        bool canStartConversationNative(UObject* self)
        {
            static bool offInit = false;
            static size_t offConPlay = 0;
            static size_t offBForceDuck = 0;
            static size_t offHealthLegLeft = 0;
            static size_t offHealthLegRight = 0;
            static size_t offRootWindow = 0;
            static size_t offConPlayCon = 0;
            static size_t offConFirstPerson = 0;
            static size_t offPlayersOnly = 0;
            static UClass* clsRootWin = nullptr;
            if (__builtin_expect(!offInit, 0)) {
                UClass* plCls = engineClasses().deusExPlayer ? engineClasses().deusExPlayer : self->cls;
                UClass* conPlayCls = objects::findClass("DeusEx.ConPlay");
                UClass* conCls = objects::findClass("ConSys.Conversation");
                clsRootWin = objects::findClass("DeusEx.DeusExRootWindow");
                offConPlay = propOffsetOrZero(plCls, "ConPlay");
                offBForceDuck = propOffsetOrZero(plCls, "bForceDuck");
                offHealthLegLeft = propOffsetOrZero(plCls, "HealthLegLeft");
                offHealthLegRight = propOffsetOrZero(plCls, "HealthLegRight");
                offRootWindow = propOffsetOrZero(plCls, "RootWindow");
                offConPlayCon = propOffsetOrZero(conPlayCls, "con");
                offConFirstPerson = propOffsetOrZero(conCls, "bFirstPerson");
                offPlayersOnly = propOffsetOrZero(engineClasses().levelInfo, "bPlayersOnly");
                offInit = true;
            }

            UObject* conPlay = offConPlay ? *reinterpret_cast<UObject**>(self->data + offConPlay) : nullptr;
            if (conPlay && conPlay->data) {
                static const Name nameCanInterrupt("CanInterrupt");
                if (!callBool0(conPlay, nameCanInterrupt)) {
                    return false;
                }
                UObject* activeCon = offConPlayCon ? *reinterpret_cast<UObject**>(conPlay->data + offConPlayCon) : nullptr;
                const bool bFirstPerson = (activeCon && activeCon->data && offConFirstPerson)
                    ? (*reinterpret_cast<const uint32_t*>(activeCon->data + offConFirstPerson) != 0)
                    : false;
                if (!bFirstPerson) {
                    return false;
                }
            }

            const bool bForceDuck = offBForceDuck && (*reinterpret_cast<const uint32_t*>(self->data + offBForceDuck) != 0);
            if (bForceDuck) {
                const int32_t legL = offHealthLegLeft ? *reinterpret_cast<const int32_t*>(self->data + offHealthLegLeft) : 0;
                const int32_t legR = offHealthLegRight ? *reinterpret_cast<const int32_t*>(self->data + offHealthLegRight) : 0;
                if (legL > 0 || legR > 0) {
                    return false;
                }
            }

            static const Name nameDying("Dying");
            static const Name namePlayerSwimming("PlayerSwimming");
            static const Name nameCheatFlying("CheatFlying");
            const Name curState = vm::stateName(self);
            if (curState == nameDying || curState == namePlayerSwimming || curState == nameCheatFlying) {
                return false;
            }
            if (actor::Physics(self) == PHYS_Falling) {
                return false;
            }
            UObject* level = actor::Level(self);
            if (level && level->data && offPlayersOnly && (*reinterpret_cast<const uint32_t*>(level->data + offPlayersOnly) != 0)) {
                return false;
            }
            UObject* root = offRootWindow ? dynCast(*reinterpret_cast<UObject**>(self->data + offRootWindow), clsRootWin) : nullptr;
            if (!root) {
                return false;
            }
            static UObject* cachedRoot = nullptr;
            static uint64_t cachedFrame = ~0ull;
            static bool cachedRootCanStart = false;
            const uint64_t curFrame = World::current ? world().frame : 0;
            if (cachedRoot == root && cachedFrame == curFrame) {
                return cachedRootCanStart;
            }
            static const Name nameCanStartConv("CanStartConversation");
            cachedRoot = root;
            cachedFrame = curFrame;
            cachedRootCanStart = callBool0(root, nameCanStartConv);
            return cachedRootCanStart;
        }

        void aotDeusExPlayerCanStartConversation(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offReturn = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offReturn = fn->returnParm->offset;
                layoutInit = true;
            }
            *reinterpret_cast<uint32_t*>(locals + offReturn) = canStartConversationNative(self) ? 1u : 0u;
        }

        // =========================================================================
        // 22. DeusEx.DeusExPlayer.StartConversation (script=1205, props=7)
        //     Fast-path the 99.9% early-out checks; fall back to VM when a
        //     conversation actually starts.
        // =========================================================================
        void aotDeusExPlayerStartConversation(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offInvokeActor = 0;
            static size_t offInvokeMethod = 0;
            static size_t offCon = 0;
            static size_t offBForcePlay = 0;
            static size_t offReturn = 0;
            static size_t offConListItems = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offInvokeActor = fn->params[0]->offset;
                offInvokeMethod = fn->params[1]->offset;
                offCon = fn->params[2]->offset;
                offBForcePlay = fn->params[4]->offset;
                offReturn = fn->returnParm->offset;
                offConListItems = propOffsetOrZero(engineClasses().actor, "ConListItems");
                layoutInit = true;
            }

            UObject* invokeActor = *reinterpret_cast<UObject**>(locals + offInvokeActor);
            const uint8_t invokeMethod = locals[offInvokeMethod];
            UObject* con = *reinterpret_cast<UObject**>(locals + offCon);
            const bool bForcePlay = *reinterpret_cast<const uint32_t*>(locals + offBForcePlay) != 0;

            if (!bForcePlay) {
                UObject* conList = (invokeActor && invokeActor->data && offConListItems)
                    ? *reinterpret_cast<UObject**>(invokeActor->data + offConListItems)
                    : nullptr;
                if (!conList || !canStartConversationNative(self)) {
                    *reinterpret_cast<uint32_t*>(locals + offReturn) = 0u;
                    return;
                }
                UObject* sp = dynCast(invokeActor, engineClasses().scriptedPawn);
                if (sp) {
                    static const Name nameCanConverse("CanConverse");
                    if (!callBool0(sp, nameCanConverse)) {
                        *reinterpret_cast<uint32_t*>(locals + offReturn) = 0u;
                        return;
                    }
                }
            }

            if (!con) {
                static const Name nameGetActiveCon("GetActiveConversation");
                vm::Call c(self, nameGetActiveCon);
                c.obj(invokeActor).byte(invokeMethod).run();
                if (uint8_t* rv = c.returnValue()) {
                    con = *reinterpret_cast<UObject**>(rv);
                }
                if (!con) {
                    *reinterpret_cast<uint32_t*>(locals + offReturn) = 0u;
                    return;
                }
            }

            // A real conversation is starting — delegate to bytecode for full setup/state transitions.
            frame.code = frame.node->script.data();
            vm::execute(frame);
        }

        // =========================================================================
        // 23. DeusEx.LaserEmitter.CalcTrace (script=756, props=11)
        // =========================================================================
        void aotLaserEmitterCalcTrace(UObject* self, uint8_t* /*locals*/, Frame& /*frame*/)
        {
            static bool layoutInit = false;
            static size_t offHitActor = 0;
            static size_t offRenderInterface = 0;
            static size_t offSpot = 0;
            static size_t offBBlueBeam = 0;
            static UClass* clsLaserIterator = nullptr;
            static UClass* clsLaserSpot = nullptr;
            static UClass* clsMover = nullptr;
            static UObject* blueSpotTex = nullptr;
            if (__builtin_expect(!layoutInit, 0)) {
                UClass* leCls = self->cls;
                offHitActor = propOffsetOrZero(leCls, "HitActor");
                offRenderInterface = propOffsetOrZero(leCls, "RenderInterface");
                offSpot = propOffsetOrZero(leCls, "spot");
                offBBlueBeam = propOffsetOrZero(leCls, "bBlueBeam");
                clsLaserIterator = objects::findClass("DeusEx.LaserIterator");
                clsLaserSpot = objects::findClass("DeusEx.LaserSpot");
                clsMover = objects::findClass("Engine.Mover");
                blueSpotTex = objects::loadObject("Effects.Laser.LaserSpot2", nullptr);
                layoutInit = true;
            }

            Vector startTrace = actor::Location(self);
            Vector endTrace = startTrace + rotationAxes(actor::Rotation(self)).xAxis * 5000.0f;
            if (offHitActor) {
                *reinterpret_cast<UObject**>(self->data + offHitActor) = nullptr;
            }

            UObject* level = actor::Level(self);
            UObject* renderIf = offRenderInterface ? dynCast(*reinterpret_cast<UObject**>(self->data + offRenderInterface), clsLaserIterator) : nullptr;
            UObject** spots = offSpot ? reinterpret_cast<UObject**>(self->data + offSpot) : nullptr;
            const bool bBlueBeam = offBBlueBeam && (*reinterpret_cast<const uint32_t*>(self->data + offBBlueBeam) != 0);

            static const Name nameAddBeam("AddBeam");
            static const Name nameDeleteBeam("DeleteBeam");
            static const Name nameSetLocation("SetLocation");
            static const Name nameSetRotation("SetRotation");

            Vector reflection {};
            for (int32_t i = 0; i < 2; i++) {
                Vector hitLocation {};
                Vector hitNormal {};
                int32_t texFlags = 0;

                if (World::current) {
                    auto hits = world().multiLineCheck(startTrace, endTrace, Vector {}, nullptr, TRACE_AllColliding);
                    for (const CheckResult& hit : hits) {
                        UObject* target = hit.actor;
                        if (!target || !target->data) {
                            continue;
                        }
                        hitLocation = hit.location;
                        hitNormal = hit.normal;
                        texFlags = 0;
                        UModel* model = target->isA(engineClasses().levelInfo)
                            ? (world().level ? world().level->model : nullptr)
                            : cast<UModel>(actor::Brush(target));
                        if (hit.item >= 0 && model && static_cast<size_t>(hit.item) < model->nodes.size()) {
                            int32_t surf = model->nodes[static_cast<size_t>(hit.item)].surf;
                            if (surf >= 0 && static_cast<size_t>(surf) < model->surfs.size()) {
                                texFlags = static_cast<int32_t>(model->surfs[static_cast<size_t>(surf)].polyFlags);
                            }
                        }

                        if (actor::DrawType(target) == 0 || actor::bHidden(target)) {
                            continue;
                        }
                        if (target == level || (clsMover && target->isA(clsMover))) {
                            break;
                        }
                        if (offHitActor) {
                            *reinterpret_cast<UObject**>(self->data + offHitActor) = target;
                        }
                        break;
                    }
                }

                if (renderIf) {
                    if (i == 0) {
                        const Vector loc = actor::Location(self);
                        vm::Call(renderIf, nameAddBeam)
                            .i(i)
                            .v(loc)
                            .r(actor::Rotation(self))
                            .f((loc - hitLocation).size())
                            .run();
                    } else {
                        vm::Call(renderIf, nameAddBeam)
                            .i(i)
                            .v(startTrace - hitNormal)
                            .r(vectorRotation(reflection))
                            .f(((startTrace - hitLocation) - hitNormal).size())
                            .run();
                    }
                }

                if (spots) {
                    if (!spots[i]) {
                        if (World::current && clsLaserSpot) {
                            spots[i] = world().spawn(clsLaserSpot, self, Name(), hitLocation, vectorRotation(hitNormal), nullptr, false);
                            if (bBlueBeam && spots[i] && blueSpotTex) {
                                actor::Skin(spots[i]) = blueSpotTex;
                            }
                        }
                    } else {
                        vm::Call(spots[i], nameSetLocation).v(hitLocation).run();
                        vm::Call(spots[i], nameSetRotation).r(vectorRotation(hitNormal)).run();
                    }
                }

                if ((texFlags & 0x08000000) == 0) {
                    if (i < 1) {
                        do {
                            i++;
                            if (spots && spots[i]) {
                                if (World::current) {
                                    world().destroy(spots[i]);
                                }
                                spots[i] = nullptr;
                            }
                            if (renderIf) {
                                vm::Call(renderIf, nameDeleteBeam).i(i).run();
                            }
                        } while (i < 1);
                    }
                    return;
                }

                Vector dir = hitLocation - startTrace;
                float dirLen = dir.size();
                if (dirLen > 1e-6f) {
                    dir = dir * (1.0f / dirLen);
                }
                reflection = dir - hitNormal * (2.0f * dir.dot(hitNormal));
                startTrace = hitLocation + hitNormal;
                endTrace = reflection * 10000.0f;
            }
        }

        // =========================================================================
        // 24. DeusEx.ScriptedPawn.PlayFootStep (script=1398, props=15)
        // =========================================================================
        void aotScriptedPawnPlayFootStep(UObject* self, uint8_t* /*locals*/, Frame& /*frame*/)
        {
            static bool init = false;
            static size_t offWalkSound = 0;
            static size_t offFootRegion = 0;
            static size_t offRegionZone = 0;
            static size_t offWaterZone = 0;
            static UObject* waterStep[3] = {};
            static UObject* carpetStep[4] = {};
            static UObject* grassStep[4] = {};
            static UObject* metalStep[4] = {};
            static UObject* tileStep[4] = {};
            static UObject* woodStep[4] = {};
            static UObject* stoneStep[4] = {};
            if (__builtin_expect(!init, 0)) {
                UClass* spCls = engineClasses().scriptedPawn ? engineClasses().scriptedPawn : self->cls;
                UClass* pawnCls = engineClasses().pawn;
                offWalkSound = propOffsetOrZero(spCls, "WalkSound");
                if (pawnCls) {
                    if (UProperty* p = pawnCls->findProperty(Name("FootRegion"))) {
                        offFootRegion = p->offset;
                        if (p->structType) {
                            if (UProperty* zp = p->structType->findProperty(Name("Zone"))) {
                                offRegionZone = zp->offset;
                            }
                        }
                    }
                }
                if (UClass* ziCls = objects::findClass("Engine.ZoneInfo")) {
                    offWaterZone = propOffsetOrZero(ziCls, "bWaterZone");
                }
                waterStep[0] = objects::loadObject("DeusExSounds.Player.WaterStep1", nullptr);
                waterStep[1] = objects::loadObject("DeusExSounds.Player.WaterStep2", nullptr);
                waterStep[2] = objects::loadObject("DeusExSounds.Player.WaterStep3", nullptr);
                carpetStep[0] = objects::loadObject("DeusExSounds.Player.CarpetStep1", nullptr);
                carpetStep[1] = objects::loadObject("DeusExSounds.Player.CarpetStep2", nullptr);
                carpetStep[2] = objects::loadObject("DeusExSounds.Player.CarpetStep3", nullptr);
                carpetStep[3] = objects::loadObject("DeusExSounds.Player.CarpetStep4", nullptr);
                grassStep[0] = objects::loadObject("DeusExSounds.Player.GrassStep1", nullptr);
                grassStep[1] = objects::loadObject("DeusExSounds.Player.GrassStep2", nullptr);
                grassStep[2] = objects::loadObject("DeusExSounds.Player.GrassStep3", nullptr);
                grassStep[3] = objects::loadObject("DeusExSounds.Player.GrassStep4", nullptr);
                metalStep[0] = objects::loadObject("DeusExSounds.Player.MetalStep1", nullptr);
                metalStep[1] = objects::loadObject("DeusExSounds.Player.MetalStep2", nullptr);
                metalStep[2] = objects::loadObject("DeusExSounds.Player.MetalStep3", nullptr);
                metalStep[3] = objects::loadObject("DeusExSounds.Player.MetalStep4", nullptr);
                tileStep[0] = objects::loadObject("DeusExSounds.Player.TileStep1", nullptr);
                tileStep[1] = objects::loadObject("DeusExSounds.Player.TileStep2", nullptr);
                tileStep[2] = objects::loadObject("DeusExSounds.Player.TileStep3", nullptr);
                tileStep[3] = objects::loadObject("DeusExSounds.Player.TileStep4", nullptr);
                woodStep[0] = objects::loadObject("DeusExSounds.Player.WoodStep1", nullptr);
                woodStep[1] = objects::loadObject("DeusExSounds.Player.WoodStep2", nullptr);
                woodStep[2] = objects::loadObject("DeusExSounds.Player.WoodStep3", nullptr);
                woodStep[3] = objects::loadObject("DeusExSounds.Player.WoodStep4", nullptr);
                stoneStep[0] = objects::loadObject("DeusExSounds.Player.StoneStep1", nullptr);
                stoneStep[1] = objects::loadObject("DeusExSounds.Player.StoneStep2", nullptr);
                stoneStep[2] = objects::loadObject("DeusExSounds.Player.StoneStep3", nullptr);
                stoneStep[3] = objects::loadObject("DeusExSounds.Player.StoneStep4", nullptr);
                init = true;
            }

            const float rnd = fastRand01();
            Name mat;
            {
                struct FloorMatCacheEntry {
                    UObject* pawn = nullptr;
                    Vector loc {};
                    float timeStamp = -100.0f;
                    Name mat;
                };
                static FloorMatCacheEntry floorCache[128];
                const Vector selfLoc = actor::Location(self);
                const float now = World::current ? world().timeSeconds : 0.0f;
                const uintptr_t h = (reinterpret_cast<uintptr_t>(self) >> 4) * 2654435761u;
                FloorMatCacheEntry& fe = floorCache[h & 127u];
                if (fe.pawn == self && now >= fe.timeStamp && (now - fe.timeStamp) < 1.5f
                    && (selfLoc - fe.loc).sizeSquared() < 48.0f * 48.0f) {
                    mat = fe.mat;
                } else {
                    static const Name nameGetFloorMat("GetFloorMaterial");
                    vm::Call c(self, nameGetFloorMat);
                    c.run();
                    if (uint8_t* rv = c.returnValue()) {
                        mat = *reinterpret_cast<Name*>(rv);
                    }
                    fe.pawn = self;
                    fe.loc = selfLoc;
                    fe.timeStamp = now;
                    fe.mat = mat;
                }
            }
            float volumeMultiplier = 1.0f;
            UObject* walkSound = offWalkSound ? *reinterpret_cast<UObject**>(self->data + offWalkSound) : nullptr;
            UObject* stepSound = nullptr;

            if (!walkSound) {
                UObject* footZone = offFootRegion ? *reinterpret_cast<UObject**>(self->data + offFootRegion + offRegionZone) : nullptr;
                const bool bWater = (footZone && footZone->data && offWaterZone)
                    && (*reinterpret_cast<const uint32_t*>(footZone->data + offWaterZone) != 0);
                if (bWater) {
                    stepSound = (rnd < 0.33f) ? waterStep[0] : ((rnd < 0.66f) ? waterStep[1] : waterStep[2]);
                } else {
                    static const Name nTextile("Textile"), nPaper("Paper");
                    static const Name nFoliage("Foliage"), nEarth("Earth");
                    static const Name nMetal("Metal"), nLadder("Ladder");
                    static const Name nCeramic("Ceramic"), nGlass("Glass"), nTiles("Tiles");
                    static const Name nWood("Wood");
                    const int idx = (rnd < 0.25f) ? 0 : ((rnd < 0.50f) ? 1 : ((rnd < 0.75f) ? 2 : 3));
                    if (mat == nTextile || mat == nPaper) {
                        volumeMultiplier = 0.7f;
                        stepSound = carpetStep[idx];
                    } else if (mat == nFoliage || mat == nEarth) {
                        volumeMultiplier = 0.6f;
                        stepSound = grassStep[idx];
                    } else if (mat == nMetal || mat == nLadder) {
                        volumeMultiplier = 1.0f;
                        stepSound = metalStep[idx];
                    } else if (mat == nCeramic || mat == nGlass || mat == nTiles) {
                        volumeMultiplier = 0.7f;
                        stepSound = tileStep[idx];
                    } else if (mat == nWood) {
                        volumeMultiplier = 0.7f;
                        stepSound = woodStep[idx];
                    } else {
                        volumeMultiplier = 0.7f;
                        stepSound = stoneStep[idx];
                    }
                }
            } else {
                stepSound = walkSound;
            }

            const float mass = actor::Mass(self);
            const float massFactor = mass / 150.0f;
            float volume = massFactor * 1.5f;
            float range = std::clamp(768.0f * volume, 0.01f, 2048.0f);
            float pitch = std::clamp(volume + 0.5f, 1.0f, 1.5f);
            volume = 1.0f;

            if (stepSound) {
                static const Name namePlaySound("PlaySound");
                vm::Call(self, namePlaySound).obj(stepSound).byte(3).f(volume).skip().f(range).f(pitch).run();
            }
            static const Name nameAISendEvent("AISendEvent");
            static const Name nameLoudNoise("LoudNoise");
            vm::Call(self, nameAISendEvent).n(nameLoudNoise).byte(1).f(volume * volumeMultiplier).f(range * volumeMultiplier).run();

            if (mass > 400.0f) {
                UObject* dxPlayer = dynCast(getPlayerPawn(), engineClasses().deusExPlayer);
                if (dxPlayer) {
                    const float playerDist = actor::DistanceFromPlayer(self);
                    const float shakeRadius = std::clamp((mass - 400.0f) / 600.0f, 0.0f, 1.0f) * (range * 0.5f);
                    float shakeMag = std::clamp((mass - 400.0f) / 1600.0f, 0.0f, 1.0f);
                    if (shakeRadius > 0.0f) {
                        shakeMag *= std::clamp(1.0f - (playerDist / shakeRadius), 0.0f, 1.0f);
                    } else {
                        shakeMag = 0.0f;
                    }
                    if (shakeMag > 0.0f) {
                        static const Name nameJoltView("JoltView");
                        vm::Call(dxPlayer, nameJoltView).f(shakeMag).run();
                    }
                }
            }
        }

        // =========================================================================
        // 25. DeusEx.DeusExPlayer.RepairInventory (script=495, props=5)
        // =========================================================================
        void aotDeusExPlayerRepairInventory(UObject* self, uint8_t* /*locals*/, Frame& /*frame*/)
        {
            static bool offInit = false;
            static size_t offNetMode = 0;
            static size_t offBeltIsMP = 0;
            static size_t offMaxInvCols = 0;
            static size_t offInvSlots = 0;
            static size_t offInvPosX = 0;
            static size_t offInvPosY = 0;
            static size_t offInvSlotsX = 0;
            static size_t offInvSlotsY = 0;
            if (__builtin_expect(!offInit, 0)) {
                UClass* plCls = engineClasses().deusExPlayer ? engineClasses().deusExPlayer : self->cls;
                UClass* invCls = objects::findClass("Engine.Inventory");
                offNetMode = propOffsetOrZero(engineClasses().levelInfo, "NetMode");
                offBeltIsMP = propOffsetOrZero(plCls, "bBeltIsMPInventory");
                offMaxInvCols = propOffsetOrZero(plCls, "maxInvCols");
                offInvSlots = propOffsetOrZero(plCls, "invSlots");
                offInvPosX = propOffsetOrZero(invCls, "invPosX");
                offInvPosY = propOffsetOrZero(invCls, "invPosY");
                offInvSlotsX = propOffsetOrZero(invCls, "invSlotsX");
                offInvSlotsY = propOffsetOrZero(invCls, "invSlotsY");
                offInit = true;
            }
            if (!offInvSlots || !offMaxInvCols) {
                return;
            }
            UObject* level = actor::Level(self);
            const uint8_t netMode = (level && level->data && offNetMode) ? level->data[offNetMode] : 0;
            const bool bBeltIsMP = offBeltIsMP && (*reinterpret_cast<const uint32_t*>(self->data + offBeltIsMP) != 0);
            if (netMode != 0 && bBeltIsMP) {
                return;
            }

            uint8_t localSlots[30] = {};
            const int32_t maxCols = *reinterpret_cast<const int32_t*>(self->data + offMaxInvCols);
            UObject* curInv = actor::Inventory(self);
            int32_t guard = 0;
            while (curInv && curInv->data && guard++ < 512) {
                const int32_t posX = offInvPosX ? *reinterpret_cast<const int32_t*>(curInv->data + offInvPosX) : -1;
                const int32_t posY = offInvPosY ? *reinterpret_cast<const int32_t*>(curInv->data + offInvPosY) : -1;
                if (posX != -1 && posY != -1) {
                    const int32_t slotsX = offInvSlotsX ? *reinterpret_cast<const int32_t*>(curInv->data + offInvSlotsX) : 0;
                    const int32_t slotsY = offInvSlotsY ? *reinterpret_cast<const int32_t*>(curInv->data + offInvSlotsY) : 0;
                    for (int32_t r = 0; r < slotsY; r++) {
                        for (int32_t c = 0; c < slotsX; c++) {
                            const int32_t idx = (r + posY) * maxCols + (c + posX);
                            if (idx >= 0 && idx < 30) {
                                localSlots[idx] = 1;
                            }
                        }
                    }
                }
                curInv = actor::Inventory(curInv);
            }

            uint8_t* invSlots = self->data + offInvSlots;
            for (int32_t i = 0; i < 30; i++) {
                if (localSlots[i] < invSlots[i]) {
                    invSlots[i] = localSlots[i];
                }
            }
        }

        // =========================================================================
        // 26. DeusEx.ScriptedPawn.GetCarcassData (script=440, props=11)
        // =========================================================================
        bool getCarcassDataNative(UObject* self, UObject* sender, Name& killer, Name& alliance, Name& carcassName, bool bCheckName)
        {
            static bool offInit = false;
            static UClass* clsCarcass = nullptr;
            static UClass* clsPovCorpse = nullptr;
            static size_t offInHand = 0;
            static size_t offPovEmit = 0, offPovAlliance = 0, offPovKiller = 0, offPovName = 0;
            static size_t offCarcEmit = 0, offCarcAlliance = 0, offCarcKiller = 0, offCarcName = 0;
            static size_t offBFearCarcass = 0, offBHateCarcass = 0, offBReactCarcass = 0;
            if (__builtin_expect(!offInit, 0)) {
                clsCarcass = objects::findClass("DeusEx.DeusExCarcass");
                clsPovCorpse = objects::findClass("DeusEx.POVCorpse");
                UClass* plCls = engineClasses().deusExPlayer;
                UClass* spCls = engineClasses().scriptedPawn ? engineClasses().scriptedPawn : self->cls;
                offInHand = propOffsetOrZero(plCls, "inHand");
                offPovEmit = propOffsetOrZero(clsPovCorpse, "bEmitCarcass");
                offPovAlliance = propOffsetOrZero(clsPovCorpse, "Alliance");
                offPovKiller = propOffsetOrZero(clsPovCorpse, "KillerAlliance");
                offPovName = propOffsetOrZero(clsPovCorpse, "CarcassName");
                offCarcEmit = propOffsetOrZero(clsCarcass, "bEmitCarcass");
                offCarcAlliance = propOffsetOrZero(clsCarcass, "Alliance");
                offCarcKiller = propOffsetOrZero(clsCarcass, "KillerAlliance");
                offCarcName = propOffsetOrZero(clsCarcass, "CarcassName");
                offBFearCarcass = propOffsetOrZero(spCls, "bFearCarcass");
                offBHateCarcass = propOffsetOrZero(spCls, "bHateCarcass");
                offBReactCarcass = propOffsetOrZero(spCls, "bReactCarcass");
                offInit = true;
            }

            alliance = Name();
            killer = Name();
            bool bValid = false;

            if (UObject* dxPlayer = dynCast(sender, engineClasses().deusExPlayer)) {
                UObject* inHand = (dxPlayer->data && offInHand) ? *reinterpret_cast<UObject**>(dxPlayer->data + offInHand) : nullptr;
                if (UObject* corpseItem = dynCast(inHand, clsPovCorpse)) {
                    if (corpseItem->data && offPovEmit && (*reinterpret_cast<const uint32_t*>(corpseItem->data + offPovEmit) != 0)) {
                        if (offPovAlliance) alliance = *reinterpret_cast<const Name*>(corpseItem->data + offPovAlliance);
                        if (offPovKiller) killer = *reinterpret_cast<const Name*>(corpseItem->data + offPovKiller);
                        if (offPovName) carcassName = *reinterpret_cast<const Name*>(corpseItem->data + offPovName);
                        bValid = true;
                    }
                }
            } else if (UObject* carcass = dynCast(sender, clsCarcass)) {
                if (carcass->data && offCarcEmit && (*reinterpret_cast<const uint32_t*>(carcass->data + offCarcEmit) != 0)) {
                    if (offCarcAlliance) alliance = *reinterpret_cast<const Name*>(carcass->data + offCarcAlliance);
                    if (offCarcKiller) killer = *reinterpret_cast<const Name*>(carcass->data + offCarcKiller);
                    if (offCarcName) carcassName = *reinterpret_cast<const Name*>(carcass->data + offCarcName);
                    bValid = true;
                }
            }

            bool bCares = false;
            if (bValid) {
                bool unseen = true;
                if (bCheckName) {
                    static const Name nameHaveSeenCarcass("HaveSeenCarcass");
                    vm::Call c(self, nameHaveSeenCarcass);
                    c.n(carcassName).run();
                    if (uint8_t* rv = c.returnValue()) {
                        unseen = (*reinterpret_cast<const uint32_t*>(rv) == 0);
                    }
                }
                if (unseen) {
                    if (offBFearCarcass && (*reinterpret_cast<const uint32_t*>(self->data + offBFearCarcass) != 0)) {
                        bCares = true;
                    } else {
                        static const Name nameGetAllianceType("GetAllianceType");
                        uint8_t allType = 1;
                        {
                            vm::Call c(self, nameGetAllianceType);
                            c.n(alliance).run();
                            if (uint8_t* rv = c.returnValue()) {
                                allType = *rv;
                            }
                        }
                        if (allType == 0) {
                            if (offBHateCarcass && (*reinterpret_cast<const uint32_t*>(self->data + offBHateCarcass) != 0)) {
                                bCares = true;
                            } else if (offBReactCarcass && (*reinterpret_cast<const uint32_t*>(self->data + offBReactCarcass) != 0)) {
                                uint8_t killerType = 1;
                                vm::Call c(self, nameGetAllianceType);
                                c.n(killer).run();
                                if (uint8_t* rv = c.returnValue()) {
                                    killerType = *rv;
                                }
                                if (killerType == 2) {
                                    bCares = true;
                                }
                            }
                        }
                    }
                }
            }
            return bCares;
        }

        void aotScriptedPawnGetCarcassData(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool layoutInit = false;
            static size_t offSender = 0, offKiller = 0, offAlliance = 0, offCarcName = 0, offBCheckName = 0, offReturn = 0;
            if (__builtin_expect(!layoutInit, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offSender = fn->params[0]->offset;
                offKiller = fn->params[1]->offset;
                offAlliance = fn->params[2]->offset;
                offCarcName = fn->params[3]->offset;
                offBCheckName = fn->params[4]->offset;
                offReturn = fn->returnParm->offset;
                layoutInit = true;
            }
            UObject* sender = *reinterpret_cast<UObject**>(locals + offSender);
            Name& killer = *reinterpret_cast<Name*>(locals + offKiller);
            Name& alliance = *reinterpret_cast<Name*>(locals + offAlliance);
            Name& carcassName = *reinterpret_cast<Name*>(locals + offCarcName);
            const bool bCheckName = *reinterpret_cast<const uint32_t*>(locals + offBCheckName) != 0;
            const bool res = getCarcassDataNative(self, sender, killer, alliance, carcassName, bCheckName);
            *reinterpret_cast<uint32_t*>(locals + offReturn) = res ? 1u : 0u;
        }

        // ---- Phase 4: DeusEx.ScriptedPawn.UpdatePoison ----
        void aotScriptedPawnUpdatePoison(UObject* self, uint8_t* locals, Frame& frame)
        {
            static bool init = false;
            static size_t offDelta = 0;
            if (__builtin_expect(!init, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                offDelta = fn->params[0]->offset;
                init = true;
            }
            if (pawn::Health(self) <= 0 || actor::bDeleteMe(self) != 0) {
                return;
            }
            int32_t& counter = scriptedpawn::poisonCounter(self);
            if (counter > 0) {
                const float deltaTime = *reinterpret_cast<const float*>(locals + offDelta);
                float& timer = scriptedpawn::poisonTimer(self);
                timer += deltaTime;
                if (timer >= 2.0f) {
                    timer = 0.0f;
                    counter--;
                    static const Name nameTakeDamage("TakeDamage");
                    static const Name namePoisonEffect("PoisonEffect");
                    vm::Call(self, nameTakeDamage)
                        .i(scriptedpawn::poisonDamage(self))
                        .obj(scriptedpawn::poisoner(self))
                        .v(actor::Location(self))
                        .v(Vector { 0.0f, 0.0f, 0.0f })
                        .n(namePoisonEffect)
                        .run();
                }
                if (counter <= 0 || pawn::Health(self) <= 0 || actor::bDeleteMe(self) != 0) {
                    static const Name nameStopPoison("StopPoison");
                    vm::Call(self, nameStopPoison).run();
                }
            }
        }

        // ---- Phase 4: DeusEx.ParticleIterator.Update ----
        struct PartIterOwnerOffsets {
            bool init = false;
            size_t offDelta = 0;
            size_t offGravity = 0;
            size_t offScale = 0;
            size_t offFade = 0;
            size_t offRiseRate = 0;
            size_t offLifeSpan = 0;
            size_t offDrawScale = 0;
        };

        void aotParticleIteratorUpdate(UObject* self, uint8_t* locals, Frame& frame)
        {
            static PartIterOwnerOffsets off;
            static const Name nameParticleGenerator("ParticleGenerator");
            static const Name nameUpdateParticles("UpdateParticles");
            UObject* owner = self->outer;
            if (!owner || !owner->data || !owner->isA(nameParticleGenerator)) {
                return;
            }
            if (__builtin_expect(!off.init, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                off.offDelta = fn->params[0]->offset;
                UClass* ocls = owner->cls;
                off.offGravity = propOffsetOrZero(ocls, "bGravity");
                off.offScale = propOffsetOrZero(ocls, "bScale");
                off.offFade = propOffsetOrZero(ocls, "bFade");
                off.offRiseRate = propOffsetOrZero(ocls, "RiseRate");
                off.offLifeSpan = propOffsetOrZero(ocls, "particleLifeSpan");
                off.offDrawScale = propOffsetOrZero(ocls, "particleDrawScale");
                off.init = true;
            }
            particleiterator::bOwnerUsesGravity(self) = *reinterpret_cast<const uint32_t*>(owner->data + off.offGravity) ? 1u : 0u;
            particleiterator::bOwnerScales(self) = *reinterpret_cast<const uint32_t*>(owner->data + off.offScale) ? 1u : 0u;
            particleiterator::bOwnerFades(self) = *reinterpret_cast<const uint32_t*>(owner->data + off.offFade) ? 1u : 0u;
            const PointRegion& reg = *reinterpret_cast<const PointRegion*>(actor::Region(owner));
            particleiterator::OwnerZoneGravity(self) = (reg.zone && reg.zone->data) ? zoneinfo::ZoneGravity(reg.zone).z : 0.0f;
            particleiterator::OwnerRiseRate(self) = *reinterpret_cast<const float*>(owner->data + off.offRiseRate);
            particleiterator::OwnerLifeSpan(self) = *reinterpret_cast<const float*>(owner->data + off.offLifeSpan);
            particleiterator::OwnerDrawScale(self) = *reinterpret_cast<const float*>(owner->data + off.offDrawScale);
            const float deltaTime = *reinterpret_cast<const float*>(locals + off.offDelta);
            vm::Call(self, nameUpdateParticles).f(deltaTime).run();
        }

        // ---- Phase 4: DeusEx.HangingDecoration.Tick ----
        struct HangingDecoOffsets {
            bool init = false;
            size_t offDelta = 0;
            size_t offFixedSwaying = 0;
            size_t offRandomize = 0;
            size_t offSwaying = 0;
            size_t offOrigRot = 0;
            size_t offWindTimer = 0;
            size_t offFixedSwayTimer = 0;
            size_t offFixedSwayPeriod = 0;
            size_t offFixedSwayDir = 0;
            size_t offWind = 0;
            size_t offSway = 0;
            size_t offSwayDamping = 0;
            size_t offSwayPeriod = 0;
            size_t offSwayTimer = 0;
        };

        void aotHangingDecorationTick(UObject* self, uint8_t* locals, Frame& frame)
        {
            static HangingDecoOffsets off;
            static const Name nameUpdateWind("UpdateWind");
            static const Name nameSetRotation("SetRotation");
            if (__builtin_expect(!off.init, 0)) {
                UFunction* fn = static_cast<UFunction*>(frame.node);
                off.offDelta = fn->params[0]->offset;
                UClass* cls = self->cls;
                off.offFixedSwaying = propOffsetOrZero(cls, "bFixedSwaying");
                off.offRandomize = propOffsetOrZero(cls, "bRandomize");
                off.offSwaying = propOffsetOrZero(cls, "bSwaying");
                off.offOrigRot = propOffsetOrZero(cls, "origRot");
                off.offWindTimer = propOffsetOrZero(cls, "windTimer");
                off.offFixedSwayTimer = propOffsetOrZero(cls, "FixedSwayTimer");
                off.offFixedSwayPeriod = propOffsetOrZero(cls, "FixedSwayPeriod");
                off.offFixedSwayDir = propOffsetOrZero(cls, "FixedSwayDirection");
                off.offWind = propOffsetOrZero(cls, "wind");
                off.offSway = propOffsetOrZero(cls, "sway");
                off.offSwayDamping = propOffsetOrZero(cls, "swayDamping");
                off.offSwayPeriod = propOffsetOrZero(cls, "swayPeriod");
                off.offSwayTimer = propOffsetOrZero(cls, "swayTimer");
                off.init = true;
            }
            aotDeusExDecorationTick(self, locals, frame);
            const float deltaTime = *reinterpret_cast<const float*>(locals + off.offDelta);
            Rotator rot = *reinterpret_cast<const Rotator*>(self->data + off.offOrigRot);

            auto scaleRot = [](const Rotator& r, float s) -> Rotator {
                return Rotator { static_cast<int32_t>(r.pitch * s), static_cast<int32_t>(r.yaw * s), static_cast<int32_t>(r.roll * s) };
            };

            if (*reinterpret_cast<const uint32_t*>(self->data + off.offFixedSwaying) != 0
                || *reinterpret_cast<const uint32_t*>(self->data + off.offRandomize) != 0) {
                vm::Call(self, nameUpdateWind).run();
                *reinterpret_cast<float*>(self->data + off.offWindTimer) += deltaTime;
                float& fixedTimer = *reinterpret_cast<float*>(self->data + off.offFixedSwayTimer);
                const float fixedPeriod = *reinterpret_cast<const float*>(self->data + off.offFixedSwayPeriod);
                const float ang = (2.0f * 3.142f * fixedTimer) / fixedPeriod;
                const Rotator& wind = *reinterpret_cast<const Rotator*>(self->data + off.offWind);
                const Rotator& fixedDir = *reinterpret_cast<const Rotator*>(self->data + off.offFixedSwayDir);
                const Rotator deltaR = scaleRot(fixedDir, std::sin(ang));
                rot.pitch += wind.pitch + deltaR.pitch;
                rot.yaw += wind.yaw + deltaR.yaw;
                rot.roll += wind.roll + deltaR.roll;
                fixedTimer += deltaTime;
                if (fixedTimer > fixedPeriod) {
                    fixedTimer -= fixedPeriod;
                }
            }
            if (*reinterpret_cast<const uint32_t*>(self->data + off.offSwaying) != 0) {
                float& swayTimer = *reinterpret_cast<float*>(self->data + off.offSwayTimer);
                const float swayPeriod = *reinterpret_cast<const float*>(self->data + off.offSwayPeriod);
                float& swayDamping = *reinterpret_cast<float*>(self->data + off.offSwayDamping);
                Rotator& sway = *reinterpret_cast<Rotator*>(self->data + off.offSway);
                const float ang = (2.0f * 3.142f * swayTimer) / swayPeriod;
                const Rotator deltaR = scaleRot(scaleRot(sway, std::sin(ang)), swayDamping);
                rot.pitch += deltaR.pitch;
                rot.yaw += deltaR.yaw;
                rot.roll += deltaR.roll;
                swayDamping *= 0.995f;
                if (swayDamping < 0.001f) {
                    *reinterpret_cast<uint32_t*>(self->data + off.offSwaying) = 0u;
                    sway = Rotator { 0, 0, 0 };
                }
                swayTimer += deltaTime;
                if (swayTimer > swayPeriod) {
                    swayTimer -= swayPeriod;
                }
            }
            vm::Call(self, nameSetRotation).r(rot).run();
        }
    }

    namespace deusex {
        void registerDeusExAot()
        {
            // Phase 1
            vm::registerAot("DeusEx.ScriptedPawn.CheckEnemyPresence", 897, 20, aotScriptedPawnCheckEnemyPresence);
            vm::registerAot("DeusEx.ScriptedPawn.CheckCarcassPresence", 868, 16, aotScriptedPawnCheckCarcassPresence);
            vm::registerAot("DeusEx.ScriptedPawn.CheckBeamPresence", 371, 5, aotScriptedPawnCheckBeamPresence);
            vm::registerAot("DeusEx.ScriptedPawn.Tick", 560, 9, aotScriptedPawnTick);
            vm::registerAot("DeusEx.DeusExPlayer.GetActiveConversation", 889, 7, aotDeusExPlayerGetActiveConversation);
            vm::registerAot("DeusEx.DeusExDecoration.Tick", 380, 4, aotDeusExDecorationTick);
            vm::registerAot("DeusEx.PawnGenerator.Tick", 267, 2, aotPawnGeneratorTick);
            vm::registerAot("DeusEx.ParticleGenerator.Tick", 571, 2, aotParticleGeneratorTick);
            // Phase 2
            vm::registerAot("Engine.Actor.SetInitialState", 34, 0, aotActorSetInitialState);
            vm::registerAot("DeusEx.DeusExWeapon.Tick", 2414, 8, aotDeusExWeaponTick);
            vm::registerAot("DeusEx.ScriptedPawn.AISafeToShoot", 475, 13, aotScriptedPawnAISafeToShoot);
            vm::registerAot("DeusEx.ScriptedPawn.Attacking.Tick", 390, 6, aotScriptedPawnAttackingTick);
            vm::registerAot("DeusEx.ScriptedPawn.SwitchToBestWeapon", 2343, 29, aotScriptedPawnSwitchToBestWeapon);
            vm::registerAot("DeusEx.LaserEmitter.Tick", 212, 2, aotLaserEmitterTick);
            vm::registerAot("DeusEx.LaserTrigger.Tick", 631, 4, aotLaserTriggerTick);
            // Phase 3
            vm::registerAot("DeusEx.ScriptedPawn.AICanShoot", 1177, 24, aotScriptedPawnAICanShoot);
            vm::registerAot("DeusEx.ScriptedPawn.Attacking.PickDestination", 508, 9, aotScriptedPawnAttackingPickDestination);
            vm::registerAot("DeusEx.ScriptedPawn.UpdateReactionLevel", 179, 3, aotScriptedPawnUpdateReactionLevel);
            vm::registerAot("DeusEx.ScriptedPawn.ComputeActorVisibility", 69, 3, aotScriptedPawnComputeActorVisibility);
            vm::registerAot("DeusEx.DeusExWeapon.CalculateAccuracy", 901, 13, aotDeusExWeaponCalculateAccuracy);
            vm::registerAot("DeusEx.DeusExPlayer.CanStartConversation", 230, 1, aotDeusExPlayerCanStartConversation);
            vm::registerAot("DeusEx.DeusExPlayer.StartConversation", 1205, 7, aotDeusExPlayerStartConversation);
            vm::registerAot("DeusEx.LaserEmitter.CalcTrace", 756, 11, aotLaserEmitterCalcTrace);
            vm::registerAot("DeusEx.ScriptedPawn.PlayFootStep", 1398, 15, aotScriptedPawnPlayFootStep);
            vm::registerAot("DeusEx.DeusExPlayer.RepairInventory", 495, 5, aotDeusExPlayerRepairInventory);
            vm::registerAot("DeusEx.ScriptedPawn.GetCarcassData", 440, 11, aotScriptedPawnGetCarcassData);
            // Phase 4
            vm::registerAot("DeusEx.ScriptedPawn.UpdatePoison", 162, 1, aotScriptedPawnUpdatePoison);
            vm::registerAot("DeusEx.ParticleIterator.Update", 210, 4, aotParticleIteratorUpdate);
            vm::registerAot("DeusEx.HangingDecoration.Tick", 337, 3, aotHangingDecorationTick);
        }
    }
}
