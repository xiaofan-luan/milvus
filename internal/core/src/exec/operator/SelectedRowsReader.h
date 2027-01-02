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

#include <cstdint>
#include <memory>

#include "common/OpContext.h"
#include "common/Types.h"
#include "common/Vector.h"
#include "mmap/ColumnInterface.h"

namespace milvus::exec {

// Reads the selected rows of one column into dense vectors, block by block.
// Whole blocks are copied or skipped when all or none of their rows are
// selected, so nothing is looked up per row.
class SelectedRowsReader {
 public:
    // Whether the values of `type` can be read from `column`.
    static bool
    Supports(DataType type);

    // `column` and `op_ctx` are borrowed and must outlive the reader.
    SelectedRowsReader(const ColumnInterface* column,
                       DataType type,
                       OpContext* op_ctx)
        : column_(column), type_(type), op_ctx_(op_ctx) {
    }

    // Returns the `count` rows that `selected` has in [begin, end). Ranges must
    // be read in ascending order.
    ColumnVectorPtr
    Read(const TargetBitmapView& selected,
         int64_t begin,
         int64_t end,
         int64_t count);

 private:
    template <typename T>
    ColumnVectorPtr
    ReadAs(const TargetBitmapView& selected,
           int64_t begin,
           int64_t end,
           int64_t count);

    const ColumnInterface* const column_;
    const DataType type_;
    OpContext* const op_ctx_;
    std::unique_ptr<ScanCursor> cursor_;
};

}  // namespace milvus::exec
