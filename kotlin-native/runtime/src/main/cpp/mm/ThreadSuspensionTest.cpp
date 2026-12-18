/*
 * Copyright 2010-2021 JetBrains s.r.o. Use of this source code is governed by the Apache 2.0 license
 * that can be found in the LICENSE file.
 */

#include "mm/ThreadSuspension.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <thread>
#include <vector>

#if KONAN_APPLE
#include <mach/mach.h>
#include <mach/thread_info.h>
#include <pthread.h>
#include <pthread/qos.h>
#endif

#include "gtest/gtest.h"
#include "gmock/gmock.h"

#include "mm/MemoryPrivate.hpp"
#include "Runtime.h"
#include "RuntimePrivate.hpp"
#include "mm/SafePoint.hpp"
#include "concurrent/ScopedThread.hpp"
#include "TestSupport.hpp"
#include "TestSupportCompilerGenerated.hpp"
#include "mm/ThreadState.hpp"

using namespace kotlin;

namespace {

#ifdef KONAN_WINDOWS
constexpr size_t kDefaultIterations = 20;
constexpr size_t kDefaultReportingStep = 2;
#else
constexpr size_t kDefaultIterations = 200;
constexpr size_t kDefaultReportingStep = 20;
#endif // #ifdef KONAN_WINDOWS

std::vector<mm::ThreadData*> collectThreadData() {
    std::vector<mm::ThreadData*> result;
    auto iter = mm::ThreadRegistry::Instance().LockForIter();
    for (auto& thread : iter) {
        result.push_back(&thread);
    }
    return result;
}

template <typename T, typename F>
std::vector<T> collectFromThreadData(F extractFunction) {
    std::vector<T> result;
    auto threadData = collectThreadData();
    std::transform(threadData.begin(), threadData.end(), std::back_inserter(result), extractFunction);
    return result;
}

std::vector<bool> collectSuspended() {
    return collectFromThreadData<bool>([](mm::ThreadData* threadData) { return threadData->suspensionData().suspendedOrNative(); });
}

void reportProgress(size_t currentIteration, size_t totalIterations) {
    if (currentIteration % kDefaultReportingStep == 0) {
        std::cout << "Iteration: " << currentIteration << " of " << totalIterations << std::endl;
    }
}

testing::MockFunction<void()>* initializationMock = nullptr;

void initializationFunction() {
    ASSERT_NE(initializationMock, nullptr);
    initializationMock->Call();
}

test_support::ScopedMockFunction<void(), /* Strict = */ true> ScopedInitializationMock() {
    return test_support::ScopedMockFunction(&initializationMock);
}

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

class ThreadSuspensionTest : public ::testing::Test {
public:
    ~ThreadSuspensionTest() {
        canStart = true;
        shouldStop = true;
    }

    static constexpr size_t kThreadCount = kDefaultThreadCount;
    static constexpr size_t kIterations = kDefaultIterations;

    std::vector<ScopedThread> threads;
    std::array<std::atomic<bool>, kThreadCount> ready{false};
    std::atomic<bool> canStart{false};
    std::atomic<bool> shouldStop{false};

    void waitUntilCanStart(size_t threadNumber) {
        ready[threadNumber] = true;
        while (!canStart) {
            std::this_thread::yield();
        }
        ready[threadNumber] = false;
    }

    void waitUntilThreadsAreReady() {
        canStart = false;
        while (!std::all_of(ready.begin(), ready.end(), [](bool it) { return it; })) {
            std::this_thread::yield();
        }
    }
};

TEST_F(ThreadSuspensionTest, SimpleStartStop) {
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());
    for (size_t i = 0; i < kThreadCount; i++) {
        threads.emplace_back([this, i]() {
            ScopedMemoryInit init;
            auto& suspensionData = init.memoryState()->GetThreadData()->suspensionData();
            EXPECT_EQ(mm::IsThreadSuspensionRequested(), false);

            while (!shouldStop) {
                waitUntilCanStart(i);

                EXPECT_FALSE(suspensionData.suspendedOrNative());
                suspensionData.suspendIfRequested();
                EXPECT_FALSE(suspensionData.suspendedOrNative());
            }
        });
    }
    waitUntilThreadsAreReady();

    for (size_t i = 0; i < kIterations; i++) {
        reportProgress(i, kIterations);
        canStart = true;

        mm::RequestThreadsSuspension("test");
        mm::WaitForThreadsSuspension();
        auto suspended = collectSuspended();
        EXPECT_THAT(suspended, testing::Each(true));
        EXPECT_EQ(mm::IsThreadSuspensionRequested(), true);

        mm::ResumeThreads();

        // Wait for threads to run and sync for the next iteration
        waitUntilThreadsAreReady();

        suspended = collectSuspended();
        EXPECT_THAT(suspended, testing::Each(false));
        EXPECT_EQ(mm::IsThreadSuspensionRequested(), false);
    }
}

