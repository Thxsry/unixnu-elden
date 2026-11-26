// SPDX-License-Identifier: MIT
// Persistent asynchronous shader & pipeline compilation worker pool (Phase 2C Wave 2a).
// Eliminates:
//   1. Main/UI/CoreAnimation thread blocking on all 10 Metal async completionHandler: APIs.
//   2. Per-call 16 MiB pthread_create/pthread_join churn in codeGenRequest() (MSL -> AIR & stitching).
//   3. Extra relay threads inside metal2vulkan-runtime (0041 checks pthread_get_stacksize_np >= 2 MiB;
//      pipeline workers run with 8 MiB stacks so Turnip compiles directly on the worker thread).
// Escape hatch: NATIVE_METAL_ASYNC_POOL=0 falls back to inline execution for A/B comparison.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdlib.h>
#include <string.h>
#include "NativeRenderServer.h"

namespace nbcompile {

enum Priority : unsigned {
    kPrioritySync = 0,   // P0: synchronous caller waiting on MSL/stitch worker
    kPriorityAsync = 1,  // P1: async completionHandler: Metal API
    kPriorityPrime = 2,  // P2: background shader priming
    kPriorityCount = 3,
};

class Pool {
    static constexpr size_t kMslStackBytes = 16u << 20;   // 16 MiB for MTLCompiler/LLVM recursion
    static constexpr size_t kPipeStackBytes = 8u << 20;   // 8 MiB (>= 2 MiB for 0041 direct compile)
    static constexpr unsigned kPipeWorkers = 4;
    static constexpr unsigned kPipeWorkersClient = 2;

    struct Lane {
        std::mutex lock;
        std::condition_variable cv;
        std::deque<void (^)(void)> queues[kPriorityCount];
        bool started = false;
        unsigned workerCount = 0;
        unsigned activePrime = 0;
        unsigned maxActivePrime = 2;
        size_t stackBytes = 0;
        const char *name = "nb-compile";

        bool ensureStartedLocked() {
            if (started) return true;
            pthread_attr_t attr;
            if (pthread_attr_init(&attr) != 0) return false;
            (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            (void)pthread_attr_setstacksize(&attr, stackBytes);
            unsigned created = 0;
            for (unsigned i = 0; i < workerCount; ++i) {
                pthread_t tid;
                if (pthread_create(&tid, &attr, &Lane::entry, this) != 0) break;
                ++created;
            }
            pthread_attr_destroy(&attr);
            if (created > 0) started = true;
            return started;
        }

        static void *entry(void *arg) {
            Lane *lane = static_cast<Lane *>(arg);
            pthread_setname_np(lane->name);
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
            for (;;) {
                void (^job)(void) = nil;
                unsigned prio = kPriorityAsync;
                {
                    std::unique_lock<std::mutex> guard(lane->lock);
                    lane->cv.wait(guard, [&] {
                        if (!lane->queues[kPrioritySync].empty() || !lane->queues[kPriorityAsync].empty())
                            return true;
                        return !lane->queues[kPriorityPrime].empty() && lane->activePrime < lane->maxActivePrime;
                    });
                    for (unsigned p = 0; p < kPriorityCount; ++p) {
                        if (p == kPriorityPrime && lane->activePrime >= lane->maxActivePrime) continue;
                        if (!lane->queues[p].empty()) {
                            prio = p;
                            job = lane->queues[p].front();
                            lane->queues[p].pop_front();
                            if (p == kPriorityPrime) ++lane->activePrime;
                            break;
                        }
                    }
                }
                if (job) {
                    pthread_set_qos_class_self_np(
                        prio == kPriorityPrime ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INITIATED, 0);
                    @autoreleasepool {
                        job();
                        job = nil;
                    }
                    if (prio == kPriorityPrime) {
                        bool notify = false;
                        {
                            std::lock_guard<std::mutex> guard(lane->lock);
                            if (lane->activePrime > 0) --lane->activePrime;
                            notify = !lane->queues[kPriorityPrime].empty();
                        }
                        if (notify) lane->cv.notify_one();
                    }
                }
            }
            return nullptr;
        }

        void enqueue(Priority prio, void (^body)(void)) {
            if (!body) return;
            const unsigned idx = prio < kPriorityCount ? unsigned(prio) : unsigned(kPriorityAsync);
            void (^copied)(void) = [body copy];
            bool ok = false;
            {
                std::lock_guard<std::mutex> guard(lock);
                ok = ensureStartedLocked();
                if (ok) queues[idx].push_back(copied);
            }
            if (ok) {
                cv.notify_one();
            } else {
                @autoreleasepool {
                    copied();
                }
            }
        }
    };

