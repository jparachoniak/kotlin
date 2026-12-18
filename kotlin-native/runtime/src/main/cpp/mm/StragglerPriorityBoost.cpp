/*
 * Copyright 2010-2026 JetBrains s.r.o. and Kotlin Programming Language contributors.
 * Use of this source code is governed by the Apache 2.0 license that can be found in the license/LICENSE.txt file.
 */

#include "mm/StragglerPriorityBoost.hpp"

#if KONAN_APPLE

#include <algorithm>
#include <mach/mach_time.h>
#include <pthread/qos.h>

#include "CallsChecker.hpp"
#include "Porting.h"
#include "mm/ThreadData.hpp"

using namespace kotlin;

namespace {

// Mutators that are being scheduled stop within tens of microseconds, so spin for this long with
// zero syscalls. Once past this threshold, each subsequent polling pass pays for a
// `mach_wait_until()` sleep syscall anyway, so raise remaining stragglers immediately and reset
// the spin window before sleeping so freshly boosted stragglers can stop without an extra sleep.
constexpr uint64_t kSpinMicros = 50;
// Below this, a sleep costs more in system calls than polling does.
constexpr uint64_t kMinSleepMicros = 100;
// Bounds how late the polling thread notices that the last thread has made progress.
constexpr uint64_t kMaxSleepMicros = 1000;

// `mach_wait_until()` instead of a C++ library sleep: timed waits through the library were
// stretched to 10 ms and more by timer coalescing in testing.
void sleepMicros(uint64_t micros) noexcept {
    static const mach_timebase_info_data_t timebase = []() noexcept {
        mach_timebase_info_data_t info;
        mach_timebase_info(&info);
        return info;
    }();
    mach_wait_until(mach_absolute_time() + micros * 1000 * timebase.denom / timebase.numer);
}

} // namespace

mm::StragglerPriorityBoost::~StragglerPriorityBoost() {
    if (overrides_.empty()) return;
    CallsCheckerIgnoreGuard guard;
    for (auto& started : overrides_) {
        if (started.handle != nullptr) {
            pthread_override_qos_class_end_np(static_cast<pthread_override_t>(started.handle));
        }
    }
}

void mm::StragglerPriorityBoost::onStraggler(mm::ThreadData& thread) noexcept {
    if (!boosting_) return;
    for (auto& started : overrides_) {
        if (started.thread == &thread) return;
    }
    CallsCheckerIgnoreGuard guard;
    // One fixed class: a thread of any class may be suspended behind this wait, or join it at any
    // moment, and the polling thread cannot tell which. User-initiated is the class for work the
    // user is waiting for, and it keeps a boosted thread below the threads that drive the UI. A
    // boosted thread shares the cores with other user-initiated work and does not run ahead of it.
    overrides_.push_back({&thread, pthread_override_qos_class_start_np(thread.pthread(), QOS_CLASS_USER_INITIATED, 0)});
}

void mm::StragglerPriorityBoost::pause() noexcept {
    CallsCheckerIgnoreGuard guard;
    uint64_t nowMicros = konan::getTimeMicros();
    if (phaseStartMicros_ == 0) {
        phaseStartMicros_ = nowMicros;
    }
    uint64_t waitedMicros = nowMicros - phaseStartMicros_;
    if (waitedMicros < kSpinMicros) return;
    if (!boosting_) {
        boosting_ = true;
        // Boosted threads should make progress soon, so spin briefly again before sleeping.
        phaseStartMicros_ = nowMicros;
        // Return without sleeping so the caller raises the remaining stragglers first.
        return;
    }
    // Not `std::this_thread::yield()`: on Darwin it depresses this thread's priority for a 10 ms
    // scheduler quantum. Sleep for half of the time already waited instead.
    uint64_t sleepForMicros = std::clamp(waitedMicros / 2, kMinSleepMicros, kMaxSleepMicros);
    sleepMicros(sleepForMicros);
}

#else // KONAN_APPLE

#include <thread>

using namespace kotlin;

mm::StragglerPriorityBoost::~StragglerPriorityBoost() = default;

void mm::StragglerPriorityBoost::onStraggler(mm::ThreadData&) noexcept {}

void mm::StragglerPriorityBoost::pause() noexcept {
    std::this_thread::yield();
}

#endif // KONAN_APPLE
