#include "render/texture_cache.h"

#include "core/objects.h"
#include "engine/props_engine.h"

#include <glad/gl.h>

#include <algorithm>
#include <bit>
#include <exception>
#include <vector>
#ifdef __vita__
#include <SDL_mutex.h>
#include <SDL_thread.h>
#include <psp2/kernel/threadmgr.h>
#endif

namespace dx {
    namespace {
        void setParameters(bool smooth, int32_t levels, bool trilinear, float anisotropy)
        {
#ifndef __vita__
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levels - 1);
#endif
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            if (smooth) {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, levels > 1 ? (trilinear ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            } else {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, levels > 1 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            }
            if (GLAD_GL_ARB_texture_filter_anisotropic || GLAD_GL_EXT_texture_filter_anisotropic) {
                glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY, smooth && levels > 1 ? anisotropy : 1.0f);
            }
        }
#ifdef __vita__
        struct AsyncProcWorker {
            SDL_Thread* thread = nullptr;
            SDL_sem* sem = nullptr;
            SDL_mutex* mutex = nullptr;
            ProceduralTextures* owner = nullptr;
            UTexture* jobTex = nullptr;
            double jobTime = 0.0;
            bool jobMasked = false;
            bool busy = false;
            bool ready = false;
            UTexture* readyTex = nullptr;
            uint32_t readyW = 0;
            uint32_t readyH = 0;
            bool readyMasked = false;
            std::vector<uint8_t> scratchRgba;
            std::vector<uint16_t> readyPacked;

            void ensureStarted()
            {
                if (thread) {
                    return;
                }
                sem = SDL_CreateSemaphore(0);
                mutex = SDL_CreateMutex();
                auto entry = [](void* arg) -> int {
                    AsyncProcWorker* self = static_cast<AsyncProcWorker*>(arg);
                    sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, 0x70000);
                    sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 172);
                    while (true) {
                        SDL_SemWait(self->sem);
                        SDL_LockMutex(self->mutex);
                        ProceduralTextures* proc = self->owner;
                        UTexture* tex = self->jobTex;
                        double t = self->jobTime;
                        bool masked = self->jobMasked;
                        if (!proc || !tex) {
                            self->busy = false;
                            SDL_UnlockMutex(self->mutex);
                            continue;
                        }
                        self->scratchRgba.clear();
                        uint32_t w = 0;
                        uint32_t h = 0;
                        bool changed = proc->update(tex, t, self->scratchRgba, w, h);
                        if (changed && !self->scratchRgba.empty() && w > 0 && h > 0) {
                            size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);
                            self->readyPacked.resize(pixelCount);
                            const uint8_t* rgba = self->scratchRgba.data();
                            if (masked) {
                                for (size_t i = 0; i < pixelCount; i++) {
                                    uint16_t r = static_cast<uint16_t>(rgba[i * 4 + 0] >> 3);
                                    uint16_t g = static_cast<uint16_t>(rgba[i * 4 + 1] >> 3);
                                    uint16_t b = static_cast<uint16_t>(rgba[i * 4 + 2] >> 3);
                                    uint16_t a = rgba[i * 4 + 3] >= 128 ? 1u : 0u;
                                    self->readyPacked[i] = static_cast<uint16_t>((r << 11) | (g << 6) | (b << 1) | a);
                                }
                            } else {
                                for (size_t i = 0; i < pixelCount; i++) {
                                    uint16_t r = static_cast<uint16_t>(rgba[i * 4 + 0] >> 3);
                                    uint16_t g = static_cast<uint16_t>(rgba[i * 4 + 1] >> 2);
                                    uint16_t b = static_cast<uint16_t>(rgba[i * 4 + 2] >> 3);
                                    self->readyPacked[i] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                                }
                            }
                            self->readyTex = tex;
                            self->readyW = w;
                            self->readyH = h;
                            self->readyMasked = masked;
                            self->ready = true;
                        }
                        self->busy = false;
                        SDL_UnlockMutex(self->mutex);
                    }
                    return 0;
                };
                thread = SDL_CreateThread(entry, "proc_tex", this);
            }

            void flush()
            {
                if (!mutex) {
                    return;
                }
                while (true) {
                    SDL_LockMutex(mutex);
                    bool b = busy;
                    if (!b) {
                        ready = false;
                        readyTex = nullptr;
                        jobTex = nullptr;
                        SDL_UnlockMutex(mutex);
                        return;
                    }
                    SDL_UnlockMutex(mutex);
                    sceKernelDelayThread(500);
                }
            }
        };
        AsyncProcWorker asyncProc;
