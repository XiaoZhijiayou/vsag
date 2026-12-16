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

#include <conse_client_c.h>
#include <vsag/conse_sdk.h>
#include <vsag/vsag.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "../../quantization/scalar_quantization/fp8_format.h"

// Stand in for the device at the SDK's C boundary. No SPDK or hardware is touched.
namespace {
struct FakeDevice {
    database_context coarse{};
    database_context precise{};
    std::vector<uint8_t> row;
    uint32_t max_batch{0};
    uint32_t reranked{0};
    int closed{0};
    int ended{0};
    bool fail{false};
};
FakeDevice device;
}  // namespace

extern "C" {
int
conse_init(conse_sdk_conf*) {
    device = {};
    return CoNSE_OK;
}

int
conse_uninit() {
    ++device.closed;
    return CoNSE_OK;
}

const database_context*
conse_db_create(const char*, const conse_db_create_options* options, int* status) {
    auto& db = options->data_type == FP32 ? device.precise : device.coarse;
    db.data_type = options->data_type;
    db.vecdim = options->vecdim;
    db.database_id = options->data_type == FP32 ? 1 : 2;
    *status = CoNSE_OK;
    return &db;
}

const database_context*
conse_db_open(const char* name, int* status) {
    *status = CoNSE_OK;
    return std::strcmp(name, "precise") == 0 ? &device.precise : &device.coarse;
}

int
conse_db_del(const database_context*) {
    return CoNSE_OK;
}

int
conse_db_get_single_upload_limit(const database_context*, uint64_t* limit) {
    *limit = 4096;
    return CoNSE_OK;
}

int
conse_db_storage(const database_context* db, const void* bytes, uint64_t size, uint64_t* id) {
    const auto* data = static_cast<const uint8_t*>(bytes);
    if (db == &device.coarse) {
        device.row.assign(data, data + size);
    }
    *id = db == &device.coarse ? 10 : 1000;
    return CoNSE_OK;
}

int
conse_get_search_query_id() {
    return 42;
}

void
conse_hnsw_search_end(int id) {
    if (id == 42) {
        ++device.ended;
    }
}

int
database_context_cal(const database_context* db, const calculate_config* args) {
    if (device.fail || args->ids_size == 0 || args->distance_type != INNER_PRODUCT) {
        return CoNSE_COMMAND_SUBMIT_FAILED;
    }
    const bool coarse = db == &device.coarse;
    if (coarse) {
        if (args->query_vector_size != device.row.size() ||
            std::memcmp(args->query_vector, device.row.data(), device.row.size()) != 0 ||
            args->ids_size > 36 || args->hnsw_query_id != 42) {
            return CoNSE_COMMAND_SUBMIT_FAILED;
        }
        device.max_batch = std::max(device.max_batch, args->ids_size);
    } else {
        if (args->query_vector_size != 4096 || db != &device.precise) {
            return CoNSE_COMMAND_SUBMIT_FAILED;
        }
        device.reranked += args->ids_size;
    }
    for (uint32_t i = 0; i < args->ids_size; ++i) {
        const uint64_t offset = args->ids_list[i] - (coarse ? 10 : 1000);
        if (offset >= 256) {
            return CoNSE_COMMAND_SUBMIT_FAILED;
        }
        static_cast<float*>(args->result_list)[i] = static_cast<float>(offset);
    }
    return CoNSE_OK;
}
}

TEST_CASE("CoNSE E4M3 preserves signed zero and exponent-zero codes", "[conse]") {
    using vsag::FP8Format;
    for (int i = 0; i < 256; ++i) {
        REQUIRE(FP8Format::Encode(FP8Format::Decode(i)) == i);
    }
    REQUIRE(FP8Format::Decode(1) == 9.0F / 1024);
    REQUIRE(FP8Format::Encode(9.0F / 2048) == 0);
    REQUIRE(FP8Format::Encode(1.0625F) == 0x38);
    REQUIRE(FP8Format::Encode(1.1875F) == 0x3a);
    REQUIRE(FP8Format::Encode(-500) == 0xfe);
}

