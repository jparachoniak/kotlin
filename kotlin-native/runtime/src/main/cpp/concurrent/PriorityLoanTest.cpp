/*
 * Copyright 2010-2026 JetBrains s.r.o. and Kotlin Programming Language contributors.
 * Use of this source code is governed by the Apache 2.0 license that can be found in the license/LICENSE.txt file.
 */

#include "concurrent/PriorityLoan.hpp"

#include <atomic>
#include <optional>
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

#include "concurrent/ScopedThread.hpp"

using namespace kotlin;

namespace {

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

TEST(PriorityLoanTest, LoanWithoutBorrowers) {
    PriorityLoan loan;
}

TEST(PriorityLoanTest, BorrowerAndLoanLifecycle) {
    std::atomic<bool> borrowerReady{false};
    std::atomic<bool> allowBorrowerExit{false};

    ScopedThread borrowerThread([&]() {
        PriorityBorrower borrower;
        borrowerReady.store(true, std::memory_order_release);
        while (!allowBorrowerExit.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });

    while (!borrowerReady.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    {
        PriorityLoan loan;
    }
    allowBorrowerExit.store(true, std::memory_order_release);
    borrowerThread.join();
}

TEST(PriorityLoanTest, BorrowerOverflowBeyondMaxBorrowers) {
    constexpr size_t kBorrowerCount = kMaxPriorityBorrowers + 2;
    std::atomic<size_t> readyCount{0};
    std::atomic<bool> allowExit{false};
    std::vector<ScopedThread> borrowerThreads;
    borrowerThreads.reserve(kBorrowerCount);

    for (size_t index = 0; index < kBorrowerCount; ++index) {
        borrowerThreads.emplace_back([&]() {
            PriorityBorrower borrower;
            readyCount.fetch_add(1, std::memory_order_acq_rel);
            while (!allowExit.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        });
    }

    while (readyCount.load(std::memory_order_acquire) < kBorrowerCount) {
        std::this_thread::yield();
    }
    {
        PriorityLoan loan;
    }
    allowExit.store(true, std::memory_order_release);
    for (auto& borrowerThread : borrowerThreads) {
        borrowerThread.join();
    }

    // Verify borrower slots are usable again after overflow threads exit.
    PriorityBorrower replacementBorrower;
    PriorityLoan followUpLoan;
}

TEST(PriorityLoanTest, BorrowerExitsWhileLoanAlive) {
    std::atomic<bool> borrowerReady{false};
    std::atomic<bool> loanActive{false};

    ScopedThread borrowerThread([&]() {
        PriorityBorrower borrower;
        borrowerReady.store(true, std::memory_order_release);
        while (!loanActive.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });

    while (!borrowerReady.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    std::optional<PriorityLoan> loan;
    loan.emplace();
    loanActive.store(true, std::memory_order_release);
    // Let the borrower thread unregister and fully exit before ending the loan.
    borrowerThread.join();
    loan.reset();
}

TEST(PriorityLoanTest, LoanCreatedBeforeBorrower) {
    PriorityLoan loan;

    ScopedThread borrowerThread([]() {
        PriorityBorrower borrower;
        std::this_thread::yield();
    });
    borrowerThread.join();
}

TEST(PriorityLoanTest, ConcurrentBorrowersAndLoansStress) {
    constexpr size_t kBorrowerThreadCount = kMaxPriorityBorrowers + 2;
    constexpr size_t kLenderThreadCount = 4;
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
    constexpr size_t kIterations = 50;
#else
    constexpr size_t kIterations = 200;
#endif

    std::vector<ScopedThread> workers;
    workers.reserve(kBorrowerThreadCount + kLenderThreadCount);

    for (size_t index = 0; index < kBorrowerThreadCount; ++index) {
        workers.emplace_back([]() {
            for (size_t iteration = 0; iteration < kIterations; ++iteration) {
                PriorityBorrower borrower;
                std::this_thread::yield();
            }
        });
    }
    for (size_t index = 0; index < kLenderThreadCount; ++index) {
        workers.emplace_back([]() {
            for (size_t iteration = 0; iteration < kIterations; ++iteration) {
                PriorityLoan loan;
                std::this_thread::yield();
            }
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }
}

#if KONAN_APPLE
TEST(PriorityLoanTest, AppleLendsPriorityToOneBorrower) {
    std::atomic<bool> borrowerReady{false};
    std::atomic<bool> loanCreated{false};
    std::atomic<bool> raisedChecked{false};
    std::atomic<bool> loanDestroyed{false};
    std::atomic<int> lenderPriority{0};
    std::atomic<bool> borrowerDone{false};
    std::atomic<bool> lenderDone{false};

    ScopedThread borrowerThread([&]() {
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0), 0);
        int baselinePriority = threadBasePriority(pthread_self());
        PriorityBorrower borrower;
        borrowerReady.store(true, std::memory_order_release);

        while (!loanCreated.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        int expectedRaisedPriority = lenderPriority.load(std::memory_order_acquire);
        EXPECT_GT(expectedRaisedPriority, baselinePriority);
        bool raised = pollUntil([&]() { return threadBasePriority(pthread_self()) >= expectedRaisedPriority; });
        EXPECT_TRUE(raised) << "baseline=" << baselinePriority << ", expected>=" << expectedRaisedPriority
                            << ", actual=" << threadBasePriority(pthread_self());
        raisedChecked.store(true, std::memory_order_release);

        while (!loanDestroyed.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        bool restored = pollUntil([&]() { return threadBasePriority(pthread_self()) == baselinePriority; });
        EXPECT_TRUE(restored) << "baseline=" << baselinePriority << ", actual=" << threadBasePriority(pthread_self());
        borrowerDone.store(true, std::memory_order_release);
    });

    ScopedThread lenderThread([&]() {
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0), 0);
        lenderPriority.store(threadBasePriority(pthread_self()), std::memory_order_release);
        while (!borrowerReady.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        {
            PriorityLoan loan;
            loanCreated.store(true, std::memory_order_release);
            while (!raisedChecked.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        loanDestroyed.store(true, std::memory_order_release);
        lenderDone.store(true, std::memory_order_release);
    });

    // Wait on flags before `join()`: `pthread_join()` lends this thread's priority to the joined thread.
    while (!borrowerDone.load(std::memory_order_acquire) || !lenderDone.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    borrowerThread.join();
    lenderThread.join();
}

TEST(PriorityLoanTest, AppleLendsPriorityToTwoBorrowers) {
    static_assert(kMaxPriorityBorrowers >= 2);
    constexpr size_t kBorrowerCount = 2;

    std::atomic<size_t> readyCount{0};
    std::atomic<bool> loanCreated{false};
    std::atomic<size_t> raisedCheckedCount{0};
    std::atomic<bool> loanDestroyed{false};
    std::atomic<int> lenderPriority{0};
    std::atomic<size_t> borrowersDoneCount{0};
    std::atomic<bool> lenderDone{false};

    std::vector<ScopedThread> borrowerThreads;
    borrowerThreads.reserve(kBorrowerCount);
    for (size_t index = 0; index < kBorrowerCount; ++index) {
        borrowerThreads.emplace_back([&]() {
            EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0), 0);
            int baselinePriority = threadBasePriority(pthread_self());
            PriorityBorrower borrower;
            readyCount.fetch_add(1, std::memory_order_acq_rel);

            while (!loanCreated.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            int expectedRaisedPriority = lenderPriority.load(std::memory_order_acquire);
            EXPECT_GT(expectedRaisedPriority, baselinePriority);
            bool raised = pollUntil([&]() { return threadBasePriority(pthread_self()) >= expectedRaisedPriority; });
            EXPECT_TRUE(raised) << "baseline=" << baselinePriority << ", expected>=" << expectedRaisedPriority
                                << ", actual=" << threadBasePriority(pthread_self());
            raisedCheckedCount.fetch_add(1, std::memory_order_acq_rel);

            while (!loanDestroyed.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            bool restored = pollUntil([&]() { return threadBasePriority(pthread_self()) == baselinePriority; });
            EXPECT_TRUE(restored) << "baseline=" << baselinePriority << ", actual=" << threadBasePriority(pthread_self());
            borrowersDoneCount.fetch_add(1, std::memory_order_acq_rel);
        });
    }

    ScopedThread lenderThread([&]() {
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0), 0);
        lenderPriority.store(threadBasePriority(pthread_self()), std::memory_order_release);
        while (readyCount.load(std::memory_order_acquire) < kBorrowerCount) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        {
            PriorityLoan loan;
            loanCreated.store(true, std::memory_order_release);
            while (raisedCheckedCount.load(std::memory_order_acquire) < kBorrowerCount) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        loanDestroyed.store(true, std::memory_order_release);
        lenderDone.store(true, std::memory_order_release);
    });

    while (borrowersDoneCount.load(std::memory_order_acquire) < kBorrowerCount || !lenderDone.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (auto& borrowerThread : borrowerThreads) {
        borrowerThread.join();
    }
    lenderThread.join();
}

TEST(PriorityLoanTest, AppleLoanCreatedBeforeBorrowerDoesNotLend) {
    std::atomic<bool> loanCreated{false};
    std::atomic<bool> borrowerChecked{false};
    std::atomic<bool> borrowerDone{false};
    std::atomic<bool> lenderDone{false};

    ScopedThread lenderThread([&]() {
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0), 0);
        {
            PriorityLoan loan;
            loanCreated.store(true, std::memory_order_release);
            while (!borrowerChecked.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        lenderDone.store(true, std::memory_order_release);
    });

    ScopedThread borrowerThread([&]() {
        EXPECT_EQ(pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0), 0);
        int baselinePriority = threadBasePriority(pthread_self());
        while (!loanCreated.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        PriorityBorrower borrower;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        EXPECT_EQ(threadBasePriority(pthread_self()), baselinePriority);
        borrowerChecked.store(true, std::memory_order_release);
        borrowerDone.store(true, std::memory_order_release);
    });

    while (!borrowerDone.load(std::memory_order_acquire) || !lenderDone.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    borrowerThread.join();
    lenderThread.join();
}
#endif
