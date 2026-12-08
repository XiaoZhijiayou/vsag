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
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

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

}  // namespace

struct ConseSdk::Impl {
    const database_context* db = nullptr;
    bool initialized = false;

    void
    Score(float* query,
          uint64_t* ids,
          uint32_t count,
          ConseMetric metric,
          float* distances,
          int statistics_query_id = 0) const;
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
    if (!impl_->initialized || impl_->db || dimension < 128 || dimension > 8192 ||
        dimension % 64 != 0 || name.empty() || name.size() > CONSE_MAX_DATABASE_NAME_BYTES ||
        name.find('\0') != std::string::npos) {
        throw std::invalid_argument("invalid new CoNSE FP32 database or session state");
    }
    const conse_db_create_options options{static_cast<uint16_t>(dimension), FP32};
    int status = CoNSE_OK;
    impl_->db = conse_db_create(name.c_str(), &options, &status);
    check_status(status, "conse_db_create");
    if (!impl_->db) {
        throw std::runtime_error("conse_db_create returned a null database");
    }
}

void
ConseSdk::OpenDatabase(const std::string& name) {
    if (!impl_->initialized || impl_->db || name.empty() ||
        name.size() > CONSE_MAX_DATABASE_NAME_BYTES || name.find('\0') != std::string::npos) {
        throw std::invalid_argument("invalid CoNSE database name or session state");
    }
    int status = CoNSE_OK;
    const auto* db = conse_db_open(name.c_str(), &status);
    check_status(status, "conse_db_open");
    if (!db || db->data_type != FP32) {
        throw std::runtime_error("CoNSE requires an existing FP32 database");
    }
    impl_->db = db;
}

uint64_t
ConseSdk::SingleUploadLimit() const {
    if (!impl_->db) {
        throw std::logic_error("no active CoNSE database");
    }
    uint64_t limit = 0;
    check_status(conse_db_get_single_upload_limit(impl_->db, &limit), "CoNSE upload limit");
    return limit;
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
ConseSdk::Impl::Score(float* query,
                      uint64_t* ids,
                      uint32_t count,
                      ConseMetric metric,
                      float* distances,
                      int statistics_query_id) const {
    if (!db || !query || !ids || !distances || count == 0 || count > kMaxDistanceBatch) {
        throw std::invalid_argument("invalid CoNSE distance request");
    }
    calculate_config args{};
    args.query_vector = query;
    args.query_vector_size = db->vecdim * sizeof(float);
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

void
ConseSdk::Score(
    float* query, uint64_t* ids, uint32_t count, ConseMetric metric, float* distances) const {
    impl_->Score(query, ids, count, metric, distances);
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
    if (!impl_->db || !query || !ids || !query->GetFloat32Vectors() ||
        query->GetNumElements() != 1 || query->GetDim() != impl_->db->vecdim || candidates <= 0 ||
        batch_size == 0 || batch_size > kMaxDistanceBatch) {
        throw std::invalid_argument("invalid FP32 query, mapping or batch size for CoNSE rerank");
    }
    const auto* values = query->GetFloat32Vectors();
    std::vector<float> query_buffer(values, values + query->GetDim());
    std::weak_ptr<Impl> sdk = impl_;
    auto statistics = statistics_query_id ? std::make_shared<QueryStatistics>() : nullptr;
    SearchRerank rerank{[sdk, ids = std::move(ids), metric, query_buffer = std::move(query_buffer), statistics](
                const int64_t* labels, uint64_t count, float* distances) mutable {
                const auto session = sdk.lock();
                if (!session) {
                    throw std::runtime_error("CoNSE rerank session has ended");
                }
                std::vector<uint64_t> disk_ids;
                disk_ids.reserve(count);
                for (uint64_t i = 0; i < count; ++i) {
                    auto found = ids->find(labels[i]);
                    if (found == ids->end()) {
                        throw std::runtime_error("missing CoNSE ID for label " +
                                                 std::to_string(labels[i]));
                    }
                    disk_ids.push_back(found->second);
                }
                if (statistics) {
                    std::lock_guard lock(statistics->batch_mutex);
                    session->Score(query_buffer.data(), disk_ids.data(), count, metric, distances,
                                   statistics->id);
                } else {
                    session->Score(query_buffer.data(), disk_ids.data(), count, metric, distances);
                }
            },
            candidates,
            batch_size};
    if (statistics) {
        *statistics_query_id = statistics->id;
    }
    return rerank;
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
    impl_->db = nullptr;
    check_status(conse_uninit(), "conse_uninit");
}

}  // namespace vsag
