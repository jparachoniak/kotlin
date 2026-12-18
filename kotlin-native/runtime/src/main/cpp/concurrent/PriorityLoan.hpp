/*
 * Copyright 2010-2026 JetBrains s.r.o. and Kotlin Programming Language contributors.
 * Use of this source code is governed by the Apache 2.0 license that can be found in the license/LICENSE.txt file.
 */

#pragma once

#include <cstddef>

#include "Utils.hpp"

namespace kotlin {

// How many threads can be marked with a `PriorityBorrower` at one time. The runtime marks two: the
// main GC thread and the finalizer thread. A thread marked beyond the limit borrows nothing.
inline constexpr size_t kMaxPriorityBorrowers = 2;

/**
 * Marks the current thread as one whose work other threads wait for on a condition variable.
 *
 * The OS scheduler cannot tell which thread will end such a wait, so it lends this thread nothing
 * on its own. Waiters lend it their priority with a `PriorityLoan`.
 *
 * Create and destroy on the thread it marks.
 */
class PriorityBorrower : private Pinned {
public:
    PriorityBorrower() noexcept;
    ~PriorityBorrower();
};

/**
 * While alive, every thread that was marked with a `PriorityBorrower` when this object was created
 * runs at no less than the priority of the thread that created it. A thread that is marked later
 * borrows nothing from this object.
 *
 * For a thread that sleeps until the borrowers have done some work. Without the loan, a borrower
 * of a lower priority stays descheduled for as long as unrelated threads of a priority in between
 * have work, and the waiter with it.
 *
 * Lends with Darwin QoS overrides and does nothing on other platforms. Lends the QoS class that
 * the creating thread asked for itself: a priority that was lent to that thread is not passed on.
 */
class PriorityLoan : private Pinned {
public:
    PriorityLoan() noexcept;
    ~PriorityLoan();

private:
#if KONAN_APPLE
    // One per borrower. Null where no override was started, and the wait goes on without it.
    void* overrides_[kMaxPriorityBorrowers] = {};
#endif
};

} // namespace kotlin
