# GC Priority Lending

Kotlin/Native propagates scheduling priority across all three GC wait paths so higher-priority threads
waiting on a pause or collection are not stalled behind lower-priority threads on Apple platforms.

## Overview

```text
  UI / High-QoS Mutator             Low-QoS Mutator             Main GC Thread              Finalizer Thread
  (QOS_CLASS_USER_INTERACTIVE)      (QOS_CLASS_BACKGROUND)      (QOS_CLASS_DEFAULT)         (QOS_CLASS_DEFAULT)
  ----------------------------      ----------------------      ----------------------      -------------------
                                                                PriorityBorrower (startup)  PriorityBorrower (startup)
                                                                  -> gBorrowers[0]            -> gBorrowers[1]

  [Path 1: Stopped at safepoint]
  suspendIfRequested()
    -> blocks on gSuspensionMutex -----------------(XNU PI)---> owns gSuspensionMutex
                                                                (runs at mutator's QoS)

  [Path 2: Late runnable mutator]
                                    running in kRunnable        WaitForThreadsSuspension() / flushMutatorQueues()
                                    (not yet at safepoint)        -> 50 us spin (0 syscalls)
                                    <--(QoS override: UI-init)--  -> StragglerPriorityBoost::onStraggler()
                                    reaches safepoint             -> mach_wait_until() backoff if still waiting
                                                                  -> drops overrides while holding ThreadRegistry lock

  [Path 3: Whole-collection wait]
  GC.collect() / MutatorAssists
    -> PriorityLoan ctor -----------(QoS override: self QoS)--> gBorrowers[0] (Main GC)
       snapshots gBorrowers[] ------(QoS override: self QoS)------------------------------> gBorrowers[1] (Finalizer)
    -> blocks on std::condition_variable
    -> PriorityLoan dtor ends overrides after wakeup
```

## The three mechanisms

1. **Pause lock (`mm/ThreadSuspension.cpp`, `mm/ThreadRegistry.hpp`, `SingleLockList.hpp`):**
   A suspension requester holds `gSuspensionMutex` from suspension request until `ResumeThreads()`.
   Suspended mutators block on `gSuspensionMutex` in `suspendIfRequested()`, so the OS scheduler
   knows the lock owner and propagates suspended mutators' priority to the requester.
2. **Straggler boost (`mm/StragglerPriorityBoost.{hpp,cpp}`, `mm/ThreadData.hpp`, `gc/cms/cpp/ConcurrentMark.cpp`):**
   Each registered thread stores its `pthread_t` on Apple platforms. `ThreadRegistry::waitAllThreads()`
   and `ConcurrentMark::flushMutatorQueues()` poll with `StragglerPriorityBoost`:
   * Spins for `50 us` with zero syscalls so scheduled mutators stop without overhead.
   * Past `50 us`, raises every remaining straggler to `QOS_CLASS_USER_INITIATED` via
     `pthread_override_qos_class_start_np()`, resets the `50 us` spin window so freshly boosted
     stragglers can stop without an extra sleep, and then backs off with `mach_wait_until()`
     (`100 us` to `1000 us`) instead of `std::this_thread::yield()`.
   * Drops all overrides on destruction.
3. **Whole-collection loan (`concurrent/PriorityLoan.{hpp,cpp}`, `gc/GCState.hpp`, `gc/MainGCThread.hpp`, `alloc/FinalizerProcessor.hpp`, `gcScheduler/MutatorAssists.cpp`):**
   Ordinary Kotlin mutators do not register as borrowers. Only the two runtime worker threads that
   complete a collection (`MainGCThread` and `FinalizerProcessor`) register a `PriorityBorrower` in
   the fixed-size `gBorrowers[]` table (`kMaxPriorityBorrowers = 2`). Threads waiting for a full
   epoch in `GCStateHolder::waitEpochFinished()`, `GCStateHolder::waitEpochFinalized()`, or
   `MutatorAssists::ThreadData::safePoint()` hold a `PriorityLoan` across their condition-variable
   wait, lending their requested QoS class (`qos_class_self()`) to every registered borrower.

## Key invariants

* **Single lock order (`ThreadRegistry` before `gSuspensionMutex`):**
  Collectors such as CMS keep `ThreadRegistry` locked across stop-the-world pauses (`lockedMutatorsList_`).
  Every suspension requester therefore acquires `ThreadRegistry` before `gSuspensionMutex` and keeps
  that recursive lock until `ResumeThreads()` unlocks `gSuspensionMutex`.
* **Non-blocking `requestThreadsSuspension()` / `TryRequestThreadsSuspension()`:**
  A registered runnable thread requesting suspension transitions to `kNative` before blocking on
  `ThreadRegistry` and `gSuspensionMutex`, then resumes `kRunnable` under `gSuspensionMutex` (where
  no other suspension can start). `TryRequestThreadsSuspension()` uses `ThreadRegistry::TryLock()`
  and `gSuspensionMutex.try_lock()` so callers never deadlock while runnable.
* **Thread-handle lifetimes:**
  * `StragglerPriorityBoost` is constructed after and destroyed before releasing the `ThreadRegistry`
    lock, guaranteeing every reported `ThreadData::pthread()` stays alive while overrides start and end.
  * `PriorityBorrower` acquires `gBorrowersMutex` to clear its slot before its thread exits, and
    `PriorityLoan` holds `gBorrowersMutex` while starting overrides. Ending an override in
    `~PriorityLoan()` runs outside `gBorrowersMutex` because XNU QoS override handles retain a kernel
    thread reference after thread exit.
* **Timing primitives on Darwin:**
  `StragglerPriorityBoost` avoids `std::this_thread::yield()` (`swtch_pri(0)` depresses the caller's
  priority under contention) and avoids `std::this_thread::sleep_for()` (Darwin timer coalescing can
  stretch sub-millisecond waits past `10 ms`).

## Platform behavior

| Mechanism | Apple (`KONAN_APPLE`) | Other platforms |
| :--- | :--- | :--- |
| Pause lock (`gSuspensionMutex`) | Active (XNU mutex priority inheritance) | Active (portable `std::mutex`) |
| `StragglerPriorityBoost` | `50 us` spin, `QOS_CLASS_USER_INITIATED` override, `mach_wait_until()` backoff | `std::this_thread::yield()` only |
| `PriorityLoan` / `PriorityBorrower` | Darwin QoS overrides on registered GC/finalizer threads | No-op |

## Appendix: Why Darwin QoS needs explicit bridges

Darwin's XNU scheduler partitions threads by Quality-of-Service (QoS) class (`user-interactive`,
`user-initiated`, `default`, `utility`, `background`) and pins `background` threads to efficiency
cores. Under CPU saturation, lower classes receive small starvation-avoidance slices separated by
hundreds of milliseconds.

XNU automatically lends a blocked waiter's priority across locks that track a kernel-visible owner
(such as `std::mutex` / `pthread_mutex_t`), but cannot infer which thread will unblock a wait on a
`std::condition_variable` or a polling loop:

* Blocking suspended mutators on a condition variable hides a `user-interactive` waiter from the
  `default`-QoS GC thread, letting higher-QoS native work preempt the GC mid-pause.
* Polling in `WaitForThreadsSuspension()` without an override leaves a `background`-QoS runnable
  Kotlin thread starved off CPU before it can reach its next safepoint, stalling every thread parked
  at the pause.
* Sleeping on a condition variable in `GC.collect()` or `MutatorAssists` hides the waiter's QoS from
  the GC and finalizer threads for the entire collection.
