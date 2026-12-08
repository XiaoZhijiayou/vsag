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

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

#include "vsag/search_request.h"

namespace vsag {

enum class ConseMetric { SquaredL2, InnerProduct };

/**
 * @brief Process-scoped CoNSESDK session for a dense FP32 index.
 *
 * Build and link the optional vsag_conse target. The SDK permits one init/shutdown
 * lifecycle per process. Close after all requests using the database have completed.
 * Mapping external labels to committed CoNSE IDs is the application's responsibility.
 */
class ConseSdk {
public:
    using IdMap = std::unordered_map<int64_t, uint64_t>;

    ConseSdk();

    ~ConseSdk();

    ConseSdk(const ConseSdk&) = delete;
    ConseSdk&
    operator=(const ConseSdk&) = delete;

    void
    CreateDatabase(const std::string& name, uint32_t dimension);

    void
    OpenDatabase(const std::string& name);

    uint64_t
    SingleUploadLimit() const;

    /// Append FP32 rows and return the first committed ID of this batch.
    uint64_t
    Upload(const float* vectors, uint64_t rows);

    /// Write lower-is-better distances for one query and up to 16000 IDs.
    void
    Score(float* query, uint64_t* ids, uint32_t count, ConseMetric metric, float* distances) const;

    /// Produce a request-scoped scorer for HGraph or Pyramid native KNN rerank.
    SearchRerank
    MakeRerank(const DatasetPtr& query,
               std::shared_ptr<const IdMap> ids,
               ConseMetric metric,
               int64_t candidates,
               uint64_t batch_size) const;

    /// Also collect SDK query statistics and return the ID through statistics_query_id.
    /// Create one scorer per search and release all its copies before closing the SDK.
    SearchRerank
    MakeRerank(const DatasetPtr& query,
               std::shared_ptr<const IdMap> ids,
               ConseMetric metric,
               int64_t candidates,
               uint64_t batch_size,
               int* statistics_query_id) const;

    void
    DeleteDatabase();

    void
    Close();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace vsag
