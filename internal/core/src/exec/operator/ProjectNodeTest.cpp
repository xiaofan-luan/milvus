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

#include <folly/CancellationToken.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/Consts.h"
#include "common/Schema.h"
#include "common/Types.h"
#include "common/Vector.h"
#include "exec/QueryContext.h"
#include "exec/Task.h"
#include "expr/ITypeExpr.h"
#include "plan/PlanNode.h"
#include "plan/PlanNodeIdGenerator.h"
#include "segcore/SegmentGrowingImpl.h"
#include "segcore/SegmentSealed.h"
#include "test_utils/DataGen.h"
#include "test_utils/storage_test_utils.h"

namespace milvus::exec {
namespace {

using segcore::GeneratedData;
using OptionalInt64 = std::optional<int64_t>;

using DuplicateKeys = plan::ProjectNode::DuplicateKeys;

constexpr int64_t kBatch = 64;

std::shared_ptr<Task>
MakeTask(const segcore::SegmentInternalInterface& segment,
         const plan::PlanNodePtr& node,
         int64_t batch_size,
         OpContext* op_context) {
    auto context = std::make_shared<QueryContext>(
        "project-test",
        &segment,
        segment.get_active_count(MAX_TIMESTAMP),
        MAX_TIMESTAMP,
        0,
        0,
        query::PlanOptions{},
        std::make_shared<QueryConfig>(
            std::unordered_map<std::string, std::string>{
                {QueryConfig::kExprEvalBatchSize,
                 std::to_string(batch_size)}}));
    context->set_op_context(op_context);
    context->set_read_snapshot(segment.CaptureReadSnapshot());
    return Task::Create("project-test", plan::PlanFragment(node), 0, context);
}

std::vector<RowVectorPtr>
RunPlan(const segcore::SegmentInternalInterface& segment,
        const plan::PlanNodePtr& node,
        int64_t batch_size) {
    OpContext op_context;
    auto task = MakeTask(segment, node, batch_size, &op_context);
    std::vector<RowVectorPtr> batches;
    while (auto batch = task->Next()) {
        batches.push_back(std::move(batch));
    }
    return batches;
}

// Rows of one int64 "pk" and one nullable int64 "val" column.
struct Rows {
    std::vector<int64_t> pks;
    std::vector<OptionalInt64> values;
};

class ProjectNodeTest : public testing::Test {
 protected:
    void
    SetUp() override {
        schema_ = std::make_shared<Schema>();
        pk_ = schema_->AddDebugField("pk", DataType::INT64);
        value_ = schema_->AddDebugField("val", DataType::INT64, true);
        schema_->set_primary_field_id(pk_);
    }

    GeneratedData
    Generate(const Rows& rows, uint64_t ts_offset = 0) const {
        auto data = segcore::DataGen(
            schema_, static_cast<int64_t>(rows.pks.size()), 42, ts_offset);
        for (auto& field : *data.raw_->mutable_fields_data()) {
            auto* scalars = field.mutable_scalars();
            auto* out = scalars->mutable_long_data()->mutable_data();
            out->Clear();
            if (field.field_id() == pk_.get()) {
                out->Add(rows.pks.begin(), rows.pks.end());
                continue;
            }
            auto* valid = scalars->mutable_valid_data();
            valid->Clear();
            for (const auto& value : rows.values) {
                out->Add(value.value_or(0));
                valid->Add(value.has_value());
            }
        }
        return data;
    }

    // Projects the given fields and returns the batches exactly as the
    // downstream operator receives them.
    std::vector<RowVectorPtr>
    Project(const segcore::SegmentInternalInterface& segment,
            std::vector<FieldId> fields,
            int64_t batch_size = kBatch,
            DuplicateKeys duplicate_keys = DuplicateKeys::KeepLatest) const {
        std::vector<std::string> names;
        for (size_t i = 0; i < fields.size(); ++i) {
            names.push_back("f" + std::to_string(i));
        }
        std::vector<DataType> types(fields.size(), DataType::INT64);
        return RunPlan(segment,
                       std::make_shared<plan::ProjectNode>(
                           plan::GetNextPlanNodeId(),
                           std::move(fields),
                           std::move(names),
                           std::move(types),
                           std::vector<plan::PlanNodePtr>{Mvcc()},
                           duplicate_keys),
                       batch_size);
    }

