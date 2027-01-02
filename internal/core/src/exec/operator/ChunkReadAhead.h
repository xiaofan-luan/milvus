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

#pragma once

#include <folly/Executor.h>
#include <folly/Unit.h>
#include <folly/futures/Future.h>

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "common/OpContext.h"
#include "common/Types.h"

namespace milvus {
class ChunkStorage;
class ColumnInterface;
}  // namespace milvus

namespace milvus::exec {

// The first set bit at or after `begin`, or the size when there is none.
int64_t
NextSelectedRow(const TargetBitmapView& selected, int64_t begin);

// Splits a scan over the selected rows into runs that follow storage chunks.
// While a run is consumed, the chunks of the next one load in the background,
// so a scan keeps at most two runs in flight whatever the segment size.
// Chunks without a selected row are not loaded.
class ChunkReadAhead {
 public:
    // Chunks can be small. A run holds enough of them that remote storage is
    // read in parallel rather than one round trip per chunk.
    static constexpr int64_t kRunBytes = 64 << 20;

    // Rows whose values take about `bytes`, going by the average row. A column
    // that cannot tell its size before loading does not count.
    static int64_t
    RowsForBytes(const std::vector<const ColumnInterface*>& columns,
                 int64_t bytes = kRunBytes);

    // The chunks of a run hold at least `run_rows` rows. `columns` and `op_ctx`
    // are borrowed. They must outlive this object, whose destructor waits for
    // the background load.
    ChunkReadAhead(std::vector<const ColumnInterface*> columns,
                   OpContext* op_ctx,
                   int64_t run_rows);

    ~ChunkReadAhead();

    ChunkReadAhead(const ChunkReadAhead&) = delete;
    ChunkReadAhead&
    operator=(const ChunkReadAhead&) = delete;

    // Starts the run at row `begin` and returns the row it ends before. The
    // chunks of the run are loaded on return. A null `executor` disables the
    // background load.
    int64_t
    StartRun(const TargetBitmapView& selected,
             int64_t begin,
             folly::Executor* executor);

    // Waits for the background load and rethrows its error.
    void
    Wait();

 private:
    using ChunkLoads =
        std::vector<std::pair<const ChunkStorage*, std::vector<int64_t>>>;

    // Ends on a chunk boundary of the first column.
    int64_t
    RunEnd(const TargetBitmapView& selected, int64_t begin) const;

    // Chunks that the selected rows in [begin, end) need and that are not in
    // memory.
    ChunkLoads
    MissingChunks(const TargetBitmapView& selected,
                  int64_t begin,
                  int64_t end) const;

    static void
    Load(OpContext* op_ctx, const ChunkLoads& loads);

    const std::vector<const ColumnInterface*> columns_;
    OpContext* const op_ctx_;
    const int64_t run_rows_;
    // The last background load covers the rows before this one.
    int64_t loaded_end_{0};
    std::optional<folly::Future<folly::Unit>> background_;
};

}  // namespace milvus::exec
