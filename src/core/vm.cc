#include "core/vm.h"

#include "core/objects.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <stdexcept>
#include <unordered_map>
#ifdef __vita__
#include <psp2/kernel/processmgr.h>
extern "C" void dxVitaLogAppend(const char* text, size_t len);
#endif

namespace dx {
    namespace {
        struct NativeRegistry {
            NativeFunction byIndex[4096] = {};
            UFunction* indexFunctions[4096] = {};
            std::unordered_map<std::string, NativeFunction> byName;
            std::set<std::string> warned;
            UFunction* current = nullptr;
            Frame* frame = nullptr;
            int depth = 0;
            uint32_t assertionFailures = 0;
            int32_t runaway = 0;
        };

        NativeRegistry* gNativesPtr = nullptr;

        inline NativeRegistry& natives()
        {
            if (__builtin_expect(!gNativesPtr, 0)) {
                static NativeRegistry instance;
                gNativesPtr = &instance;
            }
            return *gNativesPtr;
        }

        const std::vector<UObject*>* gObjTablePtr = nullptr;

        inline UObject* readObjectFast(const uint8_t*& code)
        {
            uint32_t handle;
            std::memcpy(&handle, code, 4);
            code += 4;
            if (__builtin_expect(!gObjTablePtr, 0)) {
                gObjTablePtr = &objects::all();
            }
            const auto& table = *gObjTablePtr;
            if (__builtin_expect(handle == 0 || handle >= table.size(), 0)) {
                return nullptr;
            }
            UObject* object = table[handle];
            if (__builtin_expect(object && !object->loaded, 0)) {
                objects::ensureLoaded(object);
            }
            return object;
        }

        inline void copyPropertyFast(const UProperty* property, void* destination, const uint8_t* source)
        {
            uint8_t* dst = static_cast<uint8_t*>(destination);
            if (__builtin_expect(dst == source, 0)) {
                return;
            }
            PropType t = property->type;
            if (t == PropType::Int || t == PropType::Float || t == PropType::Bool || t == PropType::Name) {
                std::memcpy(dst, source, 4);
                return;
            }
            if (t == PropType::Object || t == PropType::Class) {
                std::memcpy(dst, source, sizeof(UObject*));
                return;
            }
            if (t == PropType::Byte) {
                *dst = *source;
                return;
            }
            if (t == PropType::Struct && property->structType && property->structType->constructed.empty()) {
                std::memcpy(dst, source, property->structType->size);
                return;
            }
            property->copy(dst, source);
        }

        const char* probeNames[] = {
            "Spawned",
            "Destroyed",
            "GainedChild",
            "LostChild",
            "Probe4",
            "Probe5",
            "Trigger",
            "UnTrigger",
            "Timer",
            "HitWall",
            "Falling",
            "Landed",
            "ZoneChange",
            "Touch",
            "UnTouch",
            "Bump",
            "BeginState",
            "EndState",
            "BaseChange",
            "Attach",
            "Detach",
            "ActorEntered",
            "ActorLeaving",
            "KillCredit",
            "AnimEnd",
            "EndedRotation",
            "InterpolateEnd",
            "EncroachingOn",
            "EncroachedBy",
            "FootZoneChange",
            "HeadZoneChange",
            "PainTimer",
            "SpeechTimer",
            "MayFall",
            "Probe34",
            "Die",
            "Tick",
            "PlayerTick",
            "Expired",
            "Probe39",
            "SeePlayer",
            "EnemyNotVisible",
            "HearNoise",
            "UpdateEyeHeight",
            "SeeMonster",
            "SeeFriend",
            "SpecialHandling",
            "BotDesireability",
            "Probe48",
            "Probe49",
            "Probe50",
            "Probe51",
            "Probe52",
            "Probe53",
            "Probe54",
            "Probe55",
            "Probe56",
            "Probe57",
            "Probe58",
            "Probe59",
            "Probe60",
            "Probe61",
            "Probe62",
            "All",
        };

        std::string lowerKey(std::string_view text)
        {
            std::string key(text);
            for (char& c : key) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return key;
        }

        void evaluateDiscard(Frame& stack, UProperty* property)
        {
            if (!property) {
                stack.step(stack.object, nullptr);
                return;
            }
            size_t needed = std::max<size_t>(property->elementSize(), 16) + 16;
            alignas(8) uint8_t inlineMem[128];
            std::vector<uint8_t> heapMem;
            uint8_t* memory = inlineMem;
            if (needed > sizeof(inlineMem)) {
                heapMem.resize(needed);
                memory = heapMem.data();
            }
            property->construct(memory);
            stack.step(stack.object, memory);
            property->destroy(memory);
        }

        void unimplementedNative(UObject*, Frame& stack, void* result)
        {
            UFunction* function = natives().current;
            if (!function) {
                while (*stack.code != vm::EX_EndFunctionParms) {
                    stack.step(stack.object, nullptr);
                }
                stack.code++;
                return;
            }
            std::string key = function->outer ? function->outer->name.str() + "." + function->name.str() : function->name.str();
            if (natives().warned.insert(key).second) {
                std::fprintf(stderr, "unimplemented native %s (%d)\n", key.c_str(), function->nativeIndex);
            }
            for (UProperty* param : function->params) {
                if (*stack.code == vm::EX_EndFunctionParms) {
                    break;
                }
                if (*stack.code == vm::EX_Skip) {
                    stack.code++;
                    stack.readWord();
                }
                evaluateDiscard(stack, param);
            }
            vm::finish(stack);
            if (result && function->returnParm) {
                function->returnParm->clear(static_cast<uint8_t*>(result));
            }
            if (function->functionFlags & FUNC_Iterator) {
                uint16_t endOffset = stack.readWord();
                stack.jump(static_cast<uint16_t>(endOffset + 1));
            }
        }

        inline bool tracing()
        {
#ifdef __vita__
            return false;
#else
            static bool enabled = std::getenv("DX_TRACE") != nullptr;
            return enabled;
#endif
        }

        inline void traceCall(const char* kind, UObject* context, UFunction* function)
        {
            if (__builtin_expect(!tracing() || !function, 1)) {
                return;
            }
            std::fprintf(stderr, "%*s%s %s.%s\n", natives().depth * 2, "", kind, context ? context->name.c_str() : "None", function->pathName().c_str());
        }

        inline void callNative(Frame& stack, UObject* context, UFunction* function, NativeFunction native, void* result)
        {
            traceCall("native", context, function);
            natives().current = function;
            native(context, stack, result);
        }

        std::string floatText(float value)
        {
            char buffer[64];
            std::snprintf(buffer, sizeof(buffer), "%f", static_cast<double>(value));
            return buffer;
        }

        bool parseVector(const std::string& text, Vector& out)
        {
            return std::sscanf(text.c_str(), "%f,%f,%f", &out.x, &out.y, &out.z) == 3;
        }
    }

    UObject* Frame::readObject()
    {
        return readObjectFast(code);
    }

        [[gnu::noinline]] void warnRunaway(Frame& frame)
        {
            vm::critical(frame, "Runaway loop detected (over 10000000 iterations)");
            natives().runaway = 0;
        }

        [[gnu::noinline]] void warnAccessedNone(Frame& frame)
        {
            vm::warn(frame, "accessed None");
        }

        [[gnu::noinline]] void warnFnNotFound(Frame& frame, Name name)
        {
            vm::warn(frame, "function not found: " + name.str());
        }

        [[gnu::noinline]] void warnArrayBounds(Frame& frame, int32_t index, int32_t dim)
        {
            vm::warn(frame, "array index out of bounds " + std::to_string(index) + "/" + std::to_string(dim));
        }

        [[gnu::noinline]] void warnMissingEndParms(Frame& frame, UFunction* function)
        {
            vm::warn(frame, "missing end of function parms calling " + function->pathName());
        }

