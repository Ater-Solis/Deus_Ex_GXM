#pragma once

#ifdef DX_VITA_GXM

#include <functional>

namespace dx::gxm {
    // Dedicated PS Vita Core 2 render thread for pipelined sceGxm submission.
    class VitaRenderThread {
    public:
        static bool start();
        static void shutdown();
        static bool isRunning();

        // Submit a task to run asynchronously on Core 2 (waits if a prior task is still in-flight).
        static void submit(std::function<void()> task);

        // Submit a task to run on Core 2 and block until it finishes.
        static void runSync(std::function<void()> task);

        // Block until Core 2 has completed any in-flight render task.
        static void waitIdle();
    };
}

#endif