    Lane mslLane_;
    Lane pipeLane_;
    std::atomic<uint64_t> mslJobs_{0};
    std::atomic<uint64_t> pipeJobs_{0};

public:
    Pool() {
        mslLane_.workerCount = 1;
        mslLane_.maxActivePrime = 1;
        mslLane_.stackBytes = kMslStackBytes;
        mslLane_.name = "nb-msl-worker";
        pipeLane_.workerCount = nativeIsRenderServer() ? kPipeWorkers : kPipeWorkersClient;
        pipeLane_.maxActivePrime = 2;
        pipeLane_.stackBytes = kPipeStackBytes;
        pipeLane_.name = "nb-pipe-worker";
    }

    static bool asyncEnabled() {
        static const bool on = []() -> bool {
            const char *v = getenv("NATIVE_METAL_ASYNC_POOL");
            return !v || strcmp(v, "0") != 0;
        }();
        return on;
    }

    // Runs `body` synchronously on a >= 16 MiB stack without per-call pthread_create/pthread_join.
    // Re-entrant safe: if already on a >= 16 MiB stack (e.g. inside mslLane_), executes inline.
    void runSyncOnMsl(void (^body)(void)) {
        if (!body) return;
        if (pthread_get_stacksize_np(pthread_self()) >= kMslStackBytes) {
            @autoreleasepool {
                body();
            }
            return;
        }
        struct SyncState {
            std::mutex lock;
            std::condition_variable cv;
            bool done = false;
        };
        SyncState state;
        SyncState *statePtr = &state;
        mslJobs_.fetch_add(1, std::memory_order_relaxed);
        mslLane_.enqueue(kPrioritySync, ^{
            body();
            {
                std::lock_guard<std::mutex> guard(statePtr->lock);
                statePtr->done = true;
            }
            statePtr->cv.notify_one();
        });
        std::unique_lock<std::mutex> guard(state.lock);
        state.cv.wait(guard, [&] { return state.done; });
    }

    // Dispatches async MSL/stitch library compilation onto the persistent 16 MiB worker.
    void enqueueMsl(void (^body)(void)) {
        if (!body) return;
        mslJobs_.fetch_add(1, std::memory_order_relaxed);
        if (!asyncEnabled()) {
            runSyncOnMsl(body);
            return;
        }
        mslLane_.enqueue(kPriorityAsync, body);
    }

    // Dispatches async pipeline/function compilation onto the persistent 4 x 8 MiB worker pool.
    void enqueuePipeline(Priority prio, void (^body)(void)) {
        if (!body) return;
        pipeJobs_.fetch_add(1, std::memory_order_relaxed);
        if (!asyncEnabled()) {
            @autoreleasepool {
                body();
            }
            return;
        }
        pipeLane_.enqueue(prio, body);
    }

    uint64_t mslCount() const { return mslJobs_.load(std::memory_order_relaxed); }
    uint64_t pipeCount() const { return pipeJobs_.load(std::memory_order_relaxed); }
};

inline Pool &pool() {
    // Immortal singleton: never torn down during process exit while detached workers exist.
    static Pool *instance = new Pool();
    return *instance;
}

}  // namespace nbcompile
