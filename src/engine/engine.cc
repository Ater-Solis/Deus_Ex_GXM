#include "audio/audio.h"
#include "core/config.h"
#include "core/natives.h"
#include "core/objects.h"
#include "engine/actor.h"
#include "engine/console.h"
#include "engine/ipdrv.h"
#include "engine/mesh.h"
#include "engine/props_consys.h"
#include "engine/props_deusex.h"
#include "engine/props_engine.h"
#include "engine/props_extension.h"
#include "engine/props_fire.h"
#include "engine/resources.h"
#include "engine/world.h"
#include "extension/extension.h"

#include <filesystem>
#ifdef __vita__
#include <algorithm>
#include <cstdio>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>

// Keep Segment 0 (.text/.rodata/.exidx) clear of the 64 KiB page boundary so
// vita-elf-create always has >4 KiB headroom to append sceModuleInfo metadata.
__attribute__((used)) static const unsigned char vitaSeg0HeadroomPad[8192] = { 1 };
#endif

namespace dx::engine {
    void initializeCore(const std::string& gameRoot)
    {
        static bool initialized = false;
        if (initialized) {
            return;
        }
        initialized = true;
        std::filesystem::path root(gameRoot);
        config::initialize(root / "System");
        registerEngineResources();
        registerMeshResources();
        registerObjectNatives();
        registerEngineNatives();
        extension::registerNatives();
        registerDeusExNatives();
        registerIpDrvNatives();
        objects::initialize(root);
    }

    void initialize(const std::string& gameRoot)
    {
        static bool initialized = false;
        if (initialized) {
            return;
        }
        initialized = true;
#ifdef __vita__
        uint64_t t0 = sceKernelGetProcessTimeWide();
#endif
        initializeCore(gameRoot);
#ifdef __vita__
        uint64_t t1 = sceKernelGetProcessTimeWide();
#endif
        const char* packages[] = { "Engine", "Fire", "Extension", "ConSys", "DeusExText", "DeusEx" };
        for (const char* package : packages) {
            objects::loadPackage(Name(package));
        }
#ifdef __vita__
        uint64_t t2 = sceKernelGetProcessTimeWide();
#endif
        bindProps_engine();
        bindProps_fire();
        bindProps_extension();
        bindProps_consys();
        bindProps_deusex();
#ifdef __vita__
        uint64_t t3 = sceKernelGetProcessTimeWide();
#endif
        objects::flushLoads();
#ifdef __vita__
        uint64_t t4 = sceKernelGetProcessTimeWide();
#endif
        bindEngineClasses();
        console::loadBindings();
#ifdef __vita__
        uint64_t t5 = sceKernelGetProcessTimeWide();
        char buf[256];
        int n = std::snprintf(buf, sizeof(buf),
            "[engine::initialize] total=%.1fms (core=%.1fms, pkgs=%.1fms, bindProps=%.1fms, flushLoads=%.1fms, bindCls=%.1fms)\n",
            static_cast<double>(t5 - t0) * 0.001,
            static_cast<double>(t1 - t0) * 0.001,
            static_cast<double>(t2 - t1) * 0.001,
            static_cast<double>(t3 - t2) * 0.001,
            static_cast<double>(t4 - t3) * 0.001,
            static_cast<double>(t5 - t4) * 0.001);
        SceUID fd = sceIoOpen("ux0:data/DXV/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
        if (fd >= 0) {
            sceIoWrite(fd, buf, static_cast<SceSize>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1))));
            sceIoClose(fd);
        }
#endif
    }
}
