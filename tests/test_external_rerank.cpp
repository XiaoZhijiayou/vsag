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
#include <vector>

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

    if (name == "pyramid") {
        request.distance_batch_func_ = [](const int64_t*, uint64_t, float*) {};
        REQUIRE_FALSE(index->SearchWithRequest(request).has_value());
        request.distance_batch_func_ = nullptr;
    }

    request.rerank_.score = [](const int64_t*, uint64_t count, float* out) {
        std::fill_n(out, count, std::numeric_limits<float>::quiet_NaN());
    };
    REQUIRE_FALSE(index->SearchWithRequest(request).has_value());
    request.rerank_.candidate_count = 0;
    REQUIRE_FALSE(index->SearchWithRequest(request).has_value());
}

TEST_CASE("HGraph scores one expansion per batch before external rerank", "[ft][rerank][pr]") {
    const std::string format = GENERATE("fp16", "bf16", "fp8");
    CAPTURE(format);
    const std::string config = R"({
        "dtype":"float32","metric_type":"ip","dim":1024,
        "index_param":{"graph_type":"pipnn","graph_storage_type":"compressed",
        "max_degree":36,"ef_construction":500,"build_thread_count":32,
        "support_duplicate":true,"alpha":1.2,"pipnn_leader_sample_rate":0.005,
        "pipnn_hash_plane_count":12,"pipnn_reservoir_size":64,"pipnn_fanout":[10,2],
        "pipnn_leaf_neighbor_count":5,"pipnn_min_leaf_size":64,"pipnn_max_leaf_size":1024,
        "base_quantization_type":")" +
                               format + R"(","use_reorder":true,
        "precise_quantization_type":"fp32","precise_io_type":"block_memory_io"}
    })";
    const auto created = vsag::Factory::CreateIndex("hgraph", config);
    REQUIRE(created.has_value());
    constexpr int64_t kRows = 256;
    constexpr int64_t kDim = 1024;
    std::vector<float> vectors(kRows * kDim);
    std::vector<int64_t> labels(kRows);
    for (int64_t i = 0; i < kRows; ++i) {
        labels[i] = 500 + 3 * i;
        for (int64_t j = 0; j < kDim; ++j) {
            vectors[i * kDim + j] =
                static_cast<float>(((i + 1) * (j + 7) + i * i) % 257 - 128) / 128.0F;
        }
    }
    const auto base = vsag::Dataset::Make();
    base->NumElements(kRows)
        ->Dim(kDim)
        ->Ids(labels.data())
        ->Float32Vectors(vectors.data())
        ->Owner(false);
    REQUIRE(created.value()->Build(base).has_value());
    const auto snapshot = created.value()->Serialize();
    REQUIRE(snapshot.has_value());
    const auto restored = vsag::Factory::CreateIndex("hgraph", config);
    REQUIRE(restored.has_value());
    const auto index = restored.value();
    REQUIRE(index->Deserialize(snapshot.value()).has_value());

    vsag::SearchRequest request;
    request.query_ = vsag::Dataset::Make();
    request.query_->NumElements(1)->Dim(kDim)->Float32Vectors(vectors.data())->Owner(false);
    request.topk_ = 100;
    request.params_str_ = R"({"hgraph":{"ef_search":200}})";
    const auto baseline = index->SearchWithRequest(request);
    REQUIRE(baseline.has_value());
    REQUIRE(baseline.value()->GetDim() == 100);

    // The traversal score deliberately prefers smaller labels, and the final scorer
    // prefers larger labels. Neither callback is equivalent to the built-in metric.
    uint64_t max_batch = 0;
    uint64_t precise_calls = 0;
    uint64_t precise_count = 0;
    request.distance_batch_size_ = 16000;
    request.distance_batch_func_ = [&](const int64_t* ids, uint64_t count, float* out) {
        max_batch = std::max(max_batch, count);
        for (uint64_t i = 0; i < count; ++i) {
            out[i] = static_cast<float>(ids[i]);
        }
    };
    request.rerank_ = {[&](const int64_t* ids, uint64_t count, float* out) {
                           ++precise_calls;
                           precise_count += count;
                           for (uint64_t i = 0; i < count; ++i) {
                               out[i] = -static_cast<float>(ids[i]);
                           }
                       },
                       200,
                       200};
    const auto result = index->SearchWithRequest(request);
    REQUIRE(result.has_value());
    REQUIRE(max_batch > 1);
    REQUIRE(max_batch <= 36);
    REQUIRE(precise_calls == 1);
    REQUIRE(precise_count == 200);
    REQUIRE(result.value()->GetDim() == 100);
    for (int64_t i = 0; i < 100; ++i) {
        const auto id = result.value()->GetIds()[i];
        REQUIRE(result.value()->GetDistances()[i] == -static_cast<float>(id));
        if (i > 0) {
            REQUIRE(id < result.value()->GetIds()[i - 1]);
        }
    }
    request.distance_batch_func_ = [](const int64_t*, uint64_t count, float* out) {
        std::fill_n(out, count, std::numeric_limits<float>::quiet_NaN());
    };
    REQUIRE_FALSE(index->SearchWithRequest(request).has_value());
    REQUIRE(precise_calls == 1);
    request.distance_batch_size_ = 0;
    REQUIRE_FALSE(index->SearchWithRequest(request).has_value());
}

TEST_CASE("HGraph dual scoring reuses duplicate distances only during traversal",
          "[ft][hgraph][rerank][duplicate][pr]") {
    auto created = vsag::Factory::CreateIndex("hgraph", R"({
        "dtype":"float32","dim":128,"metric_type":"ip",
        "index_param":{"graph_type":"pipnn","graph_storage_type":"compressed",
        "support_duplicate":true,"max_degree":36,"ef_construction":500,
        "base_quantization_type":"fp16","use_reorder":true,
        "precise_quantization_type":"fp32"}})");
    REQUIRE(created.has_value());
    std::array<int64_t, 3> labels{1, 2, 3};
    std::vector<float> data(3 * 128, 0.5F);
    auto base = vsag::Dataset::Make();
    base->NumElements(3)->Dim(128)->Ids(labels.data())->Float32Vectors(data.data())->Owner(false);
    REQUIRE(created.value()->Build(base).has_value());
    vsag::SearchRequest request;
    request.query_ = vsag::Dataset::Make();
    request.query_->NumElements(1)->Dim(128)->Float32Vectors(data.data())->Owner(false);
    request.topk_ = 1;
    request.params_str_ = R"({"hgraph":{"ef_search":200}})";
    uint64_t final_count = 0;
    uint64_t traversal_count = 0;
    request.distance_batch_func_ = [&](const int64_t*, uint64_t count, float* scores) {
        traversal_count += count;
        std::fill_n(scores, count, 1.0F);
    };
    request.distance_batch_size_ = 36;
    request.rerank_ = {[&](const int64_t* ids, uint64_t count, float* scores) {
                           final_count += count;
                           for (uint64_t i = 0; i < count; ++i) {
                               scores[i] = static_cast<float>(3 - ids[i]);
                           }
                       },
                       3,
                       3};
    const auto result = created.value()->SearchWithRequest(request);
    REQUIRE(result.has_value());
    REQUIRE(result.value()->GetDim() == 1);
    REQUIRE(result.value()->GetIds()[0] == 3);
    REQUIRE(final_count == 3);
    const auto paired_count = traversal_count;
    traversal_count = 0;
    request.rerank_ = {};
    REQUIRE(created.value()->SearchWithRequest(request).has_value());
    REQUIRE(traversal_count == paired_count + 2);
}