    // SELECT val, count(*), sum(pk) GROUP BY val
    std::map<OptionalInt64, std::pair<int64_t, int64_t>>
    GroupByValue(const segcore::SegmentInternalInterface& segment,
                 int64_t batch_size) const {
        auto project = std::make_shared<plan::ProjectNode>(
            plan::GetNextPlanNodeId(),
            std::vector<FieldId>{value_, pk_},
            std::vector<std::string>{"val", "pk"},
            std::vector<DataType>{DataType::INT64, DataType::INT64},
            std::vector<plan::PlanNodePtr>{Mvcc()},
            DuplicateKeys::KeepAll);
        auto pk_expr = std::make_shared<const expr::FieldAccessTypeExpr>(
            DataType::INT64, "pk", pk_);
        std::vector<plan::AggregationNode::Aggregate> aggregates{
            {std::make_shared<const expr::CallExpr>(
                "count", std::vector<expr::TypedExprPtr>{}, nullptr)},
            {std::make_shared<const expr::CallExpr>(
                "sum", std::vector<expr::TypedExprPtr>{pk_expr}, nullptr)}};
        aggregates[0].resultType_ = DataType::INT64;
        aggregates[1].rawInputTypes_ = {DataType::INT64};
        aggregates[1].resultType_ = DataType::INT64;
        auto aggregation = std::make_shared<plan::AggregationNode>(
            plan::GetNextPlanNodeId(),
            std::vector<expr::FieldAccessTypeExprPtr>{
                std::make_shared<const expr::FieldAccessTypeExpr>(
                    DataType::INT64, "val", value_)},
            std::vector<std::string>{"count", "sum"},
            std::move(aggregates),
            std::vector<plan::PlanNodePtr>{project});

        std::map<OptionalInt64, std::pair<int64_t, int64_t>> groups;
        for (const auto& batch : RunPlan(segment, aggregation, batch_size)) {
            for (int64_t i = 0; i < batch->size(); ++i) {
                const bool inserted =
                    groups
                        .emplace(At(batch, 0, i),
                                 std::pair{At(batch, 1, i).value(),
                                           At(batch, 2, i).value()})
                        .second;
                EXPECT_TRUE(inserted) << "duplicate group";
            }
        }
        return groups;
    }

    std::unique_ptr<segcore::SegmentGrowing>
    Grow(const Rows& rows) const {
        const auto count = static_cast<int64_t>(rows.pks.size());
        auto data = Generate(rows);
        auto segment = segcore::CreateGrowingSegment(schema_, empty_index_meta);
        segment->PreInsert(count);
        segment->Insert(0,
                        count,
                        data.row_ids_.data(),
                        data.timestamps_.data(),
                        std::make_shared<InsertRecordProto>(*data.raw_));
        return segment;
    }

    static plan::PlanNodePtr
    Mvcc() {
        return std::make_shared<plan::MvccNode>(
            plan::GetNextPlanNodeId(), std::vector<plan::PlanNodePtr>{});
    }

    static OptionalInt64
    At(const RowVectorPtr& batch, int column, int64_t row) {
        auto values =
            std::static_pointer_cast<ColumnVector>(batch->child(column));
        return values->ValidAt(row)
                   ? OptionalInt64(values->ValueAt<int64_t>(row))
                   : std::nullopt;
    }

    static std::vector<OptionalInt64>
    Flatten(const std::vector<RowVectorPtr>& batches, int column) {
        std::vector<OptionalInt64> out;
        for (const auto& batch : batches) {
            for (int64_t i = 0; i < batch->size(); ++i) {
                out.push_back(At(batch, column, i));
            }
        }
        return out;
    }

    static void
    ExpectBounded(const std::vector<RowVectorPtr>& batches,
                  int64_t batch_size = kBatch) {
        for (const auto& batch : batches) {
            EXPECT_GT(batch->size(), 0);
            EXPECT_LE(batch->size(), batch_size);
        }
    }