#endif
    }

    TextureCache::TextureCache()
    {
        uint8_t pixel[4] = { 255, 255, 255, 255 };
        glGenTextures(1, &whiteTexture);
        glBindTexture(GL_TEXTURE_2D, whiteTexture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        setParameters(false, 1, false, 1.0f);
        if (GLAD_GL_ARB_texture_filter_anisotropic || GLAD_GL_EXT_texture_filter_anisotropic) {
            glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &maxAnisotropy);
        }
    }

    TextureCache::~TextureCache()
    {
        clear();
        glDeleteTextures(1, &whiteTexture);
    }

    void TextureCache::clear()
    {
        for (auto& [texture, info] : textures) {
            glDeleteTextures(1, &info.id);
        }
        textures.clear();
        for (auto& [texture, info] : maskedTextures) {
            glDeleteTextures(1, &info.id);
        }
        maskedTextures.clear();
        animations.clear();
        proceduralFrames.clear();
#ifdef __vita__
        for (auto& [texture, altId] : proceduralAltIds) {
            if (altId) {
                glDeleteTextures(1, &altId);
            }
        }
        proceduralAltIds.clear();
        asyncProc.flush();
#endif
        procedural.clear();
        replacements.rescan();
    }

    void TextureCache::resetProcedural(UTexture* texture)
    {
        procedural.reset(texture);
    }

    uint32_t TextureCache::white()
    {
        return whiteTexture;
    }

    void TextureCache::beginFrame(double now)
    {
        time = now;
        frame++;
    }

    UTexture* TextureCache::animated(UTexture* texture)
    {
        if (!texture || !texture->data || !texture::AnimNext(texture)) {
            return texture;
        }
        return advance(texture, animations[texture], time, constantRate);
    }

    UTexture* TextureCache::advance(UTexture* texture, TextureAnimation& animation, double now, float constantRate)
    {
        auto constantTimeTick = [&]() {
            UTexture* from = animation.current ? animation.current : texture;
            UObject* following = from->data ? texture::AnimNext(from) : nullptr;
            objects::ensureLoaded(following);
            UTexture* candidate = cast<UTexture>(following);
            animation.current = candidate ? candidate : texture;
        };
        if (now != animation.lastUpdate) {
            float delta = static_cast<float>(now - animation.lastUpdate);
            animation.lastUpdate = now;
            while (animation.primeCurrent < texture::PrimeCount(texture)) {
                animation.primeCurrent++;
                constantTimeTick();
            }
            float maxRate = texture::MaxFrameRate(texture);
            float minRate = texture::MinFrameRate(texture);
            if (maxRate == 0.0f && constantRate > 0.0f) {
                maxRate = constantRate;
                minRate = constantRate;
            }
            if (maxRate == 0.0f) {
                constantTimeTick();
            } else {
                float minTime = 1.0f / std::clamp(maxRate, 0.01f, 100.0f);
                float maxTime = 1.0f / std::clamp(minRate, 0.01f, 100.0f);
                animation.accumulator += delta;
                if (animation.accumulator >= minTime) {
                    constantTimeTick();
                    if (animation.accumulator < maxTime) {
                        animation.accumulator = 0;
                    } else {
                        animation.accumulator -= maxTime;
                        if (animation.accumulator > maxTime) {
                            animation.accumulator = maxTime;
                        }
                    }
                }
            }
        }
        return animation.current ? animation.current : texture;
    }

    const GLTextureInfo* TextureCache::get(UTexture* texture)
    {
        if (!texture) {
            return nullptr;
        }
        objects::ensureLoaded(texture);
        auto it = textures.find(texture);
        if (it != textures.end() && !it->second.procedural) {
            return it->second.id ? &it->second : nullptr;
        }
        bool isProcedural = it != textures.end() ? it->second.procedural : ProceduralTextures::isProcedural(texture);
        if (isProcedural) {
            uint64_t& lastFrame = proceduralFrames[texture];
#ifdef __vita__
            // Offload already-initialized large (>= 256x256) procedural textures (e.g. ocean water) to Core 0/2
            if (it != textures.end() && it->second.id && it->second.width * it->second.height >= 65536) {
                asyncProc.ensureStarted();
                SDL_LockMutex(asyncProc.mutex);
                if (asyncProc.ready && asyncProc.readyTex == texture) {
                    GLTextureInfo& info = it->second;
                    uint32_t& altId = proceduralAltIds[texture];
                    bool canSub = false;
                    if (info.width == asyncProc.readyW && info.height == asyncProc.readyH && info.masked == asyncProc.readyMasked) {
                        if (altId == 0) {
                            glGenTextures(1, &altId);
                            std::swap(info.id, altId);
                            canSub = false;
                        } else {
                            std::swap(info.id, altId);
                            canSub = true;
                        }
                    } else {
                        if (altId) {
                            glDeleteTextures(1, &altId);
                            altId = 0;
                        }
                        info.width = asyncProc.readyW;
                        info.height = asyncProc.readyH;
                        info.masked = asyncProc.readyMasked;
                    }
                    glBindTexture(GL_TEXTURE_2D, info.id);
                    if (info.masked) {
                        if (canSub) {
                            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(info.width), static_cast<GLsizei>(info.height), GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, asyncProc.readyPacked.data());
                        } else {
                            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(info.width), static_cast<GLsizei>(info.height), 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, asyncProc.readyPacked.data());
                        }
                    } else {
                        if (canSub) {
                            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(info.width), static_cast<GLsizei>(info.height), GL_RGB, GL_UNSIGNED_SHORT_5_6_5, asyncProc.readyPacked.data());
                        } else {
                            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, static_cast<GLsizei>(info.width), static_cast<GLsizei>(info.height), 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, asyncProc.readyPacked.data());
                        }
                    }
                    if (!canSub) {
                        info.smooth = true;
                        info.levels = 1;
                        setParameters(true, 1, trilinear, anisotropy);
                    }
                    asyncProc.ready = false;
                    asyncProc.readyTex = nullptr;
                }
                if (!asyncProc.busy && !asyncProc.ready && (lastFrame == 0 || frame - lastFrame >= 8)) {
                    lastFrame = frame;
                    asyncProc.owner = &procedural;
                    asyncProc.jobTex = texture;
                    asyncProc.jobTime = time;
                    asyncProc.jobMasked = texture->masked();
                    asyncProc.busy = true;
                    SDL_UnlockMutex(asyncProc.mutex);
                    SDL_SemPost(asyncProc.sem);
                } else {
                    SDL_UnlockMutex(asyncProc.mutex);
                }
                return &it->second;
            }
            if (it != textures.end() && lastFrame == frame) {
                return &it->second;
            }