    void Frame::stepCold(uint8_t token, UObject* context, void* result)
    {
        switch (token) {
        case 0x09: {
            uint16_t line = readWord();
            uint32_t value = 0;
            step(object, &value);
            if (!value) {
                natives().assertionFailures++;
                vm::critical(*this, "Assertion failed, line " + std::to_string(line));
            }
            return;
        }
        case 0x0E: {
            std::string value;
            step(object, &value);
            return;
        }
        case 0x11: {
            UObject* outerObject = context;
            Name objectName;
            int32_t objectFlags = 0;
            UObject* classObject = nullptr;
            step(object, &outerObject);
            step(object, &objectName);
            step(object, &objectFlags);
            step(object, &classObject);
            UClass* newClass = cast<UClass>(classObject);
            UObject* created = nullptr;
            if (newClass) {
                created = objects::newObject(newClass, outerObject ? outerObject : objects::packageObject(Name("Transient")), objectName, static_cast<uint32_t>(objectFlags) & 0x704005u);
            }
            vm::ret<UObject*>(result, created);
            return;
        }
        case 0x12: {
            UObject* classObject = nullptr;
            step(object, &classObject);
            UClass* contextClass = cast<UClass>(classObject);
            if (contextClass) {
                objects::ensureLoaded(contextClass);
                contextClass->linkClass();
                code += 3;
                step(contextClass->defaultObject, result);
            } else {
                vm::warn(*this, "accessed null class context");
                uint16_t skip = readWord();
                readByte();
                code += skip;
                nullContext = result;
                propAddr = nullptr;
            }
            return;
        }
        case 0x32:
        case 0x33: {
            UStruct* structType = static_cast<UStruct*>(readObjectFast(code));
            size_t needed = structType->size + 16;
            alignas(8) uint8_t inlineA[128];
            alignas(8) uint8_t inlineB[128];
            std::vector<uint8_t> heapA;
            std::vector<uint8_t> heapB;
            uint8_t* ptrA = inlineA;
            uint8_t* ptrB = inlineB;
            if (needed > sizeof(inlineA)) {
                heapA.resize(needed);
                heapB.resize(needed);
                ptrA = heapA.data();
                ptrB = heapB.data();
            }
            bool pod = structType->constructed.empty();
            if (pod) {
                std::memset(ptrA, 0, structType->size);
                std::memset(ptrB, 0, structType->size);
            } else {
                structType->initValue(ptrA);
                structType->initValue(ptrB);
            }
            step(object, ptrA);
            step(object, ptrB);
            bool equal = structType->equalsValue(ptrA, ptrB);
            if (!pod) {
                structType->destroyValue(ptrA);
                structType->destroyValue(ptrB);
            }
            vm::retBool(result, token == 0x32 ? equal : !equal);
            return;
        }
        case 0x36: {
            UProperty* member = static_cast<UProperty*>(readObjectFast(code));
            UStruct* structType = static_cast<UStruct*>(member->outer);
            size_t needed = structType->size + 16;
            alignas(8) uint8_t inlineMem[128];
            std::vector<uint8_t> heapMem;
            uint8_t* buf = inlineMem;
            if (__builtin_expect(needed > sizeof(inlineMem), 0)) {
                heapMem.resize(needed);
                buf = heapMem.data();
            }
            bool pod = structType->constructed.empty();
            if (pod) {
                std::memset(buf, 0, structType->size);
            } else {
                structType->initValue(buf);
            }
            propAddr = nullptr;
            step(context, buf);
            uint8_t* address = propAddr ? propAddr + member->offset : nullptr;
            if (result) {
                copyPropertyFast(member, result, buf + member->offset);
            }
            if (!pod) {
                structType->destroyValue(buf);
            }
            propAddr = address;
            prop = member;
            return;
        }
        case 0x05: {
            uint8_t size = readByte();
            if (size == 0) {
                std::string switchString;
                step(object, &switchString);
                while (true) {
                    code++;
                    uint16_t next = readWord();
                    if (next == 0xffff) {
                        break;
                    }
                    std::string value;
                    step(object, &value);
                    if (iequals(value, switchString)) {
                        break;
                    }
                    jump(next);
                }
            } else {
                size_t compare = std::min<size_t>(std::max<size_t>(size, 8), 256);
                alignas(8) uint8_t switchBuffer[256];
                std::memset(switchBuffer, 0, compare);
                step(object, switchBuffer);
                alignas(8) uint8_t valueBuffer[256];
                while (true) {
                    code++;
                    uint16_t next = readWord();
                    if (next == 0xffff) {
                        break;
                    }
                    std::memset(valueBuffer, 0, compare);
                    step(object, valueBuffer);
                    if (std::memcmp(switchBuffer, valueBuffer, compare) == 0) {
                        break;
                    }
                    jump(next);
                }
            }
            return;
        }
        case 0x34: {
            std::string text;
            while (true) {
                uint16_t c = readWord();
                if (c == 0) {
                    break;
                }
                text.push_back(c < 256 ? static_cast<char>(c) : '?');
            }
            if (result) {
                *static_cast<std::string*>(result) = text;
            }
            return;
        }
        case 0x49: {
            std::string value;
            step(object, &value);
            vm::ret<uint8_t>(result, static_cast<uint8_t>(std::atoi(value.c_str())));
            return;
        }
        case 0x4A: {
            std::string value;
            step(object, &value);
            vm::ret<int32_t>(result, std::atoi(value.c_str()));
            return;
        }
        case 0x4B: {
            std::string value;
            step(object, &value);
            vm::retBool(result, iequals(value, "true") || std::atoi(value.c_str()) != 0);
            return;
        }
        case 0x4C: {
            std::string value;
            step(object, &value);
            vm::ret<float>(result, static_cast<float>(std::atof(value.c_str())));
            return;
        }
        case 0x4D: {
            std::string value;
            step(object, &value);
            Vector parsed;
            parseVector(value, parsed);
            vm::ret<Vector>(result, parsed);
            return;
        }
        case 0x4E: {
            std::string value;
            step(object, &value);
            Rotator parsed;
            std::sscanf(value.c_str(), "%d,%d,%d", &parsed.pitch, &parsed.yaw, &parsed.roll);
            vm::ret<Rotator>(result, parsed);
            return;
        }
        case 0x52: {
            uint8_t value = 0;
            step(object, &value);
            vm::ret<std::string>(result, std::to_string(value));
            return;
        }
        case 0x53: {
            int32_t value = 0;
            step(object, &value);
            vm::ret<std::string>(result, std::to_string(value));
            return;
        }
        case 0x54: {
            uint32_t value = 0;
            step(object, &value);
            vm::ret<std::string>(result, value ? "True" : "False");
            return;
        }
        case 0x55: {
            float value = 0;
            step(object, &value);
            vm::ret<std::string>(result, floatText(value));
            return;
        }
        case 0x56: {
            UObject* value = nullptr;
            step(object, &value);
            vm::ret<std::string>(result, value ? value->pathName() : "None");
            return;
        }
        case 0x57: {
            Name value;
            step(object, &value);
            vm::ret<std::string>(result, value.str());
            return;
        }
        case 0x58: {
            Vector value;
            step(object, &value);
            char buffer[128];
            std::snprintf(buffer, sizeof(buffer), "%f,%f,%f", static_cast<double>(value.x), static_cast<double>(value.y), static_cast<double>(value.z));
            vm::ret<std::string>(result, buffer);
            return;
        }
        case 0x59: {
            Rotator value;
            step(object, &value);
            char buffer[128];
            std::snprintf(buffer, sizeof(buffer), "%d,%d,%d", value.pitch, value.yaw, value.roll);
            vm::ret<std::string>(result, buffer);
            return;
        }
        case 0x5A: {
            std::string value;
            step(object, &value);
            vm::ret<Name>(result, Name(value));
            return;
        }
        default:
            (void)context;
            throw std::runtime_error("unknown bytecode token " + std::to_string(token) + " in " + (node ? node->pathName() : std::string("?")));
        }
    }

