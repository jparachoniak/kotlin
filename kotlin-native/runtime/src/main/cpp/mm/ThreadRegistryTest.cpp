/*
 * Copyright 2010-2020 JetBrains s.r.o. Use of this source code is governed by the Apache 2.0 license
 * that can be found in the LICENSE file.
 */

#include "mm/ThreadRegistry.hpp"

#if KONAN_APPLE
#include <pthread.h>
#endif

#include "gtest/gtest.h"

#include "Porting.h"
#include "concurrent/ScopedThread.hpp"
#include "mm/ThreadData.hpp"

using namespace kotlin;

TEST(ThreadRegistryTest, RegisterCurrentThread) {
    ScopedThread([]() {
        class ScopedRegistration {
        public:
            ScopedRegistration() : node(mm::ThreadRegistry::Instance().RegisterCurrentThread()) {}
            ~ScopedRegistration() {
                mm::ThreadRegistry::Instance().Unregister(node);
                mm::ThreadRegistry::ClearCurrentThreadData();
            }
            mm::ThreadRegistry::Node* node;
        } registration;

        auto* threadData = registration.node->Get();
        EXPECT_EQ(konan::currentThreadId(), threadData->threadId());
        EXPECT_EQ(threadData, mm::ThreadRegistry::Instance().CurrentThreadData());
#if KONAN_APPLE
        EXPECT_EQ(pthread_self(), threadData->pthread());
#endif
    });
}

TEST(ThreadRegistryTest, TryLock) {
    auto& registry = mm::ThreadRegistry::Instance();
    auto outerLock = registry.TryLock();
    EXPECT_TRUE(outerLock.owns_lock());

    auto nestedLock = registry.TryLock();
    EXPECT_TRUE(nestedLock.owns_lock());

    bool acquiredWhileHeld = true;
    ScopedThread([&registry, &acquiredWhileHeld]() {
        acquiredWhileHeld = registry.TryLock().owns_lock();
    });
    EXPECT_FALSE(acquiredWhileHeld);

    nestedLock.unlock();
    outerLock.unlock();

    bool acquiredAfterRelease = false;
    ScopedThread([&registry, &acquiredAfterRelease]() {
        acquiredAfterRelease = registry.TryLock().owns_lock();
    });
    EXPECT_TRUE(acquiredAfterRelease);
}