#else
            if (it != textures.end() && lastFrame == frame) {
                return &it->second;
            }
#endif
            lastFrame = frame;
#ifdef __vita__
            static std::vector<uint8_t> rgba;
            rgba.clear();
            if (asyncProc.mutex) {
                SDL_LockMutex(asyncProc.mutex);
            }
#else
            std::vector<uint8_t> rgba;
#endif
            uint32_t width = 0;
            uint32_t height = 0;
            bool changed = procedural.update(texture, time, rgba, width, height);
#ifdef __vita__
            if (asyncProc.mutex) {
                SDL_UnlockMutex(asyncProc.mutex);
            }
#endif
            if (it != textures.end() && !changed) {
                return &it->second;
            }
            if (rgba.empty()) {
                return it != textures.end() ? &it->second : nullptr;
            }
            GLTextureInfo& info = textures[texture];
            info.procedural = true;
#ifdef __vita__
            // Double-buffer procedural GL texture IDs on Vita so glTexSubImage2D never stalls on the previous frame's GPU draw
            uint32_t& altId = proceduralAltIds[texture];
            bool canSub = false;
            if (info.id != 0 && info.width == width && info.height == height && info.masked == texture->masked()) {
                if (altId == 0) {
                    glGenTextures(1, &altId);
                    std::swap(info.id, altId);
                    canSub = false;
                } else {
                    std::swap(info.id, altId);
                    canSub = true;
                }
            } else {
                if (!info.id) {
                    glGenTextures(1, &info.id);
                }
                if (altId) {
                    glDeleteTextures(1, &altId);
                    altId = 0;
                }
            }
            info.width = width;
            info.height = height;
            info.masked = texture->masked();
            glBindTexture(GL_TEXTURE_2D, info.id);
            size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
            static std::vector<uint16_t> packed;
            packed.resize(pixelCount);
            if (info.masked) {
                for (size_t i = 0; i < pixelCount; i++) {
                    uint16_t r = static_cast<uint16_t>(rgba[i * 4 + 0] >> 3);
                    uint16_t g = static_cast<uint16_t>(rgba[i * 4 + 1] >> 3);
                    uint16_t b = static_cast<uint16_t>(rgba[i * 4 + 2] >> 3);
                    uint16_t a = rgba[i * 4 + 3] >= 128 ? 1u : 0u;
                    packed[i] = static_cast<uint16_t>((r << 11) | (g << 6) | (b << 1) | a);
                }
                if (canSub) {
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, packed.data());
                } else {
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, packed.data());
                }
            } else {
                for (size_t i = 0; i < pixelCount; i++) {
                    uint16_t r = static_cast<uint16_t>(rgba[i * 4 + 0] >> 3);
                    uint16_t g = static_cast<uint16_t>(rgba[i * 4 + 1] >> 2);
                    uint16_t b = static_cast<uint16_t>(rgba[i * 4 + 2] >> 3);
                    packed[i] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                }
                if (canSub) {
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGB, GL_UNSIGNED_SHORT_5_6_5, packed.data());
                } else {
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, packed.data());
                }
            }
            if (!canSub) {
                info.smooth = true;
                info.levels = 1;
                setParameters(true, 1, trilinear, anisotropy);
            }
