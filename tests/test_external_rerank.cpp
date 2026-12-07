// Copyright 2024-present the vsag project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <vsag/vsag.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <limits>
#include <string>

TEST_CASE("Native rerank runs before Top K and threshold", "[ft][rerank][pr]") {
    const std::string name = GENERATE("hgraph", "pyramid");
    const auto created = vsag::Factory::CreateIndex(name, R"({
        "dtype":"float32","metric_type":"l2","dim":128,
        "index_param":{"base_quantization_type":"fp32","use_reorder":false}
    })");
    REQUIRE(created.has_value());
    const auto index = created.value();
    constexpr int64_t kRows = 16;
    constexpr int64_t kDim = 128;
    std::array<int64_t, kRows> labels{};
    std::array<float, kRows * kDim> vectors{};
    std::array<std::string, kRows> paths{};
    for (int64_t i = 0; i < kRows; ++i) {
        labels[i] = 100 + i;
        vectors[i * kDim] = static_cast<float>(i);
        paths[i] = "/";
    }
    const auto base = vsag::Dataset::Make();
    base->NumElements(kRows)
        ->Dim(kDim)
        ->Ids(labels.data())
        ->Float32Vectors(vectors.data())
        ->Owner(false);
    if (name == "pyramid") {
        base->Paths(paths.data());
    }
    REQUIRE(index->Build(base).has_value());

    const auto query = vsag::Dataset::Make();
    query->NumElements(1)->Dim(kDim)->Float32Vectors(vectors.data())->Owner(false);
    if (name == "pyramid") {
        query->Paths(paths.data());
    }
    vsag::SearchRequest request;
    request.query_ = query;
    request.topk_ = 1;
    request.threshold_ = 0.25F;
    request.params_str_ = "{\"" + name + "\":{\"ef_search\":32}}";
    const auto cpu = index->SearchWithRequest(request);
    REQUIRE(cpu.has_value());
    REQUIRE(cpu.value()->GetDim() == 1);
    REQUIRE(cpu.value()->GetIds()[0] == labels.front());

    uint64_t calls = 0;
    uint64_t scored = 0;
    request.rerank_.candidate_count = kRows;
    request.rerank_.batch_size = 3;
    request.rerank_.score = [&](const int64_t* ids, uint64_t count, float* distances) {
        REQUIRE(count <= 3);
        ++calls;
        scored += count;
        for (uint64_t i = 0; i < count; ++i) {
            distances[i] = ids[i] == labels.back() ? 0.125F : 1.0F;
        }
    };
    const auto disk = index->SearchWithRequest(request);
    REQUIRE(disk.has_value());
    REQUIRE(disk.value()->GetDim() == 1);
    REQUIRE(disk.value()->GetIds()[0] == labels.back());
    REQUIRE(disk.value()->GetDistances()[0] == 0.125F);
    REQUIRE(scored == kRows);
    REQUIRE(calls == 6);

    request.rerank_.score = [](const int64_t*, uint64_t count, float* out) {
        std::fill_n(out, count, std::numeric_limits<float>::quiet_NaN());
    };
    REQUIRE_FALSE(index->SearchWithRequest(request).has_value());
    request.rerank_.candidate_count = 0;
    REQUIRE_FALSE(index->SearchWithRequest(request).has_value());
}
