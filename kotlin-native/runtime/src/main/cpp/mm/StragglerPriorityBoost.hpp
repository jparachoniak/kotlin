/*
 * Copyright 2010-2026 JetBrains s.r.o. and Kotlin Programming Language contributors.
 * Use of this source code is governed by the Apache 2.0 license that can be found in the license/LICENSE.txt file.
 */

#pragma once

#if KONAN_APPLE
#include <cstdint>
#include <vector>
#endif

#include "Utils.hpp"

namespace kotlin::mm {

class ThreadData;

/**
 * For a loop that polls until registered threads make progress on their own, such as reaching a
 * safepoint.
 *
 * The OS scheduler cannot tell that the polling thread, and every thread suspended behind it,
 * depends on the threads being polled. A low-priority one can then stay descheduled for seconds.
 * Once the wait outlasts a brief spin window, this raises the scheduling priority of every thread
 * still waited for, and drops the raise on destruction.
 *
 * Raises priority with Darwin QoS overrides. Only yields on other platforms.
 * See `mm/GcPriorityLending.md` for how all three GC priority-lending mechanisms fit together.
 *
 * Caller must hold the `ThreadRegistry` lock for the lifetime of this object: the lock keeps the
 * waited-for threads registered, and hence alive, while their overrides start and end.
 */
class StragglerPriorityBoost : private Pinned {
public:
    ~StragglerPriorityBoost();

    // Reports that `thread` has not made the awaited progress yet. Call on every polling pass.
    void onStraggler(ThreadData& thread) noexcept;

    // Waits before the next polling pass.
    void pause() noexcept;

private:
#if KONAN_APPLE
    struct StartedOverride {
        ThreadData* thread;
        // Null if the override could not be started. The wait then goes on without it.
        void* handle;
    };

    // When the wait began, then when the boost began. Zero until the first `pause()`.
    uint64_t phaseStartMicros_ = 0;
    bool boosting_ = false;
    std::vector<StartedOverride> overrides_;
#endif
};

} // namespace kotlin::mm
