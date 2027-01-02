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

#include "exec/operator/SelectedRowsReader.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "common/EasyAssert.h"
#include "common/FieldData.h"
#include "exec/operator/ChunkReadAhead.h"

namespace milvus::exec {
namespace {

constexpr int64_t kBlockRows = 64;

// Appends the selected rows of one scanned batch.
template <typename T, typename Stored>
class BatchCompactor {
 public:
    BatchCompactor(FixedVector<T>& values, TargetBitmap& valid)
        : values_(values), valid_(valid) {
    }

    void
    Append(const ScanBatch& batch, const TargetBitmapView& selected) {
        // The values of a nullable column may follow an unaligned validity
        // bitmap, so they are never read through a typed pointer.
        const auto* stored = reinterpret_cast<const char*>(
            batch.values.template data_as<Stored>());
        for (int64_t begin = 0; begin < batch.size; begin += kBlockRows) {
            const auto rows = std::min(kBlockRows, batch.size - begin);
            uint64_t block = selected.read(batch.row_id_start + begin, rows);
            AssertInfo(size_ + std::popcount(block) <=
                           static_cast<int64_t>(values_.size()),
                       "more rows are selected than expected: {}",
                       values_.size());
            if (!batch.validity && std::popcount(block) == kBlockRows) {
                Copy(stored + begin * sizeof(Stored), kBlockRows);
                continue;
            }
            for (; block != 0; block &= block - 1) {
                const auto row = begin + std::countr_zero(block);
                if (batch.validity && !batch.validity[row]) {
                    valid_.reset(size_++);
                    ++null_count_;
                    continue;
                }
                Copy(stored + row * sizeof(Stored), 1);
            }
        }
    }

    int64_t
    Size() const {
        return size_;
    }

    int64_t
    NullCount() const {
        return null_count_;
    }

 private:
    void
    Copy(const char* stored, int64_t count) {
        if constexpr (std::is_same_v<T, Stored>) {
            std::memcpy(values_.data() + size_, stored, count * sizeof(T));
        } else {
            const auto* views = reinterpret_cast<const Stored*>(stored);
            for (int64_t i = 0; i < count; ++i) {
                values_[size_ + i].assign(views[i]);
            }
        }
        size_ += count;
    }

    FixedVector<T>& values_;
    TargetBitmap& valid_;
    int64_t size_{0};
    int64_t null_count_{0};
};

}  // namespace

bool
SelectedRowsReader::Supports(DataType type) {
    switch (type) {
        case DataType::BOOL:
        case DataType::INT8:
        case DataType::INT16:
        case DataType::INT32:
        case DataType::INT64:
        case DataType::TIMESTAMPTZ:
        case DataType::FLOAT:
        case DataType::DOUBLE:
        case DataType::STRING:
        case DataType::VARCHAR:
            return true;
        default:
            // TEXT columns can store references to values kept elsewhere.
            return false;
    }
}

ColumnVectorPtr
SelectedRowsReader::Read(const TargetBitmapView& selected,
                         int64_t begin,
                         int64_t end,
                         int64_t count) {
    switch (type_) {
        case DataType::BOOL:
            return ReadAs<bool>(selected, begin, end, count);
        case DataType::INT8:
            return ReadAs<int8_t>(selected, begin, end, count);
        case DataType::INT16:
            return ReadAs<int16_t>(selected, begin, end, count);
        case DataType::INT32:
            return ReadAs<int32_t>(selected, begin, end, count);
        case DataType::INT64:
        case DataType::TIMESTAMPTZ:
            return ReadAs<int64_t>(selected, begin, end, count);
        case DataType::FLOAT:
            return ReadAs<float>(selected, begin, end, count);
        case DataType::DOUBLE:
            return ReadAs<double>(selected, begin, end, count);
        case DataType::STRING:
        case DataType::VARCHAR:
            return ReadAs<std::string>(selected, begin, end, count);
        default:
            ThrowInfo(UnexpectedError,
                      "selected rows of type {} cannot be read in blocks",
                      type_);
    }
}

template <typename T>
ColumnVectorPtr
SelectedRowsReader::ReadAs(const TargetBitmapView& selected,
                           int64_t begin,
                           int64_t end,
                           int64_t count) {
    using Stored =
        std::conditional_t<std::is_same_v<T, std::string>, std::string_view, T>;
    if (cursor_ == nullptr) {
        cursor_ = column_->Scan(
            op_ctx_,
            ScanOptions::ForData(
                begin, TargetTypeOf<Stored>(), ScanPinPolicy::CursorOwned));
    }
    FixedVector<T> values(count);
    TargetBitmap valid(count, true);
    BatchCompactor<T, Stored> output(values, valid);
    ScanBatch batch;
    for (auto row = NextSelectedRow(selected, begin); row < end;
         row = NextSelectedRow(selected, row + batch.size)) {
        // Chunks without a selected row are passed over, not loaded.
        cursor_->Seek(row);
        const bool read =
            cursor_->Next(end - row, ScanReadMode::DataAndValidity, &batch);
        AssertInfo(read && batch.size > 0 && batch.row_id_start == row,
                   "column scan returned no rows at {}",
                   row);
        output.Append(batch, selected);
    }
    AssertInfo(output.Size() == count,
               "column scan returned {} rows, expected {}",
               output.Size(),
               count);
    FieldDataPtr field_data = std::make_shared<FieldDataImpl<T, true>>(
        1, type_, false, std::move(values));
    return std::make_shared<ColumnVector>(
        std::move(field_data), std::move(valid), output.NullCount());
}

}  // namespace milvus::exec
