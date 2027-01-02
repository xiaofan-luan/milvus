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

#include "ProjectNode.h"

#include <algorithm>
#include <bit>
#include <optional>
#include <utility>

#include "common/Consts.h"
#include "common/EasyAssert.h"
#include "common/FieldData.h"
#include "exec/QueryContext.h"
#include "exec/expression/Utils.h"
#include "exec/operator/Operator.h"
#include "plan/PlanNode.h"
#include "segcore/InsertRecord.h"
#include "segcore/SegmentInterface.h"
#include "segcore/Utils.h"

namespace milvus {
namespace exec {
namespace {

// A range is scanned in blocks unless fewer than one row in this many is
// selected. That is where reading strings one by one starts to cost less.
constexpr int64_t kScanRowsPerSelected = 16;

struct RowBatch {
    int64_t end;
    int64_t count;
};

// The batch that starts at `begin` and holds up to `max_count` selected rows
// from before `limit`.
RowBatch
TakeBatch(const TargetBitmapView& selected,
          int64_t begin,
          int64_t limit,
          int64_t max_count) {
    constexpr int64_t kWordRows = 64;
    int64_t count = 0;
    while (begin < limit && count < max_count) {
        const auto rows = std::min(kWordRows, limit - begin);
        uint64_t word = selected.read(begin, rows);
        const auto room = max_count - count;
        if (std::popcount(word) <= room) {
            count += std::popcount(word);
            begin += rows;
            continue;
        }
        for (int64_t i = 0; i < room; ++i) {
            word &= word - 1;
        }
        return {begin + std::countr_zero(word), max_count};
    }
    return {begin, count};
}

std::vector<int64_t>
SelectedOffsets(const TargetBitmapView& selected, int64_t begin, int64_t end) {
    std::vector<int64_t> rows;
    for (auto row = NextSelectedRow(selected, begin); row < end;
         row = NextSelectedRow(selected, row + 1)) {
        rows.push_back(row);
    }
    return rows;
}

// Widens the values to an INT64 column.
template <typename T>
ColumnVectorPtr
MakeInt64Column(const T* values, int64_t count) {
    FixedVector<int64_t> output(values, values + count);
    auto field_data = std::make_shared<FieldData<int64_t>>(
        DataType::INT64, false, std::move(output));
    auto valid_map = TargetBitmap(count, true);
    return std::make_shared<ColumnVector>(
        std::move(field_data), std::move(valid_map), 0);
}

}  // namespace

PhyProjectNode::PhyProjectNode(
    int32_t operator_id,
    milvus::exec::DriverContext* ctx,
    const std::shared_ptr<const plan::ProjectNode>& projectNode)
    : Operator(ctx,
               projectNode->output_type(),
               operator_id,
               projectNode->id(),
               "Project"),
      fields_to_project_(projectNode->FieldsToProject()),
      keep_duplicate_keys_(projectNode->GetDuplicateKeys() ==
                           plan::ProjectNode::DuplicateKeys::KeepAll),
      query_context_(nullptr),
      op_context_(nullptr) {
    auto exec_context = operator_context_->get_exec_context();
    query_context_ = exec_context->get_query_context();
    segment_ = query_context_->get_segment();
    op_context_ = query_context_->get_op_context();
    batch_rows_ = std::max<int64_t>(
        1, query_context_->query_config()->get_expr_batch_size());
    AssertInfo(op_context_, "op_context_ cannot be nullptr for ProjectNode");
    AssertInfo(segment_, "segment_ cannot be nullptr for ProjectNode");
}

void
PhyProjectNode::AddInput(milvus::RowVectorPtr& input) {
    input_ = std::move(input);
}

void
PhyProjectNode::SelectRows(const TargetBitmapView& filtered) {
    if (keep_duplicate_keys_) {
        selected_ = TargetBitmap(filtered);
        selected_.flip();
    } else {
        selected_ = TargetBitmap(filtered.size(), false);
        for (const auto row :
             segment_->find_first_n(segcore::Unlimited, filtered).first) {
            selected_.set(row);
        }
    }
    next_row_ = NextSelectedRow(selected_.view(), 0);
}

void
PhyProjectNode::SelectElements(const TargetBitmapView& filtered) {
    auto struct_element_offsets = query_context_->get_struct_element_offsets();
    AssertInfo(struct_element_offsets != nullptr,
               "element-level ProjectNode requires struct element offsets");

    auto [doc_offsets, element_indices_by_doc, _] =
        segment_->find_first_n_element(segcore::Unlimited,
                                       filtered,
                                       struct_element_offsets.get(),
                                       std::nullopt);

    size_t selected_count = 0;
    for (const auto& indices : element_indices_by_doc) {
        selected_count += indices.size();
    }
    elements_.row_offsets.reserve(selected_count);
    elements_.element_indices.reserve(selected_count);
    selected_ = TargetBitmap(segment_->get_row_count(), false);
    next_row_ = static_cast<int64_t>(selected_.size());
    for (size_t i = 0; i < doc_offsets.size(); i++) {
        for (auto element_index : element_indices_by_doc[i]) {
            elements_.row_offsets.emplace_back(doc_offsets[i]);
            elements_.element_indices.emplace_back(element_index);
            selected_.set(doc_offsets[i]);
        }
    }
}

void
PhyProjectNode::OpenColumns() {
    readers_.resize(fields_to_project_.size());
    std::vector<const ColumnInterface*> columns;
    const auto& elements = elements_.row_offsets;
    const auto snapshot = query_context_->get_read_snapshot();
    // Element-level rows stay in primary key order, which may revisit chunks.
    if (snapshot != nullptr &&
        std::is_sorted(elements.begin(), elements.end())) {
        for (size_t i = 0; i < fields_to_project_.size(); ++i) {
            const auto field_id = fields_to_project_[i];
            // The values of an indexed field may come from the index. Leave its
            // column to on-demand loading rather than load data nobody reads.
            if (field_id == SegmentOffsetFieldID ||
                field_id == ElementIndexFieldID ||
                !snapshot->HasFieldData(field_id) ||
                snapshot->HasIndex(field_id)) {
                continue;
            }
            const auto* column = snapshot->GetColumn(field_id);
            if (column == nullptr ||
                !column->CoversRowPrefix(op_context_, selected_.size())) {
                continue;
            }
            columns.push_back(column);
            const auto type = OutputType()->column_type(i);
            if (elements.empty() && SelectedRowsReader::Supports(type)) {
                readers_[i] = std::make_unique<SelectedRowsReader>(
                    column, type, op_context_);
            }
        }
    }
    const auto run_rows = ChunkReadAhead::RowsForBytes(columns);
    read_ahead_ = std::make_unique<ChunkReadAhead>(
        std::move(columns), op_context_, run_rows);
}

RowVectorPtr
PhyProjectNode::GetOutput() {
    if (is_finished_) {
        return nullptr;
    }
    checkCancellation(query_context_);
    if (input_ != nullptr) {
        auto col_input = GetColumnVector(input_);
        // raw data view
        TargetBitmapView raw_data_view(col_input->GetRawData(),
                                       col_input->size());

        // When no fields need to be projected (e.g., count(*) only), count
        // valid logical rows directly from the bitmap.  For element-level
        // bitmaps this is the matching element count. find_first deduplicates
        // by PK in growing segments (OffsetOrderedMap), which would undercount
        // rows with duplicate PKs.
        if (fields_to_project_.empty()) {
            auto valid_count =
                static_cast<int64_t>(col_input->size()) - raw_data_view.count();
            is_finished_ = true;
            if (valid_count == 0) {
                return nullptr;
            }
            auto row_vector =
                std::make_shared<RowVector>(std::vector<VectorPtr>{});
            row_vector->resize(valid_count);
            return row_vector;
        }

        if (query_context_->bitset_is_element_level()) {
            SelectElements(raw_data_view);
        } else {
            SelectRows(raw_data_view);
        }
        input_ = nullptr;
        // When all rows are filtered out, return nullptr.
        // Driver requires GetOutput to return nullptr or a non-empty vector.
        if (!HasPendingRows()) {
            is_finished_ = true;
            return nullptr;
        }
        OpenColumns();
    }
    if (!HasPendingRows()) {
        return nullptr;
    }

    auto output = elements_.row_offsets.empty() ? NextRows() : NextElements();
    is_finished_ = !HasPendingRows();
    return output;
}

RowVectorPtr
PhyProjectNode::NextRows() {
    const auto selected = selected_.view();
    if (next_row_ >= run_end_) {
        run_end_ =
            read_ahead_->StartRun(selected, next_row_, prefetch_pool_.get());
    }
    const auto [end, count] =
        TakeBatch(selected, next_row_, run_end_, batch_rows_);
    const bool scan = end - next_row_ <= count * kScanRowsPerSelected;
    std::vector<int64_t> offsets;
    std::vector<VectorPtr> columns;
    columns.reserve(fields_to_project_.size());
    for (size_t i = 0; i < fields_to_project_.size(); i++) {
        if (scan && readers_[i] != nullptr) {
            columns.push_back(
                readers_[i]->Read(selected, next_row_, end, count));
            continue;
        }
        if (offsets.empty()) {
            offsets = SelectedOffsets(selected, next_row_, end);
        }
        columns.push_back(ReadField(i, offsets.data(), count));
    }
    next_row_ = NextSelectedRow(selected, end);
    return std::make_shared<RowVector>(std::move(columns));
}

RowVectorPtr
PhyProjectNode::NextElements() {
    const auto& rows = elements_.row_offsets;
    if (rows[next_element_] >= run_end_) {
        run_end_ = read_ahead_->StartRun(
            selected_.view(), rows[next_element_], prefetch_pool_.get());
    }
    // Without columns to read ahead, the rows may be in any order, and the run
    // ends after all of them.
    const auto limit =
        std::lower_bound(rows.begin() + next_element_, rows.end(), run_end_) -
        rows.begin();
    const auto count = std::min(batch_rows_, limit - next_element_);
    std::vector<VectorPtr> columns;
    columns.reserve(fields_to_project_.size());
    for (size_t i = 0; i < fields_to_project_.size(); i++) {
        if (fields_to_project_[i] == ElementIndexFieldID) {
            columns.push_back(MakeInt64Column(
                elements_.element_indices.data() + next_element_, count));
        } else {
            columns.push_back(ReadField(i, rows.data() + next_element_, count));
        }
    }
    next_element_ += count;
    return std::make_shared<RowVector>(std::move(columns));
}

VectorPtr
PhyProjectNode::ReadField(size_t index,
                          const int64_t* row_offsets,
                          int64_t count) const {
    const auto field_id = fields_to_project_[index];
    if (field_id == SegmentOffsetFieldID) {
        return MakeInt64Column(row_offsets, count);
    }
    AssertInfo(field_id != ElementIndexFieldID,
               "element indices require an element-level bitmap");
    TargetBitmap valid_map(count);
    auto field_data =
        bulk_script_field_data(op_context_,
                               field_id,
                               OutputType()->column_type(index),
                               row_offsets,
                               count,
                               segment_,
                               valid_map,
                               query_context_->get_read_snapshot());
    auto null_count = count - valid_map.count();
    return std::make_shared<ColumnVector>(
        std::move(field_data), std::move(valid_map), null_count);
}

}  // namespace exec
}  // namespace milvus