    void Frame::step(UObject* context, void* result)
    {
        uint8_t token = *code++;
        switch (token) {
        case 0x00:
        case 0x29: {
            UProperty* property = static_cast<UProperty*>(readObjectFast(code));
            uint8_t* address = locals + property->offset;
            propAddr = address;
            prop = property;
            if (result) {
                copyPropertyFast(property, result, address);
            }
            return;
        }
        case 0x01: {
            UProperty* property = static_cast<UProperty*>(readObjectFast(code));
            if (__builtin_expect(!context->data, 0)) {
                objects::ensureLoaded(context);
            }
            uint8_t* address = context->data + property->offset;
            propAddr = address;
            prop = property;
            if (result) {
                copyPropertyFast(property, result, address);
            }
            return;
        }
        case 0x02: {
            UProperty* property = static_cast<UProperty*>(readObjectFast(code));
            uint8_t* address = context->cls->defaultObject->data + property->offset;
            propAddr = address;
            prop = property;
            if (result) {
                copyPropertyFast(property, result, address);
            }
            return;
        }
        case 0x04: {
            UFunction* function = (node && node->isFunctionNode) ? static_cast<UFunction*>(node) : nullptr;
            if (function && function->returnParm && *code != vm::EX_Nothing) {
                step(object, locals + function->returnParm->offset);
            } else {
                step(object, nullptr);
            }
            code = nullptr;
            return;
        }
        case 0x05:
        case 0x09:
        case 0x0E:
        case 0x11:
        case 0x12:
        case 0x32:
        case 0x33:
        case 0x34:
            stepCold(token, context, result);
            return;
        case 0x06:
            if (__builtin_expect(++natives().runaway > 10000000, 0)) {
                warnRunaway(*this);
            }
            jump(readWord());
            return;
        case 0x07: {
            if (__builtin_expect(++natives().runaway > 10000000, 0)) {
                warnRunaway(*this);
            }
            uint16_t offset = readWord();
            uint32_t value = 0;
            step(object, &value);
            if (!value) {
                jump(offset);
            }
            return;
        }
        case 0x08:
            code = nullptr;
            return;
        case 0x0A: {
            uint16_t next = readWord();
            if (next != 0xffff) {
                step(object, nullptr);
            }
            return;
        }
        case 0x0B:
        case 0x15:
            return;
        case 0x0D: {
            Name label;
            step(object, &label);
            vm::gotoLabel(object, label);
            return;
        }
        case 0x0F:
        case 0x14: {
            uint8_t lhsTok = *code;
            uint8_t* target = nullptr;
            UProperty* targetProp = nullptr;
            if (lhsTok == 0x00 || lhsTok == 0x29) {
                code++;
                targetProp = static_cast<UProperty*>(readObjectFast(code));
                target = locals + targetProp->offset;
                propAddr = target;
                prop = targetProp;
            } else if (lhsTok == 0x01) {
                code++;
                targetProp = static_cast<UProperty*>(readObjectFast(code));
                if (__builtin_expect(!object->data, 0)) {
                    objects::ensureLoaded(object);
                }
                target = object->data + targetProp->offset;
                propAddr = target;
                prop = targetProp;
            } else {
                propAddr = nullptr;
                prop = nullptr;
                step(object, nullptr);
                target = propAddr;
                targetProp = prop;
            }
            if (!target || !targetProp) {
                step(object, nullptr);
                return;
            }
            nullContext = nullptr;
            step(object, target);
            if (__builtin_expect(nullContext == target, 0)) {
                targetProp->clear(target);
            }
            nullContext = nullptr;
            return;
        }
        case 0x13: {
            UClass* target = static_cast<UClass*>(readObjectFast(code));
            UObject* value = nullptr;
            step(object, &value);
            UClass* valueClass = cast<UClass>(value);
            vm::ret<UObject*>(result, (valueClass && target && valueClass->isChildOf(target)) ? valueClass : nullptr);
            return;
        }
        case 0x16:
            code--;
            return;
        case 0x17:
            vm::ret<UObject*>(result, context);
            return;
        case 0x18:
            readWord();
            step(object, result);
            return;
        case 0x19: {
            UObject* newContext = nullptr;
            step(context, &newContext);
            if (__builtin_expect(newContext != nullptr, 1)) {
                code += 3;
                step(newContext, result);
            } else {
                warnAccessedNone(*this);
                uint16_t skip = readWord();
                readByte();
                code += skip;
                nullContext = result;
                propAddr = nullptr;
            }
            return;
        }
        case 0x1A: {
            int32_t index = 0;
            step(object, &index);
            propAddr = nullptr;
            prop = nullptr;
            step(context, nullptr);
            UProperty* property = prop;
            uint8_t* base = propAddr;
            if (!property || !base) {
                return;
            }
            if (__builtin_expect(index < 0 || index >= property->arrayDim, 0)) {
                warnArrayBounds(*this, index, property->arrayDim);
                index = std::clamp(index, 0, property->arrayDim - 1);
            }
            uint8_t* address = base + static_cast<size_t>(index) * property->elementSize();
            propAddr = address;
            prop = property;
            if (result) {
                copyPropertyFast(property, result, address);
            }
            return;
        }
        case 0x1B: {
            Name functionName = readName();
            UFunction* function = vm::findFunction(context, functionName);
            if (__builtin_expect(!function, 0)) {
                warnFnNotFound(*this, functionName);
            }
            vm::callFunction(*this, context, function, result);
            return;
        }
        case 0x1C: {
            UFunction* function = static_cast<UFunction*>(readObjectFast(code));
            vm::callFunction(*this, context, function, result);
            return;
        }
        case 0x38: {
            Name functionName = readName();
            UFunction* function = vm::findFunction(context, functionName, true);
            vm::callFunction(*this, context, function, result);
            return;
        }
        case 0x1D:
            vm::ret<int32_t>(result, readInt());
            return;
        case 0x1E:
            vm::ret<float>(result, readFloat());
            return;
        case 0x1F: {
            const char* text = reinterpret_cast<const char*>(code);
            size_t length = std::strlen(text);
            code += length + 1;
            if (result) {
                static_cast<std::string*>(result)->assign(text, length);
            }
            return;
        }
        case 0x20:
            vm::ret<UObject*>(result, readObjectFast(code));
            return;
        case 0x21:
            vm::ret<Name>(result, readName());
            return;
        case 0x22: {
            Rotator value;
            value.pitch = readInt();
            value.yaw = readInt();
            value.roll = readInt();
            vm::ret<Rotator>(result, value);
            return;
        }
        case 0x23: {
            Vector value;
            value.x = readFloat();
            value.y = readFloat();
            value.z = readFloat();
            vm::ret<Vector>(result, value);
            return;
        }
        case 0x24:
            vm::ret<uint8_t>(result, readByte());
            return;
        case 0x25:
            vm::ret<int32_t>(result, 0);
            return;
        case 0x26:
            vm::ret<int32_t>(result, 1);
            return;
        case 0x27:
            vm::ret<uint32_t>(result, 1);
            return;
        case 0x28:
            vm::ret<uint32_t>(result, 0);
            return;
        case 0x2A:
            vm::ret<UObject*>(result, nullptr);
            return;
        case 0x2B:
            readByte();
            step(object, result);
            return;
        case 0x2C:
            vm::ret<int32_t>(result, static_cast<int32_t>(readByte()));
            return;
        case 0x2D:
            step(context, result);
            return;
        case 0x2E: {
            UClass* target = static_cast<UClass*>(readObjectFast(code));
            UObject* value = nullptr;
            step(object, &value);
            vm::ret<UObject*>(result, (value && target && value->isA(target)) ? value : nullptr);
            return;
        }
        case 0x2F:
            step(object, result);
            return;
        case 0x30:
        case 0x31:
            return;
        case 0x36: {
            const uint8_t* savedCode = code;
            UProperty* member = static_cast<UProperty*>(readObjectFast(code));
            UStruct* structType = static_cast<UStruct*>(member->outer);
            if (__builtin_expect(structType->size <= 16 && structType->constructed.empty(), 1)) {
                alignas(4) uint32_t sbuf[4] = {};
                propAddr = nullptr;
                step(context, sbuf);
                uint8_t* address = propAddr ? propAddr + member->offset : nullptr;
                if (result) {
                    copyPropertyFast(member, result, reinterpret_cast<uint8_t*>(sbuf) + member->offset);
                }
                propAddr = address;
                prop = member;
                return;
            }
            code = savedCode;
            stepCold(token, context, result);
            return;
        }
        case 0x39: {
            Rotator value;
            step(object, &value);
            vm::ret<Vector>(result, rotationVector(value));
            return;
        }
        case 0x3A: {
            uint8_t value = 0;
            step(object, &value);
            vm::ret<int32_t>(result, value);
            return;
        }
        case 0x3B: {
            uint8_t value = 0;
            step(object, &value);
            vm::retBool(result, value != 0);
            return;
        }
        case 0x3C: {
            uint8_t value = 0;
            step(object, &value);
            vm::ret<float>(result, static_cast<float>(value));
            return;
        }
        case 0x3D: {
            int32_t value = 0;
            step(object, &value);
            vm::ret<uint8_t>(result, static_cast<uint8_t>(value));
            return;
        }
        case 0x3E: {
            int32_t value = 0;
            step(object, &value);
            vm::retBool(result, value != 0);
            return;
        }
        case 0x3F: {
            int32_t value = 0;
            step(object, &value);
            vm::ret<float>(result, static_cast<float>(value));
            return;
        }
        case 0x40: {
            uint32_t value = 0;
            step(object, &value);
            vm::ret<uint8_t>(result, value ? 1 : 0);
            return;
        }
        case 0x41: {
            uint32_t value = 0;
            step(object, &value);
            vm::ret<int32_t>(result, value ? 1 : 0);
            return;
        }
        case 0x42: {
            uint32_t value = 0;
            step(object, &value);
            vm::ret<float>(result, value ? 1.0f : 0.0f);
            return;
        }
        case 0x43: {
            float value = 0;
            step(object, &value);
            vm::ret<uint8_t>(result, static_cast<uint8_t>(static_cast<int32_t>(value)));
            return;
        }
        case 0x44: {
            float value = 0;
            step(object, &value);
            vm::ret<int32_t>(result, static_cast<int32_t>(value));
            return;
        }
        case 0x45: {
            float value = 0;
            step(object, &value);
            vm::retBool(result, value != 0);
            return;
        }
        case 0x46: {
            UObject* value = nullptr;
            step(object, &value);
            vm::ret<int32_t>(result, value ? 1 : 0);
            return;
        }
        case 0x47: {
            UObject* value = nullptr;
            step(object, &value);
            vm::retBool(result, value != nullptr);
            return;
        }
        case 0x48: {
            Name value;
            step(object, &value);
            vm::retBool(result, !value.none());
            return;
        }
        case 0x49:
        case 0x4A:
        case 0x4B:
        case 0x4C:
        case 0x4D:
        case 0x4E:
            stepCold(token, context, result);
            return;
        case 0x4F: {
            Vector value;
            step(object, &value);
            vm::retBool(result, !value.zero());
            return;
        }
        case 0x50: {
            Vector value;
            step(object, &value);
            vm::ret<Rotator>(result, vectorRotation(value));
            return;
        }
        case 0x51: {
            Rotator value;
            step(object, &value);
            vm::retBool(result, value.pitch != 0 || value.yaw != 0 || value.roll != 0);
            return;
        }
        case 0x52:
        case 0x53:
        case 0x54:
        case 0x55:
        case 0x56:
        case 0x57:
        case 0x58:
        case 0x59:
        case 0x5A:
            stepCold(token, context, result);
            return;
        // Fast inlined hot native operators (no indirect call / lambda overhead)
        case 114: { // Object ==
            UObject* a = nullptr; step(object, &a);
            UObject* b = nullptr; step(object, &b);
            code++; // EX_EndFunctionParms
            vm::retBool(result, a == b);
            return;
        }
        case 119: { // Object !=
            UObject* a = nullptr; step(object, &a);
            UObject* b = nullptr; step(object, &b);
            code++;
            vm::retBool(result, a != b);
            return;
        }
        case 129: { // !bool
            uint32_t a = 0; step(object, &a);
            code++;
            vm::retBool(result, a == 0);
            return;
        }
        case 130: { // bool &&
            uint32_t a = 0; step(object, &a);
            uint16_t skip = vm::getSkip(*this);
            if (!a && skip != 0) {
                code += skip;
                vm::retBool(result, false);
                return;
            }
            uint32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, a != 0 && b != 0);
            return;
        }
        case 131: { // bool ^^
            uint32_t a = 0; step(object, &a);
            uint32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, (a != 0) != (b != 0));
            return;
        }
        case 132: { // bool ||
            uint32_t a = 0; step(object, &a);
            uint16_t skip = vm::getSkip(*this);
            if (a && skip != 0) {
                code += skip;
                vm::retBool(result, true);
                return;
            }
            uint32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, a != 0 || b != 0);
            return;
        }
        case 146: { // int +
            int32_t a = 0; step(object, &a);
            int32_t b = 0; step(object, &b);
            code++;
            vm::ret<int32_t>(result, static_cast<int32_t>(static_cast<uint32_t>(a) + static_cast<uint32_t>(b)));
            return;
        }
        case 147: { // int -
            int32_t a = 0; step(object, &a);
            int32_t b = 0; step(object, &b);
            code++;
            vm::ret<int32_t>(result, static_cast<int32_t>(static_cast<uint32_t>(a) - static_cast<uint32_t>(b)));
            return;
        }
        case 150: { // int <
            int32_t a = 0; step(object, &a);
            int32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, a < b);
            return;
        }
        case 151: { // int >
            int32_t a = 0; step(object, &a);
            int32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, a > b);
            return;
        }
        case 152: { // int <=
            int32_t a = 0; step(object, &a);
            int32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, a <= b);
            return;
        }
        case 153: { // int >=
            int32_t a = 0; step(object, &a);
            int32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, a >= b);
            return;
        }
        case 154: { // int ==
            int32_t a = 0; step(object, &a);
            int32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, a == b);
            return;
        }
        case 155: { // int !=
            int32_t a = 0; step(object, &a);
            int32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, a != b);
            return;
        }
        case 161: { // int +=
            int32_t* a = vm::getRef<int32_t>(*this);
            int32_t b = 0; step(object, &b);
            code++;
            *a += b;
            vm::ret<int32_t>(result, *a);
            return;
        }
        case 162: { // int -=
            int32_t* a = vm::getRef<int32_t>(*this);
            int32_t b = 0; step(object, &b);
            code++;
            *a -= b;
            vm::ret<int32_t>(result, *a);
            return;
        }
        case 163: { // ++int
            int32_t* a = vm::getRef<int32_t>(*this);
            code++;
            ++*a;
            vm::ret<int32_t>(result, *a);
            return;
        }
        case 164: { // --int
            int32_t* a = vm::getRef<int32_t>(*this);
            code++;
            --*a;
            vm::ret<int32_t>(result, *a);
            return;
        }
        case 165: { // int++
            int32_t* a = vm::getRef<int32_t>(*this);
            code++;
            vm::ret<int32_t>(result, (*a)++);
            return;
        }
        case 166: { // int--
            int32_t* a = vm::getRef<int32_t>(*this);
            code++;
            vm::ret<int32_t>(result, (*a)--);
            return;
        }
        case 169: { // -float
            float a = 0; step(object, &a);
            code++;
            vm::ret<float>(result, -a);
            return;
        }
        case 171: { // float *
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::ret<float>(result, a * b);
            return;
        }
        case 172: { // float /
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::ret<float>(result, a / b);
            return;
        }
        case 174: { // float +
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::ret<float>(result, a + b);
            return;
        }
        case 175: { // float -
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::ret<float>(result, a - b);
            return;
        }
        case 176: { // float <
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::retBool(result, a < b);
            return;
        }
        case 177: { // float >
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::retBool(result, a > b);
            return;
        }
        case 178: { // float <=
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::retBool(result, a <= b);
            return;
        }
        case 179: { // float >=
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::retBool(result, a >= b);
            return;
        }
        case 180: { // float ==
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::retBool(result, a == b);
            return;
        }
        case 181: { // float !=
            float a = 0; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::retBool(result, a != b);
            return;
        }
        case 184: { // float +=
            float* a = vm::getRef<float>(*this);
            float b = 0; step(object, &b);
            code++;
            *a += b;
            vm::ret<float>(result, *a);
            return;
        }
        case 185: { // float -=
            float* a = vm::getRef<float>(*this);
            float b = 0; step(object, &b);
            code++;
            *a -= b;
            vm::ret<float>(result, *a);
            return;
        }
        case 212: { // vector * float
            Vector a; step(object, &a);
            float b = 0; step(object, &b);
            code++;
            vm::ret<Vector>(result, a * b);
            return;
        }
        case 213: { // float * vector
            float a = 0; step(object, &a);
            Vector b; step(object, &b);
            code++;
            vm::ret<Vector>(result, b * a);
            return;
        }
        case 215: { // vector + vector
            Vector a; step(object, &a);
            Vector b; step(object, &b);
            code++;
            vm::ret<Vector>(result, a + b);
            return;
        }
        case 216: { // vector - vector
            Vector a; step(object, &a);
            Vector b; step(object, &b);
            code++;
            vm::ret<Vector>(result, a - b);
            return;
        }
        case 219: { // vector dot vector
            Vector a; step(object, &a);
            Vector b; step(object, &b);
            code++;
            vm::ret<float>(result, a.dot(b));
            return;
        }
        case 225: { // VSize(vector)
            Vector a; step(object, &a);
            code++;
            vm::ret<float>(result, a.size());
            return;
        }
        case 226: { // Normal(vector)
            Vector a; step(object, &a);
            code++;
            vm::ret<Vector>(result, a.normal());
            return;
        }
        case 242: { // bool ==
            uint32_t a = 0; step(object, &a);
            uint32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, (a != 0) == (b != 0));
            return;
        }
        case 243: { // bool !=
            uint32_t a = 0; step(object, &a);
            uint32_t b = 0; step(object, &b);
            code++;
            vm::retBool(result, (a != 0) != (b != 0));
            return;
        }
        case 254: { // Name ==
            Name a; step(object, &a);
            Name b; step(object, &b);
            code++;
            vm::retBool(result, a == b);
            return;
        }
        case 255: { // Name !=
            Name a; step(object, &a);
            Name b; step(object, &b);
            code++;
            vm::retBool(result, a != b);
            return;
        }
        default:
            break;
        }

        int32_t nativeIndex = -1;
        if (token >= 0x70) {
            nativeIndex = token;
        } else if (token >= 0x60) {
            nativeIndex = ((token - 0x60) << 8) | readByte();
        }
        if (__builtin_expect(nativeIndex < 0, 0)) {
            stepCold(token, context, result);
            return;
        }
        NativeRegistry& registry = natives();
        NativeFunction native = registry.byIndex[static_cast<size_t>(nativeIndex)];
        UFunction* function = registry.indexFunctions[static_cast<size_t>(nativeIndex)];
        if (!native) {
            native = unimplementedNative;
        }
        callNative(*this, context, function, native, result);
    }

    namespace vm {
        void registerNative(int32_t index, NativeFunction function)
        {
            natives().byIndex[static_cast<size_t>(index)] = function;
        }

        void registerNative(std::string_view className, std::string_view functionName, NativeFunction function)
        {
            natives().byName[lowerKey(className) + "." + lowerKey(functionName)] = function;
        }

        NativeFunction bindNative(UFunction* function)
        {
            NativeRegistry& registry = natives();
            if (function->nativeIndex > 0 && function->nativeIndex < 4096) {
                registry.indexFunctions[function->nativeIndex] = function;
                NativeFunction native = registry.byIndex[function->nativeIndex];
                if (native) {
                    return native;
                }
            }
            UObject* owner = function->outer;
            while (owner && !cast<UClass>(owner)) {
                owner = owner->outer;
            }
            if (owner) {
                auto it = registry.byName.find(lowerKey(owner->name.str()) + "." + lowerKey(function->name.str()));
                if (it != registry.byName.end()) {
                    if (function->nativeIndex > 0 && function->nativeIndex < 4096) {
                        registry.byIndex[function->nativeIndex] = it->second;
                    }
                    return it->second;
                }
            }
            return unimplementedNative;
        }

        struct AotEntry {
            size_t scriptSize = 0;
            size_t propCount = 0;
            AotFunction fn = nullptr;
        };

        std::unordered_map<std::string, AotEntry>& aotRegistry()
        {
            static std::unordered_map<std::string, AotEntry> table;
            return table;
        }

        void registerAot(std::string_view fullPath, size_t expectedScriptSize, size_t expectedPropCount, AotFunction function)
        {
            aotRegistry()[lowerKey(fullPath)] = { expectedScriptSize, expectedPropCount, function };
        }

        AotFunction bindAot(UFunction* function)
        {
            if (!function || function->script.empty()) {
                return nullptr;
            }
            const auto& table = aotRegistry();
            if (table.empty()) {
                return nullptr;
            }
            auto it = table.find(lowerKey(function->pathName()));
            if (it == table.end()) {
                return nullptr;
            }
            if ((it->second.scriptSize != 0 && function->script.size() != it->second.scriptSize)
                || (it->second.propCount != 0 && function->properties.size() != it->second.propCount)) {
#ifdef __vita__
                char buf[160];
                int n = std::snprintf(buf, sizeof(buf), "[AOT] skip %s (script=%zu/%zu props=%zu/%zu)\n",
                    function->pathName().c_str(), function->script.size(), it->second.scriptSize,
                    function->properties.size(), it->second.propCount);
                if (n > 0) {
                    dxVitaLogAppend(buf, static_cast<size_t>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1))));
                }
