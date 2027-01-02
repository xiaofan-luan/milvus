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

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "common/Types.h"
#include "common/Vector.h"
#include "exec/operator/query-agg/Aggregate.h"
#include "exec/operator/query-agg/RowContainer.h"

namespace milvus::exec {
namespace {

constexpr int kGroups = 3;

template <typename T>
using Batch = std::vector<std::optional<T>>;

// Runs one aggregate over `groups` rows laid out as the operators do.
class AggregateRunner {
 public:
    AggregateRunner(const std::string& name, DataType type, int groups)
        : type_(type),
          aggregate_(Aggregate::create(name, {type}, {})),
          rows_(groups) {
        aggregate_->setOffsets(kStateOffset,
                               RowContainer::nullByte(0),
                               RowContainer::nullMask(0),
                               0);
        std::vector<vector_size_t> indices(groups);
        std::iota(indices.begin(), indices.end(), 0);
        for (auto& row : rows_) {
            pointers_.push_back(row.bytes);
        }
        aggregate_->initializeNewGroups(pointers_.data(), indices);
    }

    // Row i belongs to group i % groups.
    template <typename T>
    void
    Add(const Batch<T>& batch, bool single_group_call) {
        ColumnVectorPtr column =
            std::make_shared<ColumnVector>(type_, batch.size());
        for (size_t i = 0; i < batch.size(); ++i) {
            if (batch[i].has_value()) {
                column->SetValueAt<T>(i, *batch[i]);
            } else {
                column->nullAt(i);
            }
        }
        if (single_group_call) {
            aggregate_->addSingleGroupRawInput(
                pointers_[0], batch.size(), {column});
            return;
        }
        std::vector<char*> groups(batch.size());
        for (size_t i = 0; i < batch.size(); ++i) {
            groups[i] = pointers_[i % pointers_.size()];
        }
        aggregate_->addRawInput(groups.data(), groups.size(), {column});
    }

    template <typename R>
    std::vector<std::optional<R>>
    Results(DataType type) {
        VectorPtr result =
            std::make_shared<ColumnVector>(type, pointers_.size());
        aggregate_->extractValues(pointers_.data(), pointers_.size(), &result);
        auto column = std::static_pointer_cast<ColumnVector>(result);
        std::vector<std::optional<R>> out;
        for (size_t i = 0; i < pointers_.size(); ++i) {
            out.push_back(column->ValidAt(i)
                              ? std::optional<R>(column->ValueAt<R>(i))
                              : std::nullopt);
        }
        return out;
    }

 private:
    static constexpr int32_t kStateOffset = 8;
    struct alignas(8) Row {
        char bytes[64] = {};
    };

    DataType type_;
    std::unique_ptr<Aggregate> aggregate_;
    std::vector<Row> rows_;
    std::vector<char*> pointers_;
};

template <typename T>
constexpr DataType
TypeOf() {
    if constexpr (std::is_same_v<T, int8_t>) {
        return DataType::INT8;
    } else if constexpr (std::is_same_v<T, int16_t>) {
        return DataType::INT16;
    } else if constexpr (std::is_same_v<T, int32_t>) {
        return DataType::INT32;
    } else if constexpr (std::is_same_v<T, int64_t>) {
        return DataType::INT64;
    } else if constexpr (std::is_same_v<T, float>) {
        return DataType::FLOAT;
    } else {
        return DataType::DOUBLE;
    }
}

template <typename T>
class SimpleNumericAggregateTest : public testing::Test {
 protected:
    using Sum =
        std::conditional_t<std::is_floating_point_v<T>, double, int64_t>;

    // NULLs in no row, some rows, or all rows. A group may see its first value
    // only after a batch of NULLs.
    static std::vector<std::vector<Batch<T>>>
    Inputs() {
        const auto make = [](int rows, auto is_null) {
            Batch<T> batch;
            for (int i = 0; i < rows; ++i) {
                batch.push_back(is_null(i)
                                    ? std::nullopt
                                    : std::optional<T>((i * 37) % 251 - 125));
            }
            return batch;
        };
        const auto none = make(200, [](int) { return false; });
        const auto some = make(131, [](int i) { return i % 5 < 2; });
        const auto all = make(70, [](int) { return true; });
        const auto one_group = make(90, [](int i) { return i % 3 == 1; });
        return {{none},
                {some},
                {all},
                {one_group},
                {none, some},
                {all, none},
                {all, some, all},
                {one_group, none}};
    }

    template <typename R, typename Update>
    static void
    Check(const std::string& name, DataType result_type, Update update) {
        for (const int groups : {1, kGroups}) {
            size_t index = 0;
            for (const auto& batches : Inputs()) {
                SCOPED_TRACE(name + " groups " + std::to_string(groups) +
                             " input " + std::to_string(index++));
                AggregateRunner runner(name, TypeOf<T>(), groups);
                std::vector<std::optional<R>> expected(groups);
                for (const auto& batch : batches) {
                    runner.Add<T>(batch, groups == 1);
                    for (size_t i = 0; i < batch.size(); ++i) {
                        if (batch[i].has_value()) {
                            auto& state = expected[i % groups];
                            const auto value = static_cast<R>(*batch[i]);
                            state = state ? update(*state, value) : value;
                        }
                    }
                }
                EXPECT_EQ(runner.Results<R>(result_type), expected);
            }
        }
    }
};

using NumericTypes =
    testing::Types<int8_t, int16_t, int32_t, int64_t, float, double>;
TYPED_TEST_SUITE(SimpleNumericAggregateTest, NumericTypes);

TYPED_TEST(SimpleNumericAggregateTest, MatchesARowByRowFold) {
    using Sum = typename TestFixture::Sum;
    this->template Check<Sum>(
        "sum", TypeOf<Sum>(), [](Sum a, Sum b) { return a + b; });
    this->template Check<TypeParam>(
        "min", TypeOf<TypeParam>(), [](TypeParam a, TypeParam b) {
            return std::min(a, b);
        });
    this->template Check<TypeParam>(
        "max", TypeOf<TypeParam>(), [](TypeParam a, TypeParam b) {
            return std::max(a, b);
        });
}

TEST(SimpleNumericAggregateOverflowTest, SumOfInt64ReportsOverflow) {
    for (const int groups : {1, kGroups}) {
        AggregateRunner runner("sum", DataType::INT64, groups);
        const Batch<int64_t> batch(2 * kGroups,
                                   std::numeric_limits<int64_t>::max());
        EXPECT_ANY_THROW(runner.Add<int64_t>(batch, groups == 1));
    }
}

}  // namespace
}  // namespace milvus::exec
