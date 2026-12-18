/*
 * Copyright 2010-2026 JetBrains s.r.o. and Kotlin Programming Language contributors.
 * Use of this source code is governed by the Apache 2.0 license that can be found in the license/LICENSE.txt file.
 */

#pragma once

#include <cstddef>

#include "Utils.hpp"

// Priority lending across condition-variable waits on Darwin (no-op on other platforms).
// See `mm/GcPriorityLending.md` for how all three GC priority-lending mechanisms fit together.
//
// XNU propagates QoS automatically across mutexes (which have a kernel-visible owner), but not
// across condition variables. Two RAII types bridge that gap:
//
//   Registered worker thread                        Waiter thread (e.g. UI thread in GC.collect())
//   ------------------------                        ----------------------------------------------
//   PriorityBorrower ctor                           PriorityLoan ctor
//     -> registers pthread_self() in gBorrowers[]     -> snapshots gBorrowers[] under gBorrowersMutex
//   ... waits for work & executes GC / finalizers     -> starts QoS override on each registered slot
//   ...                                             ... blocks on std::condition_variable ...
//   PriorityBorrower dtor (before thread exit)      PriorityLoan dtor (after wakeup)
//     -> clears its slot back to nullptr              -> ends its overrides (safe even if worker exited)
//
// Role in the runtime:
// Ordinary Kotlin mutator threads do NOT register here (safepoint waits are handled separately by
// `gSuspensionMutex` priority inheritance and `StragglerPriorityBoost`). Only the runtime's own
// GC-completion worker threads hold a `PriorityBorrower` -- currently at most two
// (`kMaxPriorityBorrowers = 2`):
//   1. The main GC thread (`MainGCThread::body()`).
//   2. The GC finalizer thread (`FinalizerProcessor`), once started.
// Callers waiting on a full collection (`GC.collect()` in `GCStateHolder` and heap-pressure
// `MutatorAssists`) hold a `PriorityLoan` across their condition-variable waits so those worker
// threads run at the waiter's QoS class.
//
// `PriorityLoan` lends only to threads already registered when it is constructed; threads
// registered later are unaffected. On Darwin it lends `qos_class_self()` (requested QoS, not
// transitively inherited priority).

namespace kotlin {

// Capacity of the process-wide borrower registry: one slot for the main GC thread and one for the
// finalizer thread. A `PriorityBorrower` created when all slots are full registers nothing.
inline constexpr size_t kMaxPriorityBorrowers = 2;

/**
 * Registers the current thread in the process-wide borrower table so threads waiting on a
 * condition variable can lend it their priority via `PriorityLoan`.
 *
 * Create and destroy on the worker thread it registers; destruction must run before thread exit.
 */
class PriorityBorrower : private Pinned {
public:
    PriorityBorrower() noexcept;
    ~PriorityBorrower();
};

/**
 * While alive, raises every thread currently registered with a `PriorityBorrower` to at least the
 * creating thread's requested QoS class (`qos_class_self()`), dropping those overrides on
 * destruction. No-op on non-Apple platforms.
 */
class PriorityLoan : private Pinned {
public:
    PriorityLoan() noexcept;
    ~PriorityLoan();

private:
#if KONAN_APPLE
    // One override handle per `gBorrowers[]` slot. Null where a slot was empty or starting the
    // override failed, in which case the wait proceeds without boosting that slot.
    void* overrides_[kMaxPriorityBorrowers] = {};
#endif
};

} // namespace kotlin