TEST_F(ThreadSuspensionTest, SwitchStateToNative) {
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());

    for (size_t i = 0; i < kThreadCount; i++) {
        threads.emplace_back([this, i]() {
            ScopedMemoryInit init;
            auto* threadData = init.memoryState()->GetThreadData();
            EXPECT_EQ(mm::IsThreadSuspensionRequested(), false);

            while (!shouldStop) {
                waitUntilCanStart(i);

                EXPECT_EQ(threadData->state(), ThreadState::kRunnable);
                SwitchThreadState(threadData, ThreadState::kNative);
                EXPECT_EQ(threadData->state(), ThreadState::kNative);
                SwitchThreadState(threadData, ThreadState::kRunnable);
                EXPECT_EQ(threadData->state(), ThreadState::kRunnable);
            }
        });
    }
    waitUntilThreadsAreReady();

    for (size_t i = 0; i < kIterations; i++) {
        reportProgress(i, kIterations);
        canStart = true;

        mm::RequestThreadsSuspension("test");
        mm::WaitForThreadsSuspension();
        EXPECT_EQ(mm::IsThreadSuspensionRequested(), true);

        mm::ResumeThreads();
        EXPECT_EQ(mm::IsThreadSuspensionRequested(), false);

        // Sync for the next iteration.
        waitUntilThreadsAreReady();
    }
}

