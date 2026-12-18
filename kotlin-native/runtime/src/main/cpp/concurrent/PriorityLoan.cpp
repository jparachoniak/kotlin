/*
 * Copyright 2010-2026 JetBrains s.r.o. and Kotlin Programming Language contributors.
 * Use of this source code is governed by the Apache 2.0 license that can be found in the license/LICENSE.txt file.
 */

#include "concurrent/PriorityLoan.hpp"

#if KONAN_APPLE

#include <mutex>
#include <pthread.h>
#include <pthread/qos.h>

#include "CallsChecker.hpp"

using namespace kotlin;

namespace {

// Process-wide registry of threads currently owning a `PriorityBorrower` (eligible to receive
// priority loans). Empty slots are null; each worker writes its `pthread_t` in `PriorityBorrower()`
// and clears it in `~PriorityBorrower()` before exiting.
//
// `gBorrowersMutex` guards slot updates and is held while `PriorityLoan()` starts its overrides,
// guaranteeing every non-null `pthread_t` is still alive when `pthread_override_qos_class_start_np`
// runs.
[[clang::no_destroy]] std::mutex gBorrowersMutex;
pthread_t gBorrowers[kMaxPriorityBorrowers] = {};

// Stores `thread` in the first slot that holds `expected`, if one does. Caller must hold
// `gBorrowersMutex`.
void replaceBorrower(pthread_t expected, pthread_t thread) noexcept {
    for (auto& borrower : gBorrowers) {
        if (borrower == expected) {
            borrower = thread;
            return;
        }
    }
}

} // namespace

PriorityBorrower::PriorityBorrower() noexcept {
    CallsCheckerIgnoreGuard callsCheckerIgnoreGuard;
    std::unique_lock guard(gBorrowersMutex);
    replaceBorrower(nullptr, pthread_self());
}

PriorityBorrower::~PriorityBorrower() {
    CallsCheckerIgnoreGuard callsCheckerIgnoreGuard;
    std::unique_lock guard(gBorrowersMutex);
    replaceBorrower(pthread_self(), nullptr);
}

PriorityLoan::PriorityLoan() noexcept {
    CallsCheckerIgnoreGuard callsCheckerIgnoreGuard;
    qos_class_t lentClass = qos_class_self();
    std::unique_lock guard(gBorrowersMutex);
    for (size_t index = 0; index < kMaxPriorityBorrowers; ++index) {
        if (gBorrowers[index] == nullptr) continue;
        // Returns null if this thread has no QoS class to lend.
        overrides_[index] = pthread_override_qos_class_start_np(gBorrowers[index], lentClass, 0);
    }
}

PriorityLoan::~PriorityLoan() {
    CallsCheckerIgnoreGuard callsCheckerIgnoreGuard;
    // Not under `gBorrowersMutex`: an override holds its own reference to the kernel thread, so
    // it can end after the borrower's thread has exited.
    for (void* started : overrides_) {
        if (started != nullptr) {
            pthread_override_qos_class_end_np(static_cast<pthread_override_t>(started));
        }
    }
}

#else // KONAN_APPLE

using namespace kotlin;

PriorityBorrower::PriorityBorrower() noexcept = default;

PriorityBorrower::~PriorityBorrower() = default;

PriorityLoan::PriorityLoan() noexcept = default;

PriorityLoan::~PriorityLoan() = default;

#endif // KONAN_APPLE