#else
            if (!info.id) {
                glGenTextures(1, &info.id);
            }
            info.width = width;
            info.height = height;
            info.masked = texture->masked();
            glBindTexture(GL_TEXTURE_2D, info.id);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            info.smooth = true;
            info.levels = 1;
            setParameters(true, 1, trilinear, anisotropy);
#endif
            return &info;
        }

        GLTextureInfo& info = textures[texture];
        if (!texture->decodable()) {
            return nullptr;
        }
        return upload(texture, info, texture->masked()) ? &info : nullptr;
    }

    const GLTextureInfo* TextureCache::getMasked(UTexture* texture)
    {
        if (!texture) {
            return nullptr;
        }
        objects::ensureLoaded(texture);
        if (texture->masked() || texture->format() != 0 || ProceduralTextures::isProcedural(texture) || !texture->decodable()) {
            return get(texture);
        }
        auto it = maskedTextures.find(texture);
        if (it != maskedTextures.end()) {
            return it->second.id ? &it->second : nullptr;
        }
        GLTextureInfo& info = maskedTextures[texture];
        return upload(texture, info, true) ? &info : nullptr;
    }

    bool TextureCache::upload(UTexture* texture, GLTextureInfo& info, bool masked)
    {
        info.width = texture->width();
        info.height = texture->height();
        info.masked = masked;
        if (uploadReplacement(texture, info)) {
            return true;
        }
        glGenTextures(1, &info.id);
        glBindTexture(GL_TEXTURE_2D, info.id);
        int32_t levels = 0;
        for (size_t mip = 0; mip < texture->mips.size(); mip++) {
#ifdef __vita__
            if (mip > 0) {
                break;
            }
#endif
            const TextureMip& level = texture->mips[mip];
            if (level.width == 0 || level.height == 0) {
                break;
            }
            if (mip > 0 && (level.width != std::max(1u, info.width >> mip) || level.height != std::max(1u, info.height >> mip))) {
                break;
            }
#ifdef __vita__
            // Fast path: decode P8 paletted textures directly to 16-bit RGB565 / RGBA5551 with zero intermediate RGBA8 buffer
            size_t pixelCount = static_cast<size_t>(level.width) * static_cast<size_t>(level.height);
            std::vector<uint16_t> packed(pixelCount);
            if (texture->format() == 0) {
                UPalette* pal = texture->palette();
                if (!pal || pal->colors.size() < 256) {
                    break;
                }
                auto& mutLevel = const_cast<TextureMip&>(level);
                mutLevel.ensureData();
                if (mutLevel.data.size() < pixelCount) {
                    break;
                }
                // Pre-pack 256-entry palette once per mip
                uint16_t pal16[256];
                if (info.masked) {
                    pal16[0] = 0;
                    for (size_t c = 1; c < 256; c++) {
                        uint32_t color = pal->colors[c];
                        uint16_t r = static_cast<uint16_t>((color & 0xff) >> 3);
                        uint16_t g = static_cast<uint16_t>(((color >> 8) & 0xff) >> 3);
                        uint16_t b = static_cast<uint16_t>(((color >> 16) & 0xff) >> 3);
                        pal16[c] = static_cast<uint16_t>((r << 11) | (g << 6) | (b << 1) | 1u);
                    }
                    for (size_t i = 0; i < pixelCount; i++) {
                        packed[i] = pal16[mutLevel.data[i]];
                    }
                    glTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(mip), GL_RGBA, static_cast<GLsizei>(level.width), static_cast<GLsizei>(level.height), 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, packed.data());
                } else {
                    for (size_t c = 0; c < 256; c++) {
                        uint32_t color = pal->colors[c];
                        uint16_t r = static_cast<uint16_t>((color & 0xff) >> 3);
                        uint16_t g = static_cast<uint16_t>(((color >> 8) & 0xff) >> 2);
                        uint16_t b = static_cast<uint16_t>(((color >> 16) & 0xff) >> 3);
                        pal16[c] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                    }
                    for (size_t i = 0; i < pixelCount; i++) {
                        packed[i] = pal16[mutLevel.data[i]];
                    }
                    glTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(mip), GL_RGB, static_cast<GLsizei>(level.width), static_cast<GLsizei>(level.height), 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, packed.data());
                }
                if (mutLevel.lazyPackage && !mutLevel.data.empty()) {
                    mutLevel.data.clear();
                    mutLevel.data.shrink_to_fit();
                }
                levels++;
                if (level.width == 1 && level.height == 1) {
                    break;
                }
                continue;
            }
            std::vector<uint8_t> pixels;
            try {
                pixels = texture->rgba(mip);
            } catch (const std::exception&) {
                break;
            }
            if (level.lazyPackage && !level.data.empty()) {
                auto& mutLevel = const_cast<TextureMip&>(level);
                mutLevel.data.clear();
                mutLevel.data.shrink_to_fit();
            }
            if (info.masked) {
                for (size_t i = 0; i < pixelCount; i++) {
                    uint16_t r = static_cast<uint16_t>(pixels[i * 4 + 0] >> 3);
                    uint16_t g = static_cast<uint16_t>(pixels[i * 4 + 1] >> 3);
                    uint16_t b = static_cast<uint16_t>(pixels[i * 4 + 2] >> 3);
                    uint16_t a = pixels[i * 4 + 3] >= 128 ? 1u : 0u;
                    packed[i] = static_cast<uint16_t>((r << 11) | (g << 6) | (b << 1) | a);
                }
                glTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(mip), GL_RGBA, static_cast<GLsizei>(level.width), static_cast<GLsizei>(level.height), 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, packed.data());
            } else {
                for (size_t i = 0; i < pixelCount; i++) {
                    uint16_t r = static_cast<uint16_t>(pixels[i * 4 + 0] >> 3);
                    uint16_t g = static_cast<uint16_t>(pixels[i * 4 + 1] >> 2);
                    uint16_t b = static_cast<uint16_t>(pixels[i * 4 + 2] >> 3);
                    packed[i] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                }
                glTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(mip), GL_RGB, static_cast<GLsizei>(level.width), static_cast<GLsizei>(level.height), 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, packed.data());
            }
