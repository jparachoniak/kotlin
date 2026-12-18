/*
 * Copyright 2010-2021 JetBrains s.r.o. Use of this source code is governed by the Apache 2.0 license
 * that can be found in the LICENSE file.
 */

#include "mm/ThreadData.hpp"
#include "mm/ThreadSuspension.hpp"

#include <mutex>
#include <thread>

#include "CallsChecker.hpp"
#include "Logging.hpp"
#include "Porting.h"
#include "mm/SafePoint.hpp"

using namespace kotlin;

namespace {

[[clang::no_destroy]] thread_local std::optional<mm::SafePointActivator> gSafePointActivator = std::nullopt;
// Held by the thread that requested a suspension, from the request until `ResumeThreads()`.
// Suspended threads block on it. A mutex has an owner, so the OS scheduler knows which thread
// they wait for and can lend it their priority. A condition variable would hide that.
// See `mm/GcPriorityLending.md` for the full GC priority-lending model and lock ordering.
[[clang::no_destroy]] std::mutex gSuspensionMutex;
// The thread registry lock of the current thread, from its suspension request until
// `ResumeThreads()`. A requester takes it before `gSuspensionMutex`. The collectors that keep the
// registry locked from before a pause take the two in that order, so any other order could
// deadlock with them.
[[clang::no_destroy]] thread_local std::optional<std::unique_lock<mm::ThreadRegistry::Mutex>> gThreadRegistryLock = std::nullopt;

// Caller must hold `gSuspensionMutex`: a thread that resumes under that lock relies on no
// suspension being requested while it holds it.
void startSuspension(mm::internal::SuspensionReason reason) noexcept {
    // First enable safepoints.
    gSafePointActivator = mm::SafePointActivator();
    // At this point, the mutators are starting to enter safepoint slow paths, but they are not getting
    // suspended there and continue executing user code.
    // Now request the threads suspension.
    mm::internal::gSuspensionRequestReason.store(reason);
    // The mutators will now start to suspend on their next encountered safepoints.
}

} // namespace

std::atomic<mm::internal::SuspensionReason> mm::internal::gSuspensionRequestReason = nullptr;

PERFORMANCE_INLINE mm::ThreadSuspensionData::MutatorPauseHandle::MutatorPauseHandle(const char* reason, mm::ThreadData& threadData) noexcept
    :
    reason_(reason), threadData_(threadData), pauseStartTimeMicros_(konan::getTimeMicros()) {
    auto prevState = threadData_.suspensionData().setStateNoSafePoint(ThreadState::kNative);
    // no special reason, fill free to implement pause from native if needed
    RuntimeAssert(prevState == ThreadState::kRunnable, "Expected runnable state");
    RuntimeLogDebug({logging::Tag::kPause}, "Suspending mutation (%s)", reason_);
}

PERFORMANCE_INLINE mm::ThreadSuspensionData::MutatorPauseHandle::~MutatorPauseHandle() noexcept {
    if (!resumed) resume();
}

PERFORMANCE_INLINE void mm::ThreadSuspensionData::MutatorPauseHandle::resume() noexcept {
    RuntimeAssert(!resumed, "Must not be resumed yet");
    auto prevState = threadData_.suspensionData().setStateNoSafePoint(ThreadState::kRunnable);
    RuntimeAssert(prevState == ThreadState::kNative, "Expected native state");
    auto pauseTimeMicros = konan::getTimeMicros() - pauseStartTimeMicros_;
    RuntimeLogInfo({logging::Tag::kPause}, "Resuming mutation after %" PRIu64 " microseconds of suspension (%s)", pauseTimeMicros, reason_);
    resumed = true;
}

kotlin::ThreadState kotlin::mm::ThreadSuspensionData::setState(kotlin::ThreadState newState) noexcept {
    ThreadState oldState = state_.exchange(newState);
    if (oldState == ThreadState::kNative && newState == ThreadState::kRunnable) {
        // Must use already acquired `ThreadData` because TLS may be in invalid state e.g. during thread detach.
        // Also, this must load SP in sequentially consistent order, because GC
        // may have touched this thread's data, and we must synchronize before
        // continuing.
        // GC would have either changed stored SP handler (with seq_cst),
        // or would have changed `internal::gSuspensionRequested` (with seq_cst),
        // so, loading SP here, or checking `internal::gSuspensionRequested` in
        // `suspendIfRequested` is enough.
        safePoint(threadData_, std::memory_order_seq_cst);
    }
    return oldState;
}

