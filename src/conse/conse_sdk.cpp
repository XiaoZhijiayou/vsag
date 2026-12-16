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

#include "vsag/conse_sdk.h"

#include <conse_client_c.h>

#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include "../quantization/scalar_quantization/fp8_format.h"
#include "../simd/bf16_simd.h"
#include "../simd/fp16_simd.h"

namespace vsag {
namespace {

constexpr uint32_t kMaxDistanceBatch = 16000;

void
check_status(int status, const char* operation) {
    if (status != CoNSE_OK) {
        throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(status));
    }
}

struct QueryStatistics {
    QueryStatistics() : id(conse_get_search_query_id()) {
        if (id <= 0) {
            throw std::runtime_error("conse_get_search_query_id failed: " + std::to_string(id));
        }
    }

    ~QueryStatistics() {
        conse_hnsw_search_end(id);
    }

    const int id;
    std::mutex batch_mutex;
};

uint16_t
coarse_type(ConseCoarseFormat format) {
    switch (format) {
        case ConseCoarseFormat::Float16:
            return FP16;
        case ConseCoarseFormat::BFloat16:
            return BF16;
        case ConseCoarseFormat::Float8:
            return FP8;
    }
    throw std::invalid_argument("unknown CoNSE traversal format");
}

uint32_t
row_bytes(const database_context* db) {
    return db->vecdim * (db->data_type == FP32 ? 4U : db->data_type == FP8 ? 1U : 2U);
}

// Use the index quantizer's conversion for both upload and query, once per query.
std::vector<uint8_t>
encode_rows(const database_context* db, const float* values, uint64_t rows) {
    if (!db || !values || !rows ||
        rows > std::numeric_limits<uint64_t>::max() / (db->vecdim * sizeof(float))) {
        throw std::invalid_argument("invalid CoNSE input rows");
    }
    std::vector<uint8_t> bytes(rows * row_bytes(db));
    const auto count = rows * db->vecdim;
    if (db->data_type == FP32) {
        std::memcpy(bytes.data(), values, bytes.size());
    } else if (db->data_type == FP8) {
        for (uint64_t i = 0; i < count; ++i) {
            bytes[i] = FP8Format::Encode(values[i]);
        }
    } else {
        const auto encode = db->data_type == FP16 ? generic::FloatToFP16 : generic::FloatToBF16;
        for (uint64_t i = 0; i < count; ++i) {
            const auto code = encode(values[i]);
            std::memcpy(bytes.data() + i * sizeof(code), &code, sizeof(code));
        }
    }
    return bytes;
}

uint64_t
upload_limit(const database_context* db) {
    if (!db) {
        throw std::logic_error("no active CoNSE database");
    }
    uint64_t limit = 0;
    check_status(conse_db_get_single_upload_limit(db, &limit), "CoNSE upload limit");
    return limit;
}

void
calculate(const database_context* db,
          void* query,
          uint64_t* ids,
          uint32_t count,
          ConseMetric metric,
          float* distances,
          int statistics_query_id = 0) {
    if (!db || !query || !ids || !distances || count == 0 || count > kMaxDistanceBatch) {
        throw std::invalid_argument("invalid CoNSE distance request");
    }
    calculate_config args{};
    args.query_vector = query;
    args.query_vector_size = row_bytes(db);
    args.ids_list = ids;
    args.ids_size = count;
    args.result_list = distances;
    args.hnsw_query_id = statistics_query_id;
    args.distance_type = metric == ConseMetric::SquaredL2 ? EUCLIDEAN : INNER_PRODUCT;
    check_status(database_context_cal(db, &args), "database_context_cal");
    if (metric == ConseMetric::InnerProduct) {
        for (uint32_t i = 0; i < count; ++i) {
            distances[i] = 1.0F - distances[i];
        }
    }
}

}  // namespace

struct ConseSdk::Impl : std::enable_shared_from_this<Impl> {
    const database_context* db = nullptr;
    const database_context* coarse = nullptr;
    bool initialized = false;

