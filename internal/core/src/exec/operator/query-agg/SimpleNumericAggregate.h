// Copyright (C) 2019-2020 Zilliz. All rights reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance
// with the License. You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied. See the License for the specific language governing permissions and limitations under the License
#pragma once

#include <utility>

#include "Aggregate.h"
namespace milvus {
namespace exec {
template <typename TInput, typename TAccumulator, typename TResult>
class SimpleNumericAggregate : public exec::Aggregate {
 protected:
    explicit SimpleNumericAggregate(DataType resultType)
        : Aggregate(resultType) {
    }

    // TData is either TAccumulator or TResult, which in most cases are the same,
    // but for sum(real) can differ.
    template <typename TData = TResult, typename ExtractOneValue>
    void
    doExtractValues(char** groups,
                    int32_t numGroups,
                    VectorPtr* result,
                    ExtractOneValue extractOneValue) {
        AssertInfo((*result)->elementSize() == sizeof(TData),
                   "Incorrect type size of input result vector");
        ColumnVectorPtr result_column =
            std::dynamic_pointer_cast<ColumnVector>(*result);
        AssertInfo(result_column != nullptr,
                   "input vector for extracting aggregation must be of Type "
                   "ColumnVector");
        result_column->resize(numGroups);
        TData* rawValues = static_cast<TData*>(result_column->GetRawData());
        for (auto i = 0; i < numGroups; i++) {
            char* group = groups[i];
            if (isNull(group)) {
                result_column->nullAt(i);
            } else {
                result_column->clearNullAt(i);
                rawValues[i] = extractOneValue(group);
            }
        }
    }

    // Calls visit(row, value) for every row that is not NULL. The type and the
    // presence of NULLs are resolved once, so that the loop over a column
    // without NULLs only reads values.
    template <typename TValue = TInput, typename Visit>
    static void
    forEachValue(const VectorPtr& vector, Visit visit) {
        auto column = std::dynamic_pointer_cast<ColumnVector>(vector);
        AssertInfo(
            column != nullptr,
            "input column data for upgrading groups should not be nullptr");
        const auto rows = column->size();
        const auto* values =
            std::as_const(*column).template RawAsValues<TValue>();
        if (column->nullCount() == 0) {
            for (int64_t i = 0; i < rows; i++) {
                visit(i, values[i]);
            }
            return;
        }
        for (int64_t i = 0; i < rows; i++) {
            if (column->ValidAt(i)) {
                visit(i, values[i]);
            }
        }
    }

    template <typename TData = TResult,
              typename TValue = TInput,
              typename UpdateSingle>
    void
    updateOneGroup(char* group,
                   const VectorPtr& vector,
                   UpdateSingle updateSingleValue) {
        auto* accumulator = Aggregate::value<TData>(group);
        TData state = *accumulator;
        forEachValue<TValue>(vector, [&](int64_t, TValue value) {
            updateSingleValue(state, TData(value));
        });
        *accumulator = state;
        if (vector->size() > static_cast<int64_t>(vector->nullCount())) {
            Aggregate::clearNull(group);
        }
    }

    template <bool tableHasNulls,
              typename TData = TResult,
              typename TValue = TInput,
              typename UpdateSingleValue>
    void
    updateGroups(char** groups,
                 const VectorPtr& vector,
                 UpdateSingleValue updateSingleValue) {
        forEachValue<TValue>(vector, [&](int64_t i, TValue value) {
            updateNonNullValue<tableHasNulls, TData>(
                groups[i], TData(value), updateSingleValue);
        });
    }

    template <bool tableHasNulls,
              typename TDataType = TAccumulator,
              typename Update>
    inline void
    updateNonNullValue(char* group, TDataType value, Update updateValue) {
        if constexpr (tableHasNulls) {
            Aggregate::clearNull(group);
        }
        updateValue(*Aggregate::value<TDataType>(group), value);
    }
};

}  // namespace exec
}  // namespace milvus