#endif
                return nullptr;
            }
#ifdef __vita__
            {
                char buf[128];
                int n = std::snprintf(buf, sizeof(buf), "[AOT] bound %s\n", function->pathName().c_str());
                if (n > 0) {
                    dxVitaLogAppend(buf, static_cast<size_t>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1))));
                }
            }
#endif
            return it->second.fn;
        }

        uint32_t assertionFailures()
        {
            return natives().assertionFailures;
        }

        CriticalHandler& criticalHandler()
        {
            static CriticalHandler handler = [](const std::string& message) {
                std::fprintf(stderr, "Critical Error: %s\n", message.c_str());
                std::fflush(stderr);
                std::_Exit(1);
            };
            return handler;
        }

        CriticalHandler setCriticalHandler(CriticalHandler handler)
        {
            CriticalHandler previous = criticalHandler();
            criticalHandler() = std::move(handler);
            return previous;
        }

        void critical(const Frame& frame, const std::string& message)
        {
            std::string text = frame.object ? frame.object->fullName() : std::string("None");
            if (frame.node) {
                bool state = cast<UState>(frame.node) && !cast<UFunction>(frame.node);
                char offset[16];
                long position = frame.code ? static_cast<long>(frame.code - frame.node->script.data()) : 0;
                std::snprintf(offset, sizeof(offset), "%04lX", static_cast<unsigned long>(position));
                text += std::string(" (") + (state ? "State " : "Function ") + frame.node->pathName() + ":" + offset + ")";
            }
            criticalHandler()(text + " " + message);
        }

        void fatal(const std::string& message)
        {
            criticalHandler()(message);
        }

        void resetRunaway()
        {
            natives().runaway = 0;
            natives().depth = 0;
        }

        void warn(const Frame& frame, const std::string& message)
        {
            static int count = 0;
            if (count++ > 2000) {
                return;
            }
            std::string where = frame.node ? frame.node->pathName() : std::string("?");
            std::string who = frame.object ? frame.object->name.str() : std::string("?");
            std::fprintf(stderr, "script warning: %s (%s in %s)\n", message.c_str(), who.c_str(), where.c_str());
        }

        void execute(Frame& frame)
        {
            const uint8_t* end = frame.node->script.data() + frame.node->script.size();
            NativeRegistry& reg = natives();
            Frame* saved = reg.frame;
            reg.frame = &frame;
            UObject* const obj = frame.object;
            while (frame.code && frame.code < end) {
                uint8_t tok = *frame.code;
                switch (tok) {
                case 0x0F:
                case 0x14: {
                    frame.code++;
                    uint8_t lhsTok = *frame.code;
                    uint8_t* target = nullptr;
                    UProperty* targetProp = nullptr;
                    if (lhsTok == 0x00 || lhsTok == 0x29) {
                        frame.code++;
                        targetProp = static_cast<UProperty*>(readObjectFast(frame.code));
                        target = frame.locals + targetProp->offset;
                        frame.propAddr = target;
                        frame.prop = targetProp;
                    } else if (lhsTok == 0x01) {
                        frame.code++;
                        targetProp = static_cast<UProperty*>(readObjectFast(frame.code));
                        if (__builtin_expect(!obj->data, 0)) {
                            objects::ensureLoaded(obj);
                        }
                        target = obj->data + targetProp->offset;
                        frame.propAddr = target;
                        frame.prop = targetProp;
                    } else {
                        frame.propAddr = nullptr;
                        frame.prop = nullptr;
                        frame.step(obj, nullptr);
                        target = frame.propAddr;
                        targetProp = frame.prop;
                    }
                    if (!target || !targetProp) {
                        frame.step(obj, nullptr);
                        break;
                    }
                    frame.nullContext = nullptr;
                    frame.step(obj, target);
                    if (__builtin_expect(frame.nullContext == target, 0)) {
                        targetProp->clear(target);
                    }
                    frame.nullContext = nullptr;
                    break;
                }
                case 0x07: {
                    frame.code++;
                    if (__builtin_expect(++reg.runaway > 10000000, 0)) {
                        warnRunaway(frame);
                    }
                    uint16_t offset = frame.readWord();
                    uint32_t value = 0;
                    frame.step(obj, &value);
                    if (!value) {
                        frame.jump(offset);
                    }
                    break;
                }
                case 0x06: {
                    frame.code++;
                    if (__builtin_expect(++reg.runaway > 10000000, 0)) {
                        warnRunaway(frame);
                    }
                    frame.jump(frame.readWord());
                    break;
                }
                case 0x04: {
                    frame.code++;
                    UFunction* function = (frame.node && frame.node->isFunctionNode) ? static_cast<UFunction*>(frame.node) : nullptr;
                    if (function && function->returnParm && *frame.code != vm::EX_Nothing) {
                        frame.step(obj, frame.locals + function->returnParm->offset);
                    } else {
                        frame.step(obj, nullptr);
                    }
                    frame.code = nullptr;
                    break;
                }
                case 0x08:
                    frame.code = nullptr;
                    break;
                case 0x0B:
                case 0x15:
                    frame.code++;
                    break;
                case 0x1B: {
                    frame.code++;
                    Name functionName = frame.readName();
                    UFunction* function = findFunction(obj, functionName);
                    if (__builtin_expect(!function, 0)) {
                        warnFnNotFound(frame, functionName);
                    }
                    callFunction(frame, obj, function, nullptr);
                    break;
                }
                case 0x1C: {
                    frame.code++;
                    UFunction* function = static_cast<UFunction*>(readObjectFast(frame.code));
                    callFunction(frame, obj, function, nullptr);
                    break;
                }
                default:
                    frame.step(obj, nullptr);
                    break;
                }
            }
            reg.frame = saved;
        }

        RemoteHook remoteHook = nullptr;

