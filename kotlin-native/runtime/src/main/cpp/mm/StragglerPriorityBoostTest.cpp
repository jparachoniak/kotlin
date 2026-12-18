/*
 * Copyright 2010-2026 JetBrains s.r.o. and Kotlin Programming Language contributors.
 * Use of this source code is governed by the Apache 2.0 license that can be found in the license/LICENSE.txt file.
 */

#include "mm/StragglerPriorityBoost.hpp"

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#if KONAN_APPLE
#include <chrono>
#include <mach/mach.h>
#include <mach/thread_info.h>
#include <pthread.h>
#include <pthread/qos.h>
#endif

#include "gtest/gtest.h"

#include "Porting.h"
#include "concurrent/ScopedThread.hpp"
#include "mm/ThreadData.hpp"
#include "mm/ThreadRegistry.hpp"

using namespace kotlin;

namespace {

class ScopedThreadRegistration : private Pinned {
public:
    ScopedThreadRegistration() : node_(mm::ThreadRegistry::Instance().RegisterCurrentThread()) {}
    ~ScopedThreadRegistration() {
        mm::ThreadRegistry::Instance().Unregister(node_);
        mm::ThreadRegistry::ClearCurrentThreadData();
    }

    mm::ThreadData* threadData() noexcept { return node_->Get(); }

private:
    mm::ThreadRegistry::Node* node_;
};

#if KONAN_APPLE
int threadBasePriority(pthread_t thread) noexcept {
    thread_extended_info_data_t info{};
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    kern_return_t status = thread_info(
            pthread_mach_thread_np(thread), THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info), &count);
    EXPECT_EQ(status, KERN_SUCCESS);
    return info.pth_priority;
}

template <typename Predicate>
bool pollUntil(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(200)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}
#endif

} // namespace

TEST(StragglerPriorityBoostTest, DestroyWithZeroStragglers) {
    auto registryLock = mm::ThreadRegistry::Instance().Lock();
    {
        mm::StragglerPriorityBoost immediateDestroyBoost;
    }
    {
        mm::StragglerPriorityBoost pausedBoost;
        pausedBoost.pause();
        pausedBoost.pause();
    }
}

TEST(StragglerPriorityBoostTest, PausePastSpinThresholdWithDedupAndMultipleStragglers) {
    constexpr size_t kWorkerCount = 2;
    std::atomic<size_t> readyCount{0};
    std::atomic<bool> allowExit{false};
    std::vector<mm::ThreadData*> workerData(kWorkerCount, nullptr);
    std::vector<ScopedThread> workers;
    workers.reserve(kWorkerCount);

    for (size_t index = 0; index < kWorkerCount; ++index) {
        workers.emplace_back([&, index]() {
            ScopedThreadRegistration registration;
            workerData[index] = registration.threadData();
            readyCount.fetch_add(1, std::memory_order_acq_rel);
            while (!allowExit.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        });
    }

    while (readyCount.load(std::memory_order_acquire) < kWorkerCount) {
        std::this_thread::yield();
    }

    {
        // Hold `ThreadRegistry` lock across the full lifetime of `StragglerPriorityBoost`.
        auto registryLock = mm::ThreadRegistry::Instance().Lock();
        mm::StragglerPriorityBoost boost;
        uint64_t startMicros = konan::getTimeMicros();
        // Run past the 50 us spin threshold so both the boost transition and sleep path execute.
        while (konan::getTimeMicros() - startMicros < 500) {
            boost.onStraggler(*workerData[0]);
            boost.onStraggler(*workerData[0]); // Duplicate report for the same thread.
            boost.onStraggler(*workerData[1]);
            boost.pause();
        }
    }

    allowExit.store(true, std::memory_order_release);
    for (auto& worker : workers) {
        worker.join();
    }
}

#if KONAN_APPLE
TEST(StragglerPriorityBoostTest, AppleBoostsStragglerPastThresholdAndRestores) {
    int expectedBoostedPriority = 0;
    ScopedThread referenceThread([&expectedBoostedPriority]() {
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0), 0);
        expectedBoostedPriority = threadBasePriority(pthread_self());
    });
    referenceThread.join();

    std::atomic<bool> workerReady{false};
    std::atomic<bool> allowExit{false};
    std::atomic<bool> workerDone{false};
    std::atomic<int> baselinePriority{0};
    mm::ThreadData* stragglerThreadData = nullptr;

    ScopedThread stragglerThread([&]() {
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0), 0);
        ScopedThreadRegistration registration;
        stragglerThreadData = registration.threadData();
        baselinePriority.store(threadBasePriority(pthread_self()), std::memory_order_release);
        workerReady.store(true, std::memory_order_release);
        while (!allowExit.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        workerDone.store(true, std::memory_order_release);
    });

    while (!workerReady.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    int workerBaseline = baselinePriority.load(std::memory_order_acquire);
    EXPECT_GT(expectedBoostedPriority, workerBaseline);

    {
        auto registryLock = mm::ThreadRegistry::Instance().Lock();
        pthread_t stragglerPthread = stragglerThreadData->pthread();
        {
            mm::StragglerPriorityBoost boost;
            // Before any `pause()`, the boost has not entered its boosting phase yet.
            boost.onStraggler(*stragglerThreadData);
            EXPECT_EQ(threadBasePriority(stragglerPthread), workerBaseline);

            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            bool boosted = false;
            while (std::chrono::steady_clock::now() < deadline) {
                boost.pause();
                boost.onStraggler(*stragglerThreadData);
                boost.onStraggler(*stragglerThreadData); // Duplicate report must be a no-op.
                if (threadBasePriority(stragglerPthread) >= expectedBoostedPriority) {
                    boosted = true;
                    break;
                }
            }
            EXPECT_TRUE(boosted) << "baseline=" << workerBaseline << ", expected>=" << expectedBoostedPriority
                                 << ", actual=" << threadBasePriority(stragglerPthread);
        }

        // Destroying `boost` must drop the QoS override while the registry lock is still held.
        bool restored = pollUntil([&]() { return threadBasePriority(stragglerPthread) == workerBaseline; });
        EXPECT_TRUE(restored) << "baseline=" << workerBaseline << ", actual=" << threadBasePriority(stragglerPthread);
    }

    allowExit.store(true, std::memory_order_release);
    // Wait on a flag before `join()`: `pthread_join()` lends this thread's priority to the joined thread.
    while (!workerDone.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stragglerThread.join();
}
#endif
