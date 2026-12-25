#include "audio/audio.h"
#include "core/config.h"
#include "core/objects.h"
#include "core/url.h"
#include "core/vm.h"
#include "deusex/deusex.h"
#include "engine/actor.h"
#include "engine/canvas_hooks.h"
#include "engine/console.h"
#include "engine/input.h"
#include "engine/net.h"
#include "engine/props_deusex.h"
#include "engine/resources.h"
#include "engine/savegame.h"
#include "engine/world.h"
#include "extension/extension.h"
#include "render/lighting.h"
#include "render/scene_renderer.h"
#ifdef DX_NETWORKING
#include "net/gns_transport.h"
#endif

#include <SDL.h>
#ifdef DX_VITA_GXM
#include "render/gxm_context.h"
#include "render/vita_render_thread.h"
namespace dx {
    void setVitaBeforeCleanupHook(void (*cb)());
}
#else
#include <glad/gl.h>
#endif

#ifndef _WIN32
#include <sys/select.h>
#include <unistd.h>
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#endif

#ifdef __vita__
#include <malloc.h>
#include <psp2/common_dialog.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/ime_dialog.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/motion.h>
#include <psp2/power.h>
#include <psp2/touch.h>
#include <cstdarg>
extern "C" {
unsigned int _newlib_heap_size_user = 240 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;
}
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
#ifdef __EMSCRIPTEN__
    constexpr bool browser = true;
#else
    constexpr bool browser = false;
#endif

#ifdef __vita__
    constexpr int VitaScreenWidth = 960;
    constexpr int VitaScreenHeight = 544;

    static std::string vitaLogBuf;

    void vitaLogFlush()
    {
        if (vitaLogBuf.empty()) {
            return;
        }
        SceUID fd = sceIoOpen("ux0:data/DXV/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
        if (fd >= 0) {
            sceIoWrite(fd, vitaLogBuf.data(), vitaLogBuf.size());
            sceIoClose(fd);
        }
        vitaLogBuf.clear();
    }

    void vitaLogReset()
    {
        vitaLogBuf.clear();
        vitaLogBuf.reserve(36864);
        sceIoMkdir("ux0:data", 0777);
        sceIoMkdir("ux0:data/DXV", 0777);
        sceIoMkdir("ux0:data/DXV/save", 0777);
        sceIoMkdir("ux0:data/DXV/shader_cache", 0777);
        SceUID fd = sceIoOpen("ux0:data/DXV/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (fd >= 0) {
            sceIoClose(fd);
        }
    }

    void vitaLog(const char* fmt, ...)
    {
        static uint64_t t0 = 0;
        uint64_t now = SDL_GetPerformanceCounter();
        uint64_t freq = SDL_GetPerformanceFrequency();
        if (t0 == 0) {
            t0 = now;
        }
        double sec = freq > 0 ? static_cast<double>(now - t0) / static_cast<double>(freq) : 0.0;
        char buf[1024];
        int prefix = std::snprintf(buf, sizeof(buf), "[%6.2fs] ", sec);
        va_list args;
        va_start(args, fmt);
        int len = std::vsnprintf(buf + prefix, sizeof(buf) - static_cast<size_t>(prefix), fmt, args);
        va_end(args);
        if (len <= 0) {
            return;
        }
        size_t n = std::min(static_cast<size_t>(prefix + len), sizeof(buf) - 1);
        vitaLogBuf.append(buf, n);
        if (vitaLogBuf.size() >= 32768) {
            vitaLogFlush();
        }
    }
}

extern "C" void dxVitaLogAppend(const char* text, size_t len)
{
    if (!text || len == 0) {
        return;
    }
    vitaLogBuf.append(text, len);
    if (vitaLogBuf.size() >= 32768) {
        vitaLogFlush();
    }
}

namespace {

    void vitaLogMem(const char* tag)
    {
        struct mallinfo mi = mallinfo();
        double heapUsed = static_cast<double>(static_cast<unsigned>(mi.uordblks)) / (1024.0 * 1024.0);
        double heapFree = static_cast<double>(static_cast<unsigned>(mi.fordblks)) / (1024.0 * 1024.0);
#ifdef DX_VITA_GXM
        vitaLog("[MEM] %s: heap_used=%.1fMB heap_free=%.1fMB (native sceGxm)\n", tag, heapUsed, heapFree);
#else
        double vramFree = static_cast<double>(vglMemFree(VGL_MEM_VRAM)) / (1024.0 * 1024.0);
        double gpuRamFree = static_cast<double>(vglMemFree(VGL_MEM_RAM)) / (1024.0 * 1024.0);
        vitaLog("[MEM] %s: heap_used=%.1fMB heap_free=%.1fMB vram_free=%.1fMB gpu_ram_free=%.1fMB\n", tag, heapUsed, heapFree, vramFree, gpuRamFree);
#endif
    }

    void getWindowSize(SDL_Window*, int* width, int* height)
    {
        if (width) {
            *width = VitaScreenWidth;
        }
        if (height) {
            *height = VitaScreenHeight;
        }
    }

    void getDrawableSize(SDL_Window*, int* width, int* height)
    {
        if (width) {
            *width = VitaScreenWidth;
        }
        if (height) {
            *height = VitaScreenHeight;
        }
    }
#else
    void getWindowSize(SDL_Window* window, int* width, int* height)
    {
        SDL_GetWindowSize(window, width, height);
    }

    void getDrawableSize(SDL_Window* window, int* width, int* height)
    {
        SDL_GL_GetDrawableSize(window, width, height);
    }
#endif

    uint8_t translateKey(SDL_Keycode key)
    {
        if (key >= SDLK_a && key <= SDLK_z) {
            return static_cast<uint8_t>(dx::IK_A + (key - SDLK_a));
        }
        if (key >= SDLK_0 && key <= SDLK_9) {
            return static_cast<uint8_t>(dx::IK_0 + (key - SDLK_0));
        }
        if (key >= SDLK_F1 && key <= SDLK_F12) {
            return static_cast<uint8_t>(dx::IK_F1 + (key - SDLK_F1));
        }
        if (key >= SDLK_KP_1 && key <= SDLK_KP_9) {
            return static_cast<uint8_t>(dx::IK_NumPad0 + 1 + (key - SDLK_KP_1));
        }
        switch (key) {
        case SDLK_KP_0:
            return dx::IK_NumPad0;
        case SDLK_BACKSPACE:
            return dx::IK_Backspace;
        case SDLK_TAB:
            return dx::IK_Tab;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            return dx::IK_Enter;
        case SDLK_LSHIFT:
        case SDLK_RSHIFT:
            return dx::IK_Shift;
        case SDLK_LCTRL:
        case SDLK_RCTRL:
            return dx::IK_Ctrl;
        case SDLK_LALT:
        case SDLK_RALT:
            return dx::IK_Alt;
        case SDLK_PAUSE:
            return dx::IK_Pause;
        case SDLK_CAPSLOCK:
            return dx::IK_CapsLock;
        case SDLK_ESCAPE:
            return dx::IK_Escape;
        case SDLK_SPACE:
            return dx::IK_Space;
        case SDLK_PAGEUP:
            return dx::IK_PageUp;
        case SDLK_PAGEDOWN:
            return dx::IK_PageDown;
        case SDLK_END:
            return dx::IK_End;
        case SDLK_HOME:
            return dx::IK_Home;
        case SDLK_LEFT:
            return dx::IK_Left;
        case SDLK_UP:
            return dx::IK_Up;
        case SDLK_RIGHT:
            return dx::IK_Right;
        case SDLK_DOWN:
            return dx::IK_Down;
        case SDLK_INSERT:
            return dx::IK_Insert;
        case SDLK_DELETE:
            return dx::IK_Delete;
        case SDLK_KP_MULTIPLY:
            return dx::IK_GreyStar;
        case SDLK_KP_PLUS:
            return dx::IK_GreyPlus;
        case SDLK_KP_MINUS:
            return dx::IK_GreyMinus;
        case SDLK_KP_PERIOD:
            return dx::IK_NumPadPeriod;
        case SDLK_KP_DIVIDE:
            return dx::IK_GreySlash;
        case SDLK_NUMLOCKCLEAR:
            return dx::IK_NumLock;
        case SDLK_SCROLLLOCK:
            return dx::IK_ScrollLock;
        case SDLK_SEMICOLON:
            return dx::IK_Semicolon;
        case SDLK_EQUALS:
            return dx::IK_Equals;
        case SDLK_COMMA:
            return dx::IK_Comma;
        case SDLK_MINUS:
            return dx::IK_Minus;
        case SDLK_PERIOD:
            return dx::IK_Period;
        case SDLK_SLASH:
            return dx::IK_Slash;
        case SDLK_BACKQUOTE:
            return dx::IK_Tilde;
        case SDLK_LEFTBRACKET:
            return dx::IK_LeftBracket;
        case SDLK_BACKSLASH:
            return dx::IK_Backslash;
        case SDLK_RIGHTBRACKET:
            return dx::IK_RightBracket;
        case SDLK_QUOTE:
            return dx::IK_SingleQuote;
        default:
            return dx::IK_None;
        }
    }

    uint8_t translateButton(uint8_t button)
    {
        switch (button) {
        case SDL_BUTTON_LEFT:
            return dx::IK_LeftMouse;
        case SDL_BUTTON_RIGHT:
            return dx::IK_RightMouse;
        case SDL_BUTTON_MIDDLE:
            return dx::IK_MiddleMouse;
        default:
            return dx::IK_None;
        }
    }

    struct Options {
        std::string map;
        std::string screenshot;
        int frames = -1;
        int width = 1280;
        int height = 720;
        int port = 0;
        int fps = 0;
        bool dedicated = false;
        bool headless = false;
        bool control = false;
        bool sizeGiven = false;
        std::vector<std::string> commands;
        std::vector<std::pair<int, std::string>> actions;
    };

    Options parseOptions(int argc, char** argv)
    {
        Options options;
        for (int i = 1; i < argc; i++) {
            std::string arg = argv[i];
            if (arg == "--screenshot" && i + 1 < argc) {
                options.screenshot = argv[++i];
            } else if (arg == "--frames" && i + 1 < argc) {
                options.frames = std::atoi(argv[++i]);
            } else if (arg == "--width" && i + 1 < argc) {
                options.width = std::atoi(argv[++i]);
                options.sizeGiven = true;
            } else if (arg == "--height" && i + 1 < argc) {
                options.height = std::atoi(argv[++i]);
                options.sizeGiven = true;
            } else if (arg == "--port" && i + 1 < argc) {
                options.port = std::atoi(argv[++i]);
            } else if (arg == "--fps" && i + 1 < argc) {
                options.fps = std::atoi(argv[++i]);
            } else if (arg == "--headless") {
                options.headless = true;
            } else if (arg == "--control") {
                options.control = true;
            } else if (arg == "--server" || arg == "-server") {
                options.dedicated = true;
            } else if (arg == "--exec" && i + 1 < argc) {
                options.commands.push_back(argv[++i]);
            } else if (arg == "--at" && i + 1 < argc) {
                std::string spec = argv[++i];
                size_t colon = spec.find(':');
                if (colon != std::string::npos) {
                    options.actions.emplace_back(std::atoi(spec.substr(0, colon).c_str()), spec.substr(colon + 1));
                }
            } else {
                options.map = arg;
            }
        }
        return options;
    }

    void saveBmp(const std::string& path, const std::vector<uint8_t>& rgba, int width, int height)
    {
        std::vector<uint8_t> pixels = rgba;
        SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormatFrom(pixels.data(), width, height, 32, width * 4, SDL_PIXELFORMAT_ABGR8888);
        SDL_SaveBMP(surface, path.c_str());
        SDL_FreeSurface(surface);
    }

    void loadDeusExClasses()
    {
        dx::Linker* linker = dx::objects::loadPackage(dx::Name("DeusEx"));
        const dx::Package& file = linker->file();
        for (size_t i = 0; i < file.exports().size(); i++) {
            if (file.exports()[i].classRef == 0) {
                dx::objects::ensureLoaded(linker->object(static_cast<int32_t>(i + 1)));
            }
        }
        dx::objects::flushLoads();
    }

    int listenPort(const Options& options)
    {
        if (options.port > 0) {
            return options.port;
        }
        return std::atoi(dx::config::system().get("URL", "Port").value_or(std::to_string(dx::net::DefaultPort)).c_str());
    }

    std::unique_ptr<dx::net::Transport> listenOn(int port)
    {
#ifdef DX_NETWORKING
        return dx::net::listenTransport(port);
#else
        static_cast<void>(port);
        return nullptr;
#endif
    }

    std::unique_ptr<dx::net::Transport> connectTo(const std::string& address)
    {
#ifdef DX_NETWORKING
        return dx::net::connectTransport(address);
#else
        static_cast<void>(address);
        return nullptr;
#endif
    }

    bool hasOption(const std::string& url, std::string_view key)
    {
        size_t mark = url.find('?');
        while (mark != std::string::npos) {
            size_t next = url.find('?', mark + 1);
            std::string item = url.substr(mark + 1, next == std::string::npos ? std::string::npos : next - mark - 1);
            if (dx::iequals(item.substr(0, item.find('=')), key)) {
                return true;
            }
            mark = next;
        }
        return false;
    }

    std::string joinOptionsFor(const std::string& url)
    {
        size_t question = url.find('?');
        std::string joinOptions = question == std::string::npos ? std::string() : url.substr(question);
        for (const auto& [key, value] : dx::config::user().section("DefaultPlayer")) {
            if (!hasOption(joinOptions, key)) {
                joinOptions += "?" + key + "=" + value;
            }
        }
        return joinOptions;
    }

    bool isServerAddress(const std::string& url)
    {
        std::string host = url.substr(0, url.find_first_of("?/"));
        if (host.empty()) {
            return false;
        }
        if (host.find(':') != std::string::npos || dx::iequals(host, "localhost")) {
            return true;
        }
        return host.find('.') != std::string::npos && host.find_first_not_of("0123456789.") == std::string::npos;
    }

    void printPlayers(dx::World& world)
    {
        for (dx::UObject* a : world.actors) {
            if (a && !a->destroyed && dx::isPlayerPawn(a)) {
                dx::Vector location = dx::actor::Location(a);
                dx::UObject* info = dx::pawn::PlayerReplicationInfo(a);
                std::string name = info ? dx::playerreplicationinfo::PlayerName(info) : std::string("?");
                std::printf("pawn %s name %s role %d at %.1f %.1f %.1f health %d state %s\n", a->cls->name.c_str(), name.c_str(), dx::actor::Role(a), static_cast<double>(location.x), static_cast<double>(location.y), static_cast<double>(location.z), dx::pawn::Health(a), dx::vm::stateName(a).c_str());
            }
        }
    }

    dx::UObject* findPlayer(dx::World& world, const std::string& name)
    {
        for (dx::UObject* a : world.actors) {
            if (a && !a->destroyed && dx::isPlayerPawn(a) && dx::pawn::PlayerReplicationInfo(a) && dx::playerreplicationinfo::PlayerName(dx::pawn::PlayerReplicationInfo(a)) == name) {
                return a;
            }
        }
        return nullptr;
    }

    std::vector<dx::UObject*> actorsOfClass(dx::World& world, const std::string& className)
    {
        std::vector<dx::UObject*> found;
        for (dx::UObject* a : world.actors) {
            if (a && !a->destroyed && a->isA(dx::Name(className))) {
                found.push_back(a);
            }
        }
        return found;
    }

    void dumpActors(dx::World& world, const std::string& rest)
    {
        std::istringstream words(rest);
        std::string className;
        words >> className;
        std::vector<std::string> names;
        for (std::string name; words >> name;) {
            names.push_back(name);
        }
        for (dx::UObject* a : actorsOfClass(world, className)) {
            std::string line = "actor " + a->cls->name.str();
            for (const std::string& name : names) {
                dx::UProperty* property = a->cls->findProperty(dx::Name(name));
                if (property) {
                    line += " " + name + "=" + property->toText(a->data + property->offset);
                }
            }
            std::printf("%s\n", line.c_str());
        }
    }

    void facePlayer(dx::UObject* pawn, const dx::Vector& target)
    {
        dx::Vector delta = target - (dx::actor::Location(pawn) + dx::Vector { 0, 0, dx::pawn::BaseEyeHeight(pawn) });
        dx::Rotator facing;
        facing.yaw = static_cast<int32_t>(std::atan2(delta.y, delta.x) * 32768.0f / dx::Pi);
        facing.pitch = static_cast<int32_t>(std::atan2(delta.z, std::sqrt(delta.x * delta.x + delta.y * delta.y)) * 32768.0f / dx::Pi) & 65535;
        dx::pawn::ViewRotation(pawn) = facing;
        dx::actor::Velocity(pawn) = {};
        dx::vm::Call(pawn, dx::Name("ClientSetLocation")).v(dx::actor::Location(pawn)).r(facing).run();
        dx::Vector location = dx::actor::Location(pawn);
        std::printf("placed at %.1f %.1f %.1f\n", static_cast<double>(location.x), static_cast<double>(location.y), static_cast<double>(location.z));
    }

    void placePlayer(dx::World& world, const std::string& rest, bool move)
    {
        std::istringstream words(rest);
        std::string playerName;
        std::string className;
        size_t index = 0;
        float distance = 70.0f;
        float raise = 0.0f;
        words >> playerName >> className >> index >> distance >> raise;
        dx::UObject* pawn = findPlayer(world, playerName);
        std::vector<dx::UObject*> targets = actorsOfClass(world, className);
        if (!pawn || index >= targets.size()) {
            std::printf("place failed\n");
            return;
        }
        dx::Vector target = dx::actor::Location(targets[index]);
        if (!move) {
            facePlayer(pawn, target + dx::Vector { 0, 0, raise });
            return;
        }
        for (int step = 0; step < 24; step++) {
            float angle = static_cast<float>(step % 8) * dx::Pi / 4.0f;
            float lift = static_cast<float>(step / 8) * 40.0f;
            dx::Vector spot = target + dx::Vector { std::cos(angle) * distance, std::sin(angle) * distance, lift };
            if (!world.fastLineCheck(spot, target) || !world.farMoveActor(pawn, spot, true, false)) {
                continue;
            }
            world.farMoveActor(pawn, spot, false, false);
            facePlayer(pawn, target + dx::Vector { 0, 0, raise });
            return;
        }
        std::printf("place failed\n");
    }

    void giveItem(dx::World& world, const std::string& rest)
    {
        std::istringstream words(rest);
        std::string playerName;
        std::string className;
        words >> playerName >> className;
        dx::UObject* pawn = findPlayer(world, playerName);
        dx::UClass* cls = dx::objects::findClass(className);
        if (pawn && cls && cls->isChildOf(dx::objects::findClass("DeusEx.Augmentation"))) {
            dx::UObject* system = *reinterpret_cast<dx::UObject**>(pawn->propertyAddress(dx::Name("AugmentationSystem")));
            dx::vm::Call(system, dx::Name("GivePlayerAugmentation")).obj(cls).run();
            std::printf("gave %s %s\n", playerName.c_str(), className.c_str());
            return;
        }
        dx::UObject* item = pawn && cls ? world.spawn(cls, nullptr, dx::Name(), dx::actor::Location(pawn), {}, nullptr, true) : nullptr;
        if (!item) {
            std::printf("give failed\n");
            return;
        }
        dx::vm::Call(item, dx::Name("Frob")).obj(pawn).obj(nullptr).run();
        if (!item->destroyed) {
            world.destroy(item);
        }
        std::printf("gave %s %s\n", playerName.c_str(), className.c_str());
    }