NO_EXTERNAL_CALLS_CHECK void kotlin::mm::ThreadSuspensionData::suspendIfRequested() noexcept {
    if (IsThreadSuspensionRequested()) {
        auto pauseHandle = pauseMutationInScope(internal::gSuspensionRequestReason.load(std::memory_order_relaxed));

        threadData_.gc().OnSuspendForGC();
        // Blocks until the requester resumes the threads.
        std::unique_lock lock(gSuspensionMutex);

        // Must return to running state under the lock.
        pauseHandle.resume();
    }
}

void mm::ThreadSuspensionData::requestThreadsSuspension(const char* reason) noexcept {
    // `startSuspension()` locks a mutex while this thread counts as running.
    CallsCheckerIgnoreGuard guard;

    RuntimeAssert(state() == ThreadState::kRunnable, "Requesting thread suspension from the Native state may lead to a deadlock");
    RuntimeAssert(gSafePointActivator == std::nullopt, "Current thread already suspended threads.");

    // Another requester may be waiting for this thread to stop, so it must not block on the locks
    // while it counts as running.
    auto pauseHandle = pauseMutationInScope(reason);
    gThreadRegistryLock = mm::ThreadRegistry::Instance().Lock();
    gSuspensionMutex.lock();
    // No suspension can be requested while this thread holds `gSuspensionMutex`, so it returns to
    // the running state without a safepoint check.
    pauseHandle.resume();
    startSuspension(reason);
}

PERFORMANCE_INLINE mm::ThreadSuspensionData::MutatorPauseHandle mm::ThreadSuspensionData::pauseMutationInScope(
        const char* reason) noexcept {
    return MutatorPauseHandle(reason, threadData_);
}

void kotlin::mm::RequestThreadsSuspension(internal::SuspensionReason reason) noexcept {
    RuntimeAssert(
            !mm::ThreadRegistry::Instance().IsCurrentThreadRegistered(),
            "Registered thread must properly handle concurrent suspension requests (suspend if requested)");

    RuntimeAssert(gSafePointActivator == std::nullopt, "Current thread already suspended threads.");
    // No requester ever waits for an unregistered thread, so this one can block on the locks.
    gThreadRegistryLock = mm::ThreadRegistry::Instance().Lock();
    gSuspensionMutex.lock();
    startSuspension(reason);
}

bool kotlin::mm::TryRequestThreadsSuspension(internal::SuspensionReason reason) noexcept {
    CallsCheckerIgnoreGuard guard;

    RuntimeAssert(gSafePointActivator == std::nullopt, "Current thread already suspended threads.");
    // The caller may be a runnable thread that another requester waits for, so it must not block
    // on either lock. A failed attempt is final only once the other requester's suspension is
    // visible. Until then it retries: a lock is held for an instant by a thread that is resuming
    // or registering, or by a requester that has not published its request yet. A collector that
    // keeps the registry locked between its pauses makes this spin until its next pause. That
    // pause never comes if the collector waits for the spinning thread to reach a safepoint.
    while (true) {
        gThreadRegistryLock = mm::ThreadRegistry::Instance().TryLock();
        if (gThreadRegistryLock->owns_lock() && gSuspensionMutex.try_lock()) break;
        gThreadRegistryLock = std::nullopt;
        // Someone else has already suspended threads.
        if (IsThreadSuspensionRequested()) {
            return false;
        }
        std::this_thread::yield();
    }
    startSuspension(reason);
    return true;
}

void kotlin::mm::WaitForThreadsSuspension() noexcept {
    auto& threadRegistry = kotlin::mm::ThreadRegistry::Instance();
    auto* currentThread = (threadRegistry.IsCurrentThreadRegistered()) ? threadRegistry.CurrentThreadData() : nullptr;
    // Spin waiting for threads to suspend. Ignore Native threads.
    threadRegistry.waitAllThreads([currentThread](mm::ThreadData& thread) noexcept {
        return &thread == currentThread || thread.suspensionData().suspendedOrNative();
    });
}

void kotlin::mm::ResumeThreads() noexcept {
    RuntimeAssert(gSafePointActivator != std::nullopt, "Current thread must have suspended threads");
    RuntimeAssert(gThreadRegistryLock != std::nullopt, "Current thread must hold the thread registry lock of its suspension request");
    gSafePointActivator = std::nullopt;
    // Cleared before the unlock: afterwards the next requester may already have stored its reason.
    internal::gSuspensionRequestReason.store(nullptr);
    gSuspensionMutex.unlock();
    gThreadRegistryLock = std::nullopt;
}