    std::shared_ptr<Schema> schema_;
    FieldId pk_{0};
    FieldId value_{0};
};

// `groups` values cycle through the rows and every seventh row is NULL.
Rows
MakeRows(int64_t first_pk, int64_t count, int64_t groups) {
    Rows rows;
    for (int64_t i = 0; i < count; ++i) {
        rows.pks.push_back(first_pk + i);
        rows.values.push_back(i % 7 == 6 ? OptionalInt64{}
                                         : OptionalInt64{i % groups});
    }
    return rows;
}

TEST_F(ProjectNodeTest, SplitsAMultiChunkSegmentIntoBoundedBatches) {
    const auto first = MakeRows(0, 150, 10);
    const auto second = MakeRows(150, 131, 10);
    auto segment =
        CreateTwoChunkSealed(schema_, Generate(first), Generate(second, 150));

    const auto batches = Project(*segment, {pk_, value_});

    ExpectBounded(batches);
    std::vector<OptionalInt64> pks(281);
    std::iota(pks.begin(), pks.end(), 0);
    auto values = first.values;
    values.insert(values.end(), second.values.begin(), second.values.end());
    EXPECT_EQ(Flatten(batches, 0), pks);
    EXPECT_EQ(Flatten(batches, 1), values);
}

TEST_F(ProjectNodeTest, ReadsRowsInStorageOrderWhenPrimaryKeysAreNot) {
    Rows rows = MakeRows(0, 200, 10);
    std::reverse(rows.pks.begin(), rows.pks.end());
    auto segment = CreateSealedWithFieldDataLoaded(schema_, Generate(rows));

    const auto batches = Project(*segment, {SegmentOffsetFieldID, value_});

    ExpectBounded(batches);
    std::vector<OptionalInt64> offsets(200);
    std::iota(offsets.begin(), offsets.end(), 0);
    EXPECT_EQ(Flatten(batches, 0), offsets);
    EXPECT_EQ(Flatten(batches, 1), rows.values);
}

TEST_F(ProjectNodeTest, SplitsAGrowingSegmentIntoBoundedBatches) {
    const auto rows = MakeRows(0, 200, 10);
    auto segment = Grow(rows);

    const auto batches = Project(*segment, {value_});

    ExpectBounded(batches);
    EXPECT_EQ(Flatten(batches, 0), rows.values);
}

// Four rows share each primary key, and no delete hides any of them.
TEST_F(ProjectNodeTest, ReadsAllRowsOfAKeyOnlyWhenAskedTo) {
    Rows rows = MakeRows(0, 200, 10);
    for (int64_t i = 0; i < 200; ++i) {
        rows.pks[i] = i / 4;
        rows.values[i] = i;
    }
    std::vector<OptionalInt64> latest;
    for (int64_t i = 3; i < 200; i += 4) {
        latest.emplace_back(i);
    }
    const auto sealed =
        CreateSealedWithFieldDataLoaded(schema_, Generate(rows));
    const auto growing = Grow(rows);

    for (const segcore::SegmentInternalInterface* segment :
         {static_cast<segcore::SegmentInternalInterface*>(sealed.get()),
          static_cast<segcore::SegmentInternalInterface*>(growing.get())}) {
        SCOPED_TRACE(segment == sealed.get() ? "sealed" : "growing");
        EXPECT_EQ(
            Flatten(Project(*segment, {value_}, kBatch, DuplicateKeys::KeepAll),
                    0),
            rows.values);
        int64_t count = 0;
        for (const auto& [value, aggregates] : GroupByValue(*segment, kBatch)) {
            count += aggregates.first;
        }
        EXPECT_EQ(count, 200);
    }
    // A sealed segment without a primary key order does not look for
    // duplicates.
    EXPECT_EQ(Flatten(Project(*growing, {value_}), 0), latest);
}

// The last batches add no group at all, so the output cannot be sized from
// the groups of the last batch.
TEST_F(ProjectNodeTest, GroupsAccumulateAcrossBatches) {
    const auto first = MakeRows(0, 150, 40);
    const auto second = MakeRows(150, 131, 5);
    auto segment =
        CreateTwoChunkSealed(schema_, Generate(first), Generate(second, 150));
    std::map<OptionalInt64, std::pair<int64_t, int64_t>> expected;
    for (const auto* rows : {&first, &second}) {
        for (size_t i = 0; i < rows->pks.size(); ++i) {
            auto& [count, sum] = expected[rows->values[i]];
            ++count;
            sum += rows->pks[i];
        }
    }

    for (const int64_t batch_size : {1, 7, 64, 8192}) {
        SCOPED_TRACE(batch_size);
        EXPECT_EQ(GroupByValue(*segment, batch_size), expected);
    }
}

TEST_F(ProjectNodeTest, StopsBetweenBatchesWhenCancelled) {
    auto segment = CreateSealedWithFieldDataLoaded(
        schema_, Generate(MakeRows(0, 200, 10)));
    folly::CancellationSource source;
    OpContext op_context(source.getToken());
    auto task = MakeTask(*segment,
                         std::make_shared<plan::ProjectNode>(
                             plan::GetNextPlanNodeId(),
                             std::vector<FieldId>{value_},
                             std::vector<std::string>{"val"},
                             std::vector<DataType>{DataType::INT64},
                             std::vector<plan::PlanNodePtr>{Mvcc()}),
                         kBatch,
                         &op_context);

    ASSERT_NE(task->Next(), nullptr);
    source.requestCancellation();

    EXPECT_ANY_THROW(task->Next());
}

// Columns of several types whose values follow from the primary key.
class ProjectColumnsTest : public testing::Test {
 protected:
    using OptionalString = std::optional<std::string>;