    void
    Attach(const std::string& name, uint32_t dimension, uint16_t type, bool create) {
        auto& slot = type == FP32 ? db : coarse;
        const auto* other = type == FP32 ? coarse : db;
        if (!initialized || slot || name.empty() || name.size() > CONSE_MAX_DATABASE_NAME_BYTES ||
            name.find('\0') != std::string::npos ||
            (create && (dimension < 128 || dimension > 8192 || dimension % 64 != 0 ||
                        (other && other->vecdim != dimension)))) {
            throw std::invalid_argument("invalid CoNSE database, dimension or session state");
        }
        int status = CoNSE_OK;
        const conse_db_create_options options{static_cast<uint16_t>(dimension), type};
        const auto* handle = create ? conse_db_create(name.c_str(), &options, &status)
                                    : conse_db_open(name.c_str(), &status);
        check_status(status, create ? "conse_db_create" : "conse_db_open");
        if (!handle || handle->data_type != type || (other && other->vecdim != handle->vecdim)) {
            throw std::runtime_error("CoNSE database format or dimension mismatch");
        }
        slot = handle;
    }

    SearchDistanceBatchFunc
    Scorer(const database_context* handle,
           const DatasetPtr& query,
           std::shared_ptr<const IdMap> ids,
           ConseMetric metric,
           std::shared_ptr<QueryStatistics> statistics) {
        if (!handle || !query || !ids || !query->GetFloat32Vectors() ||
            query->GetNumElements() != 1 || query->GetDim() != handle->vecdim) {
            throw std::invalid_argument("invalid CoNSE query, database or ID mapping");
        }
        // HGraph copies the callback for routing and bottom-layer traversal.
        auto encoded = std::make_shared<std::vector<uint8_t>>(
            encode_rows(handle, query->GetFloat32Vectors(), 1));
        return [sdk = weak_from_this(),
                ids = std::move(ids),
                metric,
                statistics,
                encoded = std::move(encoded),
                coarse_stage = handle == coarse,
                database_id = handle->database_id](
                   const int64_t* labels, uint64_t count, float* distances) {
            const auto session = sdk.lock();
            if (!session || !session->initialized) {
                throw std::runtime_error("CoNSE session has ended");
            }
            const auto* active = coarse_stage ? session->coarse : session->db;
            if (!active || active->database_id != database_id || !labels || !distances || !count ||
                count > kMaxDistanceBatch) {
                throw std::invalid_argument("invalid CoNSE batch or inactive database");
            }
            // Keep the common traversal path allocation-free, including degree 36.
            constexpr uint64_t kInlineIds = 64;
            uint64_t local_ids[kInlineIds];
            std::vector<uint64_t> large_ids;
            if (count > kInlineIds) {
                large_ids.resize(count);
            }
            auto* disk_ids = large_ids.empty() ? local_ids : large_ids.data();
            for (uint64_t i = 0; i < count; ++i) {
                auto found = ids->find(labels[i]);
                if (found == ids->end()) {
                    throw std::runtime_error("missing CoNSE ID for label " +
                                             std::to_string(labels[i]));
                }
                disk_ids[i] = found->second;
            }
            if (statistics) {
                std::lock_guard lock(statistics->batch_mutex);
                calculate(active,
                          encoded->data(),
                          disk_ids,
                          static_cast<uint32_t>(count),
                          metric,
                          distances,
                          statistics->id);
            } else {
                calculate(active,
                          encoded->data(),
                          disk_ids,
                          static_cast<uint32_t>(count),
                          metric,
                          distances);
            }
        };
    }
};

ConseSdk::ConseSdk() : impl_(std::make_shared<Impl>()) {
    check_status(conse_init(nullptr), "conse_init");
    impl_->initialized = true;
}

ConseSdk::~ConseSdk() {
    if (impl_->initialized) {
        const auto status = conse_uninit();
        if (status != CoNSE_OK) {
            std::fprintf(stderr, "conse_uninit failed: %d\n", status);
        }
    }
}

void
ConseSdk::CreateDatabase(const std::string& name, uint32_t dimension) {
    impl_->Attach(name, dimension, FP32, true);
}

void
ConseSdk::OpenDatabase(const std::string& name) {
    impl_->Attach(name, 0, FP32, false);
}

void
ConseSdk::CreateCoarseDatabase(const std::string& name,
                               uint32_t dimension,
                               ConseCoarseFormat format) {
    impl_->Attach(name, dimension, coarse_type(format), true);
}

void
ConseSdk::OpenCoarseDatabase(const std::string& name, ConseCoarseFormat format) {
    impl_->Attach(name, 0, coarse_type(format), false);
}

uint64_t
ConseSdk::SingleUploadLimit() const {
    return upload_limit(impl_->db);
}

uint64_t
ConseSdk::CoarseUploadLimit() const {
    return upload_limit(impl_->coarse);
}