    void frobActor(dx::World& world, const std::string& rest)
    {
        std::istringstream words(rest);
        std::string playerName;
        std::string className;
        size_t index = 0;
        words >> playerName >> className >> index;
        dx::UObject* pawn = findPlayer(world, playerName);
        std::vector<dx::UObject*> targets = actorsOfClass(world, className);
        if (!pawn || index >= targets.size()) {
            std::printf("frob failed\n");
            return;
        }
        dx::vm::Call(targets[index], dx::Name("Frob")).obj(pawn).obj(nullptr).run();
        std::printf("frobbed %s\n", targets[index]->name.c_str());
    }

    bool worldAction(dx::World& world, const std::string& verb, const std::string& rest)
    {
        if (verb == "players") {
            printPlayers(world);
        } else if (verb == "dump") {
            dumpActors(world, rest);
        } else if (verb == "place") {
            placePlayer(world, rest, true);
        } else if (verb == "face") {
            placePlayer(world, rest, false);
        } else if (verb == "give") {
            giveItem(world, rest);
        } else if (verb == "frob") {
            frobActor(world, rest);
        } else {
            return false;
        }
        return true;
    }

    std::vector<std::string> controlLines()
    {
        std::vector<std::string> lines;
#ifndef _WIN32
        static std::string buffer;
        static bool open = true;
        while (open) {
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(0, &ready);
            timeval none {};
            if (select(1, &ready, nullptr, nullptr, &none) <= 0) {
                break;
            }
            char chunk[512];
            ssize_t count = read(0, chunk, sizeof(chunk));
            if (count <= 0) {
                open = false;
                break;
            }
            buffer.append(chunk, static_cast<size_t>(count));
        }
        size_t end = 0;
        while ((end = buffer.find('\n')) != std::string::npos) {
            lines.push_back(buffer.substr(0, end));
            buffer.erase(0, end + 1);
        }
#endif
        return lines;
    }

    class Game {
    public:
        Game(SDL_Window* target, const Options& settings)
            : window(target)
            , options(settings)
        {
        }

        std::string videoSection()
        {
            return dx::config::system().get("Engine.Engine", "ViewportManager").value_or("WinDrv.WindowsClient");
        }

        int videoSetting(const char* key, int fallback)
        {
            std::optional<std::string> value = dx::config::system().get(videoSection(), key);
            if (!value) {
                return fallback;
            }
            if (*value == "True" || *value == "true") {
                return 1;
            }
            if (*value == "False" || *value == "false") {
                return 0;
            }
            return std::atoi(value->c_str());
        }

        void saveVideoMode(bool fullscreen, int width, int height)
        {
            dx::Ini& ini = dx::config::system();
            std::string section = videoSection();
            ini.set(section, fullscreen ? "FullscreenViewportX" : "WindowedViewportX", std::to_string(width));
            ini.set(section, fullscreen ? "FullscreenViewportY" : "WindowedViewportY", std::to_string(height));
            ini.set(section, "StartupFullscreen", fullscreen ? "True" : "False");
            ini.save();
        }

        void applyVideoMode(bool fullscreen, int width, int height)
        {
#ifdef __vita__
            static_cast<void>(fullscreen);
            static_cast<void>(width);
            static_cast<void>(height);
            return;
#else
            if (fullscreen && browser) {
                SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP);
            } else if (fullscreen) {
                int display = SDL_GetWindowDisplayIndex(window);
                SDL_DisplayMode wanted {};
                wanted.w = width;
                wanted.h = height;
                SDL_DisplayMode mode {};
                if (SDL_GetClosestDisplayMode(display, &wanted, &mode)) {
                    SDL_SetWindowDisplayMode(window, &mode);
                }
                SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN);
            } else {
                SDL_SetWindowFullscreen(window, 0);
                SDL_SetWindowSize(window, width, height);
            }
#endif
        }

        std::string availableResolutions()
        {
#ifdef DX_VITA_GXM
            return "640x368 720x408 960x544";
#elif defined(__vita__)
            return "960x544";
#else
            int display = SDL_GetWindowDisplayIndex(window);
            std::vector<std::pair<int, int>> sizes;
            for (int i = 0; i < SDL_GetNumDisplayModes(display); i++) {
                SDL_DisplayMode mode {};
                if (SDL_GetDisplayMode(display, i, &mode) == 0 && mode.w >= 800 && mode.h >= 600) {
                    sizes.emplace_back(mode.w, mode.h);
                }
            }
            std::pair<int, int> current;
            getWindowSize(window, &current.first, &current.second);
            sizes.push_back(current);
            std::sort(sizes.begin(), sizes.end());
            sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
            while (sizes.size() > 16) {
                sizes.erase(sizes.front() == current ? sizes.begin() + 1 : sizes.begin());
            }
            std::string text;
            for (const auto& [width, height] : sizes) {
                if (!text.empty()) {
                    text += " ";
                }
                text += std::to_string(width) + "x" + std::to_string(height);
            }
            return text;
#endif
        }

        float displayFov(float fov, int width, int height)
        {
            int index = std::clamp(videoSetting("FieldOfViewIndex", 3), 0, 12);
            float wanted = 60.0f + 5.0f * static_cast<float>(index);
            float adjusted = fov + (wanted - 75.0f) * std::clamp((fov - 25.0f) / 50.0f, 0.0f, 1.0f);
            float aspect = static_cast<float>(width) / static_cast<float>(height) * 0.75f;
            return std::atan(std::tan(adjusted * dx::Pi / 360.0f) * aspect) * 360.0f / dx::Pi;
        }

        dx::UClass* createExtraOptionsScreen(const char* name, const char* title)
        {
            dx::UClass* screen = dx::objects::createSubclass(dx::objects::findClass("DeusEx.MenuScreenOptions"), dx::Name(name));
            dx::UObject* defaults = screen->defaultObject;
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("Title"))) = title;
            for (int i = 0; i < screen->findProperty(dx::Name("choices"))->arrayDim; i++) {
                *reinterpret_cast<dx::UObject**>(defaults->propertyAddress(dx::Name("choices"), i)) = nullptr;
            }
            return screen;
        }

        void addChoice(dx::UClass* screen, int index, const char* parentPath, const char* name, const char* action, const char* help, const char* key, const std::vector<const char*>& values, int fallback, const std::string& seed)
        {
            dx::UClass* choice = dx::objects::createSubclass(dx::objects::findClass(parentPath), dx::Name(name));
            dx::UObject* defaults = choice->defaultObject;
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("actionText"))) = action;
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("helpText"))) = help;
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("configSetting"))) = std::string("ini:Engine.Engine.ViewportManager ") + key;
            *reinterpret_cast<int32_t*>(defaults->propertyAddress(dx::Name("defaultValue"))) = fallback;
            *reinterpret_cast<int32_t*>(defaults->propertyAddress(dx::Name("defaultInfoWidth"))) = 88;
            *reinterpret_cast<int32_t*>(defaults->propertyAddress(dx::Name("defaultInfoPosX"))) = 270;
            for (size_t i = 0; i < 40; i++) {
                *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("enumText"), static_cast<int32_t>(i))) = i < values.size() ? values[i] : "";
            }
            *reinterpret_cast<dx::UObject**>(screen->defaultObject->propertyAddress(dx::Name("choices"), index)) = choice;
            if (!dx::config::system().get(videoSection(), key)) {
                dx::config::system().set(videoSection(), key, seed);
            }
        }

        void addEnumChoice(dx::UClass* screen, int index, const char* name, const char* action, const char* help, const char* key, const std::vector<const char*>& values, int fallback)
        {
            addChoice(screen, index, "DeusEx.MenuUIChoiceEnum", name, action, help, key, values, fallback, std::to_string(fallback));
        }

        void addSwitchChoice(dx::UClass* screen, int index, const char* name, const char* action, const char* help, const char* key, bool fallback)
        {
            addChoice(screen, index, "DeusEx.MenuChoice_DetailTextures", name, action, help, key, { "Off", "On" }, fallback ? 1 : 0, fallback ? "True" : "False");
        }

        void addExtraOptions()
        {
            dx::UClass* gameplay = createExtraOptionsScreen("MenuScreenExtraGameplayOptions", "Extra Gameplay Options");
            dx::UClass* screen = createExtraOptionsScreen("MenuScreenExtraGraphicsOptions", "Extra Graphics Options");
            bool trilinear = dx::config::system().get("OpenGLDrv.OpenGLRenderDevice", "UseTrilinear").value_or("False") == "True";
            addEnumChoice(screen, 0, "MenuChoice_Anisotropy", "|&Anisotropic Filtering", "Sharpens textures seen at a steep angle, such as floors in the distance.", "Anisotropy", { "Off", "2x", "4x", "8x", "16x" }, 0);
            addSwitchChoice(screen, 1, "MenuChoice_Trilinear", "|&Trilinear Filtering", "Blends between texture detail levels to remove visible bands on floors and walls.", "UseTrilinear", trilinear);
            addEnumChoice(screen, 2, "MenuChoice_Multisampling", "Multi|&sample AA", "Smooths the edges of world geometry. Higher values cost more performance.", "Multisampling", { "Off", "2x", "4x", "8x" }, 0);
            addSwitchChoice(screen, 3, "MenuChoice_FXAA", "|&FXAA", "Fast edge smoothing of the 3D view that also covers masked textures such as fences.", "FXAA", false);
            addSwitchChoice(screen, 4, "MenuChoice_SmoothLighting", "Smooth |&Lighting", "Filters lightmaps with a bicubic filter to soften blocky shadow edges.", "SmoothLightmaps", false);
            addEnumChoice(screen, 5, "MenuChoice_DetailDistance", "|&Detail Distance", "How far away detail textures stay visible. Normal matches the original game.", "DetailDistance", { "Normal", "Far", "Very Far" }, 0);
            int next = 6;
            if (!browser) {
                addEnumChoice(screen, 6, "MenuChoice_VSync", "|&Vertical Sync", "Waits for the display refresh. Adaptive skips the wait when a frame is late.", "VSync", { "Off", "On", "Adaptive" }, 1);
                addEnumChoice(screen, 7, "MenuChoice_FrameRateLimit", "Frame Rate L|&imit", "Caps the frame rate to save power and reduce heat.", "FrameRateLimit", { "Off", "30", "60", "75", "120", "144", "165", "240" }, 0);
                next = 8;
            }
            addSwitchChoice(screen, next, "MenuChoice_LimitTextureAnimation", "Limit Texture A|&nimation", "Keeps water and fire textures at 60 updates per second. Off matches the original game.", "LimitTextureAnimation", true);
            addEnumChoice(screen, next + 1, "MenuChoice_AmbientOcclusion", "Ambient |&Occlusion", "Adds soft contact shadows under characters and objects. Higher levels are smoother and cost more performance. Off matches the original game.", "AmbientOcclusion", { "Off", "Low", "Medium", "High" }, 0);
#ifdef __vita__
            addEnumChoice(screen, next + 2, "MenuChoice_UIScale", "|&UI Scale", "Size of menus and the HUD. Auto uses 1.25x in-game and 1.13x in menus so nothing clips.", "UIScale", { "Auto", "1.0x", "1.13x", "1.25x", "1.35x", "1.5x" }, 0);
#else
            addEnumChoice(screen, next + 2, "MenuChoice_UIScale", "|&UI Scale", "Size of menus and the HUD. Auto keeps the whole interface on screen. Larger scales can push long conversations and some menus off the screen.", "UIScale", { "Auto", "1x", "2x", "3x", "4x" }, 0);
#endif
            dx::UObject* graphicsDefaults = screen->defaultObject;
            int gap = *reinterpret_cast<int32_t*>(graphicsDefaults->propertyAddress(dx::Name("choiceVerticalGap")));
            int sliderRow = *reinterpret_cast<int32_t*>(graphicsDefaults->propertyAddress(dx::Name("choiceStartY"))) + 8 * gap;
            int32_t& clientHeight = *reinterpret_cast<int32_t*>(graphicsDefaults->propertyAddress(dx::Name("ClientHeight")));
            int extraRows = browser ? 0 : 2;
            dx::deusex::spliceMenuBackground(graphicsDefaults, clientHeight, *reinterpret_cast<int32_t*>(graphicsDefaults->propertyAddress(dx::Name("textureRows"))) * 256);
            dx::deusex::spliceMenuBackground(graphicsDefaults, sliderRow, sliderRow + gap);
            dx::deusex::spliceMenuBackground(graphicsDefaults, sliderRow, sliderRow - gap);
            for (int i = 0; i < extraRows; i++) {
                dx::deusex::spliceMenuBackground(graphicsDefaults, sliderRow + gap, sliderRow);
            }
            clientHeight += extraRows * gap;
            *reinterpret_cast<int32_t*>(graphicsDefaults->propertyAddress(dx::Name("helpPosY"))) += extraRows * gap;
            addPlayerSpeedChoice(gameplay, 0);
            addFixVanillaBugsChoice(gameplay, 1);
            dx::UObject* gameplayDefaults = gameplay->defaultObject;
            dx::deusex::spliceMenuBackground(gameplayDefaults, 91, 343);
            *reinterpret_cast<int32_t*>(gameplayDefaults->propertyAddress(dx::Name("ClientHeight"))) -= 252;
            *reinterpret_cast<int32_t*>(gameplayDefaults->propertyAddress(dx::Name("helpPosY"))) -= 252;
            dx::UObject* settings = dx::objects::findClass("DeusEx.MenuSettings")->defaultObject;
            dx::deusex::insertMenuButton(settings, 3, "Extra Gameplay", gameplay);
            dx::deusex::insertMenuButton(settings, 5, "Extra Graphics", screen);
#ifdef __vita__
            dx::UClass* vita = createExtraOptionsScreen("MenuScreenVitaOptions", "Vita Options");
            addSwitchChoice(vita, 0, "MenuChoice_GyroAim", "|&Gyro Aim", "Use the PS Vita motion sensor (gyroscope) for fine aiming.", "GyroAim", false);
            addEnumChoice(vita, 1, "MenuChoice_GyroSensitivity", "Gyro |&Sensitivity", "Adjusts how fast the camera turns when tilting the PS Vita.", "GyroSensitivity", { "Low", "Normal", "High", "Very High" }, 1);
            dx::UObject* vitaDefaults = vita->defaultObject;
            dx::deusex::spliceMenuBackground(vitaDefaults, 91, 343);
            *reinterpret_cast<int32_t*>(vitaDefaults->propertyAddress(dx::Name("ClientHeight"))) -= 252;
            *reinterpret_cast<int32_t*>(vitaDefaults->propertyAddress(dx::Name("helpPosY"))) -= 252;
            dx::deusex::insertMenuButton(settings, 6, "Vita", vita);
#endif
        }

        void addBotsChoice()
        {
            dx::UClass* choice = dx::objects::createSubclass(dx::objects::findClass("DeusEx.MenuChoice_ServerMode"), dx::Name("MenuChoice_Bots"));
            dx::UObject* defaults = choice->defaultObject;
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("actionText"))) = "|&Bots";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("helpText"))) = "Number of computer controlled players that join the game you host.";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("configSetting"))) = "ini:Engine.Engine.GameEngine Bots";
            *reinterpret_cast<int32_t*>(defaults->propertyAddress(dx::Name("defaultValue"))) = 0;
            for (int i = 0; i <= 8; i++) {
                *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("enumText"), i)) = std::to_string(i);
            }
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("ModeNames"), 0)) = "0";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("ModeNames"), 1)) = "1";
            std::string section = dx::config::system().get("Engine.Engine", "GameEngine").value_or("DeusEx.DeusExGameEngine");
            if (!dx::config::system().get(section, "Bots")) {
                dx::config::system().set(section, "Bots", "0");
            }
            for (const char* screen : { "DeusEx.MenuScreenHostGame", "DeusEx.MenuScreenHostLan", "DeusEx.MenuScreenHostNet" }) {
                dx::UObject* host = dx::objects::findClass(screen)->defaultObject;
                *reinterpret_cast<dx::UObject**>(host->propertyAddress(dx::Name("choices"), 12)) = choice;
                *reinterpret_cast<int32_t*>(host->propertyAddress(dx::Name("ServerMode"))) = 1;
            }
        }

        void addPlayerSpeedChoice(dx::UClass* screen, int index)
        {
            dx::UClass* choice = dx::objects::createSubclass(dx::objects::findClass("DeusEx.MenuUIChoiceSlider"), dx::Name("MenuChoice_PlayerSpeed"));
            *reinterpret_cast<dx::UObject**>(screen->defaultObject->propertyAddress(dx::Name("choices"), index)) = choice;
            dx::UObject* defaults = choice->defaultObject;
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("actionText"))) = "Player Sp|&eed";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("helpText"))) = "Player movement speed in percent of normal speed. Also sets the speed of every player in multiplayer games you host.";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("configSetting"))) = "ini:Engine.Engine.GameEngine PlayerSpeed";
            *reinterpret_cast<int32_t*>(defaults->propertyAddress(dx::Name("numTicks"))) = 16;
            *reinterpret_cast<float*>(defaults->propertyAddress(dx::Name("startValue"))) = 50.0f;
            *reinterpret_cast<float*>(defaults->propertyAddress(dx::Name("endValue"))) = 200.0f;
            *reinterpret_cast<float*>(defaults->propertyAddress(dx::Name("defaultValue"))) = 100.0f;
            std::string section = dx::config::system().get("Engine.Engine", "GameEngine").value_or("DeusEx.DeusExGameEngine");
            if (!dx::config::system().get(section, "PlayerSpeed")) {
                dx::config::system().set(section, "PlayerSpeed", "100");
            }
        }

        void addFixVanillaBugsChoice(dx::UClass* screen, int index)
        {
            dx::UClass* choice = dx::objects::createSubclass(dx::objects::findClass("DeusEx.MenuChoice_DetailTextures"), dx::Name("MenuChoice_FixVanillaBugs"));
            *reinterpret_cast<dx::UObject**>(screen->defaultObject->propertyAddress(dx::Name("choices"), index)) = choice;
            dx::UObject* defaults = choice->defaultObject;
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("actionText"))) = "Fix |&Vanilla Bugs";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("helpText"))) = "Fixes bugs of the original game, such as stunned or gassed enemies attacking as soon as they are hit. Off matches the original game.";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("configSetting"))) = "ini:Engine.Engine.GameEngine FixVanillaBugs";
            *reinterpret_cast<int32_t*>(defaults->propertyAddress(dx::Name("defaultValue"))) = 1;
            std::string section = dx::config::system().get("Engine.Engine", "GameEngine").value_or("DeusEx.DeusExGameEngine");
            if (!dx::config::system().get(section, "FixVanillaBugs")) {
                dx::config::system().set(section, "FixVanillaBugs", "True");
            }
        }

        void applyPlayerSpeed()
        {
            std::string section = dx::config::system().get("Engine.Engine", "GameEngine").value_or("DeusEx.DeusExGameEngine");
            float speed = static_cast<float>(std::atof(dx::config::system().get(section, "PlayerSpeed").value_or("100").c_str())) / 100.0f;
            if (speed == appliedPlayerSpeed) {
                return;
            }
            appliedPlayerSpeed = speed;
            dx::UClass* playerPawn = dx::objects::findClass("Engine.PlayerPawn");
            for (dx::UObject* object : dx::objects::all()) {
                dx::UClass* cls = dx::cast<dx::UClass>(object);
                if (!cls || !cls->defaultObject || !cls->isChildOf(playerPawn)) {
                    continue;
                }
                float* ground = reinterpret_cast<float*>(cls->defaultObject->propertyAddress(dx::Name("GroundSpeed")));
                float* water = reinterpret_cast<float*>(cls->defaultObject->propertyAddress(dx::Name("WaterSpeed")));
                const std::pair<float, float>& base = basePlayerSpeeds.try_emplace(cls, *ground, *water).first->second;
                *ground = base.first * speed;
                *water = base.second * speed;
            }
        }

        void applyRenderOptions()
        {
            dx::RenderOptions render;
#ifdef __vita__
            render.anisotropy = 1.0f;
            render.trilinear = false;
            render.multisample = 0;
            render.fxaa = false;
            render.smoothLightmaps = false;
            render.detailDistance = 380.0f;
            render.textureRate = 30.0f;
            render.ambientOcclusion = dx::OcclusionQuality::Off;
            renderer->setOptions(render);
            const float vitaUiScales[] = { 0.0f, 1.0f, 544.0f / 480.0f, 1.25f, 1.35f, 1.5f };
            int uiScaleIdx = std::clamp(videoSetting("UIScale", 0), 0, 5);
            dx::extension::setUIScale(vitaUiScales[uiScaleIdx]);
            vitaGyroEnabled = videoSetting("GyroAim", 0) != 0;
            const float vitaGyroSensTable[] = { 0.6f, 1.0f, 1.5f, 2.1f };
            int gyroSensIdx = std::clamp(videoSetting("GyroSensitivity", 1), 0, 3);
            vitaGyroSens = vitaGyroSensTable[gyroSensIdx];
            return;
#else
            render.anisotropy = static_cast<float>(1 << std::clamp(videoSetting("Anisotropy", 0), 0, 4));
            render.trilinear = videoSetting("UseTrilinear", 0) != 0;
            int multisample = std::clamp(videoSetting("Multisampling", 0), 0, 3);
            render.multisample = multisample > 0 ? 1 << multisample : 0;
            render.fxaa = videoSetting("FXAA", 0) != 0;
            render.smoothLightmaps = videoSetting("SmoothLightmaps", 0) != 0;
            const float detailDistances[] = { 380.0f, 1024.0f, 2048.0f };
            render.detailDistance = detailDistances[std::clamp(videoSetting("DetailDistance", 0), 0, 2)];
            render.textureRate = videoSetting("LimitTextureAnimation", 1) != 0 ? 60.0f : 0.0f;
            render.ambientOcclusion = static_cast<dx::OcclusionQuality>(std::clamp(videoSetting("AmbientOcclusion", 0), 0, 3));
            renderer->setOptions(render);
            float uiScale = static_cast<float>(std::atof(dx::config::system().get(videoSection(), "UIScale").value_or("0").c_str()));
            dx::extension::setUIScale(std::max(uiScale, 0.0f));
            if (browser || options.frames >= 0) {
                return;
            }
            int vsync = std::clamp(videoSetting("VSync", 1), 0, 2);
            if (vsync != appliedVSync) {
                appliedVSync = vsync;
                if (vsync != 2 || SDL_GL_SetSwapInterval(-1) != 0) {
                    SDL_GL_SetSwapInterval(std::min(vsync, 1));
                }
            }
#endif
        }

        void limitFrameRate()
        {
            const int limits[] = { 0, 30, 60, 75, 120, 144, 165, 240 };
            int limit = limits[std::clamp(videoSetting("FrameRateLimit", 0), 0, 7)];
            if (browser || limit == 0 || options.frames >= 0) {
                return;
            }
            uint64_t frequency = SDL_GetPerformanceFrequency();
            uint64_t deadline = frameDeadline + frequency / static_cast<uint64_t>(limit);
            uint64_t now = SDL_GetPerformanceCounter();
            if (now >= deadline) {
                frameDeadline = now;
                return;
            }
            while (now < deadline) {
                uint64_t remaining = (deadline - now) * 1000 / frequency;
                if (remaining > 1) {
                    SDL_Delay(static_cast<uint32_t>(remaining - 1));
                }
                now = SDL_GetPerformanceCounter();
            }
            frameDeadline = deadline;
        }

        void addFieldOfViewChoice()
        {
            dx::UClass* screen = dx::objects::findClass("DeusEx.MenuScreenDisplay");
            dx::UClass* choice = dx::objects::createSubclass(dx::objects::findClass("DeusEx.MenuUIChoiceEnum"), dx::Name("MenuChoice_FieldOfView"));
            *reinterpret_cast<dx::UObject**>(screen->defaultObject->propertyAddress(dx::Name("choices"), 2)) = choice;
            dx::UObject* defaults = choice->defaultObject;
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("actionText"))) = "Field of |&View";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("helpText"))) = "Horizontal field of view on a 4:3 screen. Wider screens show more at the sides.";
            *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("configSetting"))) = "ini:Engine.Engine.ViewportManager FieldOfViewIndex";
            *reinterpret_cast<int32_t*>(defaults->propertyAddress(dx::Name("defaultValue"))) = 3;
            *reinterpret_cast<int32_t*>(defaults->propertyAddress(dx::Name("defaultInfoWidth"))) = 98;
            for (int i = 0; i <= 12; i++) {
                *reinterpret_cast<std::string*>(defaults->propertyAddress(dx::Name("enumText"), i)) = std::to_string(60 + 5 * i);
            }
            if (!dx::config::system().get(videoSection(), "FieldOfViewIndex")) {
                dx::config::system().set(videoSection(), "FieldOfViewIndex", "3");
            }
        }

        bool start()
        {
#ifdef __vita__
            std::string rootPath = dx::config::findGameRoot(DEUSEX_GAME_DATA).string();
            vitaLog("Game::start: root=%s\n", rootPath.c_str());
#ifdef DX_VITA_GXM
            dx::gxm::presentLoadingScreen("INITIALIZING ENGINE", "LOADING CORE PACKAGES...", 0.15f);
#endif
            dx::engine::initialize(rootPath);
            vitaLog("Game::start: engine::initialize ok\n");
            vitaLogMem("after engine::initialize");
#ifdef DX_VITA_GXM
            dx::gxm::presentLoadingScreen("INITIALIZING ENGINE", "LOADING AUDIO & RENDERER...", 0.65f);
#endif
            dx::audio::initialize();
            vitaLog("Game::start: audio::initialize ok\n");
            dx::audio::setLightRandom(dx::lightRandomBase);
            renderer = std::make_unique<dx::SceneRenderer>();
            vitaLog("Game::start: SceneRenderer ok\n");
#else
            dx::engine::initialize(dx::config::findGameRoot(DEUSEX_GAME_DATA).string());
            dx::audio::initialize();
            dx::audio::setLightRandom(dx::lightRandomBase);
            renderer = std::make_unique<dx::SceneRenderer>();
#endif
            renderer->iteratorHook = [this](dx::UObject* actor, const std::function<void(dx::UObject*)>& emit) {
                return world && dx::deusex::renderIterate(*world, actor, emit);
            };
            dx::console::openMapHook = [this](const std::string& url, int32_t travelType) {
                pendingMap = url;
                pendingTravelType = travelType;
            };
            dx::console::quitHook = [this]() {
                running = false;
            };
            dx::console::currentResHook = [this]() {
#ifdef DX_VITA_GXM
                return std::to_string(dx::gxm::sceneWidth()) + "x" + std::to_string(dx::gxm::sceneHeight());
#else
                int width = 0;
                int height = 0;
                getWindowSize(window, &width, &height);
                return std::to_string(width) + "x" + std::to_string(height);
#endif
            };
            dx::console::resolutionsHook = [this]() {
                return availableResolutions();
            };
            dx::console::setResHook = [this](int width, int height) {
#ifdef DX_VITA_GXM
                dx::gxm::VitaRenderThread::waitIdle();
                dx::gxm::setSceneResolution(width, height);
                saveVideoMode(true, dx::gxm::sceneWidth(), dx::gxm::sceneHeight());
#elif defined(__vita__)
                static_cast<void>(width);
                static_cast<void>(height);
#else
                bool fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
                applyVideoMode(fullscreen, width, height);
                saveVideoMode(fullscreen, width, height);
#endif
            };
            dx::console::toggleFullscreenHook = [this]() {
#ifdef __vita__
                return;
#else
                bool fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) == 0;
                int width = videoSetting(fullscreen ? "FullscreenViewportX" : "WindowedViewportX", 640);
                int height = videoSetting(fullscreen ? "FullscreenViewportY" : "WindowedViewportY", 480);
                applyVideoMode(fullscreen, width, height);
                saveVideoMode(fullscreen, width, height);
#endif
            };
            dx::console::screenshotHook = [this]() {
                std::filesystem::path directory = dx::config::system().path.parent_path() / "Screenshots";
                std::filesystem::create_directories(directory);
                int index = 0;
                std::filesystem::path file;
                do {
                    char name[32];
                    std::snprintf(name, sizeof(name), "Shot%04d.bmp", index++);
                    file = directory / name;
                } while (std::filesystem::exists(file));
                pendingShot = file.string();
            };
            dx::console::applyAudioSettings();
