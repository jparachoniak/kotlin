/*
 * Copyright 2022 JetBrains s.r.o. Use of this source code is governed by the Apache 2.0 license
 * that can be found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <vector>

#include "CustomAllocatorTestSupport.hpp"
#include "gtest/gtest.h"

#include "AtomicStack.hpp"
#include "mm/ExtraObjectData.hpp"
#include "FixedBlockPage.hpp"
#include "SingleObjectPage.hpp"
#include "AllocationSize.hpp"

using namespace kotlin::alloc::test_support;

namespace {

using FixedBlockPage = typename kotlin::alloc::FixedBlockPage;
using SingleObjectPage = typename kotlin::alloc::SingleObjectPage;
using AllocationSize = typename kotlin::alloc::AllocationSize;
using ExtraObjectCell = typename kotlin::alloc::ExtraObjectCell;

} // namespace

TEST_F(CustomAllocatorTest, ExtraDataSweepFullFinalizedPage) {
    auto* page = FixedBlockPage::Create(ExtraObjectCell::size().inCells());
    while (ExtraObjectCell* cell = allocExtraObjectCell(page)) {
        cell->Data()->setFlag(kotlin::mm::ExtraObjectData::FLAGS_SWEEPABLE);
    }
    auto sweepScope = kotlin::alloc::ExtraDataSweepTraits::currentGCSweepScope(gcHandle());
    EXPECT_FALSE(page->Sweep<kotlin::alloc::ExtraDataSweepTraits>(sweepScope, finalizerQueue()));
    EXPECT_EQ(finalizerQueue().size(), size_t(0));
    page->Destroy();
}

TEST_F(CustomAllocatorTest, ExtraDataSweepStatistics) {
    auto* fixedPage = FixedBlockPage::Create(ExtraObjectCell::size().inCells());
    std::vector<ExtraObjectCell*> liveCells;
    size_t sweptCount = 0;
    for (size_t index = 0; ExtraObjectCell* cell = allocExtraObjectCell(fixedPage); ++index) {
        if (index % 3 == 0) {
            cell->Data()->setFlag(kotlin::mm::ExtraObjectData::FLAGS_SWEEPABLE);
            ++sweptCount;
        } else {
            liveCells.push_back(cell);
        }
    }
    ASSERT_GT(liveCells.size(), size_t(0));
    ASSERT_GT(sweptCount, size_t(0));

    auto firstHandle = kotlin::gc::GCHandle::create(1);
    {
        auto sweepScope = kotlin::alloc::ExtraDataSweepTraits::currentGCSweepScope(firstHandle);
        EXPECT_TRUE(fixedPage->Sweep<kotlin::alloc::ExtraDataSweepTraits>(sweepScope, finalizerQueue()));
    }
    EXPECT_EQ(firstHandle.getKeptSizeBytes(), liveCells.size() * sizeof(kotlin::mm::ExtraObjectData));
    EXPECT_EQ(finalizerQueue().size(), size_t(0));
    firstHandle.finished();

    for (ExtraObjectCell* cell : liveCells) {
        cell->Data()->setFlag(kotlin::mm::ExtraObjectData::FLAGS_SWEEPABLE);
    }
    auto secondHandle = kotlin::gc::GCHandle::create(2);
    {
        auto sweepScope = kotlin::alloc::ExtraDataSweepTraits::currentGCSweepScope(secondHandle);
        EXPECT_FALSE(fixedPage->Sweep<kotlin::alloc::ExtraDataSweepTraits>(sweepScope, finalizerQueue()));
    }
    EXPECT_EQ(secondHandle.getKeptSizeBytes(), size_t(0));
    EXPECT_EQ(finalizerQueue().size(), size_t(0));
    secondHandle.finished();

    fixedPage->Destroy();
    kotlin::gc::GCHandle::ClearForTests();
}