    void
    SetUp() override {
        schema_ = std::make_shared<Schema>();
        pk_ = schema_->AddDebugField("pk", DataType::INT64);
        small_ = schema_->AddDebugField("small", DataType::INT8);
        real_ = schema_->AddDebugField("real", DataType::DOUBLE, true);
        name_ = schema_->AddDebugField("name", DataType::VARCHAR);
        note_ = schema_->AddDebugField("note", DataType::VARCHAR, true);
        schema_->set_primary_field_id(pk_);
        // The chunk boundary is not a multiple of any block size.
        segment_ = CreateTwoChunkSealed(
            schema_, Generate(0, kFirstChunk), Generate(kFirstChunk, kRows));
    }

    static std::string
    Name(int64_t pk) {
        return std::string(pk % 40, 'x') + std::to_string(pk);
    }

    static std::optional<double>
    Real(int64_t pk) {
        return pk % 7 == 6 ? std::nullopt : std::optional<double>(pk * 0.5);
    }

    static OptionalString
    Note(int64_t pk) {
        return pk % 5 == 4 ? std::nullopt : OptionalString(Name(pk * 3));
    }

    GeneratedData
    Generate(int64_t begin, int64_t end) const {
        auto data = segcore::DataGen(schema_, end - begin, 42, begin);
        for (auto& field : *data.raw_->mutable_fields_data()) {
            auto* scalars = field.mutable_scalars();
            auto* valid = scalars->mutable_valid_data();
            valid->Clear();
            const FieldId id(field.field_id());
            if (id == pk_) {
                scalars->mutable_long_data()->clear_data();
            } else if (id == small_) {
                scalars->mutable_int_data()->clear_data();
            } else if (id == real_) {
                scalars->mutable_double_data()->clear_data();
            } else {
                scalars->mutable_string_data()->clear_data();
            }
            for (auto pk = begin; pk < end; ++pk) {
                if (id == pk_) {
                    scalars->mutable_long_data()->add_data(pk);
                } else if (id == small_) {
                    scalars->mutable_int_data()->add_data(pk % 100);
                } else if (id == real_) {
                    valid->Add(Real(pk).has_value());
                    scalars->mutable_double_data()->add_data(
                        Real(pk).value_or(-1));
                } else if (id == name_) {
                    scalars->mutable_string_data()->add_data(Name(pk));
                } else {
                    valid->Add(Note(pk).has_value());
                    scalars->mutable_string_data()->add_data(
                        Note(pk).value_or("unused"));
                }
            }
        }
        return data;
    }

