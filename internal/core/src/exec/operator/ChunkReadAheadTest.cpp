// Licensed to the LF AI & Data foundation under one
// or more contributor license agreements. See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership. The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License. You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <folly/executors/ManualExecutor.h>
#include <gtest/gtest.h>

#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "cachinglayer/Manager.h"
#include "common/Chunk.h"
#include "common/FieldMeta.h"
#include "common/OpContext.h"
#include "exec/operator/ChunkReadAhead.h"
#include "mmap/ChunkedColumn.h"
#include "test_utils/cachinglayer_test_utils.h"

namespace milvus::exec {
namespace {

using cachinglayer::cid_t;

constexpr int64_t kRowsPerChunk = 100;

struct LoadLog {
    // The cache does not define the order within one request.
    std::multiset<cid_t> loaded;
    cid_t failing = -1;
};

class RecordingTranslator : public TestChunkTranslator {
 public:
    RecordingTranslator(std::vector<int64_t> rows,
                        const std::string& key,
                        std::vector<std::unique_ptr<Chunk>>&& chunks,
                        std::shared_ptr<LoadLog> log)
        : TestChunkTranslator(std::move(rows), key, std::move(chunks)),
          log_(std::move(log)) {
    }

    std::vector<std::pair<cid_t, std::unique_ptr<Chunk>>>
    get_cells(OpContext* ctx, const std::vector<cid_t>& cids) override {
        for (const auto cid : cids) {
            if (cid == log_->failing) {
                ThrowInfo(ErrorCode::UnexpectedError, "injected load failure");
            }
            log_->loaded.insert(cid);
        }
        return TestChunkTranslator::get_cells(ctx, cids);
    }

 private:
    std::shared_ptr<LoadLog> log_;
};

class ChunkReadAheadTest : public testing::Test {
 protected:
    void
    SetUp() override {
        constexpr int kChunks = 4;
        std::vector<std::unique_ptr<Chunk>> chunks;
        for (int i = 0; i < kChunks; ++i) {
            buffers_.emplace_back(kRowsPerChunk * sizeof(int64_t));
        }
        for (auto& buffer : buffers_) {
            chunks.push_back(std::make_unique<FixedWidthChunk>(
                kRowsPerChunk,
                1,
                buffer.data(),
                buffer.size(),
                sizeof(int64_t),
                false,
                std::make_shared<ChunkMmapGuard>(nullptr, 0, "")));
        }
        static int unique = 0;
        auto slot = cachinglayer::Manager::GetInstance().CreateCacheSlot<Chunk>(
            std::make_unique<RecordingTranslator>(
                std::vector<int64_t>(kChunks, kRowsPerChunk),
                "chunk_read_ahead_" + std::to_string(unique++),
                std::move(chunks),
                log_),
            nullptr);
        column_ = std::make_shared<ChunkedColumn>(std::move(slot),
                                                  FieldMeta(FieldName("f"),
                                                            FieldId(101),
                                                            DataType::INT64,
                                                            false,
                                                            std::nullopt));
        rows_ = TargetBitmap(kChunks * kRowsPerChunk, true);
    }

    void
    TearDown() override {
        // The read-ahead waits for its background load. Run it even if the
        // test stopped early.
        executor_.drain();
        read_ahead_.reset();
    }

    ChunkReadAhead&
    Make(int64_t run_rows = 10) {
        read_ahead_ = std::make_unique<ChunkReadAhead>(
            std::vector<const ColumnInterface*>{column_.get()},
            &op_context_,
            run_rows);
        return *read_ahead_;
    }

    std::vector<std::vector<char>> buffers_;
    std::shared_ptr<LoadLog> log_ = std::make_shared<LoadLog>();
    std::shared_ptr<ChunkedColumn> column_;
    TargetBitmap rows_;
    OpContext op_context_;
    folly::ManualExecutor executor_;
    std::unique_ptr<ChunkReadAhead> read_ahead_;
};

TEST_F(ChunkReadAheadTest, LoadsTheRunAndOnlyTheNextOneInTheBackground) {
    auto& read_ahead = Make();

    EXPECT_EQ(read_ahead.StartRun(rows_.view(), 0, &executor_), 100);
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0}));
    executor_.drain();
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0, 1}));

    EXPECT_EQ(read_ahead.StartRun(rows_.view(), 100, &executor_), 200);
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0, 1}));
    executor_.drain();
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0, 1, 2}));
}

TEST_F(ChunkReadAheadTest, SkipsChunksWithoutSelectedRows) {
    auto& read_ahead = Make(1);
    TargetBitmap rows(rows_.size(), false);
    for (const auto row : {5, 7, 310, 311}) {
        rows.set(row);
    }

    EXPECT_EQ(read_ahead.StartRun(rows.view(), 0, &executor_), 100);
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0}));
    executor_.drain();
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0, 3}));

    EXPECT_EQ(NextSelectedRow(rows.view(), 100), 310);
    EXPECT_EQ(read_ahead.StartRun(rows.view(), 310, &executor_), 400);
    EXPECT_EQ(NextSelectedRow(rows.view(), 312), 400);
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0, 3}));
}

TEST_F(ChunkReadAheadTest, SchedulesNothingForLoadedChunks) {
    column_->PrefetchChunks(&op_context_, {0, 1, 2, 3});
    log_->loaded.clear();
    auto& read_ahead = Make();

    for (int64_t begin = 0; begin < 400; begin += 100) {
        EXPECT_EQ(read_ahead.StartRun(rows_.view(), begin, &executor_),
                  begin + 100);
        EXPECT_EQ(executor_.run(), 0);
    }
    EXPECT_TRUE(log_->loaded.empty());
}

TEST_F(ChunkReadAheadTest, MergesChunksSmallerThanARun) {
    auto& read_ahead = Make(150);

    EXPECT_EQ(read_ahead.StartRun(rows_.view(), 0, &executor_), 200);
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0, 1}));
}

TEST_F(ChunkReadAheadTest, LoadsEveryRunInlineWithoutAnExecutor) {
    auto& read_ahead = Make();

    EXPECT_EQ(read_ahead.StartRun(rows_.view(), 0, nullptr), 100);
    EXPECT_EQ(read_ahead.StartRun(rows_.view(), 100, nullptr), 200);
    EXPECT_EQ(log_->loaded, (std::multiset<cid_t>{0, 1}));
}

TEST_F(ChunkReadAheadTest, ReportsABackgroundFailureWhenItsRunStarts) {
    log_->failing = 1;
    auto& read_ahead = Make();

    EXPECT_EQ(read_ahead.StartRun(rows_.view(), 0, &executor_), 100);
    executor_.drain();

    EXPECT_ANY_THROW(read_ahead.StartRun(rows_.view(), 100, &executor_));
}

TEST_F(ChunkReadAheadTest, ScansEverythingInOneRunWithoutColumns) {
    ChunkReadAhead read_ahead({}, &op_context_, 10);

    EXPECT_EQ(read_ahead.StartRun(rows_.view(), 0, &executor_), 400);
    EXPECT_EQ(executor_.run(), 0);
}

TEST_F(ChunkReadAheadTest, SizesRunsByTheAverageRow) {
    column_->PrefetchChunks(&op_context_, {0, 1, 2, 3});

    EXPECT_EQ(ChunkReadAhead::RowsForBytes({column_.get()}, 800), 100);
    EXPECT_EQ(ChunkReadAhead::RowsForBytes({column_.get(), column_.get()}, 800),
              50);
}

}  // namespace
}  // namespace milvus::exec