TEST_F(ThreadSuspensionTest, ConcurrentSuspendExclusive) {
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());
    std::atomic<size_t> successCount = 0;

    for (size_t i = 0; i < kThreadCount; i++) {
        threads.emplace_back([this, i, &successCount]() {
            ScopedMemoryInit init;
            auto* currentThreadData = init.memoryState()->GetThreadData();
            EXPECT_EQ(mm::IsThreadSuspensionRequested(), false);

            // Sync with other threads.
            ready[i] = true;
            waitUntilThreadsAreReady();

            bool success = mm::TryRequestThreadsSuspension("test");
            if (success) {
                mm::WaitForThreadsSuspension();
                successCount++;
                auto allThreadData = collectThreadData();
                auto isCurrentOrSuspended = [currentThreadData](mm::ThreadData* data) {
                    return data == currentThreadData || data->suspensionData().suspendedOrNative();
                };
                EXPECT_THAT(allThreadData, testing::Each(testing::Truly(isCurrentOrSuspended)));
                EXPECT_FALSE(currentThreadData->suspensionData().suspendedOrNative());
                mm::ResumeThreads();
            } else {
                EXPECT_TRUE(mm::IsThreadSuspensionRequested());
                currentThreadData->suspensionData().suspendIfRequested();
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(successCount, 1u);
}

TEST_F(ThreadSuspensionTest, ConcurrentSuspendSeries) {
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());
    std::atomic<size_t> successCount = 0;

    for (size_t i = 0; i < kThreadCount; i++) {
        threads.emplace_back([this, i, &successCount]() {
            const bool registeredThread = i < kThreadCount / 2;

            auto memoryInit = registeredThread ? std::optional<ScopedMemoryInit>{std::in_place} : std::nullopt;

            auto* currentThreadData = registeredThread ? memoryInit->memoryState()->GetThreadData() : nullptr;
            EXPECT_EQ(mm::IsThreadSuspensionRequested(), false);

            // Sync with other threads.
            ready[i] = true;
            waitUntilThreadsAreReady();

            if (registeredThread) {
                currentThreadData->suspensionData().requestThreadsSuspension("test");
            } else {
                mm::RequestThreadsSuspension("test");
            }
            mm::WaitForThreadsSuspension();

            successCount++;
            auto threadRegistryLock = mm::ThreadRegistry::Instance().LockForIter(); // don't let threads deregister too early
            auto allThreadData = collectThreadData();
            auto isCurrentOrSuspended = [=](mm::ThreadData* data) {
                return data == currentThreadData || data->suspensionData().suspendedOrNative();
            };
            EXPECT_THAT(allThreadData, testing::Each(testing::Truly(isCurrentOrSuspended)));
            if (registeredThread) {
                EXPECT_FALSE(currentThreadData->suspensionData().suspendedOrNative());
            }
            mm::ResumeThreads();
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(successCount, kThreadCount);
}

TEST_F(ThreadSuspensionTest, FileInitializationWithSuspend) {
#if KONAN_LINUX
    GTEST_SKIP() << "KT-83220: fails on Linux";
#endif
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());
    ASSERT_FALSE(mm::IsThreadSuspensionRequested());

    uintptr_t lock = internal::FILE_NOT_INITIALIZED;

    auto scopedInitializationMock = ScopedInitializationMock();
    EXPECT_CALL(*scopedInitializationMock, Call()).WillOnce([] {
        EXPECT_EQ(GetThreadState(), ThreadState::kRunnable);
        // Give other threads a chance to call CallInitGlobalPossiblyLock.
        std::this_thread::yield();
        mm::safePoint();
    });

    for (size_t i = 0; i < kThreadCount; i++) {
        threads.emplace_back([this, i, &lock] {
            ScopedMemoryInit init;
            auto* threadData = init.memoryState()->GetThreadData();
            ASSERT_EQ(threadData->state(), ThreadState::kRunnable);

            waitUntilCanStart(i);

            CallInitGlobalPossiblyLock(&lock, initializationFunction, nullptr);
            // Try to suspend to handle a case when this thread doesn't call the initialization function.
            mm::safePoint();
        });
    }
    waitUntilThreadsAreReady();

    auto gcThread = std::async(std::launch::async, [] {
        mm::RequestThreadsSuspension("test");
        mm::WaitForThreadsSuspension();
        mm::ResumeThreads();
    });
    while (!mm::IsThreadSuspensionRequested()) {
    }
    canStart = true;

    auto futureStatus = gcThread.wait_for(std::chrono::seconds(10));
    EXPECT_NE(futureStatus, std::future_status::timeout);
    if (futureStatus == std::future_status::timeout) {
        // Possibly CallInitGlobalPossiblyLock is hanging in a dead-lock.
        // Set the lock variable to FILE_INITIALIZED to interrupt the loop inside CallInitGlobalPossiblyLock.
        // And wait for the gc thread to stop.
        lock = internal::FILE_INITIALIZED;
        gcThread.wait();
    }

    for (auto& t : threads) {
        t.join();
    }
}

TEST_F(ThreadSuspensionTest, LockOrderConcurrencyStress) {
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());
    ASSERT_FALSE(mm::IsThreadSuspensionRequested());

#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
    constexpr size_t kStressIterations = 30;
#else
    constexpr size_t kStressIterations = 100;
#endif
    constexpr size_t kMutatorCount = 2;

    std::atomic<bool> stop{false};
    std::vector<ScopedThread> backgroundThreads;

    for (size_t mutatorIndex = 0; mutatorIndex < kMutatorCount; ++mutatorIndex) {
        backgroundThreads.emplace_back([&stop]() {
            ScopedMemoryInit init;
            auto* threadData = init.memoryState()->GetThreadData();
            while (!stop.load(std::memory_order_acquire)) {
                mm::safePoint(*threadData);
                std::this_thread::yield();
            }
        });
    }

    // Churn thread registration and unregistration concurrently with suspensions.
    backgroundThreads.emplace_back([&stop]() {
        while (!stop.load(std::memory_order_acquire)) {
            ScopedMemoryInit init;
            mm::safePoint(*init.memoryState()->GetThreadData());
            std::this_thread::yield();
        }
    });

    // Repeatedly acquire the thread registry lock without requesting suspension.
    backgroundThreads.emplace_back([&stop]() {
        while (!stop.load(std::memory_order_acquire)) {
            auto registryLock = mm::ThreadRegistry::Instance().Lock();
            std::this_thread::yield();
        }
    });

    // Collector-style requester: holds the registry lock across the entire suspension cycle.
    ScopedThread collectorThread([]() {
        for (size_t iteration = 0; iteration < kStressIterations; ++iteration) {
            auto registryLock = mm::ThreadRegistry::Instance().Lock();
            std::this_thread::yield();
            mm::RequestThreadsSuspension("collector");
            mm::WaitForThreadsSuspension();
            mm::ResumeThreads();
        }
    });

    // Unregistered requester without a pre-held registry lock.
    ScopedThread unregisteredRequester([]() {
        for (size_t iteration = 0; iteration < kStressIterations; ++iteration) {
            mm::RequestThreadsSuspension("unregistered");
            mm::WaitForThreadsSuspension();
            mm::ResumeThreads();
        }
    });

    // Registered mutator requesting suspension while other requesters contend.
    ScopedThread registeredRequester([]() {
        ScopedMemoryInit init;
        auto* threadData = init.memoryState()->GetThreadData();
        for (size_t iteration = 0; iteration < kStressIterations; ++iteration) {
            threadData->suspensionData().requestThreadsSuspension("registered");
            mm::WaitForThreadsSuspension();
            mm::ResumeThreads();
            mm::safePoint(*threadData);
        }
    });

    collectorThread.join();
    unregisteredRequester.join();
    registeredRequester.join();

    stop.store(true, std::memory_order_release);
    for (auto& backgroundThread : backgroundThreads) {
        backgroundThread.join();
    }

    EXPECT_FALSE(mm::IsThreadSuspensionRequested());
    EXPECT_THAT(collectThreadData(), testing::IsEmpty());
}

TEST_F(ThreadSuspensionTest, TryRequestThreadsSuspensionRetriesWhileRegistryLocked) {
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());
    ASSERT_FALSE(mm::IsThreadSuspensionRequested());

    std::atomic<bool> workerReady{false};
    std::atomic<bool> registryLocked{false};
    std::atomic<bool> trying{false};
    std::atomic<bool> finished{false};
    bool acquired = false;

    ScopedThread worker([&]() {
        ScopedMemoryInit init;
        workerReady.store(true, std::memory_order_release);
        while (!registryLocked.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        trying.store(true, std::memory_order_release);
        acquired = mm::TryRequestThreadsSuspension("try_retry");
        if (acquired) {
            mm::ResumeThreads();
        }
        finished.store(true, std::memory_order_release);
    });

    while (!workerReady.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    auto registryLock = mm::ThreadRegistry::Instance().Lock();
    registryLocked.store(true, std::memory_order_release);

    while (!trying.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_FALSE(finished.load(std::memory_order_acquire));

    registryLock.unlock();
    worker.join();

    EXPECT_TRUE(acquired);
    EXPECT_FALSE(mm::IsThreadSuspensionRequested());
}

TEST_F(ThreadSuspensionTest, TryRequestThreadsSuspensionReturnsFalseWhenAlreadySuspended) {
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());
    ASSERT_FALSE(mm::IsThreadSuspensionRequested());

    mm::RequestThreadsSuspension("holder");

    bool acquired = true;
    ScopedThread contender([&acquired]() {
        acquired = mm::TryRequestThreadsSuspension("contender");
    });
    // Joining before `ResumeThreads()` proves `TryRequestThreadsSuspension()` did not block.
    contender.join();

    EXPECT_FALSE(acquired);
    EXPECT_TRUE(mm::IsThreadSuspensionRequested());

    mm::ResumeThreads();
    EXPECT_FALSE(mm::IsThreadSuspensionRequested());
}

#if KONAN_APPLE
TEST_F(ThreadSuspensionTest, AppleSuspendedMutatorLendsPriorityToRequester) {
    ASSERT_THAT(collectThreadData(), testing::IsEmpty());
    ASSERT_FALSE(mm::IsThreadSuspensionRequested());

    std::atomic<bool> mutatorReady{false};
    std::atomic<int> mutatorPriority{0};
    std::atomic<bool> suspensionRequested{false};
    std::atomic<bool> abortTest{false};
    std::atomic<bool> mutatorResumed{false};
    std::atomic<bool> requesterDone{false};

    ScopedThread mutatorThread([&]() {
        ScopedMemoryInit init;
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0), 0);
        mutatorPriority.store(threadBasePriority(pthread_self()), std::memory_order_release);
        mutatorReady.store(true, std::memory_order_release);
        while (!suspensionRequested.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        if (!abortTest.load(std::memory_order_acquire)) {
            init.memoryState()->GetThreadData()->suspensionData().suspendIfRequested();
        }
        mutatorResumed.store(true, std::memory_order_release);
    });

    ScopedThread requesterThread([&]() {
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0), 0);
        int baselinePriority = threadBasePriority(pthread_self());
        while (!mutatorReady.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        int expectedRaisedPriority = mutatorPriority.load(std::memory_order_acquire);
        EXPECT_GT(expectedRaisedPriority, baselinePriority);
        if (expectedRaisedPriority <= baselinePriority) {
            abortTest.store(true, std::memory_order_release);
            suspensionRequested.store(true, std::memory_order_release);
            requesterDone.store(true, std::memory_order_release);
            return;
        }

        mm::RequestThreadsSuspension("priority_inheritance");
        suspensionRequested.store(true, std::memory_order_release);
        mm::WaitForThreadsSuspension();

        bool priorityRaised = pollUntil([&]() { return threadBasePriority(pthread_self()) >= expectedRaisedPriority; });
        EXPECT_TRUE(priorityRaised) << "baseline=" << baselinePriority << ", expected>=" << expectedRaisedPriority
                                    << ", actual=" << threadBasePriority(pthread_self());

        mm::ResumeThreads();
        while (!mutatorResumed.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }

        bool priorityRestored = pollUntil([&]() { return threadBasePriority(pthread_self()) == baselinePriority; });
        EXPECT_TRUE(priorityRestored) << "baseline=" << baselinePriority << ", actual=" << threadBasePriority(pthread_self());

        requesterDone.store(true, std::memory_order_release);
    });

    // Wait on a flag instead of `join()`: `pthread_join()` lends this thread's priority to the joined thread.
    while (!requesterDone.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    requesterThread.join();
    mutatorThread.join();
}
#endif
