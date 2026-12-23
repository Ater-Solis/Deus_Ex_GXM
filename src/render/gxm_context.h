#pragma once

#ifdef DX_VITA_GXM

#include "render/render_device.h"

#include <psp2/gxm.h>

#include <cstddef>
#include <cstdint>

namespace dx::gxm {
    constexpr int DisplayWidth = 960;
    constexpr int DisplayHeight = 544;
    constexpr int DisplayStride = 960;
    constexpr int DisplayBufferCount = 3;

    constexpr int SceneWidth = 720;
    constexpr int SceneHeight = 408;
    constexpr int SceneStride = 720;
    // When 3D scene resolution matches Display resolution, skip the offscreen RT and full-screen blit pass.
    constexpr bool DirectToDisplay = (SceneWidth == DisplayWidth && SceneHeight == DisplayHeight);

    constexpr uint32_t MaxIdentityIndices = 131072;
    constexpr int32_t ProgramVariantCount = 9;
    constexpr int32_t BlendModeCount = 6;

    struct VertexUniformParams {
        const SceGxmProgramParameter* uViewProj = nullptr;
        const SceGxmProgramParameter* uPan = nullptr;
        const SceGxmProgramParameter* uScale = nullptr;
        const SceGxmProgramParameter* uFullbright = nullptr;
        const SceGxmProgramParameter* uTint = nullptr;
        const SceGxmProgramParameter* uEye = nullptr;
        const SceGxmProgramParameter* uForward = nullptr;
        const SceGxmProgramParameter* uDetailDistance = nullptr;
        const SceGxmProgramParameter* uModelOrigin = nullptr;
        const SceGxmProgramParameter* uModelX = nullptr;
        const SceGxmProgramParameter* uModelY = nullptr;
        const SceGxmProgramParameter* uModelZ = nullptr;
        const SceGxmProgramParameter* uAmbient = nullptr;
        const SceGxmProgramParameter* uMeshParams = nullptr;
        const SceGxmProgramParameter* uMeshLightCount = nullptr;
        const SceGxmProgramParameter* uMeshLightPos[4] = {};
        const SceGxmProgramParameter* uMeshLightColor[4] = {};
        const SceGxmProgramParameter* uMeshLightSpot[4] = {};
    };

    struct FragmentUniformParams {
        const SceGxmProgramParameter* uTextured = nullptr;
        const SceGxmProgramParameter* uHasLightmap = nullptr;
        const SceGxmProgramParameter* uIsFog = nullptr;
        const SceGxmProgramParameter* uTint = nullptr;
        const SceGxmProgramParameter* uLightCount = nullptr;
        const SceGxmProgramParameter* uLightPosition = nullptr;
        const SceGxmProgramParameter* uLightColor = nullptr;
        const SceGxmProgramParameter* uLightDirection = nullptr;
    };

    bool initialize();
    void shutdown();
    void swapBuffers(bool imeActive);
    void presentLoadingScreen(const char* title, const char* subtitle, float progress);

    SceGxmContext* context();
    SceGxmShaderPatcher* shaderPatcher();
    uint64_t frameIndex();

    void* allocGpu(size_t size, size_t alignment = 16, bool preferCdram = true);
    void freeGpuDeferred(void* ptr);
    void drainDeferredFrees();

    // Per-frame triple-buffered ring allocators for dynamic vertices & indices (no free needed).
    void* allocFrameVertices(size_t bytes);
    uint32_t* allocFrameIndices(uint32_t count);
    const uint32_t* identityIndexBuffer();
    const void* zeroVertexStream();

    // Scene lifecycle (offscreen 640x368 vs display 960x544).
    void beginDisplayScene();
    void beginOffscreenScene();
    void endCurrentScene();
    bool inOffscreenScene();
    int currentTargetWidth();
    int currentTargetHeight();

    // Hardware clear via fullscreen triangle (restores active viewport/depth/cull state).
    void clear(bool color, bool depth, float depthValue);
    void setGammaExponent(float exponent);
    void blitOffscreenToDisplay();
    void readDisplayPixels(int width, int height, uint8_t* rgba);

    // Pre-patched uber-shader accessors.
    SceGxmVertexProgram* getVertexProgram(int32_t variant);
    const VertexUniformParams& getVertexParams(int32_t variant);
    SceGxmFragmentProgram* getFragmentProgram(int32_t variant, BlendMode blend, bool colorWrite);
    const FragmentUniformParams& getFragmentParams(int32_t variant);

    // State sync helpers so clear()/blit() can restore caller's pipeline state.
    void setActiveDepthState(bool test, bool write, DepthFunc func);
    void setActiveCullState(bool enabled, bool frontClockwise);
    void setActiveViewport(int x, int y, int w, int h, float nearRange, float farRange);
    void setActiveScissor(bool enabled, int x, int y, int w, int h);
    void applyViewportAndScissor();
    void applyDepthAndCull();
}

#endif