#ifdef DX_VITA_GXM
            {
                int savedW = videoSetting("FullscreenViewportX", 720);
                int savedH = videoSetting("FullscreenViewportY", 408);
                if ((savedW == 960 && savedH == 544) || (savedW == 720 && savedH == 408) || (savedW == 640 && savedH == 368)) {
                    dx::gxm::setSceneResolution(savedW, savedH);
                } else {
                    dx::gxm::setSceneResolution(720, 408);
                }
            }
#endif
            if (options.frames < 0 && !options.sizeGiven) {
                bool fullscreen = videoSetting("StartupFullscreen", 0) != 0;
                applyVideoMode(fullscreen, videoSetting(fullscreen ? "FullscreenViewportX" : "WindowedViewportX", options.width), videoSetting(fullscreen ? "FullscreenViewportY" : "WindowedViewportY", options.height));
            }
            dx::CanvasHooks& hooks = dx::canvasHooks();
            hooks.target = &renderer->canvas();
            hooks.drawActor = [this](dx::UObject* actor, bool clearZ) {
#ifdef DX_VITA_GXM
                if (vitaDeferOverlays) {
                    vitaDeferredOverlays.push_back({ actor, viewLocation, viewRotation, viewFov, clearZ });
                    return;
                }
#else
                static_cast<void>(clearZ);
#endif
                renderer->drawActorOverlay(actor, viewLocation, viewRotation, viewFov, true);
            };
            hooks.clipboardCopy = [](const std::string& text) {
                SDL_SetClipboardText(text.c_str());
            };
            hooks.clipboardPaste = []() {
                char* text = SDL_GetClipboardText();
                std::string result = text ? text : "";
                SDL_free(text);
                return result;
            };
            hooks.snapshot = [this](int width, int height) {
                return captureScene(width, height);
            };
            dx::extension::setFrameCanvas(&renderer->canvas());
            dx::extension::setProjector([this](const dx::Vector& location, float& pixelX, float& pixelY) {
                return project(location, pixelX, pixelY);
            });
            dx::extension::setActorDrawer([this](dx::Canvas2D&, const dx::extension::ActorDrawRequest& request) {
                if (request.actor) {
#ifdef DX_VITA_GXM
                    renderer->canvas().endDeferredFrame();
                    dx::gxm::VitaRenderThread::runSync([&]() {
                        renderer->canvas().replayDeferredFrame();
                        renderer->drawActorOverlay(request.actor, viewLocation, viewRotation, viewFov, request.clearZ);
                    });
                    renderer->canvas().beginDeferredFrame();
#else
                    renderer->drawActorOverlay(request.actor, viewLocation, viewRotation, viewFov, request.clearZ);
#endif
                }
            });
            dx::extension::setViewportDrawer([this](dx::Canvas2D&, const dx::extension::ViewportRequest& request) {
                if (!world || !world->level) {
                    return;
                }
                dx::UObject* hidden = request.showActor ? nullptr : request.originActor;
                int x = static_cast<int>(std::lround(request.x));
                int y = static_cast<int>(std::lround(request.y));
                int width = static_cast<int>(std::lround(request.width));
                int height = static_cast<int>(std::lround(request.height));
#ifdef DX_VITA_GXM
                renderer->canvas().endDeferredFrame();
                dx::gxm::VitaRenderThread::runSync([&]() {
                    renderer->canvas().replayDeferredFrame();
                    renderer->drawSceneRect(world->level, world->actors, request.location, request.rotation, request.fov, hidden, x, y, width, height);
                });
                renderer->canvas().beginDeferredFrame();
#else
                renderer->drawSceneRect(world->level, world->actors, request.location, request.rotation, request.fov, hidden, x, y, width, height);
#endif
            });
#ifdef __vita__
            // Skip eager loadDeusExClasses() on Vita: saves ~6s at boot and ~50MB RAM; classes load on demand.
            addFieldOfViewChoice();
            addExtraOptions();
#else
            loadDeusExClasses();
            addFieldOfViewChoice();
            addExtraOptions();
            addBotsChoice();
#endif
            std::string map = options.map;
            std::filesystem::path mapFile = map;
            if (mapFile.has_parent_path() && std::filesystem::is_regular_file(mapFile)) {
                map = mapFile.stem().string();
                dx::objects::loadPackageFile(dx::Name(map), mapFile, false);
            }
            if (map.empty()) {
                auto local = dx::config::system().get("URL", "LocalMap");
                map = local ? *local : "DX.dx";
            }
#ifdef __vita__
            vitaLog("Game::start: opening map %s\n", map.c_str());