#else
            std::vector<uint8_t> pixels;
            try {
                pixels = texture->rgba(mip);
            } catch (const std::exception&) {
                break;
            }
            if (texture->format() == 0) {
                size_t count = std::min(level.data.size(), pixels.size() / 4);
                for (size_t i = 0; i < count; i++) {
                    pixels[i * 4 + 3] = level.data[i] == 0 ? 0 : 255;
                    if (info.masked && level.data[i] == 0) {
                        pixels[i * 4 + 0] = 0;
                        pixels[i * 4 + 1] = 0;
                        pixels[i * 4 + 2] = 0;
                    }
                }
            }
            glTexImage2D(GL_TEXTURE_2D, static_cast<GLint>(mip), GL_RGBA8, static_cast<GLsizei>(level.width), static_cast<GLsizei>(level.height), 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
#endif
            levels++;
            if (level.width == 1 && level.height == 1) {
                break;
            }
        }
        if (levels == 0) {
            glDeleteTextures(1, &info.id);
            info.id = 0;
            return false;
        }
        info.smooth = !texture::bNoSmooth(texture);
        info.levels = levels;
        setParameters(info.smooth, levels, trilinear, anisotropy);
        return true;
    }

    bool TextureCache::uploadReplacement(UTexture* texture, GLTextureInfo& info)
    {
        ReplacementImage image;
        if (!replacements.load(texture, image)) {
            return false;
        }
        if (info.masked) {
            for (size_t i = 0; i < image.rgba.size(); i += 4) {
                if (image.rgba[i + 3] == 0) {
                    image.rgba[i + 0] = 0;
                    image.rgba[i + 1] = 0;
                    image.rgba[i + 2] = 0;
                }
            }
        }
        glGenTextures(1, &info.id);
        glBindTexture(GL_TEXTURE_2D, info.id);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(image.width), static_cast<GLsizei>(image.height), 0, GL_RGBA, GL_UNSIGNED_BYTE, image.rgba.data());
        glGenerateMipmap(GL_TEXTURE_2D);
        info.smooth = !texture::bNoSmooth(texture);
        info.levels = static_cast<int32_t>(std::bit_width(std::max(image.width, image.height)));
        setParameters(info.smooth, info.levels, trilinear, anisotropy);
        return true;
    }

    void TextureCache::setConstantRate(float rate)
    {
        constantRate = rate;
        procedural.setConstantRate(rate);
    }

    void TextureCache::setFiltering(float newAnisotropy, bool newTrilinear)
    {
        newAnisotropy = std::clamp(newAnisotropy, 1.0f, maxAnisotropy);
        if (newAnisotropy == anisotropy && newTrilinear == trilinear) {
            return;
        }
        anisotropy = newAnisotropy;
        trilinear = newTrilinear;
        for (auto* cache : { &textures, &maskedTextures }) {
            for (auto& [texture, info] : *cache) {
                if (info.id) {
                    glBindTexture(GL_TEXTURE_2D, info.id);
                    setParameters(info.smooth, info.levels, trilinear, anisotropy);
                }
            }
        }
    }
}