uint64_t
ConseSdk::UploadCoarse(const float* vectors, uint64_t rows) {
    if (!impl_->coarse || rows > CoarseUploadLimit() / row_bytes(impl_->coarse)) {
        throw std::invalid_argument("invalid CoNSE traversal database or upload size");
    }
    auto bytes = encode_rows(impl_->coarse, vectors, rows);
    uint64_t first = 0;
    check_status(conse_db_storage(impl_->coarse, bytes.data(), bytes.size(), &first),
                 "conse_db_storage");
    return first;
}

uint64_t
ConseSdk::Upload(const float* vectors, uint64_t rows) {
    if (!impl_->db || !vectors || rows == 0) {
        throw std::invalid_argument("upload requires an active CoNSE database and FP32 rows");
    }
    const uint64_t row_bytes = impl_->db->vecdim * sizeof(float);
    if (rows > std::numeric_limits<uint64_t>::max() / row_bytes) {
        throw std::invalid_argument("CoNSE upload size overflows");
    }
    uint64_t first = 0;
    check_status(conse_db_storage(impl_->db, vectors, rows * row_bytes, &first),
                 "conse_db_storage");
    return first;
}

void
ConseSdk::Score(
    float* query, uint64_t* ids, uint32_t count, ConseMetric metric, float* distances) const {
    calculate(impl_->db, query, ids, count, metric, distances);
}

SearchRerank
ConseSdk::MakeRerank(const DatasetPtr& query,
                     std::shared_ptr<const IdMap> ids,
                     ConseMetric metric,
                     int64_t candidates,
                     uint64_t batch_size) const {
    return MakeRerank(query, std::move(ids), metric, candidates, batch_size, nullptr);
}

SearchRerank
ConseSdk::MakeRerank(const DatasetPtr& query,
                     std::shared_ptr<const IdMap> ids,
                     ConseMetric metric,
                     int64_t candidates,
                     uint64_t batch_size,
                     int* statistics_query_id) const {
    if (!impl_->db || candidates <= 0 || batch_size == 0 || batch_size > kMaxDistanceBatch) {
        throw std::invalid_argument("invalid CoNSE rerank size");
    }
    auto statistics = statistics_query_id ? std::make_shared<QueryStatistics>() : nullptr;
    auto scorer = impl_->Scorer(impl_->db, query, std::move(ids), metric, statistics);
    if (statistics) {
        *statistics_query_id = statistics->id;
    }
    return {std::move(scorer), candidates, batch_size};
}

void
ConseSdk::ConfigureFullPushdown(SearchRequest& request,
                                std::shared_ptr<const IdMap> coarse_ids,
                                std::shared_ptr<const IdMap> precise_ids,
                                ConseMetric metric,
                                int64_t candidates,
                                uint64_t rerank_batch_size,
                                int* statistics_query_id) const {
    if (!impl_->initialized || !impl_->db || !impl_->coarse ||
        request.mode_ != SearchMode::KNN_SEARCH || request.topk_ <= 0 ||
        candidates < request.topk_ || !rerank_batch_size || rerank_batch_size > kMaxDistanceBatch) {
        throw std::invalid_argument("invalid CoNSE full pushdown databases or KNN parameters");
    }
    auto statistics = statistics_query_id ? std::make_shared<QueryStatistics>() : nullptr;
    auto traversal =
        impl_->Scorer(impl_->coarse, request.query_, std::move(coarse_ids), metric, statistics);
    auto rerank =
        impl_->Scorer(impl_->db, request.query_, std::move(precise_ids), metric, statistics);
    request.distance_batch_func_ = std::move(traversal);
    // BasicSearcher passes only this expansion's unvisited IDs, never padding to this limit.
    request.distance_batch_size_ = kMaxDistanceBatch;
    request.rerank_ = {std::move(rerank), candidates, rerank_batch_size};
    if (statistics) {
        *statistics_query_id = statistics->id;
    }
}

void
ConseSdk::DeleteCoarseDatabase() {
    if (!impl_->coarse) {
        throw std::logic_error("no active CoNSE traversal database");
    }
    check_status(conse_db_del(impl_->coarse), "conse_db_del");
    impl_->coarse = nullptr;
}

void
ConseSdk::DeleteDatabase() {
    if (!impl_->db) {
        throw std::logic_error("no active CoNSE database");
    }
    check_status(conse_db_del(impl_->db), "conse_db_del");
    impl_->db = nullptr;
}

void
ConseSdk::Close() {
    if (!impl_->initialized) {
        return;
    }
    impl_->initialized = false;
    impl_->coarse = nullptr;
    impl_->db = nullptr;
    check_status(conse_uninit(), "conse_uninit");
}

}  // namespace vsag