#endif
            return openMap(map);
        }

        bool project(const dx::Vector& location, float& pixelX, float& pixelY)
        {
            dx::Coords axes = dx::rotationAxes(viewRotation);
            dx::Vector delta = location - viewLocation;
            float forward = delta.dot(axes.xAxis);
            if (forward <= 1.0f) {
                return false;
            }
            float right = delta.dot(axes.yAxis);
            float up = delta.dot(axes.zAxis);
            float halfWidth = static_cast<float>(frameWidth) * 0.5f;
            float halfHeight = static_cast<float>(frameHeight) * 0.5f;
            float scale = halfWidth / std::tan(viewFov * dx::Pi / 360.0f);
            pixelX = halfWidth + right / forward * scale;
            pixelY = halfHeight - up / forward * scale;
            return true;
        }

        void closeNetwork()
        {
            driver.reset();
            transport.reset();
        }

        bool connect(const std::string& url)
        {
            closeNetwork();
            size_t mark = url.find_first_of("?/");
            transport = connectTo(url.substr(0, mark));
            if (!transport) {
                std::fprintf(stderr, "cannot connect to %s\n", url.c_str());
                return false;
            }
            driver = std::make_unique<dx::net::Driver>(*transport, false);
            joinOptions = joinOptionsFor(url);
            return true;
        }

        void pollNetwork(float delta)
        {
            if (!driver) {
                return;
            }
            driver->tick(delta);
            if (driver->closed) {
                std::string reason = driver->failure;
                std::fprintf(stderr, "disconnected: %s\n", reason.c_str());
                bool inGame = world && world->netMode == dx::NM_Client;
                closeNetwork();
                if (inGame || !world) {
                    openMap(dx::config::system().get("URL", "LocalMap").value_or("DX.dx"));
                }
                dx::UObject* player = world ? world->player() : nullptr;
                if (player) {
                    dx::vm::Call(player, dx::Name("ClientMessage")).s(reason).run();
                    dx::console::execute(player, "ShowMainMenu");
                }
                return;
            }
            if (!driver->welcomeUrl.empty()) {
                std::string url = driver->welcomeUrl;
                driver->welcomeUrl.clear();
                openMap(url, false, dx::NM_Client);
            }
        }

        bool openMap(const std::string& url, bool carryItems = false, uint8_t netMode = dx::NM_Standalone)
        {
            if (netMode == dx::NM_Standalone && isServerAddress(url)) {
                return connect(url);
            }
            if (netMode == dx::NM_Standalone && hasOption(url, "listen")) {
                netMode = dx::NM_ListenServer;
            }
            if (netMode == dx::NM_Standalone || (netMode == dx::NM_ListenServer && !(driver && driver->server))) {
                closeNetwork();
            }
            if (netMode == dx::NM_ListenServer && !driver) {
                transport = listenOn(listenPort(options));
                if (transport) {
                    driver = std::make_unique<dx::net::Driver>(*transport, true);
                } else {
                    std::fprintf(stderr, "cannot listen on port %d\n", listenPort(options));
                    netMode = dx::NM_Standalone;
                }
            }
            std::vector<dx::TravelActor> travel;
            std::vector<std::pair<std::string, std::string>> travelInfo;
            if (carryItems && world) {
                travel = world->collectTravel();
                dx::UObject* player = world->player();
                if (player) {
                    dx::UObject* replication = dx::pawn::PlayerReplicationInfo(player);
                    std::string key = replication ? dx::playerreplicationinfo::PlayerName(replication) : std::string("Player");
                    travelInfo.emplace_back(key, world->travelString(player));
                }
            }
            std::string target = url;
            if (world && !target.empty() && target[0] == '?') {
                target = world->url.substr(0, world->url.find('?')) + target;
            }
            int32_t loadIndex = 0;
            bool loading = dx::savegame::loadRequested(target, loadIndex);
            if (loading) {
                std::string map;
                if (!dx::savegame::prepareLoad(loadIndex, map)) {
                    std::fprintf(stderr, "cannot load saved game %d\n", loadIndex);
#ifdef __vita__
                    vitaLog("openMap: prepareLoad(%d) FAILED (map='%s')\n", loadIndex, map.c_str());
#endif
                    dx::World::releaseTravel(travel);
                    return false;
                }
                target = map + "?loadgame=" + std::to_string(loadIndex);
            } else if (world && world->netMode == dx::NM_Standalone) {
                dx::savegame::storeDepartingLevel(*world, target);
            }
#ifdef DX_VITA_GXM
            std::string loadScreenTitle;
            bool isMenuMap = false;
            {
                std::string mapName = dx::savegame::mapBaseName(target);
                std::string lowerMap = mapName;
                for (char& ch : lowerMap) {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
                isMenuMap = (lowerMap == "dx" || lowerMap == "dxonly");
                if (isMenuMap) {
                    loadScreenTitle = "LOADING MAIN MENU";
                } else if (loading) {
                    loadScreenTitle = "LOADING SAVE GAME";
                } else {
                    std::string pretty = mapName;
                    for (char& ch : pretty) {
                        if (ch == '_') {
                            ch = ' ';
                        } else {
                            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                        }
                    }
                    if (pretty.size() > 28) {
                        pretty.resize(28);
                    }
                    loadScreenTitle = pretty.empty() ? "LOADING LEVEL" : ("LOADING " + pretty);
                }
                dx::gxm::VitaRenderThread::waitIdle();
                dx::gxm::presentLoadingScreen(loadScreenTitle.c_str(),
                    isMenuMap ? "PREPARING INTERFACE..." : "LOADING LEVEL DATA...",
                    isMenuMap ? 0.80f : 0.15f);
            }
#endif
#ifdef DX_VITA_GXM
            dx::gxm::VitaRenderThread::waitIdle();
#endif
            if ((loading || world) && netMode == dx::NM_Standalone) {
                dx::savegame::selectLevel(target);
            }
            dx::extension::reset();
            renderer->flushLevel();
            std::vector<std::pair<std::string, std::string>> previousTravelInfo;
            if (world && world->level) {
                previousTravelInfo = world->level->travelInfo;
            }
            dx::Name oldLevelPkg;
            if (world && world->level) {
                oldLevelPkg = world->level->outermost()->name;
            }
            if (driver) {
                driver->setWorld(nullptr);
            }
            world.reset();
            canvasObject = nullptr;
#ifdef __vita__
            dx::audio::clearCaches();
#endif
            if (!oldLevelPkg.none()) {
#ifdef __vita__
                dx::World::preserveTravelObjects(travel, oldLevelPkg);
#endif
                dx::objects::unloadPackage(oldLevelPkg);
            }
#ifdef __vita__
            {
                size_t evictedBytes = 0;
                size_t reclaimedTransient = 0;
                dx::UObject* transientPkg = dx::objects::packageObject(dx::Name("Transient"));
                for (dx::UObject* obj : dx::objects::all()) {
                    if (!obj) {
                        continue;
                    }
                    if (obj->destroyed && obj->data && obj->outermost() == transientPkg) {
                        if (obj->cls) {
                            reclaimedTransient += obj->cls->size;
                            obj->cls->destroyValue(obj->data);
                        }
                        delete[] obj->data;
                        obj->data = nullptr;
                        obj->stateFrame.reset();
                        continue;
                    }
                    if (auto* snd = dx::cast<dx::USound>(obj)) {
                        if (snd->lazyPackage && !snd->bytes.empty()) {
                            evictedBytes += snd->bytes.size();
                            snd->bytes.clear();
                            snd->bytes.shrink_to_fit();
                        }
                    } else if (auto* mus = dx::cast<dx::UMusic>(obj)) {
                        if (mus->lazyPackage && !mus->bytes.empty()) {
                            evictedBytes += mus->bytes.size();
                            mus->bytes.clear();
                            mus->bytes.shrink_to_fit();
                        }
                    } else if (auto* tex = dx::cast<dx::UTexture>(obj)) {
                        for (auto& m : tex->mips) {
                            if (m.lazyPackage && !m.data.empty()) {
                                evictedBytes += m.data.size();
                                m.data.clear();
                                m.data.shrink_to_fit();
                            }
                        }
                        for (auto& m : tex->compressedMips) {
                            if (m.lazyPackage && !m.data.empty()) {
                                evictedBytes += m.data.size();
                                m.data.clear();
                                m.data.shrink_to_fit();
                            }
                        }
                    }
                }
                vitaLog("openMap: evicted %.1fMB lazy resource data, reclaimed %.1fMB transient data\n",
                    evictedBytes / (1024.0 * 1024.0), reclaimedTransient / (1024.0 * 1024.0));
            }
            vitaLogMem("after unloadPackage");
#endif
            world = std::make_unique<dx::World>();
            world->netMode = netMode;
            world->netPort = netMode == dx::NM_ListenServer ? listenPort(options) : 0;
            if (driver) {
                driver->setWorld(world.get());
            }
            world->incomingTravel = std::move(travel);
            if (!loading) {
                bool restart = target.find("?restart") != std::string::npos || target.find("?RESTART") != std::string::npos;
                if (restart) {
                    travelInfo = previousTravelInfo;
                }
                world->arrivalTravelInfo = std::move(travelInfo);
                world->replaceTravelInfo = true;
            }
            world->inputHook = [](dx::UObject* player, float delta) {
                dx::console::readInput(player, delta);
            };
#ifdef __vita__
            vitaLog("openMap: calling world->loadMap(%s)\n", target.c_str());
#endif
            if (!world->loadMap(target)) {
#ifdef __vita__
                vitaLog("openMap: world->loadMap FAILED for '%s'\n", target.c_str());
#endif
                world.reset();
                std::string fallback = dx::config::system().get("URL", "LocalMap").value_or("DX.dx");
                if (target != fallback) {
                    return openMap(fallback);
                }
                return false;
            }
#ifdef __vita__
            vitaLog("openMap: world->loadMap OK (%u actors)\n", static_cast<unsigned>(world->actors.size()));
#ifdef DX_VITA_GXM
            dx::gxm::presentLoadingScreen(loadScreenTitle.c_str(),
                isMenuMap ? "STARTING MENU..." : "PREWARMING ASSETS & AUDIO...",
                isMenuMap ? 0.92f : 0.55f);
#endif
            if (world->actors.size() < 256) {
                renderer->prewarmTextures(world->actors);
            }
            renderer->prewarmWeaponOverlays(world->actors, world->localPlayer);
            // Preload mission ConAudio package metadata during map load to avoid 1.1s in-game voice stutter
            {
                std::string mapBase = target;
                size_t q = mapBase.find('?');
                if (q != std::string::npos) {
                    mapBase.resize(q);
                }
                size_t slash = mapBase.find_last_of("/\\");
                if (slash != std::string::npos) {
                    mapBase = mapBase.substr(slash + 1);
                }
                if (mapBase.size() >= 3 && std::isdigit(static_cast<unsigned char>(mapBase[0])) && std::isdigit(static_cast<unsigned char>(mapBase[1])) && mapBase[2] == '_') {
                    std::string missionNum = mapBase.substr(0, 2);
                    std::string pkgName = "DeusExConAudioMission" + missionNum;
                    if (dx::Linker* conLinker = dx::objects::loadPackage(dx::Name(pkgName))) {
                        int32_t ref = conLinker->findExport(dx::Name("ConAudioList_Mission" + missionNum), dx::Name("ConAudioList"), "*");
                        if (ref != 0) {
                            if (dx::UObject* listObj = conLinker->object(ref)) {
                                dx::objects::ensureLoaded(listObj);
                            }
                        }
                        vitaLog("openMap: preloaded %s\n", pkgName.c_str());
                    }
                    // Preload AI combat bark audio list once so first enemy combat speech doesn't freeze for ~1.2s
                    static bool preloadedAIBarks = false;
                    if (!preloadedAIBarks) {
                        preloadedAIBarks = true;
                        if (dx::Linker* barkLinker = dx::objects::loadPackage(dx::Name("DeusExConAudioAIBarks"))) {
                            int32_t ref = barkLinker->findExport(dx::Name("ConAudioList_AIBarks"), dx::Name("ConAudioList"), "*");
                            if (ref != 0) {
                                if (dx::UObject* listObj = barkLinker->object(ref)) {
                                    dx::objects::ensureLoaded(listObj);
                                }
                            }
                            vitaLog("openMap: preloaded DeusExConAudioAIBarks (ref=%d)\n", ref);
                        }
                    }
                    // Preload common combat explosion/gib classes once so the first GEP/explosion kill doesn't stall on SD I/O
                    static bool preloadedCombatFx = false;
                    if (!preloadedCombatFx) {
                        preloadedCombatFx = true;
                        const char* fxClasses[] = {
                            "DeusEx.FleshFragment", "DeusEx.MetalFragment", "DeusEx.WoodFragment",
                            "DeusEx.Rockchip", "DeusEx.ExplosionLight", "DeusEx.ShockRing",
                            "DeusEx.Fireball", "DeusEx.SmokeTrail", "DeusEx.BloodSpurt",
                            "DeusEx.BloodDrop", "DeusEx.BloodPool", "DeusEx.ScorchMark"
                        };
                        for (const char* clsName : fxClasses) {
                            if (dx::UClass* cls = dx::objects::findClass(clsName)) {
                                dx::objects::ensureLoaded(cls);
                            }
                        }
                        dx::objects::flushLoads();
                    }
                }
            }
            vitaLogMem("after loadMap");
            vitaLogFlush();
#endif
            if (loading) {
                std::string restoredUrl = world->level->url;
                std::string restoredMap = dx::savegame::mapBaseName(restoredUrl);
                std::string lowerRestored = restoredMap;
                for (char& ch : lowerRestored) {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
                if (restoredMap.empty() || lowerRestored == "index") {
                    std::string targetMap = dx::savegame::mapBaseName(target);
                    size_t q = restoredUrl.find('?');
                    world->url = q != std::string::npos ? (targetMap + restoredUrl.substr(q)) : targetMap;
                } else {
                    world->url = restoredUrl;
                }
            }
            dx::console::resetInput(world->player());
            if (netMode == dx::NM_Client) {
                driver->join(joinOptions);
            }
#ifdef DX_VITA_GXM
            if (!isMenuMap) {
                dx::gxm::presentLoadingScreen(loadScreenTitle.c_str(), "BUILDING LIGHTMAPS & GEOMETRY...", 0.85f);
                renderer->prepareLevel(world->level, world->actors);
            }
#endif
            return true;
        }

        dx::UObject* canvas(int width, int height)
        {
            if (!canvasObject) {
                canvasObject = dx::objects::newObject(dx::engineClasses().canvas, dx::objects::packageObject(dx::Name("Transient")), dx::Name("Canvas0"), 0);
                dx::canvas::Viewport(canvasObject) = world->viewport;
            }
            dx::vm::event(canvasObject, dx::Name("Reset"));
            dx::canvas::SizeX(canvasObject) = width;
            dx::canvas::SizeY(canvasObject) = height;
            dx::canvas::ClipX(canvasObject) = static_cast<float>(width);
            dx::canvas::ClipY(canvasObject) = static_cast<float>(height);
            return canvasObject;
        }

        dx::UObject* scriptConsole()
        {
            if (!world || !world->viewport || !world->player()) {
                return nullptr;
            }
            return dx::player::Console(world->viewport);
        }

        bool consoleKeyEvent(uint8_t key, uint8_t action, float delta)
        {
            dx::UObject* console = scriptConsole();
            if (!console) {
                return false;
            }
            dx::vm::Call call(console, dx::Name("KeyEvent"));
            if (!call.valid()) {
                return false;
            }
            call.byte(key).byte(action).f(delta).run();
            return call.returnValue() && *reinterpret_cast<uint32_t*>(call.returnValue());
        }

        void charEvent(char c)
        {
            dx::UObject* console = scriptConsole();
            if (console) {
                dx::vm::Call call(console, dx::Name("KeyType"));
                if (call.valid()) {
                    call.byte(static_cast<uint8_t>(c)).run();
                    if (call.returnValue() && *reinterpret_cast<uint32_t*>(call.returnValue())) {
                        return;
                    }
                }
            }
            dx::extension::charEvent(c);
        }

        void handleKey(uint8_t key, bool pressed)
        {
            if (key == dx::IK_None) {
                return;
            }
            uint8_t action = pressed ? dx::IST_Press : dx::IST_Release;
            if (consoleKeyEvent(key, action, 0)) {
                return;
            }
            if (dx::extension::keyEvent(key, action, 0)) {
                if (!pressed) {
                    dx::console::key(key, action, 0);
                }
                return;
            }
            dx::console::key(key, action, 0);
        }

#ifdef __vita__
        struct VitaWheelEntry {
            int slot = 0; // beltPos (1..9, 0=PutAway) or aug HotKeyNum
            std::string label;
            bool active = false;
            dx::UObject* obj = nullptr;
        };

        void openVitaIme(const std::string& initialText, const std::string& title)
        {
            if (vitaImeActive) {
                return;
            }
            auto toUtf16 = [](const std::string& src, SceWChar16* dst, size_t maxLen) {
                size_t n = std::min(src.size(), maxLen - 1);
                for (size_t i = 0; i < n; i++) {
                    dst[i] = static_cast<SceWChar16>(static_cast<unsigned char>(src[i]));
                }
                dst[n] = 0;
            };
            toUtf16(title, vitaImeTitle, sizeof(vitaImeTitle) / sizeof(vitaImeTitle[0]));
            toUtf16(initialText, vitaImeInitial, sizeof(vitaImeInitial) / sizeof(vitaImeInitial[0]));
            std::memset(vitaImeResult, 0, sizeof(vitaImeResult));
            SceImeDialogParam param;
            sceImeDialogParamInit(&param);
            param.supportedLanguages = 0x0001FFFF;
            param.languagesForced = SCE_TRUE;
            param.type = SCE_IME_TYPE_BASIC_LATIN;
            param.title = vitaImeTitle;
            param.maxTextLength = 64;
            param.initialText = vitaImeInitial;
            param.inputTextBuffer = vitaImeResult;
            if (sceImeDialogInit(&param) >= 0) {
                vitaImeActive = true;
            }
        }

        void pollVitaIme()
        {
            if (!vitaImeActive) {
                return;
            }
            SceCommonDialogStatus status = sceImeDialogGetStatus();
            if (status == SCE_COMMON_DIALOG_STATUS_FINISHED) {
                SceImeDialogResult result {};
                sceImeDialogGetResult(&result);
                if (result.button == SCE_IME_DIALOG_BUTTON_ENTER) {
                    std::string text;
                    for (size_t i = 0; i < (sizeof(vitaImeResult) / sizeof(vitaImeResult[0])) && vitaImeResult[i] != 0; i++) {
                        uint16_t ch = vitaImeResult[i];
                        if (ch >= 32 && ch < 127) {
                            text.push_back(static_cast<char>(ch));
                        }
                    }
                    dx::extension::setFocusedEditText(text);
                }
                sceImeDialogTerm();
                vitaImeActive = false;
            }
        }

        std::vector<VitaWheelEntry> collectBeltEntries(dx::UObject* player)
        {
            std::vector<VitaWheelEntry> entries;
            if (!player || player->destroyed || !player->data) {
                return entries;
            }
            for (dx::UObject* inv = dx::actor::Inventory(player); inv && !inv->destroyed; inv = dx::actor::Inventory(inv)) {
                if (!inv->data) {
                    continue;
                }
                if (dx::inventory::bInObjectBelt(inv)) {
                    int pos = dx::inventory::beltPos(inv);
                    if (pos >= 1 && pos <= 9) {
                        std::string desc = dx::inventory::beltDescription(inv);
                        if (desc.empty()) {
                            desc = inv->cls ? inv->cls->name.str() : "Item";
                        }
                        bool inHand = (dx::deusexplayer::inHand(player) == inv);
                        entries.push_back({ pos, desc, inHand });
                    }
                }
            }
            std::sort(entries.begin(), entries.end(), [](const VitaWheelEntry& a, const VitaWheelEntry& b) {
                return a.slot < b.slot;
            });
            if (entries.size() < 8) {
                entries.push_back({ 0, "Put Away", dx::deusexplayer::inHand(player) == nullptr });
            }
            return entries;
        }

        static bool readBoolProp(dx::UObject* obj, const char* name)
        {
            if (!obj || !obj->cls || !obj->data) {
                return false;
            }
            uint8_t* addr = obj->propertyAddress(dx::Name(name));
            return addr && (*reinterpret_cast<uint32_t*>(addr) != 0);
        }

        std::vector<VitaWheelEntry> collectAugEntries(dx::UObject* player)
        {
            std::vector<VitaWheelEntry> entries;
            if (!player || player->destroyed || !player->data) {
                return entries;
            }
            dx::UObject* augSys = dx::deusexplayer::AugmentationSystem(player);
            if (!augSys || augSys->destroyed || !augSys->data) {
                return entries;
            }
            uint8_t* firstAddr = augSys->propertyAddress(dx::Name("FirstAug"));
            if (!firstAddr) {
                return entries;
            }
            for (dx::UObject* aug = *reinterpret_cast<dx::UObject**>(firstAddr); aug && !aug->destroyed && aug->data;) {
                bool hasIt = readBoolProp(aug, "bHasIt");
                bool alwaysActive = readBoolProp(aug, "bAlwaysActive");
                bool isActive = readBoolProp(aug, "bIsActive");
                uint8_t* hotKeyAddr = aug->propertyAddress(dx::Name("HotKeyNum"));
                uint8_t* nameAddr = aug->propertyAddress(dx::Name("AugmentationName"));
                uint8_t* nextAddr = aug->propertyAddress(dx::Name("next"));
                int hotKey = hotKeyAddr ? *reinterpret_cast<int32_t*>(hotKeyAddr) : -1;
                if (hasIt && !alwaysActive) {
                    std::string label = nameAddr ? *reinterpret_cast<std::string*>(nameAddr) : (aug->cls ? aug->cls->name.str() : "Aug");
                    entries.push_back({ hotKey, label, isActive, aug });
                }
                aug = nextAddr ? *reinterpret_cast<dx::UObject**>(nextAddr) : nullptr;
            }
            std::sort(entries.begin(), entries.end(), [](const VitaWheelEntry& a, const VitaWheelEntry& b) {
                return a.slot < b.slot;
            });
            return entries;
        }

        void triggerBeltSlot(dx::UObject* player, int beltPos)
        {
            if (beltPos <= 0) {
                if (player && !player->destroyed) {
                    dx::vm::Call(player, dx::Name("PutInHand")).obj(nullptr).run();
                }
                return;
            }
            if (beltPos >= 1 && beltPos <= 9) {
                uint8_t key = static_cast<uint8_t>(dx::IK_0 + beltPos);
                handleKey(key, true);
                handleKey(key, false);
            }
        }

        void triggerAugEntry(dx::UObject* player, const VitaWheelEntry& entry)
        {
            if (!player || player->destroyed || !player->data) {
                return;
            }
            bool wasActive = entry.obj ? readBoolProp(entry.obj, "bIsActive") : entry.active;
            dx::UObject* augSys = dx::deusexplayer::AugmentationSystem(player);
            if (augSys && !augSys->destroyed && entry.slot >= 0) {
                int keyArg = (entry.slot >= 3) ? (entry.slot - 3) : entry.slot;
                dx::vm::Call call(augSys, dx::Name("ActivateAugByKey"));
                if (call.valid()) {
                    call.i(keyArg).run();
                    if (!entry.obj || readBoolProp(entry.obj, "bIsActive") != wasActive) {
                        return;
                    }
                }
            }
            if (entry.obj && !entry.obj->destroyed) {
                dx::vm::Call call(entry.obj, dx::Name(wasActive ? "Deactivate" : "Activate"));
                if (call.valid()) {
                    call.run();
                }
            }
        }

        void drawVitaWheel(int width, int height)
        {
            if (vitaWheelMode == 0 || vitaWheelEntries.empty()) {
                return;
            }
            dx::Canvas2D& c = renderer->canvas();
            c.clearClip();
            if (!vitaWheelFont) {
                vitaWheelFont = dx::cast<dx::UFont>(dx::objects::findObject("DeusExUI.FontMenuSmall_DS", nullptr));
                if (!vitaWheelFont) {
                    vitaWheelFont = dx::cast<dx::UFont>(dx::objects::findObject("Engine.SmallFont", nullptr));
                }
                if (vitaWheelFont) {
                    dx::objects::ensureLoaded(vitaWheelFont);
                }
            }
            float cx = static_cast<float>(width) * 0.5f;
            float cy = static_cast<float>(height) * 0.5f;
            float ringR = 148.0f;
            float boxW = 138.0f;
            float boxH = 34.0f;
            // Center hub
            c.drawRect(cx - 88.0f, cy - 32.0f, 176.0f, 64.0f, { 0.04f, 0.08f, 0.12f, 0.85f }, dx::BlendStyle::Normal);
            std::string title = (vitaWheelMode == 1) ? "BELT WHEEL" : "AUGMENTATIONS";
            if (vitaWheelFont) {
                float tw = dx::textWidth(vitaWheelFont, title, 0);
                dx::drawText(c, vitaWheelFont, title, cx - tw * 0.5f, cy - 22.0f, { 0.35f, 0.85f, 1.0f, 1.0f }, dx::BlendStyle::Masked, 0);
                if (vitaWheelSelected >= 0 && vitaWheelSelected < static_cast<int>(vitaWheelEntries.size())) {
                    const auto& sel = vitaWheelEntries[static_cast<size_t>(vitaWheelSelected)];
                    std::string sub = sel.label;
                    if (vitaWheelMode == 2) {
                        sub += sel.active ? " [ON]" : " [OFF]";
                    }
                    if (sub.size() > 22) {
                        sub.resize(22);
                    }
                    float sw = dx::textWidth(vitaWheelFont, sub, 0);
                    dx::drawText(c, vitaWheelFont, sub, cx - sw * 0.5f, cy + 4.0f, { 1.0f, 0.95f, 0.5f, 1.0f }, dx::BlendStyle::Masked, 0);
                }
            }
            int count = static_cast<int>(vitaWheelEntries.size());
            constexpr float twoPi = 6.2831853f;
            constexpr float halfPi = 1.5707963f;
            for (int i = 0; i < count; i++) {
                float angle = -halfPi + twoPi * (static_cast<float>(i) / static_cast<float>(count));
                float sx = cx + std::cos(angle) * ringR;
                float sy = cy + std::sin(angle) * ringR;
                bool isSel = (i == vitaWheelSelected);
                const auto& entry = vitaWheelEntries[static_cast<size_t>(i)];
                dx::LinearColor bg = isSel
                    ? dx::LinearColor { 0.14f, 0.45f, 0.62f, 0.92f }
                    : (entry.active ? dx::LinearColor { 0.08f, 0.28f, 0.18f, 0.82f } : dx::LinearColor { 0.05f, 0.09f, 0.14f, 0.80f });
                c.drawRect(sx - boxW * 0.5f, sy - boxH * 0.5f, boxW, boxH, bg, dx::BlendStyle::Normal);
                if (isSel) {
                    c.drawLine(cx, cy, sx, sy, { 0.35f, 0.9f, 1.0f, 0.9f });
                }
                if (vitaWheelFont) {
                    std::string lbl = entry.label;
                    if (lbl.size() > 16) {
                        lbl.resize(16);
                    }
                    float lw = dx::textWidth(vitaWheelFont, lbl, 0);
                    float lh = dx::textHeight(vitaWheelFont);
                    dx::LinearColor tc = isSel ? dx::LinearColor { 1.0f, 1.0f, 1.0f, 1.0f } : (entry.active ? dx::LinearColor { 0.5f, 1.0f, 0.6f, 1.0f } : dx::LinearColor { 0.78f, 0.88f, 0.95f, 1.0f });
                    dx::drawText(c, vitaWheelFont, lbl, sx - lw * 0.5f, sy - lh * 0.5f, tc, dx::BlendStyle::Masked, 0);
                }
            }
        }
#endif

        void processEvents()
        {
#ifdef __vita__
            pollVitaIme();
            if (vitaImeActive) {
                return;
            }
            SceCtrlData pad {};
            bool isMainMenuMap = false;
            bool inCutscene = false;
            dx::UObject* player = world ? world->player() : nullptr;
            if (world) {
                std::string mapStem = world->url;
                size_t q = mapStem.find('?');
                if (q != std::string::npos) mapStem.resize(q);
                size_t slash = mapStem.find_last_of("/\\");
                if (slash != std::string::npos) mapStem = mapStem.substr(slash + 1);
                size_t dot = mapStem.rfind('.');
                if (dot != std::string::npos) mapStem.resize(dot);
                for (char& ch : mapStem) {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
                isMainMenuMap = (mapStem == "dx");
                if (mapStem.rfind("00_intro", 0) == 0 || mapStem.rfind("99_endgame", 0) == 0) {
                    inCutscene = true;
                }
                static const dx::Name nameDxPlayer("DeusExPlayer");
                if (player && !player->destroyed && player->data && player->isA(nameDxPlayer)) {
                    if (dx::deusexplayer::ConPlay(player) != nullptr) {
                        inCutscene = true;
                    }
                }
            }
            if (sceCtrlPeekBufferPositive(0, &pad, 1) >= 0) {
                bool wantsMouse = dx::extension::wantsMouse();
                bool buttonMenu = dx::extension::isButtonNavMenu() || (isMainMenuMap && wantsMouse);
                bool blockScreens = isMainMenuMap || inCutscene;
                bool inUiOrWheel = wantsMouse || vitaWheelMode != 0;
                if (inUiOrWheel && !vitaWasInUi) {
                    if (vitaFireHeld) {
                        vitaFireHeld = false;
                        handleKey(dx::IK_LeftMouse, false);
                    }
                    dx::console::resetInput(player);
                }
                vitaWasInUi = inUiOrWheel;
                double nowSec = static_cast<double>(sceKernelGetProcessTimeWide()) * 1e-6;
                auto mapBtn = [&](uint32_t mask, uint8_t key) {
                    bool nowDown = (pad.buttons & mask) != 0;
                    bool wasDown = (vitaPrevButtons & mask) != 0;
                    if (nowDown != wasDown) {
                        if (wantsMouse && !buttonMenu && (key == dx::IK_LeftMouse || key == dx::IK_RightMouse)) {
                            if (dx::extension::mouseButton(key, nowDown)) {
                                return;
                            }
                        }
                        handleKey(key, nowDown);
                    }
                };
                auto justPressed = [&](uint32_t mask) {
                    return ((pad.buttons & mask) != 0) && ((vitaPrevButtons & mask) == 0);
                };
                auto justReleased = [&](uint32_t mask) {
                    return ((pad.buttons & mask) == 0) && ((vitaPrevButtons & mask) != 0);
                };
                uint8_t keyDuck = static_cast<uint8_t>(dx::IK_A + ('X' - 'A'));
                for (int k = 1; k < 255; k++) {
                    std::string b = dx::console::binding(static_cast<uint8_t>(k));
                    if (b == "Duck" || b == "duck") {
                        keyDuck = static_cast<uint8_t>(k);
                        break;
                    }
                }
                constexpr uint8_t keyR = static_cast<uint8_t>(dx::IK_A + ('R' - 'A'));
                constexpr uint8_t keyI = static_cast<uint8_t>(dx::IK_A + ('I' - 'A'));
                constexpr uint8_t keyW = static_cast<uint8_t>(dx::IK_A + ('W' - 'A'));
                constexpr uint8_t keyS = static_cast<uint8_t>(dx::IK_A + ('S' - 'A'));
                constexpr uint8_t keyA = static_cast<uint8_t>(dx::IK_A);
                constexpr uint8_t keyD = static_cast<uint8_t>(dx::IK_A + ('D' - 'A'));

                if (wantsMouse) {
                    vitaWheelMode = 0;
                    vitaWheelEntries.clear();
                    vitaWheelSelected = -1;
                }

                if (buttonMenu) {
                    // Pure button-only navigation for BOTH main menu (DX.dx) AND in-game pause/options/new game/save/load menus
                    auto menuDir = [&](uint32_t mask, int dir, uint8_t key) {
                        if (justPressed(mask)) {
                            if (!dx::extension::menuDpad(dir)) {
                                handleKey(key, true);
                            }
                        } else if (justReleased(mask)) {
                            handleKey(key, false);
                        }
                    };
                    menuDir(SCE_CTRL_LEFT, 0, dx::IK_Left);
                    menuDir(SCE_CTRL_RIGHT, 1, dx::IK_Right);
                    menuDir(SCE_CTRL_UP, 2, dx::IK_Up);
                    menuDir(SCE_CTRL_DOWN, 3, dx::IK_Down);
                    if (justPressed(SCE_CTRL_LTRIGGER)) {
                        dx::extension::stepFocusFlat(false);
                    }
                    if (justPressed(SCE_CTRL_RTRIGGER)) {
                        dx::extension::stepFocusFlat(true);
                    }
                    if (justPressed(SCE_CTRL_CROSS)) {
                        if (dx::extension::isEditFocused()) {
                            openVitaIme(dx::extension::focusedEditText(), "Enter Text");
                        } else {
                            handleKey(dx::IK_Enter, true);
                        }
                    } else if (justReleased(SCE_CTRL_CROSS)) {
                        handleKey(dx::IK_Enter, false);
                    }
                    mapBtn(SCE_CTRL_CIRCLE, dx::IK_Escape);
                    mapBtn(SCE_CTRL_START, dx::IK_Escape);
                } else if (wantsMouse) {
                    // In-game UI (Dialogue, Inventory, Persona, Computers/Hacking, ATMs, Keypads):
                    // Full D-Pad / L / R / Cross / Square / Circle button navigation + analog stick / touchscreen cursor
                    auto snapCursorToFocus = [&]() {
                        float fx = 0.0f;
                        float fy = 0.0f;
                        if (dx::extension::focusedWidgetCenter(fx, fy)) {
                            vitaCursorX = std::clamp(fx, 0.0f, static_cast<float>(VitaScreenWidth - 1));
                            vitaCursorY = std::clamp(fy, 0.0f, static_cast<float>(VitaScreenHeight - 1));
                            dx::extension::mouseMove(vitaCursorX, vitaCursorY);
                        }
                    };
                    auto uiDir = [&](uint32_t mask, int dir, uint8_t key) {
                        if (justPressed(mask)) {
                            if (dx::extension::menuDpad(dir)) {
                                snapCursorToFocus();
                            } else {
                                handleKey(key, true);
                            }
                        } else if (justReleased(mask)) {
                            handleKey(key, false);
                        }
                    };
                    uiDir(SCE_CTRL_LEFT, 0, dx::IK_Left);
                    uiDir(SCE_CTRL_RIGHT, 1, dx::IK_Right);
                    uiDir(SCE_CTRL_UP, 2, dx::IK_Up);
                    uiDir(SCE_CTRL_DOWN, 3, dx::IK_Down);
                    if (justPressed(SCE_CTRL_LTRIGGER)) {
                        dx::extension::stepFocusFlat(false);
                        snapCursorToFocus();
                    }
                    if (justPressed(SCE_CTRL_RTRIGGER)) {
                        dx::extension::stepFocusFlat(true);
                        snapCursorToFocus();
                    }
                    if (justPressed(SCE_CTRL_CROSS)) {
                        if (dx::extension::isEditFocused()) {
                            openVitaIme(dx::extension::focusedEditText(), "Enter Text");
                        } else if (!dx::extension::mouseButton(dx::IK_LeftMouse, true)) {
                            handleKey(dx::IK_LeftMouse, true);
                        }
                    } else if (justReleased(SCE_CTRL_CROSS)) {
                        if (!dx::extension::mouseButton(dx::IK_LeftMouse, false)) {
                            handleKey(dx::IK_LeftMouse, false);
                        }
                    }
                    if (justPressed(SCE_CTRL_TRIANGLE)) {
                        dx::extension::triggerInventoryAction(false);
                    }
                    if (justPressed(SCE_CTRL_SQUARE)) {
                        if (!dx::extension::triggerInventoryAction(true)) {
                            handleKey(dx::IK_RightMouse, true);
                        }
                    } else if (justReleased(SCE_CTRL_SQUARE)) {
                        handleKey(dx::IK_RightMouse, false);
                    }
                    mapBtn(SCE_CTRL_CIRCLE, dx::IK_Escape);
                    mapBtn(SCE_CTRL_START, dx::IK_Escape);
                    if (!blockScreens) {
                        mapBtn(SCE_CTRL_SELECT, keyI);
                    }
                } else {
                    // In-game controls overhaul:
                    // R = Fire/Click, L = Use/Pickup/Open (Hold L on body = Pick up without looting), Cross = Jump, Circle = Crouch
                    // Square = Tap Reload / Hold Change Ammo
                    // Triangle = Toggle selected augmentation
                    // D-Pad Up = Tap Put item away / Hold Drop item
                    // D-Pad Down = Tap Zoom (Scope / Binoculars) / Hold Toggle Weapon Laser Sight
                    // D-Pad Right = Tap Next belt item / Hold Belt Wheel (Right Stick picks, release chooses)
                    // D-Pad Left = Tap Next augmentation / Hold Augmentation Wheel (Right Stick picks, release chooses)
                    // Select = Inventory, Start = Pause menu
                    // Always sync R-trigger directly to Fire so bFire can never get stuck across menus/wheels/switches
                    bool rTriggerDown = (pad.buttons & SCE_CTRL_RTRIGGER) != 0;
                    if (rTriggerDown != vitaFireHeld) {
                        vitaFireHeld = rTriggerDown;
                        handleKey(dx::IK_LeftMouse, rTriggerDown);
                    }
                    {
                        static const dx::Name nameDeusExCarcass("DeusExCarcass");
                        dx::UObject* frobTarget = (player && !player->destroyed && player->data)
                            ? dx::deusexplayer::FrobTarget(player) : nullptr;
                        bool lookingAtLootableCarcass = frobTarget && !frobTarget->destroyed && frobTarget->data
                            && frobTarget->isA(nameDeusExCarcass)
                            && dx::actor::Inventory(frobTarget) != nullptr;
                        if (justPressed(SCE_CTRL_LTRIGGER) && lookingAtLootableCarcass) {
                            vitaLDownTime = nowSec;
                            vitaLCarcassHold = true;
                            vitaLCarcassFired = false;
                        } else if (vitaLCarcassHold) {
                            if ((pad.buttons & SCE_CTRL_LTRIGGER) != 0) {
                                if (!vitaLCarcassFired && (nowSec - vitaLDownTime) >= 0.30) {
                                    vitaLCarcassFired = true;
                                    if (frobTarget && !frobTarget->destroyed && frobTarget->data
                                        && frobTarget->isA(nameDeusExCarcass)) {
                                        dx::UObject* savedInv = dx::actor::Inventory(frobTarget);
                                        dx::actor::Inventory(frobTarget) = nullptr;
                                        dx::vm::Call(frobTarget, dx::Name("Frob")).obj(player).obj(nullptr).run();
                                        if (!frobTarget->destroyed && frobTarget->data) {
                                            dx::actor::Inventory(frobTarget) = savedInv;
                                        }
                                    }
                                }
                            } else {
                                if (!vitaLCarcassFired) {
                                    handleKey(dx::IK_RightMouse, true);
                                    handleKey(dx::IK_RightMouse, false);
                                }
                                vitaLCarcassHold = false;
                                vitaLCarcassFired = false;
                            }
                        } else {
                            mapBtn(SCE_CTRL_LTRIGGER, dx::IK_RightMouse);
                        }
                    }
                    mapBtn(SCE_CTRL_CROSS, dx::IK_Space);
                    mapBtn(SCE_CTRL_CIRCLE, keyDuck);
                    mapBtn(SCE_CTRL_START, dx::IK_Escape);
                    if (!blockScreens) {
                        mapBtn(SCE_CTRL_SELECT, keyI);
                    }

                    // Square: Tap = Reload, Hold (>= 0.35s) = Change Ammo Type
                    if (justPressed(SCE_CTRL_SQUARE)) {
                        vitaSquareDownTime = nowSec;
                        vitaSquareHeldFired = false;
                    } else if ((pad.buttons & SCE_CTRL_SQUARE) != 0 && !vitaSquareHeldFired && (nowSec - vitaSquareDownTime) >= 0.35) {
                        vitaSquareHeldFired = true;
                        if (player && !player->destroyed) {
                            bool switched = false;
                            for (const char* fn : { "NextAmmo", "SwitchAmmo", "CycleAmmo" }) {
                                dx::vm::Call call(player, dx::Name(fn));
                                if (call.valid()) {
                                    call.run();
                                    switched = true;
                                    break;
                                }
                            }
                            if (!switched) {
                                dx::UObject* held = dx::deusexplayer::inHand(player);
                                if (held && !held->destroyed) {
                                    for (const char* fn : { "CycleAmmo", "NextAmmo" }) {
                                        dx::vm::Call call(held, dx::Name(fn));
                                        if (call.valid()) {
                                            call.run();
                                            switched = true;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (!switched) {
                                dx::console::execute(player, "NextAmmo");
                            }
                        }
                    } else if (justReleased(SCE_CTRL_SQUARE) && !vitaSquareHeldFired) {
                        if (player && !player->destroyed) {
                            dx::console::execute(player, "ReloadWeapon");
                        }
                    }

                    // Triangle: Toggle selected augmentation on/off
                    if (justPressed(SCE_CTRL_TRIANGLE) && player && !player->destroyed) {
                        auto augs = collectAugEntries(player);
                        if (!augs.empty()) {
                            size_t targetIdx = 0;
                            for (size_t i = 0; i < augs.size(); i++) {
                                if (augs[i].slot == vitaSelectedAugHotKey) {
                                    targetIdx = i;
                                    break;
                                }
                            }
                            vitaSelectedAugHotKey = augs[targetIdx].slot;
                            triggerAugEntry(player, augs[targetIdx]);
                        }
                    }

                    // D-Pad Up: Tap = Put item away, Hold (>= 0.35s) = Drop item
                    if (justPressed(SCE_CTRL_UP)) {
                        vitaUpDownTime = nowSec;
                        vitaUpHeldFired = false;
                    } else if ((pad.buttons & SCE_CTRL_UP) != 0 && !vitaUpHeldFired && (nowSec - vitaUpDownTime) >= 0.35) {
                        vitaUpHeldFired = true;
                        if (player && !player->destroyed) {
                            dx::console::execute(player, "DropItem");
                        }
                    } else if (justReleased(SCE_CTRL_UP) && !vitaUpHeldFired) {
                        if (player && !player->destroyed) {
                            dx::vm::Call(player, dx::Name("PutInHand")).obj(nullptr).run();
                        }
                    }

                    // D-Pad Down: Tap = Zoom (Scope / Binoculars), Hold (>= 0.35s) = Toggle Weapon Laser Sight
                    if (justPressed(SCE_CTRL_DOWN)) {
                        vitaDownDownTime = nowSec;
                        vitaDownHeldFired = false;
                    } else if ((pad.buttons & SCE_CTRL_DOWN) != 0 && !vitaDownHeldFired && (nowSec - vitaDownDownTime) >= 0.35) {
                        vitaDownHeldFired = true;
                        if (player && !player->destroyed) {
                            bool toggled = false;
                            for (const char* fn : { "ToggleLaser", "LaserToggle" }) {
                                dx::vm::Call call(player, dx::Name(fn));
                                if (call.valid()) {
                                    call.run();
                                    toggled = true;
                                    break;
                                }
                            }
                            if (!toggled) {
                                dx::UObject* held = dx::deusexplayer::inHand(player);
                                if (held && !held->destroyed) {
                                    for (const char* fn : { "LaserToggle", "ToggleLaser" }) {
                                        dx::vm::Call call(held, dx::Name(fn));
                                        if (call.valid()) {
                                            call.run();
                                            toggled = true;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (!toggled) {
                                dx::console::execute(player, "LaserToggle");
                            }
                        }
                    } else if (justReleased(SCE_CTRL_DOWN) && !vitaDownHeldFired) {
                        if (player && !player->destroyed) {
                            dx::UObject* held = dx::deusexplayer::inHand(player);
                            static const dx::Name nameBino("Binoculars");
                            if (held && !held->destroyed && held->isA(nameBino)) {
                                dx::vm::Call(held, dx::Name("Activate")).run();
                            } else {
                                dx::console::execute(player, "ToggleScope");
                            }
                        }
                    }

                    // D-Pad Right: Tap = Next belt item, Hold (>= 0.25s) = Belt Wheel
                    if (justPressed(SCE_CTRL_RIGHT)) {
                        vitaRightDownTime = nowSec;
                    } else if ((pad.buttons & SCE_CTRL_RIGHT) != 0 && vitaWheelMode == 0 && (nowSec - vitaRightDownTime) >= 0.25) {
                        vitaWheelEntries = collectBeltEntries(player);
                        if (!vitaWheelEntries.empty()) {
                            vitaWheelMode = 1;
                            vitaWheelSelected = -1;
                        }
                    } else if (justReleased(SCE_CTRL_RIGHT)) {
                        if (vitaWheelMode == 1) {
                            if (vitaWheelSelected >= 0 && vitaWheelSelected < static_cast<int>(vitaWheelEntries.size())) {
                                triggerBeltSlot(player, vitaWheelEntries[static_cast<size_t>(vitaWheelSelected)].slot);
                            }
                            vitaWheelMode = 0;
                            vitaWheelEntries.clear();
                            vitaWheelSelected = -1;
                        } else {
                            handleKey(dx::IK_MouseWheelDown, true);
                            handleKey(dx::IK_MouseWheelDown, false);
                        }
                    }

                    // D-Pad Left: Tap = Next augmentation, Hold (>= 0.25s) = Augmentation Wheel
                    if (justPressed(SCE_CTRL_LEFT)) {
                        vitaLeftDownTime = nowSec;
                    } else if ((pad.buttons & SCE_CTRL_LEFT) != 0 && vitaWheelMode == 0 && (nowSec - vitaLeftDownTime) >= 0.25) {
                        vitaWheelEntries = collectAugEntries(player);
                        if (!vitaWheelEntries.empty()) {
                            vitaWheelMode = 2;
                            vitaWheelSelected = -1;
                        }
                    } else if (justReleased(SCE_CTRL_LEFT)) {
                        if (vitaWheelMode == 2) {
                            if (vitaWheelSelected >= 0 && vitaWheelSelected < static_cast<int>(vitaWheelEntries.size())) {
                                const auto& entry = vitaWheelEntries[static_cast<size_t>(vitaWheelSelected)];
                                vitaSelectedAugHotKey = entry.slot;
                                triggerAugEntry(player, entry);
                            }
                            vitaWheelMode = 0;
                            vitaWheelEntries.clear();
                            vitaWheelSelected = -1;
                        } else if (player && !player->destroyed) {
                            auto augs = collectAugEntries(player);
                            if (!augs.empty()) {
                                int nextIdx = 0;
                                for (size_t i = 0; i < augs.size(); i++) {
                                    if (augs[i].slot == vitaSelectedAugHotKey) {
                                        nextIdx = static_cast<int>((i + 1) % augs.size());
                                        break;
                                    }
                                }
                                vitaSelectedAugHotKey = augs[static_cast<size_t>(nextIdx)].slot;
                            }
                        }
                    }
                }
                vitaPrevButtons = pad.buttons;

                auto normalizeAxis = [](uint8_t raw) -> float {
                    float v = (static_cast<float>(raw) - 128.0f) / 128.0f;
                    constexpr float deadzone = 0.2f;
                    if (std::abs(v) < deadzone) {
                        return 0.0f;
                    }
                    return (v > 0.0f ? (v - deadzone) : (v + deadzone)) / (1.0f - deadzone);
                };

                float lx = normalizeAxis(pad.lx);
                float ly = normalizeAxis(pad.ly);
                float rx = normalizeAxis(pad.rx);
                float ry = normalizeAxis(pad.ry);

                if (wantsMouse) {
                    if (!buttonMenu) {
                        float moveX = lx * 10.0f;
                        float moveY = ly * 10.0f;
                        if (moveX != 0.0f || moveY != 0.0f) {
                            vitaCursorX = std::clamp(vitaCursorX + moveX, 0.0f, static_cast<float>(VitaScreenWidth - 1));
                            vitaCursorY = std::clamp(vitaCursorY + moveY, 0.0f, static_cast<float>(VitaScreenHeight - 1));
                            dx::extension::mouseMove(vitaCursorX, vitaCursorY);
                        }
                    }
                    // Right stick Y scrolls texts, notes, and weapon/ammo descriptions in menus
                    static double vitaLastScrollTime = 0.0;
                    if (std::abs(ry) > 0.15f) {
                        double interval = std::clamp(0.14 / static_cast<double>(std::abs(ry)), 0.045, 0.22);
                        if ((nowSec - vitaLastScrollTime) >= interval) {
                            uint8_t wheelKey = ry < 0.0f ? dx::IK_MouseWheelUp : dx::IK_MouseWheelDown;
                            dx::extension::mouseButton(wheelKey, true);
                            dx::extension::mouseButton(wheelKey, false);
                            vitaLastScrollTime = nowSec;
                        }
                    } else {
                        vitaLastScrollTime = 0.0;
                    }
                    // Release any held movement keys when entering GUI
                    const uint8_t moveKeys[4] = { keyW, keyS, keyA, keyD };
                    for (uint8_t idx = 0; idx < 4; idx++) {
                        uint8_t bit = static_cast<uint8_t>(1u << idx);
                        if (vitaMoveMask & bit) {
                            handleKey(moveKeys[idx], false);
                            vitaMoveMask &= static_cast<uint8_t>(~bit);
                        }
                    }
                } else {
                    auto updateMove = [&](uint8_t bit, uint8_t key, bool active) {
                        bool was = (vitaMoveMask & bit) != 0;
                        if (active != was) {
                            handleKey(key, active);
                            if (active) {
                                vitaMoveMask |= bit;
                            } else {
                                vitaMoveMask &= static_cast<uint8_t>(~bit);
                            }
                        }
                    };
                    updateMove(1, keyW, ly < -0.25f);
                    updateMove(2, keyS, ly > 0.25f);
                    updateMove(4, keyA, lx < -0.25f);
                    updateMove(8, keyD, lx > 0.25f);
                    if (vitaWheelMode != 0 && !vitaWheelEntries.empty()) {
                        float mag = std::sqrt(rx * rx + ry * ry);
                        if (mag > 0.35f) {
                            constexpr float twoPi = 6.2831853f;
                            constexpr float halfPi = 1.5707963f;
                            float ang = std::atan2(ry, rx) + halfPi;
                            if (ang < 0.0f) {
                                ang += twoPi;
                            }
                            int count = static_cast<int>(vitaWheelEntries.size());
                            int idx = static_cast<int>(std::floor((ang / twoPi) * static_cast<float>(count) + 0.5f)) % count;
                            vitaWheelSelected = idx;
                        }
                    } else {
                        float lookX = rx * 14.0f;
                        float lookY = -ry * 11.0f;
                        if (vitaGyroEnabled && !inCutscene && !isMainMenuMap) {
                            SceMotionState mstate {};
                            if (sceMotionGetState(&mstate) >= 0) {
                                float gx = -mstate.angularVelocity.y;
                                float gy = mstate.angularVelocity.x;
                                constexpr float gyroDeadband = 0.025f;
                                if (std::abs(gx) < gyroDeadband) gx = 0.0f;
                                if (std::abs(gy) < gyroDeadband) gy = 0.0f;
                                float scale = 16.0f * vitaGyroSens;
                                lookX += std::clamp(gx * scale, -45.0f, 45.0f);
                                lookY += std::clamp(gy * scale, -45.0f, 45.0f);
                            }
                        }
                        if (lookX != 0.0f) {
                            dx::console::key(dx::IK_MouseX, dx::IST_Axis, lookX);
                        }
                        if (lookY != 0.0f) {
                            dx::console::key(dx::IK_MouseY, dx::IST_Axis, lookY);
                        }
                    }
                }
            }

            // Front touchscreen -> mouse cursor + tap click in cursor-based UIs (disabled in button-only menus)
            SceTouchData touch {};
            bool blockTouch = dx::extension::isButtonNavMenu() || isMainMenuMap;
            if (!blockTouch && sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) >= 0) {
                bool touching = touch.reportNum > 0;
                if (touching) {
                    vitaCursorX = std::clamp(static_cast<float>(touch.report[0].x) * static_cast<float>(VitaScreenWidth) / 1920.0f, 0.0f, static_cast<float>(VitaScreenWidth - 1));
                    vitaCursorY = std::clamp(static_cast<float>(touch.report[0].y) * static_cast<float>(VitaScreenHeight) / 1088.0f, 0.0f, static_cast<float>(VitaScreenHeight - 1));
                    if (dx::extension::wantsMouse()) {
                        dx::extension::mouseMove(vitaCursorX, vitaCursorY);
                    }
                }
                if (touching != vitaTouchDown) {
                    vitaTouchDown = touching;
                    if (dx::extension::wantsMouse()) {
                        dx::extension::mouseButton(dx::IK_LeftMouse, touching);
                    } else if (touching && vitaWheelMode == 0 && !vitaImeActive) {
                        int beltSlot = dx::extension::hitTestObjectBelt(vitaCursorX, vitaCursorY);
                        if (beltSlot >= 0 && beltSlot <= 9) {
                            uint8_t key = static_cast<uint8_t>(dx::IK_0 + beltSlot);
                            handleKey(key, true);
                            handleKey(key, false);
                        }
                    }
                }
            }

            // Rear touchpad: Left half (x < 760) = Lean Left, Right half (x > 1160) = Lean Right
            {
                bool wantLeanLeft = false;
                bool wantLeanRight = false;
                bool inGameLean = !blockTouch && !dx::extension::wantsMouse() && vitaWheelMode == 0 && !vitaImeActive;
                SceTouchData backTouch {};
                if (inGameLean && sceTouchPeek(SCE_TOUCH_PORT_BACK, &backTouch, 1) >= 0 && backTouch.reportNum > 0) {
                    for (uint32_t ti = 0; ti < backTouch.reportNum; ti++) {
                        int16_t bx = backTouch.report[ti].x;
                        if (bx < 760) {
                            wantLeanLeft = true;
                        } else if (bx > 1160) {
                            wantLeanRight = true;
                        }
                    }
                    if (wantLeanLeft && wantLeanRight) {
                        wantLeanLeft = false;
                        wantLeanRight = false;
                    }
                }
                if (wantLeanLeft != vitaLeanLeftDown || wantLeanRight != vitaLeanRightDown) {
                    uint8_t keyLeanL = static_cast<uint8_t>(dx::IK_A + ('Q' - 'A'));
                    uint8_t keyLeanR = static_cast<uint8_t>(dx::IK_A + ('E' - 'A'));
                    for (int k = 1; k < 255; k++) {
                        std::string b = dx::console::binding(static_cast<uint8_t>(k));
                        if (dx::iequals(b, "LeanLeft")) {
                            keyLeanL = static_cast<uint8_t>(k);
                        } else if (dx::iequals(b, "LeanRight")) {
                            keyLeanR = static_cast<uint8_t>(k);
                        }
                    }
                    if (wantLeanLeft != vitaLeanLeftDown) {
                        vitaLeanLeftDown = wantLeanLeft;
                        handleKey(keyLeanL, wantLeanLeft);
                    }
                    if (wantLeanRight != vitaLeanRightDown) {
                        vitaLeanRightDown = wantLeanRight;
                        handleKey(keyLeanR, wantLeanRight);
                    }
                }
            }
#else
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                switch (event.type) {
                case SDL_QUIT:
                    running = false;
                    break;
                case SDL_KEYDOWN:
                    if (!event.key.repeat) {
                        handleKey(translateKey(event.key.keysym.sym), true);
                    } else if (!consoleKeyEvent(translateKey(event.key.keysym.sym), dx::IST_Hold, 0)) {
                        dx::extension::keyEvent(translateKey(event.key.keysym.sym), dx::IST_Hold, 0);
                    }
                    break;
                case SDL_KEYUP:
                    handleKey(translateKey(event.key.keysym.sym), false);
                    break;
                case SDL_TEXTINPUT:
                    for (const char* c = event.text.text; *c; c++) {
                        charEvent(*c);
                    }
                    break;
                case SDL_MOUSEMOTION:
                    if (dx::extension::wantsMouse()) {
                        int width = 0;
                        int height = 0;
                        getWindowSize(window, &width, &height);
                        int drawWidth = 0;
                        int drawHeight = 0;
                        getDrawableSize(window, &drawWidth, &drawHeight);
                        float scaleX = width > 0 ? static_cast<float>(drawWidth) / static_cast<float>(width) : 1.0f;
                        float scaleY = height > 0 ? static_cast<float>(drawHeight) / static_cast<float>(height) : 1.0f;
                        dx::extension::mouseMove(static_cast<float>(event.motion.x) * scaleX, static_cast<float>(event.motion.y) * scaleY);
                    } else {
                        dx::console::key(dx::IK_MouseX, dx::IST_Axis, static_cast<float>(event.motion.xrel));
                        dx::console::key(dx::IK_MouseY, dx::IST_Axis, static_cast<float>(-event.motion.yrel));
                    }
                    break;
                case SDL_MOUSEBUTTONDOWN:
                case SDL_MOUSEBUTTONUP: {
                    uint8_t key = translateButton(event.button.button);
                    bool pressed = event.type == SDL_MOUSEBUTTONDOWN;
                    if (dx::extension::wantsMouse() && dx::extension::mouseButton(key, pressed)) {
                        break;
                    }
                    handleKey(key, pressed);
                    break;
                }
                case SDL_MOUSEWHEEL: {
                    uint8_t key = event.wheel.y > 0 ? dx::IK_MouseWheelUp : dx::IK_MouseWheelDown;
                    if (event.wheel.y != 0) {
                        dx::console::key(dx::IK_MouseW, dx::IST_Axis, static_cast<float>(event.wheel.y * 120));
                        handleKey(key, true);
                        handleKey(key, false);
                    }
                    break;
                }
                default:
                    break;
                }
            }
#endif
        }

        void handleTravel()
        {
            bool hosting = world && world->netMode == dx::NM_ListenServer;
            if (!pendingMap.empty()) {
                std::string url = isServerAddress(pendingMap) ? pendingMap : dx::travelUrl(world ? world->url : std::string(), pendingMap, pendingTravelType);
                bool keepHosting = hosting && pendingTravelType == dx::TRAVEL_Relative;
                std::string section = dx::config::system().get("Engine.Engine", "GameEngine").value_or("DeusEx.DeusExGameEngine");
                if (hasOption(url, "listen") && !hasOption(url, "Bots")) {
                    url += "?Bots=" + dx::config::system().get(section, "Bots").value_or("0");
                }
                if (hasOption(url, "listen") && !hasOption(url, "Speed")) {
                    url += "?Speed=" + dx::config::system().get(section, "PlayerSpeed").value_or("100");
                }
                pendingMap.clear();
                openMap(url, false, keepHosting ? dx::NM_ListenServer : dx::NM_Standalone);
                return;
            }
            if (world && world->travelPending) {
                world->travelPending = false;
                if (world->netMode == dx::NM_Client) {
                    return;
                }
                std::string url = dx::travelUrl(world->url, world->travelUrl, world->travelType);
                openMap(url, world->travelItems, hosting ? dx::NM_ListenServer : dx::NM_Standalone);
            }
        }

        void render(int width, int height)
        {
#ifdef DX_VITA_GXM
            dx::gxm::VitaRenderThread::waitIdle();
#endif
            frameWidth = width;
            frameHeight = height;
            dx::extension::setViewportSize(static_cast<float>(width), static_cast<float>(height));
            if (world) {
                renderer->setTime(world->timeSeconds);
            }
            renderer->setViewportTime(viewportTime);
            viewLocation = {};
            viewRotation = {};
            viewFov = 90;
            bool hasView = world && world->calcView(viewLocation, viewRotation, viewFov);
            dx::UObject* player = hasView ? world->player() : nullptr;
            dx::UObject* viewActor = nullptr;
            if (hasView) {
                viewFov = displayFov(viewFov, width, height);
                if (player && !dx::pawn::bBehindView(player)) {
                    viewActor = dx::playerpawn::ViewTarget(player) ? dx::playerpawn::ViewTarget(player) : player;
                }
            }
#ifdef DX_VITA_GXM
            bool interactiveUiNow = dx::extension::wantsMouse() || vitaWheelMode != 0 || vitaImeActive;
            vitaPipelineViewActor = viewActor;
            vitaFramePipelined = hasView && !interactiveUiNow && !vitaImeActive && pendingShot.empty() && options.frames < 0;
            if (vitaFramePipelined) {
                // Phase 2/3 Pipelined Path: Capture iterators, overlays, and 2D HUD on Core 0 while Core 2 is idle,
                // then submit the ENTIRE frame (beginFrame + drawScene + overlays + HUD + swap) asynchronously to Core 2
                // so Core 0 immediately overlaps World::tick(N+1) with Core 2's full Render(N)!
                renderer->captureVitaIterators(world->level, world->actors);
                vitaAfterScene = SDL_GetPerformanceCounter();
                vitaDeferredOverlays.clear();
                vitaDeferOverlays = true;
            } else {
                renderer->clearVitaIterators();
                // Menus / security terminals / IME / screenshots: run 3D scene synchronously on Core 2 first
                // so any UI 3D preview or security camera viewport renders in exact painter's order.
                dx::gxm::VitaRenderThread::runSync([&]() {
                    renderer->beginFrame(width, height);
                    if (hasView) {
                        renderer->drawScene(world->level, world->actors, viewLocation, viewRotation, viewFov, viewActor);
                    }
                });
                if (hasView) {
                    vitaAfterScene = SDL_GetPerformanceCounter();
                    renderer->beginAsyncOcclusion(world->level, viewLocation, viewRotation, viewFov);
                }
            }
            if (hasView) {
#else
            renderer->beginFrame(width, height);
            if (hasView) {
                renderer->drawScene(world->level, world->actors, viewLocation, viewRotation, viewFov, viewActor);
#ifdef __vita__
                vitaAfterScene = SDL_GetPerformanceCounter();
                // Kick off Core 0 async visibility right after 3D scene so it overlaps with HUD + audio + next World::tick (~25-30ms)
                renderer->beginAsyncOcclusion(world->level, viewLocation, viewRotation, viewFov);
#endif
#endif
                dx::UObject* canvasActor = canvas(width, height);
                if (player && !player->destroyed) {
#ifdef __vita__
                    static double hudOvSum = 0, hudPlSum = 0, hudCoSum = 0;
                    static int hudProfFrames = 0;
                    static int hudCacheHits = 0;
                    static int hudMissUi = 0, hudMissSt = 0, hudMissSn = 0;
                    uint64_t th0 = SDL_GetPerformanceCounter();
#endif
                    dx::vm::Call(player, dx::Name("PreRender")).obj(canvasActor).run();
                    if (viewActor) {
                        // DeusExPlayer.DrugEffects wobbles DesiredFOV while poisoned/drugged, which trips
                        // Weapon.RenderOverlays' `if (DesiredFOV != DefaultFOV) return;` check and makes the
                        // first-person weapon disappear/flicker. Temporarily match DefaultFOV when not zoomed.
                        bool restoredDrugFov = false;
                        float savedDesiredFov = 0.0f;
                        static const dx::Name nameDxPlayerOv("DeusExPlayer");
                        static const dx::Name nameDxWeaponOv("DeusExWeapon");
                        if (viewActor == player && player->isA(nameDxPlayerOv) && dx::deusexplayer::drugEffectTimer(player) > 0.0f) {
                            dx::UObject* held = dx::deusexplayer::inHand(player);
                            bool zoomed = held && !held->destroyed && held->data && held->isA(nameDxWeaponOv) && dx::deusexweapon::bZoomed(held) != 0;
                            if (!zoomed) {
                                savedDesiredFov = dx::playerpawn::DesiredFOV(player);
                                dx::playerpawn::DesiredFOV(player) = dx::playerpawn::DefaultFOV(player);
                                restoredDrugFov = true;
                            }
                        }
                        dx::vm::Call(viewActor, dx::Name("RenderOverlays")).obj(canvasActor).run();
                        if (restoredDrugFov) {
                            dx::playerpawn::DesiredFOV(player) = savedDesiredFov;
                        }
                    }
#ifdef __vita__
                    uint64_t th1 = SDL_GetPerformanceCounter();
#ifdef DX_VITA_GXM
                    vitaDeferOverlays = false;
                    renderer->canvas().beginDeferredFrame();
#endif
                    {
                        static dx::ULevel* hudLastLevel = nullptr;
                        static int32_t hudLastHealth = -1;
                        static int32_t hudLastEnergy = -1;
                        static int32_t hudLastAmmo = -1;
                        static float hudLastAcc = -1.0f;
                        static dx::UObject* hudLastInHand = nullptr;
                        static dx::UObject* hudLastFrob = nullptr;
                        static int hudSkipAge = 0;

                        if (hudLastLevel != (world ? world->level : nullptr)) {
                            renderer->canvas().clearHudSnapshot();
                            hudLastLevel = world ? world->level : nullptr;
                            hudSkipAge = 99;
                        }

                        static const dx::Name namePostRenderFlash("PostRenderFlash");
                        static const dx::Name namePostRender("PostRender");
                        static const dx::Name nameDxWeaponHud("DeusExWeapon");

                        static int32_t hudLastFlashKey = 0;
                        int32_t curHealth = dx::pawn::Health(player);
                        int32_t curEnergy = static_cast<int32_t>(dx::deusexplayer::Energy(player));
                        dx::UObject* curInHand = dx::deusexplayer::inHand(player);
                        dx::UObject* curFrob = dx::deusexplayer::FrobTarget(player);
                        const dx::Vector& flashFog = dx::playerpawn::FlashFog(player);
                        int32_t curFlashKey = (static_cast<int32_t>(dx::playerpawn::InstantFlash(player) * 8.0f) & 0xFF)
                            | ((static_cast<int32_t>(flashFog.x * 8.0f) & 0xFF) << 8)
                            | ((static_cast<int32_t>(flashFog.y * 8.0f) & 0xFF) << 16)
                            | ((static_cast<int32_t>(flashFog.z * 8.0f) & 0xFF) << 24);
                        int32_t curAmmo = -1;
                        float curAcc = -1.0f;
                        if (curInHand && !curInHand->destroyed && curInHand->data && curInHand->isA(nameDxWeaponHud)) {
                            curAmmo = dx::deusexweapon::ClipCount(curInHand);
                            curAcc = dx::deusexweapon::currentAccuracy(curInHand);
                        }

                        bool interactiveUi = dx::extension::wantsMouse() || vitaWheelMode != 0 || vitaImeActive;
                        bool urgentChange = (curHealth != hudLastHealth)
                            || (curInHand != hudLastInHand)
                            || (curAmmo != hudLastAmmo)
                            || (curFrob != hudLastFrob);
                        bool accChanged = (std::abs(curAcc - hudLastAcc) > 0.06f);
                        bool flashChanged = (curFlashKey != hudLastFlashKey);
                        bool stateChanged = urgentChange
                            || (curEnergy != hudLastEnergy)
                            || ((accChanged || flashChanged) && hudSkipAge >= 2);
                        int maxSkip = (vitaLastWorkMs > 30.0) ? 8 : ((vitaLastWorkMs > 22.0) ? 6 : 5);
                        bool heavyFrameDefer = (vitaLastWorkMs > 26.0) && !urgentChange && (hudSkipAge < 3);

                        bool hasSnap = renderer->canvas().hasHudSnapshot();
                        if (!interactiveUi && hasSnap && ((!stateChanged && hudSkipAge < maxSkip) || heavyFrameDefer)) {
                            renderer->canvas().replayHudSnapshot();
                            hudSkipAge++;
                            hudCacheHits++;
                            vitaHudSkippedLast = true;
                        } else {
                            if (interactiveUi) hudMissUi++;
                            else if (stateChanged) hudMissSt++;
                            else if (!hasSnap) hudMissSn++;
                            if (!interactiveUi) {
                                renderer->canvas().beginHudRecord();
                                dx::vm::Call(player, namePostRenderFlash).obj(canvasActor).run();
                                dx::vm::Call(player, namePostRender).obj(canvasActor).run();
                                renderer->canvas().endHudRecord();
                            } else {
                                renderer->canvas().clearHudSnapshot();
                                dx::vm::Call(player, namePostRenderFlash).obj(canvasActor).run();
                                dx::vm::Call(player, namePostRender).obj(canvasActor).run();
                            }
                            hudLastHealth = curHealth;
                            hudLastEnergy = curEnergy;
                            hudLastAmmo = curAmmo;
                            hudLastAcc = curAcc;
                            hudLastInHand = curInHand;
                            hudLastFrob = curFrob;
                            hudLastFlashKey = curFlashKey;
                            hudSkipAge = 0;
                            vitaHudSkippedLast = false;
                        }
                    }
#else
                    dx::vm::Call(player, dx::Name("PostRenderFlash")).obj(canvasActor).run();
                    dx::vm::Call(player, dx::Name("PostRender")).obj(canvasActor).run();
#endif
#ifdef __vita__
                    uint64_t th2 = SDL_GetPerformanceCounter();
#endif
                    dx::UObject* console = scriptConsole();
                    if (console) {
                        dx::console::FrameX(console) = static_cast<float>(width);
                        dx::console::FrameY(console) = static_cast<float>(height);
                        dx::vm::Call(console, dx::Name("PostRender")).obj(canvasActor).run();
                    }
#ifdef __vita__
                    uint64_t th3 = SDL_GetPerformanceCounter();
                    double hFreq = static_cast<double>(SDL_GetPerformanceFrequency());
                    hudOvSum += static_cast<double>(th1 - th0) * 1000.0 / hFreq;
                    hudPlSum += static_cast<double>(th2 - th1) * 1000.0 / hFreq;
                    hudCoSum += static_cast<double>(th3 - th2) * 1000.0 / hFreq;
                    hudProfFrames++;
                    if (hudProfFrames >= 60) {
                        double inv = 1.0 / static_cast<double>(hudProfFrames);
                        vitaLog("[HUD] avg(60f): overlays=%.1fms playerPost=%.1fms(hit=%d/60 ui=%d st=%d sn=%d) consolePost=%.1fms extTick=%.1fms\n",
                            hudOvSum * inv, hudPlSum * inv, hudCacheHits, hudMissUi, hudMissSt, hudMissSn, hudCoSum * inv, vitaExtTickSum * inv);
                        hudOvSum = hudPlSum = hudCoSum = 0;
                        vitaExtTickSum = 0;
                        hudProfFrames = 0;
                        hudCacheHits = 0;
                        hudMissUi = hudMissSt = hudMissSn = 0;
                    }
#endif
                }
#ifdef __vita__
                drawVitaWheel(width, height);
#endif
#ifdef DX_VITA_GXM
                vitaDeferOverlays = false;
                renderer->canvas().endDeferredFrame();
                if (vitaFramePipelined) {
                    vitaRenderActorsSnap = world->actors;
                }
#endif
            }
#ifndef DX_VITA_GXM
            renderer->endFrame();
#endif
        }

        std::vector<uint8_t> captureScene(int width, int height)
        {
#ifdef DX_VITA_GXM
            dx::gxm::VitaRenderThread::waitIdle();
#endif
            dx::Vector location;
            dx::Rotator rotation;
            float fov = 90;
            if (!world || !world->calcView(location, rotation, fov)) {
                return {};
            }
            int frameW = 0;
            int frameH = 0;
            getDrawableSize(window, &frameW, &frameH);
            renderer->beginFrame(frameW, frameH);
            dx::UObject* player = world->player();
            dx::UObject* viewActor = nullptr;
            if (player && !dx::pawn::bBehindView(player)) {
                viewActor = dx::playerpawn::ViewTarget(player) ? dx::playerpawn::ViewTarget(player) : player;
            }
            renderer->drawScene(world->level, world->actors, location, rotation, displayFov(fov, frameW, frameH), viewActor);
            renderer->endFrame();
            renderer->applyBrightness(static_cast<float>(std::atof(dx::config::system().get(videoSection(), "Brightness").value_or("0.6").c_str())));
            std::vector<uint8_t> pixels;
            int shotWidth = 0;
            int shotHeight = 0;
            renderer->readPixels(pixels, shotWidth, shotHeight);
            int cropWidth = std::min(shotWidth, shotHeight * width / height);
            int cropHeight = std::min(shotHeight, shotWidth * height / width);
            int left = (shotWidth - cropWidth) / 2;
            int top = (shotHeight - cropHeight) / 2;
            std::vector<uint8_t> out(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
            for (int y = 0; y < height; y++) {
                int y0 = top + y * cropHeight / height;
                int y1 = std::max(top + (y + 1) * cropHeight / height, y0 + 1);
                for (int x = 0; x < width; x++) {
                    int x0 = left + x * cropWidth / width;
                    int x1 = std::max(left + (x + 1) * cropWidth / width, x0 + 1);
                    uint32_t sum[3] = {};
                    for (int sy = y0; sy < y1; sy++) {
                        for (int sx = x0; sx < x1; sx++) {
                            const uint8_t* pixel = pixels.data() + (static_cast<size_t>(sy) * static_cast<size_t>(shotWidth) + static_cast<size_t>(sx)) * 4;
                            sum[0] += pixel[0];
                            sum[1] += pixel[1];
                            sum[2] += pixel[2];
                        }
                    }
                    uint32_t count = static_cast<uint32_t>((y1 - y0) * (x1 - x0));
                    uint8_t* target = out.data() + (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
                    target[0] = static_cast<uint8_t>(sum[0] / count);
                    target[1] = static_cast<uint8_t>(sum[1] / count);
                    target[2] = static_cast<uint8_t>(sum[2] / count);
                    target[3] = 255;
                }
            }
            return out;
        }

        void scriptedAction(const std::string& action)
        {
            size_t space = action.find(' ');
            std::string verb = action.substr(0, space);
            std::string rest = space == std::string::npos ? std::string() : action.substr(space + 1);
            if (verb == "press" || verb == "release") {
                uint8_t key = dx::console::keyFromName(rest);
                if (dx::extension::wantsMouse() && (key == dx::IK_LeftMouse || key == dx::IK_RightMouse)) {
                    dx::extension::mouseButton(key, verb == "press");
                } else {
                    handleKey(key, verb == "press");
                }
            } else if (verb == "cursor") {
                float x = 0;
                float y = 0;
                std::sscanf(rest.c_str(), "%f %f", &x, &y);
                dx::extension::mouseMove(x, y);
            } else if (verb == "type") {
                for (char c : rest) {
                    charEvent(c);
                }
            } else if (verb == "ccursor") {
                float x = 0;
                float y = 0;
                std::sscanf(rest.c_str(), "%f %f", &x, &y);
                x += std::floor(static_cast<float>(frameWidth - options.width) * 0.5f);
                y += std::floor(static_cast<float>(frameHeight - options.height) * 0.5f);
                dx::extension::mouseMove(x, y);
            } else if (verb == "mouse") {
                float dx = 0;
                float dy = 0;
                std::sscanf(rest.c_str(), "%f %f", &dx, &dy);
                dx::console::key(dx::IK_MouseX, dx::IST_Axis, dx);
                dx::console::key(dx::IK_MouseY, dx::IST_Axis, -dy);
            } else if (verb == "exec") {
                std::string output = dx::console::execute(world ? world->player() : nullptr, rest);
                if (!output.empty()) {
                    std::printf("%s\n", output.c_str());
                }
            } else if (verb == "shot") {
                pendingShot = rest;
            } else if (verb == "state") {
                dx::UObject* player = world ? world->player() : nullptr;
                if (player) {
                    dx::Vector location = dx::actor::Location(player);
                    std::printf("player at %.1f %.1f %.1f yaw %d state %s health %d\n", static_cast<double>(location.x), static_cast<double>(location.y), static_cast<double>(location.z), dx::actor::Rotation(player).yaw & 65535, dx::vm::stateName(player).c_str(), dx::pawn::Health(player));
                }
            } else if (world) {
                worldAction(*world, verb, rest);
            }
            std::fflush(stdout);
        }

        void begin()
        {
            for (const std::string& command : options.commands) {
                dx::console::execute(world ? world->player() : nullptr, command);
            }
            last = SDL_GetPerformanceCounter();
        }

        int run()
        {
            begin();
            while (running) {
                step();
            }
            return 0;
        }

        void step()
        {
#ifdef __vita__
            uint64_t frameStart = SDL_GetPerformanceCounter();
#endif
            processEvents();
            bool gui = dx::extension::wantsMouse();
            if (gui != guiMode) {
                guiMode = gui;
#ifndef __vita__
                SDL_SetRelativeMouseMode(gui ? SDL_FALSE : SDL_TRUE);
                float cursorX = 0;
                float cursorY = 0;
                if (gui && dx::extension::cursorPosition(cursorX, cursorY)) {
                    int windowWidth = 0;
                    int windowHeight = 0;
                    getWindowSize(window, &windowWidth, &windowHeight);
                    int drawWidth = 0;
                    int drawHeight = 0;
                    getDrawableSize(window, &drawWidth, &drawHeight);
                    if (drawWidth > 0 && drawHeight > 0) {
                        SDL_WarpMouseInWindow(window, static_cast<int>(cursorX * static_cast<float>(windowWidth) / static_cast<float>(drawWidth)), static_cast<int>(cursorY * static_cast<float>(windowHeight) / static_cast<float>(drawHeight)));
                    }
                }
#endif
            }
            uint64_t now = SDL_GetPerformanceCounter();
            float delta = static_cast<float>(now - last) / static_cast<float>(SDL_GetPerformanceFrequency());
            last = now;
            if (options.frames >= 0) {
                delta = 1.0f / 30.0f;
            }
#ifdef __vita__
            delta = std::min(delta, 0.1f);
#endif
            viewportTime += static_cast<double>(delta);
            applyPlayerSpeed();
            dx::deusex::applyVanillaFixes();
            applyRenderOptions();
#ifdef __vita__
            uint64_t tAfterTick = SDL_GetPerformanceCounter();
#endif
            if (world) {
                world->tick(delta);
            }
            pollNetwork(delta);
#ifdef __vita__
            uint64_t tExt0 = SDL_GetPerformanceCounter();
            vitaExtTickAccum += delta;
            if (gui || vitaWheelMode != 0 || vitaImeActive || (vitaHudSkippedLast && vitaExtTickAccum >= 0.050f) || vitaExtTickAccum >= 0.095f) {
                dx::extension::tick(vitaExtTickAccum);
                vitaExtTickAccum = 0.0f;
            }
            vitaExtTickSum += static_cast<double>(SDL_GetPerformanceCounter() - tExt0) * 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency());
#else
            dx::extension::tick(delta);
#endif
            dx::UObject* console = scriptConsole();
            if (console) {
                dx::vm::Call(console, dx::Name("Tick")).f(delta).run();
                int height = 0;
                getDrawableSize(window, nullptr, &height);
                dx::console::ConsoleLines(console) = static_cast<int32_t>(std::min(dx::console::ConsolePos(console) * static_cast<float>(height), static_cast<float>(height)));
            }
            handleTravel();
#ifdef __vita__
            uint64_t tBeforeRender = SDL_GetPerformanceCounter();
#endif
            int width = 0;
            int height = 0;
            getDrawableSize(window, &width, &height);
            render(width, height);
#ifdef DX_VITA_GXM
            float frameBrightness = static_cast<float>(std::atof(dx::config::system().get(videoSection(), "Brightness").value_or("0.6").c_str()));
#else
            renderer->applyBrightness(static_cast<float>(std::atof(dx::config::system().get(videoSection(), "Brightness").value_or("0.6").c_str())));
#endif
#ifdef __vita__
            uint64_t tAfterRender = SDL_GetPerformanceCounter();
#endif
            dx::audio::update(viewLocation, viewRotation, delta);
            if (!pendingShot.empty()) {
#ifdef DX_VITA_GXM
                dx::gxm::VitaRenderThread::waitIdle();
#endif
                std::vector<uint8_t> pixels;
                int shotWidth = 0;
                int shotHeight = 0;
                renderer->readPixels(pixels, shotWidth, shotHeight);
                saveBmp(pendingShot, pixels, shotWidth, shotHeight);
                pendingShot.clear();
            }
            frame++;
            for (const auto& [actionFrame, action] : options.actions) {
                if (actionFrame == frame) {
                    scriptedAction(action);
                }
            }
            if (options.control) {
                for (const std::string& line : controlLines()) {
                    scriptedAction(line);
                    std::printf("done\n");
                    std::fflush(stdout);
                }
            }
            if (options.frames >= 0 && frame >= options.frames) {
                if (!options.screenshot.empty()) {
#ifdef DX_VITA_GXM
                    dx::gxm::VitaRenderThread::waitIdle();
#endif
                    std::vector<uint8_t> pixels;
                    int shotWidth = 0;
                    int shotHeight = 0;
                    renderer->readPixels(pixels, shotWidth, shotHeight);
                    saveBmp(options.screenshot, pixels, shotWidth, shotHeight);
                }
                running = false;
            }
#ifdef __vita__
            uint64_t tBeforeSwap = SDL_GetPerformanceCounter();
#ifdef DX_VITA_GXM
            {
                bool ime = vitaImeActive;
                if (vitaFramePipelined && world && world->level) {
                    dx::ULevel* level = world->level;
                    dx::Vector loc = viewLocation;
                    dx::Rotator rot = viewRotation;
                    float fov = viewFov;
                    dx::UObject* va = vitaPipelineViewActor;
                    int rw = width;
                    int rh = height;
                    dx::gxm::VitaRenderThread::submit([this, rw, rh, level, loc, rot, fov, va, ime, frameBrightness]() {
                        uint64_t rt0 = SDL_GetPerformanceCounter();
                        renderer->beginFrame(rw, rh);
                        renderer->drawScene(level, vitaRenderActorsSnap, loc, rot, fov, va);
                        renderer->beginAsyncOcclusion(level, loc, rot, fov);
                        for (const VitaDeferredOverlay& ov : vitaDeferredOverlays) {
                            if (ov.actor && !ov.actor->destroyed) {
                                renderer->drawActorOverlay(ov.actor, ov.loc, ov.rot, ov.fov, ov.clearZ);
                            }
                        }
                        renderer->canvas().replayDeferredFrame();
                        renderer->endFrame();
                        renderer->applyBrightness(frameBrightness);
                        dx::gxm::swapBuffers(ime);
                        uint64_t rt1 = SDL_GetPerformanceCounter();
                        vitaLastRenderThreadMs = static_cast<double>(rt1 - rt0) * 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency());
                    });
                } else {
                    auto finishAndSwap = [this, ime, frameBrightness]() {
                        renderer->canvas().replayDeferredFrame();
                        renderer->endFrame();
                        renderer->applyBrightness(frameBrightness);
                        dx::gxm::swapBuffers(ime);
                    };
                    if (ime || !pendingShot.empty()) {
                        dx::gxm::VitaRenderThread::runSync(std::move(finishAndSwap));
                    } else {
                        dx::gxm::VitaRenderThread::submit(std::move(finishAndSwap));
                    }
                }
            }
#else
            vglSwapBuffers(vitaImeActive ? GL_TRUE : GL_FALSE);
#endif
            uint64_t tAfterSwap = SDL_GetPerformanceCounter();
            double freq = static_cast<double>(SDL_GetPerformanceFrequency());
            double tickMs = static_cast<double>(tBeforeRender - tAfterTick) * 1000.0 / freq;
            double sceneMs = (vitaAfterScene >= tBeforeRender) ? static_cast<double>(vitaAfterScene - tBeforeRender) * 1000.0 / freq : 0.0;
            double hudMs = (vitaAfterScene >= tBeforeRender) ? static_cast<double>(tAfterRender - vitaAfterScene) * 1000.0 / freq : static_cast<double>(tAfterRender - tBeforeRender) * 1000.0 / freq;
            double audMs = static_cast<double>(tBeforeSwap - tAfterRender) * 1000.0 / freq;
            double swapMs = static_cast<double>(tAfterSwap - tBeforeSwap) * 1000.0 / freq;
            double workMs = static_cast<double>(tAfterSwap - frameStart) * 1000.0 / freq;
            vitaLastWorkMs = workMs;
            vitaWorkMsSum += workMs;
            vitaWorkMsMax = std::max(vitaWorkMsMax, workMs);
            vitaFrameCount++;
            if (frame <= 3 || vitaFrameCount >= 30) {
                double avgWork = vitaWorkMsSum / static_cast<double>(vitaFrameCount);
                double fps = delta > 0.0f ? (1.0 / static_cast<double>(delta)) : 0.0;
#ifdef DX_VITA_GXM
                unsigned err = 0;
#else
                unsigned err = static_cast<unsigned>(glGetError());
#endif
#ifdef DX_VITA_GXM
                vitaLog("[PERF] frame=%d fps=%.1f clk=%d/%d tick=%.1fms scene=%.1fms rt=%.1fms hud=%.1fms aud=%.1fms swap=%.1fms avg=%.1fms max=%.1fms glErr=0x%x\n",
                    frame, fps, scePowerGetArmClockFrequency(), scePowerGetGpuClockFrequency(), tickMs, sceneMs, vitaLastRenderThreadMs, hudMs, audMs, swapMs, avgWork, vitaWorkMsMax, err);
#else
                vitaLog("[PERF] frame=%d fps=%.1f clk=%d/%d tick=%.1fms scene=%.1fms hud=%.1fms aud=%.1fms swap=%.1fms avg=%.1fms max=%.1fms glErr=0x%x\n",
                    frame, fps, scePowerGetArmClockFrequency(), scePowerGetGpuClockFrequency(), tickMs, sceneMs, hudMs, audMs, swapMs, avgWork, vitaWorkMsMax, err);
#endif
                if (vitaFrameCount >= 30) {
                    vitaWorkMsSum = 0.0;
                    vitaWorkMsMax = 0.0;
                    vitaFrameCount = 0;
                }
            }
            // Precise 30 FPS cap (33.333 ms target): only sleep for remaining budget, never penalize slow frames
            if (workMs < 33.333) {
                sceKernelDelayThread(static_cast<SceUInt>((33.333 - workMs) * 1000.0));
            }
#else
            SDL_GL_SwapWindow(window);
            limitFrameRate();
            if (options.fps > 0) {
                SDL_Delay(static_cast<uint32_t>(1000 / options.fps));
            }
#endif
        }

        bool isRunning() const
        {
            return running;
        }

    private:
        SDL_Window* window;
        Options options;
        std::unique_ptr<dx::SceneRenderer> renderer;
        std::unique_ptr<dx::World> world;
        std::unique_ptr<dx::net::Transport> transport;
        std::unique_ptr<dx::net::Driver> driver;
        std::string joinOptions;
        dx::UObject* canvasObject = nullptr;
        std::string pendingMap;
        int32_t pendingTravelType = dx::TRAVEL_Partial;
        std::string pendingShot;
        dx::Vector viewLocation;
        dx::Rotator viewRotation;
        float viewFov = 90;
        int frameWidth = 1;
        double viewportTime = 0;
        int frameHeight = 1;
        bool running = true;
        uint64_t last = 0;
        int frame = 0;
        bool guiMode = true;
        float appliedPlayerSpeed = 1.0f;
        int appliedVSync = -1;
        uint64_t frameDeadline = 0;
        std::unordered_map<dx::UClass*, std::pair<float, float>> basePlayerSpeeds;
#ifdef __vita__
        uint32_t vitaPrevButtons = 0;
        bool vitaWasInUi = false;
        bool vitaFireHeld = false;
        uint8_t vitaMoveMask = 0;
        bool vitaTouchDown = false;
        bool vitaLeanLeftDown = false;
        bool vitaLeanRightDown = false;
        float vitaCursorX = 480.0f;
        float vitaCursorY = 272.0f;
        double vitaWorkMsSum = 0.0;
        double vitaWorkMsMax = 0.0;
        uint64_t vitaAfterScene = 0;
        int vitaFrameCount = 0;
        bool vitaImeActive = false;
        SceWChar16 vitaImeTitle[64] = {};
        SceWChar16 vitaImeInitial[128] = {};
        SceWChar16 vitaImeResult[128] = {};
        double vitaSquareDownTime = 0.0;
        bool vitaSquareHeldFired = false;
        double vitaUpDownTime = 0.0;
        bool vitaUpHeldFired = false;
        double vitaDownDownTime = 0.0;
        bool vitaDownHeldFired = false;
        double vitaLDownTime = 0.0;
        bool vitaLCarcassHold = false;
        bool vitaLCarcassFired = false;
        double vitaLastWorkMs = 0.0;
        double vitaExtTickSum = 0.0;
        float vitaExtTickAccum = 0.0f;
        bool vitaHudSkippedLast = false;
        double vitaRightDownTime = 0.0;
        double vitaLeftDownTime = 0.0;
        int vitaSelectedAugHotKey = 3;
        int vitaWheelMode = 0; // 0=closed, 1=belt, 2=aug
        int vitaWheelSelected = -1;
        std::vector<VitaWheelEntry> vitaWheelEntries;
        dx::UFont* vitaWheelFont = nullptr;
        bool vitaGyroEnabled = false;
        float vitaGyroSens = 1.0f;
#ifdef DX_VITA_GXM
        struct VitaDeferredOverlay {
            dx::UObject* actor = nullptr;
            dx::Vector loc {};
            dx::Rotator rot {};
            float fov = 90.0f;
            bool clearZ = true;
        };
        bool vitaDeferOverlays = false;
        bool vitaFramePipelined = false;
        dx::UObject* vitaPipelineViewActor = nullptr;
        std::vector<VitaDeferredOverlay> vitaDeferredOverlays;
        std::vector<dx::UObject*> vitaRenderActorsSnap;
        double vitaLastRenderThreadMs = 0.0;
#endif
#endif
    };
}

namespace {
    int runHeadless(const Options& options)
    {
        SDL_Init(SDL_INIT_TIMER);
        dx::engine::initialize(dx::config::findGameRoot(DEUSEX_GAME_DATA).string());
        loadDeusExClasses();
        bool server = options.dedicated;
        std::unique_ptr<dx::net::Transport> transport = server ? listenOn(listenPort(options)) : connectTo(options.map.substr(0, options.map.find_first_of("?/")));
        if (!transport) {
            std::fprintf(stderr, server ? "cannot listen on port %d\n" : "cannot connect\n", listenPort(options));
            return 1;
        }
        dx::net::Driver driver(*transport, server);
        std::unique_ptr<dx::World> world;
        std::string pendingMap;
        if (server) {
            pendingMap = options.map.empty() ? std::string("DXMP_Smuggler?game=DeusEx.DeathMatchGame") : options.map;
        }
        int32_t pendingTravelType = dx::TRAVEL_Absolute;
        bool running = true;
        dx::console::openMapHook = [&](const std::string& url, int32_t travelType) {
            if (server) {
                pendingMap = url;
                pendingTravelType = travelType;
            }
        };
        dx::console::quitHook = [&]() {
            running = false;
        };
        uint64_t last = SDL_GetPerformanceCounter();
        while (running) {
            if (world && world->travelPending) {
                world->travelPending = false;
                if (server) {
                    pendingMap = world->travelUrl;
                    pendingTravelType = world->travelType;
                }
            }
            if (!server && !driver.welcomeUrl.empty()) {
                pendingMap = driver.welcomeUrl;
                pendingTravelType = dx::TRAVEL_Absolute;
                driver.welcomeUrl.clear();
            }
            if (!pendingMap.empty()) {
                std::string url = dx::travelUrl(world ? world->url : std::string(), pendingMap, pendingTravelType);
                pendingMap.clear();
                dx::extension::reset();
                driver.setWorld(nullptr);
                if (world && world->level) {
                    dx::objects::unloadPackage(world->level->outermost()->name);
                }
                world.reset();
                world = std::make_unique<dx::World>();
                world->netMode = server ? dx::NM_DedicatedServer : dx::NM_Client;
                world->netPort = server ? listenPort(options) : 0;
                world->inputHook = [](dx::UObject* player, float delta) {
                    dx::console::readInput(player, delta);
                };
                driver.setWorld(world.get());
                if (!world->loadMap(url)) {
                    std::fprintf(stderr, "cannot load %s\n", url.c_str());
                    return 1;
                }
                if (server) {
                    std::printf("server running %s on port %d\n", world->url.c_str(), listenPort(options));
                    std::fflush(stdout);
                } else {
                    driver.join(joinOptionsFor(options.map));
                }
                for (const std::string& command : options.commands) {
                    dx::console::execute(nullptr, command);
                }
            }
            uint64_t now = SDL_GetPerformanceCounter();
            float delta = static_cast<float>(now - last) / static_cast<float>(SDL_GetPerformanceFrequency());
            last = now;
            if (world) {
                world->tick(delta);
            }
            driver.tick(delta);
            if (driver.closed) {
                std::printf("disconnected: %s\n", driver.failure.c_str());
                return 1;
            }
            if (options.control && world) {
                for (const std::string& line : controlLines()) {
                    size_t space = line.find(' ');
                    std::string verb = line.substr(0, space);
                    std::string rest = space == std::string::npos ? std::string() : line.substr(space + 1);
                    if (verb == "exec") {
                        dx::console::execute(world->player(), rest);
                    } else if (verb == "press" || verb == "release") {
                        dx::console::key(dx::console::keyFromName(rest), verb == "press" ? dx::IST_Press : dx::IST_Release, 0);
                    } else {
                        worldAction(*world, verb, rest);
                    }
                    std::printf("done\n");
                    std::fflush(stdout);
                }
            }
            SDL_Delay(20);
        }
        driver.setWorld(nullptr);
        return 0;
    }
}

int main(int argc, char** argv)
{
#ifdef __vita__
    // Pin main thread (World::tick) to Core 0 so it never migrates onto Cores 1/2/3 and contends
    // with dx_render_thread (Core 2), pose_w0 (Core 1), and pose_w1/AsyncVis (Core 3).
    sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, SCE_KERNEL_CPU_MASK_USER_0);
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(166);
    scePowerSetGpuXbarClockFrequency(166);
    vitaLogReset();
    vitaLog("OpenDE PS Vita starting (444MHz CPU, 166MHz GPU, 222MHz Bus, 166MHz Xbar, 720x408 3D, 30fps cap)...\n");

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
    sceMotionStartSampling();
    sceMotionSetGyroBiasCorrection(1);
    sceMotionSetDeadband(1);

    if (SDL_Init(SDL_INIT_TIMER | SDL_INIT_AUDIO) != 0) {
        vitaLog("SDL_Init failed: %s\n", SDL_GetError());
        sceKernelExitProcess(1);
        return 1;
    }
    vitaLog("SDL_Init ok\n");

#ifdef DX_VITA_GXM
    if (!dx::gxm::initialize()) {
        vitaLog("[GXM] dx::gxm::initialize failed\n");
        vitaLogFlush();
        sceKernelExitProcess(1);
        return 1;
    }
    vitaLog("[GXM] native sceGxm initialized (960x544 display, 720x408 3D RT)\n");
    if (dx::gxm::VitaRenderThread::start()) {
        dx::setVitaBeforeCleanupHook([]() {
            dx::gxm::VitaRenderThread::waitIdle();
        });
        vitaLog("[RenderThread] dedicated Core 2 render thread started (pipelined Tick || Render)\n");
    }
    dx::gxm::presentLoadingScreen("DEUS EX", "STARTING SYSTEM...", 0.05f);
#else
    vglUseTripleBuffering(GL_TRUE);
    vglWaitVblankStart(GL_FALSE);
    // All shaders are precompiled offline to .gxp (no SceShaccCg runtime compiler needed).
    // Note: vglInitExtended returns GL_TRUE only if it fell back to a lower resolution; GL_FALSE means exact resolution succeeded.
    vglInitExtended(0x400000, VitaScreenWidth, VitaScreenHeight, 16 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    vitaLog("vglInitExtended ok\n");
    // Cleanly stop vitaGL's background splashscreen thread before compiling shaders or loading assets.
    glClearColor(0.05f, 0.08f, 0.18f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    vglSwapBuffers(GL_FALSE);
    vitaLog("vitaGL splashscreen cleared\n");
#endif

    Options options = parseOptions(argc, argv);
    options.width = VitaScreenWidth;
    options.height = VitaScreenHeight;
    dx::vm::setCriticalHandler([](const std::string& message) {
        vitaLog("Critical Error: %s\n", message.c_str());
        vitaLogFlush();
        sceKernelExitProcess(1);
    });

    int result = 0;
    try {
        Game game(nullptr, options);
        vitaLog("Calling game.start()...\n");
        if (!game.start()) {
            vitaLog("failed to start game (check ux0:data/DXV/game-data/System/DeusEx.u or ux0:data/DXV/System/DeusEx.u)\n");
            result = 1;
        } else {
            vitaLog("Game started successfully, entering main loop...\n");
            result = game.run();
        }
    } catch (const std::exception& error) {
        vitaLog("Exception: %s\n", error.what());
        result = 1;
    } catch (...) {
        vitaLog("Unknown C++ exception\n");
        result = 1;
    }
    vitaLog("Exiting with code %d\n", result);
    vitaLogFlush();
#ifdef DX_VITA_GXM
    dx::setVitaBeforeCleanupHook(nullptr);
    dx::gxm::VitaRenderThread::shutdown();
#endif
    dx::audio::shutdown();
    SDL_Quit();
    sceKernelExitProcess(result);
    return result;
#else
    Options options = parseOptions(argc, argv);
    if (options.dedicated || options.headless) {
        return runHeadless(options);
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
#ifdef __EMSCRIPTEN__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#endif
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_Window* window = SDL_CreateWindow("Deus Ex", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, options.width, options.height, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GLContext context = SDL_GL_CreateContext(window);
    if (!context) {
        std::fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return 1;
    }
    if (!gladLoadGL(reinterpret_cast<GLADloadfunc>(SDL_GL_GetProcAddress))) {
        std::fprintf(stderr, "failed to load OpenGL\n");
        return 1;
    }
    SDL_GL_SetSwapInterval(options.frames >= 0 ? 0 : 1);
    SDL_StartTextInput();
    SDL_ShowCursor(SDL_DISABLE);
    dx::vm::setCriticalHandler([window](const std::string& message) {
        std::fprintf(stderr, "Critical Error: %s\n", message.c_str());
        std::fflush(stderr);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Critical Error", message.c_str(), window);
        std::_Exit(1);
    });
#ifdef __EMSCRIPTEN__
    try {
        Game* game = new Game(window, options);
        if (!game->start()) {
            std::fprintf(stderr, "failed to start game\n");
            return 1;
        }
        game->begin();
        emscripten_set_click_callback("#fullscreen", nullptr, true, [](int, const EmscriptenMouseEvent*, void*) -> EM_BOOL {
            dx::console::toggleFullscreenHook();
            return true;
        });
        emscripten_set_main_loop_arg(
            [](void* argument) {
                Game* running = static_cast<Game*>(argument);
                try {
                    running->step();
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "error: %s\n", error.what());
                    emscripten_cancel_main_loop();
                    return;
                }
                if (!running->isRunning()) {
                    emscripten_cancel_main_loop();
                }
            },
            game, 0, true);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
    return 0;
#else
    int result = 0;
    try {
        Game game(window, options);
        if (!game.start()) {
            std::fprintf(stderr, "failed to start game\n");
            result = 1;
        } else {
            result = game.run();
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Deus Ex", error.what(), window);
        result = 1;
    }
    dx::audio::shutdown();
    SDL_GL_DeleteContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return result;
#endif
#endif
}