#ifdef __vita__
        namespace {
            struct VitaVmProfEntry {
                UFunction* fn = nullptr;
                uint64_t selfUs = 0;
                uint32_t calls = 0;
            };
            bool gVitaVmProfOn = false;
            VitaVmProfEntry gVitaVmProf[64];
            int gVitaVmProfCount = 0;
            uint64_t gVitaVmChildUs[260] = {};

            inline void recordVitaVmProf(UFunction* fn, uint64_t selfUs)
            {
                for (int i = 0; i < gVitaVmProfCount; i++) {
                    if (gVitaVmProf[i].fn == fn) {
                        gVitaVmProf[i].selfUs += selfUs;
                        gVitaVmProf[i].calls++;
                        return;
                    }
                }
                if (gVitaVmProfCount < 64) {
                    gVitaVmProf[gVitaVmProfCount++] = { fn, selfUs, 1 };
                }
            }
        }
#endif

        void callFunction(Frame& stack, UObject* context, UFunction* function, void* result)
        {
            if (!function) {
                while (*stack.code != EX_EndFunctionParms) {
                    stack.step(stack.object, nullptr);
                }
                stack.code++;
                return;
            }
            bool remoteNative = remoteHook && context && (function->functionFlags & (FUNC_Native | FUNC_Net)) == (FUNC_Native | FUNC_Net);
            if ((function->functionFlags & FUNC_Native) && !remoteNative) {
                if (!function->native) {
                    function->native = bindNative(function);
                }
                callNative(stack, context, function, function->native, result);
                return;
            }
            if (__builtin_expect(!function->loaded, 0)) {
                objects::ensureLoaded(function);
            }
            if (__builtin_expect(!function->linked, 0)) {
                function->link();
            }

            NativeRegistry& registry = natives();
            if (__builtin_expect(registry.depth > 250, 0)) {
                critical(stack, "Infinite script recursion (250 calls) detected");
                while (*stack.code != EX_EndFunctionParms) {
                    stack.step(stack.object, nullptr);
                }
                stack.code++;
                return;
            }

            size_t localSize = function->size + 16;
            alignas(8) uint8_t inlineLocals[256];
            uint8_t* heapLocals = nullptr;
            uint8_t* localsPtr = inlineLocals;
            if (__builtin_expect(localSize > sizeof(inlineLocals), 0)) {
                heapLocals = new uint8_t[localSize];
                localsPtr = heapLocals;
            }
            bool podLocals = function->constructed.empty();
            if (podLocals) {
                if (function->size > 0) {
                    std::memset(localsPtr, 0, function->size);
                }
            } else {
                function->initValue(localsPtr);
            }

            struct OutParm {
                uint8_t* address;
                UProperty* property;
            };

            OutParm outs[32];
            size_t outCount = 0;
            if (!function->params.empty()) {
                for (UProperty* param : function->params) {
                    if (*stack.code == EX_EndFunctionParms) {
                        break;
                    }
                    uint8_t* slot = localsPtr + param->offset;
                    stack.nullContext = nullptr;
                    if (param->propertyFlags & CPF_OutParm) {
                        stack.propAddr = nullptr;
                        stack.step(stack.object, slot);
                        if (stack.propAddr && outCount < 32) {
                            outs[outCount++] = { stack.propAddr, param };
                        }
                    } else {
                        stack.propAddr = nullptr;
                        stack.step(stack.object, slot);
                    }
                    if (__builtin_expect(param->arrayDim > 1 && stack.propAddr != nullptr, 0)) {
                        param->copyAll(slot, stack.propAddr);
                    }
                    if (__builtin_expect(stack.nullContext == slot, 0)) {
                        param->clear(slot);
                    }
                    stack.nullContext = nullptr;
                }
            }
            if (__builtin_expect(*stack.code == EX_EndFunctionParms, 1)) {
                stack.code++;
            } else {
                warnMissingEndParms(stack, function);
            }

#ifndef __vita__
            traceCall("call", context, function);
#endif
            uint32_t singular = function->functionFlags & FUNC_Singular;
            bool probing = true;
            if (context && context->stateFrame) {
                int8_t pIdx = function->probeIdx;
                if (__builtin_expect(pIdx == -2, 0)) {
                    pIdx = static_cast<int8_t>(probeIndex(function->name));
                    function->probeIdx = pIdx;
                }
                if (pIdx >= 0) {
                    const StateFrame& sf = *context->stateFrame;
                    uint64_t bit = 1ull << pIdx;
                    probing = !(sf.disabledProbes & bit) && (!sf.state || (sf.state->ignoreMask & bit));
                }
            }
            if (context && probing && !(singular && context->singular)) {
                Frame frame;
                frame.object = context;
                frame.node = function;
                frame.code = function->script.data();
                frame.locals = localsPtr;
                frame.previous = &stack;
                if (singular) {
                    context->singular = true;
                }
                registry.depth++;
#ifdef __vita__
                bool prof = gVitaVmProfOn && registry.depth < 258;
                uint64_t tp0 = prof ? static_cast<uint64_t>(sceKernelGetProcessTimeWide()) : 0;
                if (prof) {
                    gVitaVmChildUs[registry.depth] = 0;
                }
#endif
                if (__builtin_expect(!function->aotChecked, 0)) {
                    function->aot = bindAot(function);
                    function->aotChecked = true;
                }
                if (function->aot) {
                    function->aot(context, localsPtr, frame);
                } else if (function->scriptOverride) {
                    frame.code = function->stub.data();
                    callNative(frame, context, function, function->scriptOverride, function->returnParm ? localsPtr + function->returnParm->offset : nullptr);
                } else {
                    execute(frame);
                }
#ifdef __vita__
                if (prof) {
                    uint64_t totalUs = static_cast<uint64_t>(sceKernelGetProcessTimeWide()) - tp0;
                    uint64_t childUs = gVitaVmChildUs[registry.depth];
                    uint64_t selfUs = totalUs > childUs ? (totalUs - childUs) : 0;
                    recordVitaVmProf(function, selfUs);
                    gVitaVmChildUs[registry.depth - 1] += totalUs;
                }
#endif
                registry.depth--;
                if (singular) {
                    context->singular = false;
                }
            }

            for (size_t i = outCount; i > 0; i--) {
                const UProperty* outProp = outs[i - 1].property;
                if (__builtin_expect(outProp->arrayDim > 1, 0)) {
                    outProp->copyAll(outs[i - 1].address, localsPtr + outProp->offset);
                } else {
                    copyPropertyFast(outProp, outs[i - 1].address, localsPtr + outProp->offset);
                }
            }
            if (result && function->returnParm) {
                copyPropertyFast(function->returnParm, result, localsPtr + function->returnParm->offset);
            }
            if (!podLocals) {
                function->destroyValue(localsPtr);
            }
            if (__builtin_expect(heapLocals != nullptr, 0)) {
                delete[] heapLocals;
            }
        }

        int32_t probeIndex(Name eventName)
        {
            static std::vector<int8_t> table = [] {
                std::vector<int8_t> v;
                for (int32_t i = 0; i < 64; i++) {
                    uint32_t idx = Name(probeNames[i]).index();
                    if (idx >= v.size()) {
                        v.resize(idx + 1, -1);
                    }
                    v[idx] = static_cast<int8_t>(i);
                }
                return v;
            }();
            uint32_t idx = eventName.index();
            return idx < table.size() ? static_cast<int32_t>(table[idx]) : -1;
        }

        StateFrame& stateFrame(UObject* object)
        {
            if (!object->stateFrame) {
                object->stateFrame = std::make_unique<StateFrame>();
                object->stateFrame->object = object;
                object->stateFrame->node = object->cls;
            }
            return *object->stateFrame;
        }

