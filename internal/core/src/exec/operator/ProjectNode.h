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
#include <memory>
#include <vector>

#include "Operator.h"
#include "exec/operator/ChunkReadAhead.h"
#include "exec/operator/SelectedRowsReader.h"
#include "plan/PlanNode.h"

namespace milvus {
namespace exec {
class QueryContext;

class PhyProjectNode : public Operator {
 public:
    PhyProjectNode(int32_t operator_id,
                   DriverContext* ctx,
                   const std::shared_ptr<const plan::ProjectNode>& projectNode);

    bool
    IsFilter() const override {
        return false;
    }

    bool
    NeedInput() const override {
        return !is_finished_ && input_ == nullptr && !HasPendingRows();
    }

    void
    AddInput(RowVectorPtr& input) override;

    RowVectorPtr
    GetOutput() override;

    // Finished once the rows selected by the single input bitmap have all been
    // emitted, or when the upstream operator had no bitmap to offer (e.g. an
    // empty segment).
    bool
    IsFinished() override {
        return is_finished_ ||
               (no_more_input_ && input_ == nullptr && !HasPendingRows());
    }

    void
    PrefetchAsync(const std::shared_ptr<folly::CPUThreadPoolExecutor>
                      prefetch_pool) override {
        // The rows are known only after filtering. Loading starts with them.
        prefetch_pool_ = prefetch_pool;
    }

    void
    WaitPrefetch() override {
        if (read_ahead_ != nullptr) {
            read_ahead_->Wait();
        }
    }

    void
    Close() override {
        Operator::Close();
        read_ahead_.reset();
        readers_.clear();
        selected_ = {};
        elements_ = {};
    }

    BlockingReason
    IsBlocked(ContinueFuture* /* unused */) override {
        return BlockingReason::kNotBlocked;
    }

    std::string
    ToString() const override {
        return "Project Operator";
    }

 private:
    // Rows of an element-level bitmap, one per selected element. They are in
    // primary key order.
    struct SelectedElements {
        std::vector<int64_t> row_offsets;
        std::vector<int32_t> element_indices;
    };

    bool
    HasPendingRows() const {
        return next_row_ < static_cast<int64_t>(selected_.size()) ||
               next_element_ <
                   static_cast<int64_t>(elements_.row_offsets.size());
    }

    void
    SelectRows(const TargetBitmapView& filtered);

    void
    SelectElements(const TargetBitmapView& filtered);

    void
    OpenColumns();

    RowVectorPtr
    NextRows();

    RowVectorPtr
    NextElements();

    // Reads `count` rows given by their offsets.
    VectorPtr
    ReadField(size_t index, const int64_t* row_offsets, int64_t count) const;

    const segcore::SegmentInternalInterface* segment_;
    const std::vector<FieldId> fields_to_project_;
    const bool keep_duplicate_keys_;
    bool is_finished_{false};
    // The rows to emit. For an element-level bitmap, the rows that `elements_`
    // refers to.
    TargetBitmap selected_;
    SelectedElements elements_;
    // The first row, or element, that has not been emitted.
    int64_t next_row_{0};
    int64_t next_element_{0};
    // The chunks of the rows before this one are already loaded.
    int64_t run_end_{0};
    int64_t batch_rows_{0};
    std::unique_ptr<ChunkReadAhead> read_ahead_;
    // Parallel to fields_to_project_. Null for a field whose values do not come
    // from a column, such as an index or the growing segment's buffers.
    std::vector<std::unique_ptr<SelectedRowsReader>> readers_;
    std::shared_ptr<folly::CPUThreadPoolExecutor> prefetch_pool_;
    QueryContext* query_context_;
    OpContext* op_context_;
};
}  // namespace exec
}  // namespace milvus
