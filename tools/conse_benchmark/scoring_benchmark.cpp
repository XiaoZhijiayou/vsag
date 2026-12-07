// Copyright 2024-present the vsag project
// Licensed under the Apache License, Version 2.0.
// See LICENSE for the full license text.

#include <conse_client_c.h>
#include <vsag/vsag.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsag::conse_benchmark {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

struct Config {
    std::string index;
    std::string metric;
    std::string backend;
    std::string hierarchy;
    std::string build;
    std::string search;
    uint32_t candidates;
    uint32_t top;
    uint32_t requests;
};

struct Data {
    uint64_t rows;
    uint64_t queries;
    uint32_t dim;
    std::vector<int64_t> labels;
    std::vector<float> base;
    std::vector<float> query;
    std::vector<std::string> base_paths;
    std::vector<std::string> query_paths;
    std::unordered_map<int64_t, uint64_t> row_by_label;
};

void
require(bool ok, const std::string& message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void
sdk_ok(int code, const char* operation) {
    require(code == CoNSE_OK, std::string(operation) + " failed: " + std::to_string(code));
}

std::string
read_text(const fs::path& file) {
    std::ifstream input(file);
    require(input.is_open(), "cannot open " + file.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

Config
load_config(const fs::path& dir) {
    std::unordered_map<std::string, std::string> fields;
    std::ifstream input(dir / "scoring.conf");
    require(input.is_open(), "cannot open scoring.conf");
    std::string line;
    while (std::getline(input, line)) {
        if (line.empty() || line.front() == '#') {
            continue;
        }
        auto split = line.find('=');
        require(split != std::string::npos && split > 0, "invalid config line: " + line);
        require(fields.emplace(line.substr(0, split), line.substr(split + 1)).second,
                "duplicate config field: " + line.substr(0, split));
    }
    const auto number = [&](const std::string& key) {
        const auto& value = fields.at(key);
        uint64_t end = 0;
        const auto parsed = std::stoul(value, &end);
        require(end == value.size() && parsed > 0 && parsed <= 1000000,
                "invalid positive integer: " + key);
        return static_cast<uint32_t>(parsed);
    };
    Config config{fields.at("index"),
                  fields.at("metric"),
                  fields.count("score_backend") ? fields.at("score_backend") : "cpu",
                  fields.count("hierarchy") ? fields.at("hierarchy") : "",
                  read_text(dir / "build.json"),
                  read_text(dir / "search.json"),
                  number("candidates"),
                  number("top"),
                  number("random_requests")};
    require(config.backend == "cpu" || config.backend == "conse" || config.backend == "compare",
            "score_backend must be cpu, conse, or compare");
    require(config.metric == "l2" || config.metric == "ip", "metric must be l2 or ip");
    require(config.top <= config.candidates && config.candidates <= 16000,
            "require top <= candidates <= 16000");
    return config;
}

template <class T>
std::vector<T>
load_binary(const fs::path& file, uint64_t count) {
    require(count <= static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max()) / sizeof(T),
            "input too large: " + file.string());
    const uint64_t bytes = count * sizeof(T);
    require(fs::file_size(file) == bytes, "unexpected file size: " + file.string());
    std::vector<T> result(count);
    std::ifstream input(file, std::ios::binary);
    require(static_cast<bool>(input.read(reinterpret_cast<char*>(result.data()), bytes)),
            "cannot read " + file.string());
    return result;
}

std::vector<std::string>
load_paths(const fs::path& path, uint64_t count) {
    std::ifstream input(path);
    require(input.is_open(), "cannot open " + path.string());
    std::vector<std::string> result;
    std::string line;
    while (std::getline(input, line)) {
        result.push_back(line);
    }
    require(result.size() == count, "unexpected path count: " + path.string());
    return result;
}

Data
load_data(const fs::path& dir, bool with_paths) {
    Data data{};
    std::ifstream shape(dir / "shape.txt");
    require(static_cast<bool>(shape >> data.rows >> data.queries >> data.dim), "invalid shape.txt");
    require(data.dim >= 128 && data.dim <= 8192 && data.dim % 64 == 0 && data.rows > 0 &&
                data.queries > 0 &&
                std::max(data.rows, data.queries) <=
                    static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) / data.dim,
            "invalid CoNSE FP32 dataset shape");
    data.base = load_binary<float>(dir / "base.f32", data.rows * data.dim);
    data.query = load_binary<float>(dir / "queries.f32", data.queries * data.dim);
    data.labels = load_binary<int64_t>(dir / "ids.i64", data.rows);
    for (uint64_t row = 0; row < data.rows; ++row) {
        require(data.labels[row] >= 0 && data.row_by_label.emplace(data.labels[row], row).second,
                "duplicate or negative document ID");
    }
    if (with_paths) {
        data.base_paths = load_paths(dir / "base.paths", data.rows);
        data.query_paths = load_paths(dir / "queries.paths", data.queries);
    }
    return data;
}

class DiskScorer {
public:
    void
    Open(const std::string& name, const Data& data) {
        sdk_ok(conse_init(nullptr), "conse_init");
        initialized_ = true;
        const conse_db_create_options options{static_cast<uint16_t>(data.dim), FP32};
        int error = CoNSE_OK;
        db_ = conse_db_create(name.c_str(), &options, &error);
        sdk_ok(error, "conse_db_create");
        require(db_ != nullptr, "conse_db_create returned a null handle");
        uint64_t limit = 0;
        sdk_ok(conse_db_get_single_upload_limit(db_, &limit), "SDK upload limit");
        const uint64_t vector_bytes = data.dim * sizeof(float);
        const uint64_t batch = std::min<uint64_t>(limit / vector_bytes, 32768);
        require(batch > 0, "SDK cannot upload one FP32 vector in the configured dimension");
        disk_id_by_row_.resize(data.rows);
        for (uint64_t start = 0; start < data.rows; start += batch) {
            const uint64_t count = std::min(batch, data.rows - start);
            uint64_t first = 0;
            sdk_ok(
                conse_db_storage(db_, &data.base[start * data.dim], count * vector_bytes, &first),
                "conse_db_storage");
            require(first <= std::numeric_limits<uint64_t>::max() - (count - 1),
                    "SDK vector IDs overflow");
            std::iota(
                disk_id_by_row_.begin() + start, disk_id_by_row_.begin() + start + count, first);
        }
    }

    std::vector<uint64_t>
    Translate(const Data& data, const std::vector<int64_t>& labels) const {
        std::vector<uint64_t> ids;
        ids.reserve(labels.size());
        for (const auto label : labels) {
            ids.push_back(disk_id_by_row_.at(data.row_by_label.at(label)));
        }
        return ids;
    }

    int
    Score(float* query,
          uint32_t dim,
          std::vector<uint64_t>& ids,
          bool inner_product,
          std::vector<float>& scores) const {
        calculate_config request{};
        request.query_vector = query;
        request.query_vector_size = dim * sizeof(float);
        request.ids_list = ids.data();
        request.ids_size = static_cast<uint32_t>(ids.size());
        request.result_list = scores.data();
        request.distance_type = inner_product ? INNER_PRODUCT : EUCLIDEAN;
        return database_context_cal(db_, &request);
    }

    void
    Close() {
        sdk_ok(conse_db_del(db_), "conse_db_del");
        initialized_ = false;
        sdk_ok(conse_uninit(), "conse_uninit");
    }

    ~DiskScorer() {
        if (initialized_) {
            // Preserve the temporary database after an error for outcome inspection.
            const int status = conse_uninit();
            if (status != CoNSE_OK) {
                std::cerr << "conse_uninit failed: " << status << '\n';
            }
        }
    }

private:
    bool initialized_ = false;
    const database_context* db_ = nullptr;
    std::vector<uint64_t> disk_id_by_row_;
};

struct Sample {
    double lookup_us = 0;
    double cpu_us = 0;
    double conse_us = 0;
    double rank_cpu_us = 0;
    double rank_conse_us = 0;
    double max_error = 0;
    uint64_t top_overlap = 0;
};

double
micros(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

std::vector<int64_t>
rank(const std::vector<int64_t>& labels, const std::vector<float>& scores, uint32_t top) {
    std::vector<uint32_t> order(labels.size());
    std::iota(order.begin(), order.end(), 0);
    for (const auto score : scores) {
        require(std::isfinite(score), "nonfinite score");
    }
    std::partial_sort(order.begin(), order.begin() + top, order.end(), [&](auto a, auto b) {
        return scores[a] == scores[b] ? labels[a] < labels[b] : scores[a] < scores[b];
    });
    std::vector<int64_t> result;
    for (uint32_t i = 0; i < top; ++i) {
        result.push_back(labels[order[i]]);
    }
    return result;
}

Sample
score(const Config& config,
      Data& data,
      const IndexPtr& index,
      const DiskScorer& disk,
      uint64_t query_row,
      const std::vector<int64_t>& labels,
      bool do_rank) {
    Sample timing;
    const bool cpu = config.backend != "conse";
    const bool conse = config.backend != "cpu";
    float* query = &data.query[query_row * data.dim];
    std::vector<float> cpu_scores;
    if (cpu && labels.size() == 1) {
        const auto begin = Clock::now();
        const auto result = index->CalcDistanceById(query, labels[0], true);
        timing.cpu_us = micros(begin);
        require(result.has_value(), result.has_value() ? "" : result.error().message);
        cpu_scores.push_back(result.value());
    } else if (cpu) {
        const auto begin = Clock::now();
        const auto result = index->CalcDistancesById(query, labels.data(), labels.size(), true);
        timing.cpu_us = micros(begin);
        require(result.has_value(), result.has_value() ? "" : result.error().message);
        const float* distances = result.value()->GetDistances();
        require(distances != nullptr && result.value()->GetDim() == labels.size(),
                "unexpected VSAG distance result shape");
        cpu_scores.assign(distances, distances + labels.size());
    }

    std::vector<float> disk_scores;
    if (conse) {
        auto begin = Clock::now();
        auto ids = disk.Translate(data, labels);
        timing.lookup_us = micros(begin);
        disk_scores.resize(labels.size());
        begin = Clock::now();
        const auto status = disk.Score(query, data.dim, ids, config.metric == "ip", disk_scores);
        timing.conse_us = micros(begin);
        sdk_ok(status, "database_context_cal");
        if (config.metric == "ip") {
            for (auto& value : disk_scores) {
                // VSAG's FP32 inner-product distance sorts by 1 minus raw inner product.
                value = 1.0F - value;
            }
        }
    }
    if (cpu && conse) {
        for (uint64_t i = 0; i < labels.size(); ++i) {
            const double error = std::fabs(static_cast<double>(cpu_scores[i]) - disk_scores[i]);
            require(std::isfinite(error) && error <= 2e-4 + 1e-5 * std::fabs(cpu_scores[i]),
                    "CPU/CoNSE FP32 mismatch for label " + std::to_string(labels[i]) +
                        "; verify exact VSAG scoring and matching metrics");
            timing.max_error = std::max(timing.max_error, error);
        }
    }

    if (do_rank) {
        const uint32_t top = std::min<uint64_t>(config.top, labels.size());
        std::vector<int64_t> cpu_top;
        std::vector<int64_t> disk_top;
        if (cpu) {
            const auto begin = Clock::now();
            cpu_top = rank(labels, cpu_scores, top);
            timing.rank_cpu_us = micros(begin);
        }
        if (conse) {
            const auto begin = Clock::now();
            disk_top = rank(labels, disk_scores, top);
            timing.rank_conse_us = micros(begin);
        }
        if (cpu && conse) {
            for (const auto label : disk_top) {
                timing.top_overlap += std::count(cpu_top.begin(), cpu_top.end(), label);
            }
        }
    }
    return timing;
}

void
emit(std::ostream& out,
     const Config& config,
     const char* workload,
     uint64_t row,
     uint64_t count,
     double search,
     const Sample& timing) {
    out << workload << ',' << row << ',' << count << ',' << search << ',';
    if (config.backend != "conse") {
        out << timing.cpu_us << ',' << timing.rank_cpu_us;
    } else {
        out << ',';
    }
    out << ',';
    if (config.backend != "cpu") {
        out << timing.lookup_us << ',' << timing.conse_us << ',' << timing.rank_conse_us;
    } else {
        out << ",,";
    }
    out << ',';
    if (config.backend == "compare") {
        out << timing.max_error << ',' << timing.top_overlap;
    } else {
        out << ',';
    }
    out << '\n';
}

void
run(const fs::path& data_dir,
    const fs::path& config_dir,
    const fs::path& result,
    const std::string& db_name) {
    const auto config = load_config(config_dir);
    auto data = load_data(data_dir, !config.hierarchy.empty());
    require(config.candidates <= data.rows, "candidate count exceeds dataset rows");
    auto base = Dataset::Make();
    base->NumElements(data.rows)
        ->Dim(data.dim)
        ->Ids(data.labels.data())
        ->Float32Vectors(data.base.data())
        ->Owner(false);
    if (!config.hierarchy.empty()) {
        base->Paths(config.hierarchy, data.base_paths.data());
    }
    const auto created = Factory::CreateIndex(config.index, config.build);
    require(created.has_value(), created.has_value() ? "" : created.error().message);
    const auto index = created.value();
    const auto built = index->Build(base);
    require(built.has_value(), built.has_value() ? "" : built.error().message);
    require(built.value().empty() && index->GetNumElements() == data.rows,
            "VSAG did not build all input rows");

    std::ofstream out(result);
    require(out.is_open(), "cannot open output CSV");
    out << "workload,query_row,candidates,search_us,cpu_us,cpu_rank_us,"
           "map_us,conse_us,conse_rank_us,max_score_error,top_overlap\n";

    DiskScorer disk;
    if (config.backend != "cpu") {
        require(!db_name.empty(), "provide a new temporary database name for CoNSE");
        disk.Open(db_name, data);
        std::cerr << "Temporary CoNSE database: " << db_name << '\n';
    }
    std::mt19937 random(47);
    for (const uint32_t batch : {1U, 32U, 100U, 512U}) {
        if (batch > data.rows) {
            continue;
        }
        for (uint32_t request = 0; request < config.requests + 100; ++request) {
            const uint64_t query = random() % data.queries;
            std::unordered_set<uint64_t> used;
            std::vector<int64_t> labels;
            while (labels.size() < batch) {
                const uint64_t row = random() % data.rows;
                if (used.insert(row).second) {
                    labels.push_back(data.labels[row]);
                }
            }
            const auto sample = score(config, data, index, disk, query, labels, false);
            if (request >= 100) {
                emit(out, config, "random", query, batch, 0, sample);
            }
        }
    }

    for (uint64_t q = 0; q < data.queries; ++q) {
        const auto query = Dataset::Make();
        query->NumElements(1)
            ->Dim(data.dim)
            ->Float32Vectors(&data.query[q * data.dim])
            ->Owner(false);
        if (!config.hierarchy.empty()) {
            query->Paths(config.hierarchy, &data.query_paths[q]);
        }
        const auto begin = Clock::now();
        const auto found = index->KnnSearch(query, config.candidates, config.search);
        const double search_us = micros(begin);
        require(found.has_value(), found.has_value() ? "" : found.error().message);
        const auto count = found.value()->GetDim();
        require(count >= 0 && count <= config.candidates, "unexpected candidate count");
        if (count == 0) {
            // Empty results are included in query coverage and excluded from score latency.
            out << "empty," << q << ",0," << search_us << ",,,,,,,\n";
            continue;
        }
        const auto* ids = found.value()->GetIds();
        require(ids != nullptr, "VSAG candidate IDs are missing");
        const std::vector<int64_t> labels(ids, ids + count);
        const auto sample = score(config, data, index, disk, q, labels, true);
        emit(out, config, "ann", q, count, search_us, sample);
    }
    out.flush();
    require(out.good(), "cannot finish writing output CSV");
    if (config.backend != "cpu") {
        disk.Close();
    }
    std::cout << "PASS: " << config.index << ' ' << config.backend << " rows=" << data.rows
              << " queries=" << data.queries << '\n';
}

}  // namespace vsag::conse_benchmark

int
main(int argc, char** argv) {
    if (argc != 4 && argc != 5) {
        std::cerr << "Usage: vsag_conse_scoring DATA_DIR CONFIG_DIR OUTPUT.csv [NEW_CONSE_DB]\n";
        return 2;
    }
    try {
        vsag::conse_benchmark::run(argv[1], argv[2], argv[3], argc == 5 ? argv[4] : "");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        if (argc == 5) {
            std::cerr << "Check temporary database " << argv[4] << " before retrying.\n";
        }
        return 1;
    }
    return 0;
}