#ifdef __vita__
        namespace {
            struct VitaFnCacheEntry {
                UClass* cls = nullptr;
                UState* state = nullptr;
                uint32_t nameIdx = 0;
                UFunction* fn = nullptr;
            };
            constexpr size_t VitaFnCacheMask = 2047;
            VitaFnCacheEntry* vitaFnCachePtr = nullptr;
            inline VitaFnCacheEntry* getVitaFnCache()
            {
                if (!vitaFnCachePtr) {
                    vitaFnCachePtr = new VitaFnCacheEntry[VitaFnCacheMask + 1]();
                }
                return vitaFnCachePtr;
            }
        }

        void clearVitaFunctionCache()
        {
            if (vitaFnCachePtr) {
                for (size_t i = 0; i <= VitaFnCacheMask; i++) {
                    vitaFnCachePtr[i].cls = nullptr;
                }
            }
        }

        void setVitaProfEnabled(bool enabled)
        {
            gVitaVmProfOn = enabled;
        }

        int formatVitaProf(char* buf, size_t cap, int sampledFrames)
        {
            if (gVitaVmProfCount == 0 || sampledFrames <= 0) {
                gVitaVmProfCount = 0;
                return 0;
            }
            std::sort(gVitaVmProf, gVitaVmProf + gVitaVmProfCount,
                [](const VitaVmProfEntry& a, const VitaVmProfEntry& b) { return a.selfUs > b.selfUs; });
            double invMs = 0.001 / static_cast<double>(sampledFrames);
            int n = std::snprintf(buf, cap, "[VM_TOP] self(ms/f):");
            int lim = std::min(gVitaVmProfCount, 6);
            for (int i = 0; i < lim && n > 0 && static_cast<size_t>(n) + 48 < cap; i++) {
                UFunction* f = gVitaVmProf[i].fn;
                const char* owner = (f && f->outer) ? f->outer->name.c_str() : "?";
                const char* fname = f ? f->name.c_str() : "?";
                n += std::snprintf(buf + n, cap - static_cast<size_t>(n), " %s.%s=%.2f(%u)",
                    owner, fname, static_cast<double>(gVitaVmProf[i].selfUs) * invMs,
                    gVitaVmProf[i].calls / static_cast<uint32_t>(sampledFrames));
            }
            if (n > 0 && static_cast<size_t>(n) + 2 < cap) {
                buf[n++] = '\n';
                buf[n] = '\0';
            }
            gVitaVmProfCount = 0;
            return n;
        }