    // Projects all columns of the rows where (pk % modulus == 0) is `equal`.
    std::vector<RowVectorPtr>
    Project(int64_t modulus, bool equal, int64_t batch_size) const {
        proto::plan::GenericValue divisor;
        divisor.set_int64_val(modulus);
        proto::plan::GenericValue zero;
        zero.set_int64_val(0);
        auto filter = std::make_shared<expr::BinaryArithOpEvalRangeExpr>(
            expr::ColumnInfo(pk_, DataType::INT64),
            equal ? proto::plan::OpType::Equal : proto::plan::OpType::NotEqual,
            proto::plan::ArithOpType::Mod,
            zero,
            divisor);
        plan::PlanNodePtr node = std::make_shared<plan::FilterBitsNode>(
            plan::GetNextPlanNodeId(), filter);
        node = std::make_shared<plan::MvccNode>(
            plan::GetNextPlanNodeId(), std::vector<plan::PlanNodePtr>{node});
        node = std::make_shared<plan::ProjectNode>(
            plan::GetNextPlanNodeId(),
            std::vector<FieldId>{
                pk_, small_, real_, name_, note_, SegmentOffsetFieldID},
            std::vector<std::string>{
                "pk", "small", "real", "name", "note", "offset"},
            std::vector<DataType>{DataType::INT64,
                                  DataType::INT8,
                                  DataType::DOUBLE,
                                  DataType::VARCHAR,
                                  DataType::VARCHAR,
                                  DataType::INT64},
            std::vector<plan::PlanNodePtr>{node},
            DuplicateKeys::KeepAll);
        return RunPlan(*segment_, node, batch_size);
    }

    template <typename T>
    static std::optional<T>
    At(const RowVectorPtr& batch, int column, int64_t row) {
        auto values =
            std::static_pointer_cast<ColumnVector>(batch->child(column));
        return values->ValidAt(row) ? std::optional<T>(values->ValueAt<T>(row))
                                    : std::nullopt;
    }

    static constexpr int64_t kFirstChunk = 1237;
    static constexpr int64_t kRows = 3001;

    std::shared_ptr<Schema> schema_;
    FieldId pk_{0}, small_{0}, real_{0}, name_{0}, note_{0};
    std::unique_ptr<segcore::SegmentSealed> segment_;
};

TEST_F(ProjectColumnsTest, ReadsExactlyTheSelectedRowsAtAnyDensity) {
    for (const int64_t modulus : {1, 2, 3, 9, 64, 65, 700, 2999}) {
        for (const bool equal : {true, false}) {
            for (const int64_t batch_size : {1, 7, 64, 1000, 8192}) {
                SCOPED_TRACE(testing::Message()
                             << "modulus " << modulus << (equal ? " ==" : " !=")
                             << " batch " << batch_size);
                int64_t pk = 0;
                const auto advance = [&] {
                    while (pk < kRows && (pk % modulus == 0) != equal) {
                        ++pk;
                    }
                };
                advance();
                for (const auto& batch : Project(modulus, equal, batch_size)) {
                    ASSERT_GT(batch->size(), 0);
                    ASSERT_LE(batch->size(), batch_size);
                    for (int64_t i = 0; i < batch->size(); ++i) {
                        ASSERT_EQ(At<int64_t>(batch, 0, i), pk);
                        ASSERT_EQ(At<int8_t>(batch, 1, i), pk % 100);
                        ASSERT_EQ(At<double>(batch, 2, i), Real(pk));
                        ASSERT_EQ(At<std::string>(batch, 3, i), Name(pk));
                        ASSERT_EQ(At<std::string>(batch, 4, i), Note(pk));
                        ASSERT_EQ(At<int64_t>(batch, 5, i), pk);
                        ++pk;
                        advance();
                    }
                }
                ASSERT_EQ(pk, kRows);
            }
        }
    }
}

}  // namespace
}  // namespace milvus::exec
