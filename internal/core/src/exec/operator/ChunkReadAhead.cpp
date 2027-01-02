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

#include "exec/operator/ChunkReadAhead.h"

#include <algorithm>

#include "mmap/ChunkStorage.h"
#include "monitor/QueryMetrics.h"

namespace milvus::exec {
namespace {

// A chunk can hold several cache cells (a Vortex chunk spans a whole file), so
// look at more than its first row before calling it loaded.
constexpr int64_t kLoadedProbeRows = 1024;

}  // namespace

int64_t
NextSelectedRow(const TargetBitmapView& selected, int64_t begin) {
    const auto total = static_cast<int64_t>(selected.size());
    if (begin >= total || selected[begin]) {
        return std::min(begin, total);
    }
    return static_cast<int64_t>(selected.find_next(begin).value_or(total));
}

int64_t
ChunkReadAhead::RowsForBytes(const std::vector<const ColumnInterface*>& columns,
                             int64_t bytes) {
    double row_bytes = 0;
    for (const auto* column : columns) {
        row_bytes +=
            static_cast<double>(column->DataByteSize()) /
            static_cast<double>(std::max<size_t>(1, column->NumRows()));
    }
    return static_cast<int64_t>(static_cast<double>(bytes) /
                                std::max(1.0, row_bytes));
}

ChunkReadAhead::ChunkReadAhead(std::vector<const ColumnInterface*> columns,
                               OpContext* op_ctx,
                               int64_t run_rows)
    : columns_(std::move(columns)),
      op_ctx_(op_ctx),
      run_rows_(std::max<int64_t>(1, run_rows)) {
}

ChunkReadAhead::~ChunkReadAhead() {
    if (background_.has_value()) {
        background_->wait();
    }
}

int64_t
ChunkReadAhead::StartRun(const TargetBitmapView& selected,
                         int64_t begin,
                         folly::Executor* executor) {
    Wait();
    const auto total = static_cast<int64_t>(selected.size());
    const auto end = RunEnd(selected, begin);
    const bool loaded = begin < loaded_end_;
    if (executor != nullptr && end < total) {
        loaded_end_ = RunEnd(selected, end);
        auto next = MissingChunks(selected, end, loaded_end_);
        if (!next.empty()) {
            background_ = folly::via(
                executor, [op_ctx = op_ctx_, next = std::move(next)]() {
                    Load(op_ctx, next);
                });
        }
    }
    if (!loaded) {
        Load(op_ctx_, MissingChunks(selected, begin, end));
    }
    return end;
}

void
ChunkReadAhead::Wait() {
    if (background_.has_value()) {
        auto background = std::move(*background_);
        background_.reset();
        std::move(background).get();
    }
}

int64_t
ChunkReadAhead::RunEnd(const TargetBitmapView& selected, int64_t begin) const {
    const auto total = static_cast<int64_t>(selected.size());
    if (columns_.empty()) {
        return total;
    }
    auto end = begin;
    for (int64_t rows = 0; rows < run_rows_;) {
        const auto row = NextSelectedRow(selected, end);
        if (row == total) {
            return total;
        }
        const auto [start, count] =
            columns_.front()->GetChunkRowRange(op_ctx_, row);
        end = std::min(start + count, total);
        rows += count;
    }
    return end;
}

ChunkReadAhead::ChunkLoads
ChunkReadAhead::MissingChunks(const TargetBitmapView& selected,
                              int64_t begin,
                              int64_t end) const {
    ChunkLoads loads;
    for (const auto* column : columns_) {
        const auto* chunks = dynamic_cast<const ChunkStorage*>(column);
        if (chunks == nullptr) {
            continue;
        }
        std::vector<int64_t> chunk_ids;
        std::vector<int64_t> probes;
        for (auto row = NextSelectedRow(selected, begin); row < end;) {
            const auto [start, count] = column->GetChunkRowRange(op_ctx_, row);
            chunk_ids.push_back(
                static_cast<int64_t>(chunks->GetChunkIDByOffset(row).first));
            const auto chunk_end = std::min(start + count, end);
            while (row < chunk_end) {
                probes.push_back(row);
                row = NextSelectedRow(selected, row + kLoadedProbeRows);
            }
            row = NextSelectedRow(selected, chunk_end);
        }
        if (!column->CellsLoaded(probes.data(),
                                 static_cast<int64_t>(probes.size()))) {
            loads.emplace_back(chunks, std::move(chunk_ids));
        }
    }
    return loads;
}

void
ChunkReadAhead::Load(OpContext* op_ctx, const ChunkLoads& loads) {
    if (loads.empty()) {
        return;
    }
    milvus::monitor::QueryStageTimer timer(
        milvus::monitor::QueryStage::FieldPrefetchLoad);
    for (const auto& [column, chunk_ids] : loads) {
        column->PrefetchChunks(op_ctx, chunk_ids);
    }
}

}  // namespace milvus::exec
