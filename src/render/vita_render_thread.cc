#ifdef DX_VITA_GXM

#include "render/vita_render_thread.h"

#include <psp2/kernel/threadmgr.h>

#include <atomic>
#include <cstdio>
#include <exception>

namespace dx::gxm {
    namespace {
        SceUID renderThreadId = -1;
        SceUID workReadySema = -1;
        SceUID workDoneSema = -1;
        std::atomic<bool> threadRunning { false };
        std::atomic<bool> stopRequested { false };
        std::atomic<bool> taskInFlight { false };
        std::function<void()> currentTask;

        int renderThreadEntry(SceSize /*args*/, void* /*argp*/)
        {
            while (true) {
                sceKernelWaitSema(workReadySema, 1, nullptr);
                if (stopRequested.load(std::memory_order_acquire)) {
                    break;
                }
                if (currentTask) {
                    try {
                        currentTask();
                    } catch (const std::exception& e) {
                        std::fprintf(stderr, "[RenderThread] exception: %s\n", e.what());
                    } catch (...) {
                        std::fprintf(stderr, "[RenderThread] unknown exception\n");
                    }
                    currentTask = nullptr;
                }
                taskInFlight.store(false, std::memory_order_release);
                sceKernelSignalSema(workDoneSema, 1);
            }
            return 0;
        }
    }

    bool VitaRenderThread::start()
    {
        if (threadRunning.load(std::memory_order_acquire)) {
            return true;
        }
        stopRequested.store(false, std::memory_order_release);
        taskInFlight.store(false, std::memory_order_release);
        workReadySema = sceKernelCreateSema("dx_rt_ready", 0, 0, 1, nullptr);
        workDoneSema = sceKernelCreateSema("dx_rt_done", 0, 1, 1, nullptr);
        if (workReadySema < 0 || workDoneSema < 0) {
            std::fprintf(stderr, "[RenderThread] semaphore creation failed\n");
            return false;
        }
        // Pin to Core 2 (SCE_KERNEL_CPU_MASK_USER_2 = 0x40000) with 512 KB stack for SceneRenderer + sceGxm
        renderThreadId = sceKernelCreateThread("dx_render_thread", renderThreadEntry,
            0x10000100, 512 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, nullptr);
        if (renderThreadId < 0) {
            std::fprintf(stderr, "[RenderThread] thread creation failed (0x%08x)\n", static_cast<unsigned>(renderThreadId));
            sceKernelDeleteSema(workReadySema);
            sceKernelDeleteSema(workDoneSema);
            workReadySema = -1;
            workDoneSema = -1;
            return false;
        }
        if (sceKernelStartThread(renderThreadId, 0, nullptr) < 0) {
            std::fprintf(stderr, "[RenderThread] thread start failed\n");
            sceKernelDeleteThread(renderThreadId);
            sceKernelDeleteSema(workReadySema);
            sceKernelDeleteSema(workDoneSema);
            renderThreadId = -1;
            workReadySema = -1;
            workDoneSema = -1;
            return false;
        }
        threadRunning.store(true, std::memory_order_release);
        return true;
    }

    void VitaRenderThread::shutdown()
    {
        if (!threadRunning.load(std::memory_order_acquire)) {
            return;
        }
        waitIdle();
        stopRequested.store(true, std::memory_order_release);
        sceKernelSignalSema(workReadySema, 1);
        int status = 0;
        sceKernelWaitThreadEnd(renderThreadId, &status, nullptr);
        sceKernelDeleteThread(renderThreadId);
        sceKernelDeleteSema(workReadySema);
        sceKernelDeleteSema(workDoneSema);
        renderThreadId = -1;
        workReadySema = -1;
        workDoneSema = -1;
        threadRunning.store(false, std::memory_order_release);
    }

    bool VitaRenderThread::isRunning()
    {
        return threadRunning.load(std::memory_order_acquire);
    }

    void VitaRenderThread::submit(std::function<void()> task)
    {
        if (!threadRunning.load(std::memory_order_acquire)) {
            if (task) {
                task();
            }
            return;
        }
        // Wait for any previous task to finish before overwriting currentTask
        sceKernelWaitSema(workDoneSema, 1, nullptr);
        currentTask = std::move(task);
        taskInFlight.store(true, std::memory_order_release);
        sceKernelSignalSema(workReadySema, 1);
    }

    void VitaRenderThread::runSync(std::function<void()> task)
    {
        if (!threadRunning.load(std::memory_order_acquire)) {
            if (task) {
                task();
            }
            return;
        }
        submit(std::move(task));
        waitIdle();
    }

    void VitaRenderThread::waitIdle()
    {
        if (!threadRunning.load(std::memory_order_acquire)) {
            return;
        }
        // Acquire workDoneSema and immediately release it so subsequent waitIdle()/submit() calls don't block
        sceKernelWaitSema(workDoneSema, 1, nullptr);
        sceKernelSignalSema(workDoneSema, 1);
    }
}

#endif