TEST_CASE("CoNSE HGraph synchronous two-database search", "[conse]") {
    using Format = vsag::ConseCoarseFormat;
    using Metric = vsag::ConseMetric;
    const auto format = GENERATE(Format::Float16, Format::BFloat16, Format::Float8);
    const bool fp8 = format == Format::Float8;
    const std::string name = fp8 ? "fp8" : format == Format::Float16 ? "fp16" : "bf16";
    CAPTURE(name);
    vsag::ConseSdk sdk;
    sdk.CreateDatabase("precise", 1024);
    REQUIRE_THROWS(sdk.CreateCoarseDatabase("coarse", 128, format));
    sdk.CreateCoarseDatabase("coarse", 1024, format);
    REQUIRE(sdk.CoarseUploadLimit() == 4096);
    REQUIRE(sdk.SingleUploadLimit() == 4096);
    std::vector<float> query(1024, 1.0F);
    REQUIRE_THROWS(sdk.UploadCoarse(query.data(), 5));
    REQUIRE(sdk.UploadCoarse(query.data(), 1) == 10);
    REQUIRE(sdk.Upload(query.data(), 1) == 1000);
    REQUIRE(device.row.size() == (fp8 ? 1024 : 2048));
    if (fp8) {
        REQUIRE(device.row[0] == 0x38);
    } else {
        uint16_t first;
        std::memcpy(&first, device.row.data(), sizeof(first));
        REQUIRE(first == (format == Format::Float16 ? 0x3c00 : 0x3f80));
    }
    const auto created = vsag::Factory::CreateIndex("hgraph",
                                                    R"({
        "dtype":"float32","dim":1024,"metric_type":"ip","index_param":{
        "graph_type":"pipnn","graph_storage_type":"compressed","support_duplicate":true,
        "max_degree":36,"ef_construction":500,"use_reorder":true,
        "precise_quantization_type":"fp32","base_quantization_type":")" +
                                                        name + R"("}})");
    REQUIRE(created.has_value());
    auto coarse = std::make_shared<vsag::ConseSdk::IdMap>();
    auto precise = std::make_shared<vsag::ConseSdk::IdMap>();
    std::vector<int64_t> labels(256);
    std::vector<float> vectors(256 * 1024);
    for (int i = 0; i < 256; ++i) {
        labels[i] = 10000 + i;
        (*coarse)[labels[i]] = 10 + i;
        (*precise)[labels[i]] = 1000 + 255 - i;
        for (int j = 0; j < 1024; ++j) {
            vectors[i * 1024 + j] = static_cast<float>((i + 1) * (j + 7) % 257 - 128) / 128;
        }
    }
    // Duplicate labels share their representative's graph score. They still have
    // distinct entries in the FP32 database.
    std::copy_n(vectors.begin(), 1024, vectors.begin() + 1024);
    const auto base = vsag::Dataset::Make();
    base->NumElements(256)
        ->Dim(1024)
        ->Ids(labels.data())
        ->Float32Vectors(vectors.data())
        ->Owner(false);
    REQUIRE(created.value()->Build(base).has_value());
    vsag::SearchRequest request;
    request.query_ = vsag::Dataset::Make();
    request.query_->NumElements(1)->Dim(1024)->Float32Vectors(query.data())->Owner(false);
    request.topk_ = 100;
    request.params_str_ = R"({"hgraph":{"ef_search":200}})";
    int id = 0;
    REQUIRE_THROWS(sdk.ConfigureFullPushdown(request, coarse, precise, Metric::InnerProduct, 99));
    sdk.ConfigureFullPushdown(request, coarse, precise, Metric::InnerProduct, 200, 200, &id);
    REQUIRE(id == 42);
    const auto results = created.value()->SearchWithRequest(request);
    REQUIRE(results.has_value());
    REQUIRE(device.max_batch > 1);
    REQUIRE(device.max_batch <= 36);
    REQUIRE(device.reranked == 200);
    REQUIRE(results.value()->GetDim() == 100);
    for (int i = 0; i < 100; ++i) {
        const auto label = results.value()->GetIds()[i];
        REQUIRE(results.value()->GetDistances()[i] == label - 10000 - 254);
    }
    device.fail = true;
    REQUIRE_FALSE(created.value()->SearchWithRequest(request).has_value());
    device.fail = false;
    int64_t missing = -10;
    float out = 0;
    REQUIRE_THROWS(request.distance_batch_func_(&missing, 1, &out));
    request.distance_batch_func_ = nullptr;
    REQUIRE(device.ended == 0);
    request.rerank_ = {};
    REQUIRE(device.ended == 1);
    sdk.DeleteCoarseDatabase();
    REQUIRE_THROWS(sdk.OpenCoarseDatabase("precise", format));
    sdk.OpenCoarseDatabase("coarse", format);
    sdk.DeleteDatabase();
    sdk.OpenDatabase("precise");
    auto rerank = sdk.MakeRerank(request.query_, precise, Metric::InnerProduct, 200, 200);
    rerank.score(labels.data(), 1, &out);
    REQUIRE(out == -254);
    sdk.Close();
    REQUIRE(device.closed == 1);
    REQUIRE_THROWS(rerank.score(labels.data(), 1, &out));
}