#endif

        UFunction* findFunction(UObject* object, Name functionName, bool global)
        {
            if (!object || !object->cls) {
                return nullptr;
            }
#ifdef __vita__
            UClass* cls = object->cls;
            UState* state = (!global && object->stateFrame) ? object->stateFrame->state : nullptr;
            uint32_t nIdx = functionName.index();
            size_t hash = ((reinterpret_cast<uintptr_t>(cls) >> 4) ^ (reinterpret_cast<uintptr_t>(state) >> 3) ^ (static_cast<size_t>(nIdx) * 2654435761u)) & VitaFnCacheMask;
            VitaFnCacheEntry& entry = getVitaFnCache()[hash];
            if (entry.cls == cls && entry.state == state && entry.nameIdx == nIdx) {
                return entry.fn;
            }
            UFunction* fn = nullptr;
            if (state) {
                fn = state->findStateFunction(functionName);
            }
            if (!fn) {
                fn = cls->findFunction(functionName);
            }
            entry.cls = cls;
            entry.state = state;
            entry.nameIdx = nIdx;
            entry.fn = fn;
            return fn;
#else
            if (!global && object->stateFrame && object->stateFrame->state) {
                UFunction* function = object->stateFrame->state->findStateFunction(functionName);
                if (function) {
                    return function;
                }
            }
            return object->cls->findFunction(functionName);
#endif
        }

        bool isProbing(UObject* object, Name functionName)
        {
            if (!object->stateFrame) {
                return true;
            }
            int32_t probe = probeIndex(functionName);
            if (probe < 0) {
                return true;
            }
            StateFrame& frame = *object->stateFrame;
            if (frame.disabledProbes & (1ull << probe)) {
                return false;
            }
            return !frame.state || (frame.state->ignoreMask & (1ull << probe));
        }

        UFunction* findEvent(UObject* object, Name eventName)
        {
            if (!object || object->destroyed || !isProbing(object, eventName)) {
                return nullptr;
            }
            return findFunction(object, eventName);
        }

        Name stateName(UObject* object)
        {
            if (!object->stateFrame || !object->stateFrame->state) {
                return Name();
            }
            return object->stateFrame->state->name;
        }

        bool gotoLabel(UObject* object, Name label)
        {
            StateFrame& frame = stateFrame(object);
            for (UState* source = frame.state; source; source = cast<UState>(source->superField)) {
                objects::ensureLoaded(source);
                if (source->labelTableOffset == 0xffff || source->labelTableOffset >= source->script.size()) {
                    continue;
                }
                const uint8_t* entry = source->script.data() + source->labelTableOffset;
                while (true) {
                    uint32_t labelName;
                    uint32_t offset;
                    std::memcpy(&labelName, entry, 4);
                    std::memcpy(&offset, entry + 4, 4);
                    entry += 8;
                    if (labelName == 0) {
                        break;
                    }
                    if (Name::fromIndex(labelName) == label) {
                        frame.node = source;
                        frame.code = source->script.data() + offset;
                        frame.latentAction = 0;
                        return true;
                    }
                }
            }
            return false;
        }

        bool gotoState(UObject* object, Name newStateName, Name label)
        {
            StateFrame& frame = stateFrame(object);
            UState* newState = nullptr;
            if (newStateName == Name("Auto")) {
                for (UClass* cls = object->cls; cls && !newState; cls = cls->superClass()) {
                    for (UField* child = cls->children; child; child = child->next) {
                        UState* state = cast<UState>(child);
                        if (state && !cast<UFunction>(child) && (state->stateFlags & STATE_Auto)) {
                            newState = object->cls->findState(state->name);
                            break;
                        }
                    }
                }
            } else if (!newStateName.none()) {
                newState = object->cls->findState(newStateName);
            }
            frame.latentAction = 0;
            UState* oldState = frame.state;
            if (oldState && oldState != newState && !frame.inEndState) {
                frame.stateChanged = false;
                frame.inEndState = true;
                event(object, Name("EndState"));
                frame.inEndState = false;
                if (frame.stateChanged) {
                    return false;
                }
            }
            frame.state = newState;
            frame.node = newState ? static_cast<UStruct*>(newState) : static_cast<UStruct*>(object->cls);
            frame.code = nullptr;
            frame.disabledProbes = 0;
            if (newState && newState != oldState) {
                frame.stateChanged = false;
                event(object, Name("BeginState"));
                if (frame.stateChanged) {
                    return false;
                }
            }
            if (!newState) {
                return false;
            }
            frame.stateChanged = true;
            gotoLabel(object, label.none() ? Name("Begin") : label);
            return true;
        }

        void runStateCode(UObject* object)
        {
            if (!object->stateFrame) {
                return;
            }
            StateFrame& frame = *object->stateFrame;
            if (!frame.code || frame.latentAction != 0 || frame.running || object->destroyed) {
                return;
            }
            frame.running = true;
            Frame* saved = natives().frame;
            natives().frame = &frame;
            UState* lastState = frame.state;
            int32_t stateChanges = 0;
            try {
                while (frame.code && frame.latentAction == 0 && !object->destroyed) {
                    const uint8_t* end = frame.node->script.data() + frame.node->script.size();
                    if (frame.code >= end) {
                        frame.code = nullptr;
                        break;
                    }
                    frame.step(object, nullptr);
                    if (frame.state != lastState) {
                        lastState = frame.state;
                        if (++stateChanges > 4) {
                            break;
                        }
                    }
                }
            } catch (const std::exception& error) {
                std::fprintf(stderr, "script error in state code of %s: %s\n", object->name.c_str(), error.what());
#ifdef __vita__
                char ebuf[256];
                int en = std::snprintf(ebuf, sizeof(ebuf), "[VM_ERR] state code error in %s: %s\n", object->name.c_str(), error.what());
                if (en > 0) {
                    dxVitaLogAppend(ebuf, static_cast<size_t>(std::min<int>(en, static_cast<int>(sizeof(ebuf) - 1))));
                }
#endif
                frame.code = nullptr;
            }
            natives().frame = saved;
            frame.running = false;
        }

        void restoreState(UObject* object, UState* state, UStruct* node, int32_t offset, uint64_t)
        {
            if (!state) {
                return;
            }
            StateFrame& frame = stateFrame(object);
            frame.state = cast<UClass>(state) ? nullptr : state;
            frame.node = node ? node : state;
            frame.code = nullptr;
            if (node && offset >= 0 && static_cast<size_t>(offset) < node->script.size()) {
                frame.code = node->script.data() + offset;
            }
        }

        void disable(UObject* object, Name eventName)
        {
            int32_t probe = probeIndex(eventName);
            if (probe >= 0) {
                stateFrame(object).disabledProbes |= 1ull << probe;
            }
        }

        void enable(UObject* object, Name eventName)
        {
            int32_t probe = probeIndex(eventName);
            if (probe >= 0) {
                stateFrame(object).disabledProbes &= ~(1ull << probe);
            }
        }

        void iterate(Frame& stack, const std::function<bool()>& next)
        {
            uint16_t endOffset = stack.readWord();
            const uint8_t* start = stack.code;
            while (true) {
                if (!next()) {
                    stack.jump(static_cast<uint16_t>(endOffset + 1));
                    return;
                }
                uint8_t token = 0;
                while (stack.code && (token = *stack.code) != EX_IteratorPop && token != EX_IteratorNext) {
                    stack.step(stack.object, nullptr);
                }
                if (!stack.code) {
                    return;
                }
                stack.code++;
                if (token == EX_IteratorPop) {
                    return;
                }
                stack.code = start;
            }
        }

        Call::Call(UObject* target, Name functionName)
            : Call(target, findEvent(target, functionName))
        {
        }

        Call::Call(UObject* target, UFunction* callee)
            : object(target)
            , function(callee)
        {
            if (!callee || !target || target->destroyed) {
                function = nullptr;
                return;
            }
            if (__builtin_expect(!callee->loaded, 0)) {
                objects::ensureLoaded(callee);
            }
            if (__builtin_expect(!callee->linked, 0)) {
                callee->link();
            }
            size_t needed = callee->size + 16;
            if (__builtin_expect(needed > sizeof(inlineBuf), 0)) {
                heapBuf.resize(needed);
                bufPtr = heapBuf.data();
            } else {
                bufPtr = inlineBuf;
            }
            if (callee->constructed.empty()) {
                if (callee->size > 0) {
                    std::memset(bufPtr, 0, callee->size);
                }
            } else {
                callee->initValue(bufPtr);
            }
        }

        Call::~Call()
        {
            if (function && !function->constructed.empty()) {
                function->destroyValue(bufPtr);
            }
        }

        bool Call::valid() const
        {
            return function != nullptr;
        }

        UProperty* Call::nextParam()
        {
            if (!function || argument >= function->params.size()) {
                return nullptr;
            }
            return function->params[argument++];
        }

        uint8_t* Call::parameter(size_t index)
        {
            if (!function || index >= function->params.size()) {
                return nullptr;
            }
            return bufPtr + function->params[index]->offset;
        }

        uint8_t* Call::returnValue()
        {
            if (!function || !function->returnParm) {
                return nullptr;
            }
            return bufPtr + function->returnParm->offset;
        }

        Call& Call::obj(UObject* value)
        {
            if (UProperty* param = nextParam()) {
                *reinterpret_cast<UObject**>(bufPtr + param->offset) = value;
            }
            return *this;
        }

        Call& Call::f(float value)
        {
            if (UProperty* param = nextParam()) {
                *reinterpret_cast<float*>(bufPtr + param->offset) = value;
            }
            return *this;
        }

        Call& Call::i(int32_t value)
        {
            if (UProperty* param = nextParam()) {
                if (param->type == PropType::Byte) {
                    bufPtr[param->offset] = static_cast<uint8_t>(value);
                } else {
                    *reinterpret_cast<int32_t*>(bufPtr + param->offset) = value;
                }
            }
            return *this;
        }

        Call& Call::b(bool value)
        {
            if (UProperty* param = nextParam()) {
                *reinterpret_cast<uint32_t*>(bufPtr + param->offset) = value ? 1 : 0;
            }
            return *this;
        }

        Call& Call::byte(uint8_t value)
        {
            if (UProperty* param = nextParam()) {
                bufPtr[param->offset] = value;
            }
            return *this;
        }

        Call& Call::n(Name value)
        {
            if (UProperty* param = nextParam()) {
                *reinterpret_cast<Name*>(bufPtr + param->offset) = value;
            }
            return *this;
        }

        Call& Call::s(const std::string& value)
        {
            if (UProperty* param = nextParam()) {
                *reinterpret_cast<std::string*>(bufPtr + param->offset) = value;
            }
            return *this;
        }

        Call& Call::v(const Vector& value)
        {
            if (UProperty* param = nextParam()) {
                *reinterpret_cast<Vector*>(bufPtr + param->offset) = value;
            }
            return *this;
        }

        Call& Call::r(const Rotator& value)
        {
            if (UProperty* param = nextParam()) {
                *reinterpret_cast<Rotator*>(bufPtr + param->offset) = value;
            }
            return *this;
        }

        Call& Call::skip()
        {
            nextParam();
            return *this;
        }

        void Call::run()
        {
            if (!function || !object || object->destroyed) {
                return;
            }
            if (remoteHook && remoteHook(object, function, bufPtr)) {
                return;
            }
            if (function->functionFlags & FUNC_Native) {
                Frame stub;
                stub.object = object;
                stub.node = function;
                stub.locals = bufPtr;
                stub.code = function->stub.data();
                if (!function->native) {
                    function->native = bindNative(function);
                }
                callNative(stub, object, function, function->native, returnValue());
                return;
            }
            uint32_t singular = function->functionFlags & FUNC_Singular;
            bool probing = true;
            if (object->stateFrame) {
                int8_t pIdx = function->probeIdx;
                if (__builtin_expect(pIdx == -2, 0)) {
                    pIdx = static_cast<int8_t>(probeIndex(function->name));
                    function->probeIdx = pIdx;
                }
                if (pIdx >= 0) {
                    const StateFrame& sf = *object->stateFrame;
                    uint64_t bit = 1ull << pIdx;
                    probing = !(sf.disabledProbes & bit) && (!sf.state || (sf.state->ignoreMask & bit));
                }
            }
            if (!probing || (singular && object->singular)) {
                return;
            }
            traceCall("event", object, function);
            Frame frame;
            frame.object = object;
            frame.node = function;
            frame.code = function->script.data();
            frame.locals = bufPtr;
            frame.previous = natives().frame;
            NativeRegistry& registry = natives();
            if (registry.depth > 250) {
                critical(frame, "Infinite script recursion (250 calls) detected");
                return;
            }
            if (singular) {
                object->singular = true;
            }
            registry.depth++;
#ifdef __vita__
            bool prof = gVitaVmProfOn && registry.depth < 258;
            uint64_t tp0 = prof ? static_cast<uint64_t>(sceKernelGetProcessTimeWide()) : 0;
            if (prof) {
                gVitaVmChildUs[registry.depth] = 0;
            }
#endif
            try {
                if (__builtin_expect(!function->aotChecked, 0)) {
                    function->aot = bindAot(function);
                    function->aotChecked = true;
                }
                if (function->aot) {
                    function->aot(object, bufPtr, frame);
                } else if (function->scriptOverride) {
                    frame.code = function->stub.data();
                    callNative(frame, object, function, function->scriptOverride, returnValue());
                } else {
                    execute(frame);
                }
            } catch (const std::exception& error) {
                std::fprintf(stderr, "script error in %s: %s\n", function->pathName().c_str(), error.what());
            }
#ifdef __vita__
            if (prof) {
                uint64_t totalUs = static_cast<uint64_t>(sceKernelGetProcessTimeWide()) - tp0;
                uint64_t childUs = gVitaVmChildUs[registry.depth];
                uint64_t selfUs = totalUs > childUs ? (totalUs - childUs) : 0;
                recordVitaVmProf(function, selfUs);
                gVitaVmChildUs[registry.depth - 1] += totalUs;
            }
#endif
            registry.depth--;
            if (singular) {
                object->singular = false;
            }
        }

        bool event(UObject* object, Name eventName)
        {
            Call call(object, eventName);
            if (!call.valid()) {
                return false;
            }
            call.run();
            return true;
        }
    }
}
