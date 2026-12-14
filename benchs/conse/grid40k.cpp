// Copyright 2024-present the vsag project
// Licensed under the Apache License, Version 2.0.
// See LICENSE for the full license text.

#include <pthread.h>
#include <sched.h>
#include <vsag/conse_sdk.h>
#include <vsag/options.h>
#include <vsag/vsag.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <mutex>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef CONSE_BENCH_SPDK_TRACE
extern "C" void
conse_bench_flush_trace();
extern "C" void
conse_bench_cq_live(uint32_t qps, uint32_t seconds, int64_t start_ns);
#endif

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
    std::string workload;
    uint32_t target_qps;
    uint32_t pressure_seconds;
    uint32_t pressure_workers;
    uint32_t sdk_callback_concurrency;
    uint32_t max_dispatch_lag_us;
    std::vector<uint32_t> pressure_qps_steps;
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
pin_query_worker() {
    const auto* range = std::getenv("CONSE_BENCH_QUERY_CPUS");
    if (!range) {
        return;
    }
    char* separator = nullptr;
    const long first = std::strtol(range, &separator, 10);
    require(separator != range && *separator == '-' && first >= 0 && first < CPU_SETSIZE,
            "CONSE_BENCH_QUERY_CPUS must be a CPU range such as 8-63");
    char* end = nullptr;
    const long last = std::strtol(separator + 1, &end, 10);
    require(end != separator + 1 && !*end && last >= first && last < CPU_SETSIZE,
            "invalid query CPU range");
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    for (long cpu = first; cpu <= last; ++cpu) {
        CPU_SET(cpu, &cpus);
    }
    require(pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus) == 0,
            "cannot set query worker affinity");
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
    const auto parse_number = [&](const std::string& value, const std::string& key) {
        uint64_t end = 0;
        const auto parsed = std::stoul(value, &end);
        require(end == value.size() && parsed > 0 && parsed <= 1000000,
                "invalid positive integer: " + key);
        return static_cast<uint32_t>(parsed);
    };
    const auto number = [&](const std::string& key) { return parse_number(fields.at(key), key); };
    Config config{fields.at("index"),
                  fields.at("metric"),
                  fields.count("score_backend") ? fields.at("score_backend") : "cpu",
                  fields.count("hierarchy") ? fields.at("hierarchy") : "",
                  read_text(dir / "build.json"),
                  read_text(dir / "search.json"),
                  number("candidates"),
                  number("top"),
                  number("random_requests"),
                  fields.count("workload") ? fields.at("workload") : "native",
                  0,
                  0,
                  0,
                  1,
                  0,
                  {}};
    require(config.workload == "native" || config.workload == "groundtruth_replay" ||
                config.workload == "build_snapshot" || config.workload == "open_loop" ||
                config.workload == "rerank_replay",
            "unknown workload");
    if (config.workload == "open_loop" || config.workload == "rerank_replay") {
        config.target_qps = number("target_qps");
        config.pressure_seconds = number("pressure_seconds");
        config.pressure_workers = number("pressure_workers");
        if (fields.count("sdk_callback_concurrency")) {
            config.sdk_callback_concurrency = number("sdk_callback_concurrency");
            require(config.sdk_callback_concurrency <= config.pressure_workers,
                    "sdk_callback_concurrency exceeds pressure_workers");
        }
        if (fields.count("max_dispatch_lag_us")) {
            config.max_dispatch_lag_us = number("max_dispatch_lag_us");
        }
        if (fields.count("pressure_qps_steps")) {
            std::istringstream steps(fields.at("pressure_qps_steps"));
            std::unordered_set<uint32_t> rates;
            std::string step;
            while (std::getline(steps, step, ',')) {
                const auto rate = parse_number(step, "pressure_qps_steps");
                require(rates.insert(rate).second, "duplicate pressure QPS step");
                require(uint64_t(rate) * config.pressure_seconds <= 1000000,
                        "pressure QPS step exceeds request limit");
                config.pressure_qps_steps.push_back(rate);
            }
            require(!config.pressure_qps_steps.empty(), "pressure_qps_steps is empty");
        }
        require(config.pressure_workers <= 384 &&
                    uint64_t(config.target_qps) * config.pressure_seconds <= 1000000,
                "open-loop workload exceeds worker or request limits");
    }
    require(config.backend == "cpu" || config.backend == "conse" || config.backend == "compare",
            "score_backend must be cpu, conse, or compare");
    require(config.workload != "build_snapshot" || config.backend == "cpu",
            "build_snapshot requires score_backend=cpu");
    require(config.workload != "rerank_replay" ||
                (config.backend == "conse" && config.index == "hgraph" && config.hierarchy.empty()),
            "rerank_replay requires HGraph, score_backend=conse and no hierarchy");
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
        sdk_ = std::make_unique<ConseSdk>();
        sdk_->CreateDatabase(name, data.dim);
        const uint64_t vector_bytes = data.dim * sizeof(float);
        const uint64_t batch = std::min<uint64_t>(sdk_->SingleUploadLimit() / vector_bytes, 32768);
        require(batch > 0, "SDK cannot upload one FP32 vector in the configured dimension");
        ids_->reserve(data.rows);
        for (uint64_t start = 0; start < data.rows; start += batch) {
            const uint64_t count = std::min(batch, data.rows - start);
            const uint64_t first = sdk_->Upload(&data.base[start * data.dim], count);
            require(first <= std::numeric_limits<uint64_t>::max() - (count - 1),
                    "SDK vector IDs overflow");
            for (uint64_t i = 0; i < count; ++i) {
                ids_->emplace(data.labels[start + i], first + i);
            }
        }
    }

    std::vector<uint64_t>
    Translate(const std::vector<int64_t>& labels) const {
        std::vector<uint64_t> ids;
        ids.reserve(labels.size());
        for (const auto label : labels) {
            ids.push_back(ids_->at(label));
        }
        return ids;
    }

    void
    Score(float* query,
          std::vector<uint64_t>& ids,
          ConseMetric metric,
          std::vector<float>& scores) const {
        sdk_->Score(query, ids.data(), static_cast<uint32_t>(ids.size()), metric, scores.data());
    }

    SearchRerank
    MakeRerank(const DatasetPtr& query,
               ConseMetric metric,
               int64_t candidates,
               int* statistics_query_id = nullptr) const {
        const uint64_t batch_size = match_candidate_batch_ ? candidates : 512;
        return sdk_->MakeRerank(query, ids_, metric, candidates, batch_size, statistics_query_id);
    }

    void
    Close() {
        sdk_->DeleteDatabase();
        sdk_->Close();
    }

private:
    const bool match_candidate_batch_ = [] {
        const auto* value = std::getenv("CONSE_BATCH_MATCH_CANDIDATES");
        return value != nullptr && std::string(value) == "1";
    }();
    std::unique_ptr<ConseSdk> sdk_;
    std::shared_ptr<ConseSdk::IdMap> ids_ = std::make_shared<ConseSdk::IdMap>();
};

ConseMetric
metric_for(const Config& config) {
    return config.metric == "ip" ? ConseMetric::InnerProduct : ConseMetric::SquaredL2;
}

std::vector<std::vector<int64_t>>
capture_rerank_candidates(const Config& config, const Data& data, const IndexPtr& index) {
    std::vector<std::vector<int64_t>> candidates(data.queries);
    for (uint64_t row = 0; row < data.queries; ++row) {
        auto& labels = candidates[row];
        const auto query = Dataset::Make();
        query->NumElements(1)
            ->Dim(data.dim)
            ->Float32Vectors(&data.query[row * data.dim])
            ->Owner(false);
        SearchRequest request;
        request.query_ = query;
        request.topk_ = config.top;
        request.params_str_ = config.search;
        request.rerank_ = {[&labels](const int64_t* ids, uint64_t count, float* distances) {
                               labels.insert(labels.end(), ids, ids + count);
                               std::fill_n(distances, count, 0.0F);
                           },
                           config.candidates,
                           config.candidates};
        const auto found = index->SearchWithRequest(request);
        require(found.has_value(), found.has_value() ? "" : found.error().message);
        require(!labels.empty() && labels.size() <= config.candidates,
                "rerank_replay requires a nonempty candidate set within the configured limit");
    }
    std::cerr << "Captured HGraph rerank candidates for " << candidates.size()
              << " queries; limit=" << config.candidates << '\n';
    return candidates;
}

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
micros(Clock::time_point start, Clock::time_point end = Clock::now()) {
    return std::chrono::duration<double, std::micro>(end - start).count();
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
        auto ids = disk.Translate(labels);
        timing.lookup_us = micros(begin);
        disk_scores.resize(labels.size());
        begin = Clock::now();
        disk.Score(query, ids, metric_for(config), disk_scores);
        timing.conse_us = micros(begin);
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

uint64_t
hits_against_groundtruth(const DatasetPtr& result, const int64_t* ids, uint32_t count) {
    std::unordered_set<int64_t> truth(ids, ids + count);
    uint64_t hits = 0;
    for (int64_t i = 0; i < result->GetDim(); ++i) {
        hits += truth.erase(result->GetIds()[i]);
    }
    return hits;
}

struct PressureSample {
    uint64_t scored_vectors = 0;
    double accepted_us = -1;
    double search_started_us = -1;
    double search_us = 0;
    double offered_us = 0;
    double start_us = 0;
    double completed_us = 0;
    double latency_us = 0;
    double sdk_wait_us = 0;
    double sdk_us = 0;
    double query_setup_us = 0;
    double graph_route_us = 0;
    double rerank_wall_us = 0;
    double rank_finalize_us = 0;
    uint64_t sdk_calls = 0;
    uint64_t sdk_candidates = 0;
    int sdk_query_id = 0;
    uint64_t hits = 0;
    uint64_t results = 0;
    bool success = false;
    bool dropped = false;
    bool queue_full = false;
};

class ScoreGate {
public:
    explicit ScoreGate(uint32_t limit) : available_(limit) {
    }

    void
    lock() {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] { return available_ > 0; });
        --available_;
    }

    void
    unlock() {
        {
            std::lock_guard lock(mutex_);
            ++available_;
        }
        ready_.notify_one();
    }

private:
    std::mutex mutex_;
    std::condition_variable ready_;
    uint32_t available_;
};

uint64_t
native_reorder_distances(const DatasetPtr& result) {
    constexpr std::string_view key = "\"reorder_distance_count\"";
    const auto stats = result->GetStatistics();
    const auto field = stats.find(key);
    require(field != std::string::npos, "native Search result has no reorder distance counter");
    const auto colon = stats.find(':', field + key.size());
    require(colon != std::string::npos, "invalid reorder distance counter field");
    const auto start = stats.find_first_not_of(" \t\n\r", colon + 1);
    require(start != std::string::npos, "missing reorder distance counter value");
    uint64_t count = 0;
    const auto parsed = std::from_chars(stats.data() + start, stats.data() + stats.size(), count);
    require(parsed.ec == std::errc{}, "invalid reorder distance counter value");
    return count;
}

constexpr auto kRequestDeadline = std::chrono::milliseconds(500);
constexpr uint32_t kWarmupSeconds = 5;
constexpr uint32_t kTicksPerSecond = 1000;

enum class OpenOutcome : uint8_t { Unsubmitted, QueueTimeout, SearchTimeout, Error, Success };

struct OpenSample {
    Clock::time_point submitted;
    Clock::time_point done;
    double search_us = 0;
    bool valid_return = false;
    OpenOutcome outcome = OpenOutcome::Unsubmitted;
};

void
write_latency_summary(std::ostream& output, std::vector<double>& microseconds) {
    if (microseconds.empty()) {
        output << ",,,,,";
        return;
    }

    std::sort(microseconds.begin(), microseconds.end());
    const double average =
        std::accumulate(microseconds.begin(), microseconds.end(), 0.0) / microseconds.size();
    output << ',' << average / 1000.0;
    for (const auto permille : {500U, 950U, 990U, 999U}) {
        const auto rank = (microseconds.size() * permille + 999) / 1000;
        output << ',' << microseconds[rank - 1] / 1000.0;
    }
}

void
run_deadline_rate(const Data& data,
                  const IndexPtr& index,
                  const DiskScorer& disk,
                  const Config& config,
                  uint32_t rate,
                  std::ostream& output) {
    const auto seconds =
        std::max<uint64_t>(config.pressure_seconds, (data.queries + rate - 1) / rate);
    const auto tick_count = (seconds + kWarmupSeconds) * kTicksPerSecond;
    std::vector<OpenSample> samples((seconds + kWarmupSeconds) * rate);
    std::mutex mutex;
    std::condition_variable ready;
    uint64_t available = 0;
    uint64_t next = 0;
    uint32_t waiting_workers = 0;
    bool closed = false;
    Clock::time_point measure_start;
    Clock::time_point measure_end;
    uint64_t epoch_ms = 0;
    const bool aliflash = config.backend == "conse";

    const auto worker = [&] {
        for (;;) {
            uint64_t seq;
            {
                std::unique_lock lock(mutex);
                ++waiting_workers;
                ready.wait(lock, [&] { return next < available || closed; });
                --waiting_workers;
                if (next == available)
                    return;
                seq = next++;
            }

            auto& sample = samples[seq];
            const auto deadline = sample.submitted + kRequestDeadline;
            if (Clock::now() >= deadline) {
                sample.outcome = OpenOutcome::QueueTimeout;
                continue;
            }
            try {
                const auto row = seq % data.queries;
                const auto query = Dataset::Make();
                query->NumElements(1)
                    ->Dim(data.dim)
                    ->Float32Vectors(&data.query[row * data.dim])
                    ->Owner(false);
                SearchRequest request;
                request.query_ = query;
                request.topk_ = config.top;
                request.params_str_ = config.search;
                if (aliflash) {
                    request.rerank_ = disk.MakeRerank(query, metric_for(config), config.candidates);
                }

                const auto search_start = Clock::now();
                if (search_start >= deadline) {
                    sample.outcome = OpenOutcome::QueueTimeout;
                    continue;
                }
                const auto result = index->SearchWithRequest(request);
                sample.done = Clock::now();
                sample.search_us = micros(search_start, sample.done);
                sample.valid_return = result.has_value() && result.value()->GetDim() == config.top;
                if (!sample.valid_return) {
                    sample.outcome = OpenOutcome::Error;
                } else if (sample.done >= deadline) {
                    sample.outcome = OpenOutcome::SearchTimeout;
                } else {
                    sample.outcome = OpenOutcome::Success;
                }
            } catch (const std::exception&) {
                sample.done = Clock::now();
                sample.outcome = OpenOutcome::Error;
            }
        }
    };

    std::vector<std::future<void>> workers;
    workers.reserve(config.pressure_workers);
    for (uint32_t i = 0; i < config.pressure_workers; ++i) {
        workers.emplace_back(std::async(std::launch::async, worker));
    }
    auto producer = std::async(std::launch::async, [&] {
        try {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(64, &set);
            require(pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0,
                    "cannot bind the open-loop producer to CPU 64");

            const auto launch_delay = std::chrono::milliseconds(50);
            const auto start = Clock::now() + launch_delay;
            measure_start = start + std::chrono::seconds(kWarmupSeconds);
            measure_end = measure_start + std::chrono::seconds(seconds);
            epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           (std::chrono::system_clock::now() + launch_delay +
                            std::chrono::seconds(kWarmupSeconds))
                               .time_since_epoch())
                           .count();
            std::cerr << "Deadline window: target_qps=" << rate << " start_epoch_ms=" << epoch_ms
                      << " seconds=" << seconds << '\n';

            for (uint64_t tick = 0; tick < tick_count; ++tick) {
                const auto end = (tick + 1) * rate / kTicksPerSecond;
                if (end == available)
                    continue;
                std::this_thread::sleep_until(start + std::chrono::milliseconds(tick));
                uint64_t wakes;
                {
                    std::lock_guard lock(mutex);
                    const auto submitted = Clock::now();
                    for (uint64_t seq = available; seq < end; ++seq) {
                        samples[seq].submitted = submitted;
                    }
                    wakes = std::min<uint64_t>(waiting_workers, end - available);
                    available = end;
                }
                for (uint64_t i = 0; i < wakes; ++i) ready.notify_one();
            }
        } catch (...) {
            {
                std::lock_guard lock(mutex);
                closed = true;
            }
            ready.notify_all();
            throw;
        }
        {
            std::lock_guard lock(mutex);
            closed = true;
        }
        ready.notify_all();
    });
    producer.wait();
    for (auto& lane : workers) lane.get();
    // get() also propagates producer setup failures after releasing all workers.
    producer.get();

    uint64_t submitted = 0;
    uint64_t completed = 0;
    uint64_t within_deadline = 0;
    uint64_t succeeded_from_submitted = 0;
    uint64_t queue_timeouts = 0;
    uint64_t search_timeouts = 0;
    uint64_t errors = 0;
    uint64_t submitted_after_window = 0;
    std::vector<double> e2e_us;
    std::vector<double> search_us;
    std::vector<uint64_t> completed_buckets(seconds, 0);

    for (const auto& sample : samples) {
        if (sample.valid_return && sample.done >= measure_start && sample.done < measure_end) {
            ++completed;
            within_deadline += sample.outcome == OpenOutcome::Success;
            const auto bucket =
                std::chrono::duration_cast<std::chrono::seconds>(sample.done - measure_start)
                    .count();
            ++completed_buckets[bucket];
        }
        if (sample.submitted < measure_start)
            continue;
        if (sample.submitted >= measure_end) {
            ++submitted_after_window;
            continue;
        }
        ++submitted;
        switch (sample.outcome) {
            case OpenOutcome::QueueTimeout:
                ++queue_timeouts;
                break;
            case OpenOutcome::SearchTimeout:
                ++search_timeouts;
                break;
            case OpenOutcome::Error:
                ++errors;
                break;
            case OpenOutcome::Success:
                ++succeeded_from_submitted;
                e2e_us.push_back(micros(sample.submitted, sample.done));
                search_us.push_back(sample.search_us);
                break;
            case OpenOutcome::Unsubmitted:
                throw std::logic_error("unclassified submitted query");
        }
    }
    require(submitted == succeeded_from_submitted + queue_timeouts + search_timeouts + errors,
            "open-loop counters do not reconcile");
    const double success_pct = submitted ? 100.0 * succeeded_from_submitted / submitted : 0.0;
    output << rate << ',' << config.pressure_workers << ',' << seconds << ',' << epoch_ms << ','
           << submitted << ',' << completed << ',' << within_deadline << ','
           << succeeded_from_submitted << ',' << queue_timeouts << ',' << search_timeouts << ','
           << errors << ',' << submitted_after_window << ',' << double(submitted) / seconds << ','
           << double(completed) / seconds << ',' << double(within_deadline) / seconds << ','
           << success_pct;
    write_latency_summary(output, e2e_us);
    write_latency_summary(output, search_us);
    output << ',';
    for (uint32_t i = 0; i < seconds; ++i) {
        output << (i == 0 ? "" : ";") << completed_buckets[i];
    }

    std::vector<double> wait_all, exec_all, end_all;
    for (auto& z : samples)
        if (z.valid_return && z.submitted >= measure_start && z.submitted < measure_end) {
            double elapsed = micros(z.submitted, z.done);
            wait_all.push_back(elapsed - z.search_us);
            exec_all.push_back(z.search_us);
            end_all.push_back(elapsed);
        }
    write_latency_summary(output, wait_all);
    write_latency_summary(output, exec_all);
    write_latency_summary(output, end_all);
    output << std::endl;
    require(output.good(), "cannot write deadline benchmark result");
}

// Match native HGraph KNN for this Top100 grid (ef >= k).
// A factor of one leaves native reorder uncapped. Larger factors can
// narrow the result heap, but must never widen the external graph search.
constexpr int
grid_candidates(int ef, int factor) {
    return factor == 1 ? ef : std::min(ef, 100 * factor);
}
static_assert(grid_candidates(100, 4) == 100);
static_assert(grid_candidates(300, 1) == 300);
static_assert(grid_candidates(300, 2) == 200);
static_assert(grid_candidates(500, 10) == 500);

void
fixed_grid(const Data& data,
           const IndexPtr& index,
           const DiskScorer& disk,
           const Config& original,
           std::ostream& out,
           const std::vector<int64_t>& truth_ids,
           const std::vector<uint32_t>& truth_counts) {
    using C = std::chrono::steady_clock;
    using namespace std::chrono;
    const bool ali = original.backend == "conse";
    const double rate = 1250.0 / 3;
    const auto pin = [&](bool monitor) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        if (monitor) {
            CPU_SET(ali ? 60 : 61, &mask);
        } else if (ali) {
            for (int j = 2; j <= 59; ++j) CPU_SET(j, &mask);
            CPU_SET(61, &mask);
        } else {
            for (int j = 1; j <= 60; ++j) CPU_SET(j, &mask);
        }
        require(sched_setaffinity(0, sizeof(mask), &mask) == 0, "affinity");
        cpu_set_t check;
        require(sched_getaffinity(0, sizeof(check), &check) == 0 && CPU_EQUAL(&mask, &check),
                "mask");
    };
    auto cpu = []() {
        timespec t{};
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
        return t.tv_sec + t.tv_nsec * 1e-9;
    };
    out << "ef_search,factor,candidates,threads,per_thread,target,start_ms,end_ms,seconds,"
           "completed,qps,avg_ms,p99_ms,cpu_cores,errors,min_sec,max_sec,sec_qps,first_lane,first_"
           "ns,begin_ns,cpu_start_lag_us,cpu_stop_lag_us,p999_ms,hits,truth,recall100,recall_"
           "queries\n";

    for (int ef : {100, 200, 300, 400, 500})
        for (int factor : {1, 2, 4, 6, 8, 10}) {
            auto config = original;
            config.candidates = grid_candidates(ef, factor);
            config.search = "{\"hgraph\":{\"ef_search\":" + std::to_string(ef) +
                            ",\"factor\":" + std::to_string(factor) + "}}";
            std::cerr << "grid " << config.search << " candidates " << config.candidates
                      << std::endl;
            for (int n : {32, 48, 60, 72, 84, 96}) {
                std::atomic<int> ready{0};
                std::atomic<bool> go{false};
                C::time_point begin;
                std::vector<C::time_point> exits(n), captured(data.queries);
                std::vector<int64_t> found(data.queries * 100);
                std::atomic<bool> first{false};
                const int duration_s = 15;
                struct Sample {
                    C::time_point finish;
                    double ms;
                    bool ok;
                };
                std::vector<std::vector<Sample>> samples(n);
                std::vector<std::future<void>> jobs;
                for (int i = 0; i < n; ++i)
                    jobs.emplace_back(std::async(std::launch::async, [&, i] {
                        pin(false);
                        auto& v = samples[i];
                        v.reserve(rate * 30);
                        ++ready;
                        while (!go.load()) std::this_thread::sleep_for(microseconds(100));
                        int validation = i;
                        for (int j = 0; !first.load(); ++j) {
                            const auto due =
                                begin + nanoseconds((int64_t(j) * n + i) * 2400000LL / n);
                            if (due >= begin + seconds(duration_s))
                                break;
                            if (C::now() < due)
                                std::this_thread::sleep_until(due);
                            if (C::now() >= begin + seconds(duration_s))
                                break;
                            const bool capture =
                                validation < 6000 && C::now() >= begin + seconds(5);
                            const auto row = capture ? (validation * 37LL) % data.queries
                                                     : (i * 997LL + j * 37LL) % data.queries;
                            auto query = Dataset::Make();
                            query->NumElements(1)
                                ->Dim(data.dim)
                                ->Float32Vectors(&data.query[row * data.dim])
                                ->Owner(false);
                            SearchRequest request;
                            request.query_ = query;
                            request.topk_ = config.top;
                            request.params_str_ = config.search;
                            if (ali)
                                request.rerank_ =
                                    disk.MakeRerank(query, metric_for(config), config.candidates);
                            uint64_t scored = 0;
                            if (ali && capture) {
                                auto score = std::move(request.rerank_.score);
                                request.rerank_.score =
                                    [score = std::move(score), &scored](
                                        const int64_t* ids, uint64_t count, float* distances) {
                                        score(ids, count, distances);
                                        scored += count;
                                    };
                            }
                            auto a = C::now();
                            auto answer = index->SearchWithRequest(request);
                            auto b = C::now();
                            if (capture && answer.has_value() && answer.value()->GetDim() == 100) {
                                require(!ali || scored == config.candidates,
                                        "unexpected rerank count");
                                std::copy_n(
                                    answer.value()->GetIds(), 100, found.data() + 100 * row);
                                captured[row] = b;
                                validation += n;
                            }
                            v.push_back(
                                {b,
                                 duration<double, std::milli>(b - a).count(),
                                 answer.has_value() && answer.value()->GetDim() == config.top});
                        }
                        exits[i] = C::now();
                        first.store(true);
                    }));
                while (ready < n) {
                    for (auto& job : jobs)
                        if (job.wait_for(seconds(0)) == std::future_status::ready)
                            job.get();
                    std::this_thread::sleep_for(milliseconds(1));
                }
                pin(true);
                begin = C::now() + milliseconds(100);
                go = true;
                std::this_thread::sleep_until(begin + seconds(5));
                const auto a = begin + seconds(5);
                auto a0 = C::now();
                auto start =
                    duration_cast<milliseconds>(system_clock::now().time_since_epoch() - (a0 - a))
                        .count();
                double c = cpu();
                std::this_thread::sleep_until(begin + seconds(duration_s));
                while (!first.load()) std::this_thread::yield();
                auto b0 = C::now();
                double used = cpu() - c;
                for (auto& job : jobs) job.get();
                auto first_it = std::min_element(exits.begin(), exits.end());
                auto b = *first_it;
                double secs = duration<double>(b - a).count();
                std::vector<double> times;
                int errors = 0;
                std::vector<int> buckets(int(std::ceil(secs)));
                for (auto& v : samples)
                    for (auto& x : v)
                        if (x.finish >= a && x.finish < b) {
                            if (!x.ok) {
                                ++errors;
                                continue;
                            }
                            times.push_back(x.ms);
                            ++buckets[std::min(int(buckets.size()) - 1,
                                               int(duration_cast<seconds>(x.finish - a).count()))];
                        }
                require(!times.empty(), "no completions");
                uint64_t hits = 0, total = 0, checked = 0;
                for (size_t row = 0; row < 6000; ++row)
                    if (captured[row] >= a && captured[row] < b) {
                        const auto* ids = truth_ids.data() + row * 100;
                        const auto count = truth_counts[row];
                        std::unordered_set<int64_t> truth(ids, ids + count);
                        for (int k = 0; k < 100; ++k) hits += truth.erase(found[row * 100 + k]);
                        total += count;
                        ++checked;
                    }
                require(checked == 6000 && total == 600000, "incomplete recall sample");
                std::sort(times.begin(), times.end());
                out << std::setprecision(12) << ef << ',' << factor << ',' << config.candidates
                    << ',' << n << ',' << rate << ',' << n * rate << ',' << start << ','
                    << start + llround(secs * 1000) << ',' << secs << ',' << times.size() << ','
                    << times.size() / secs << ','
                    << std::accumulate(times.begin(), times.end(), 0.) / times.size() << ','
                    << times[(99 * times.size() + 99) / 100 - 1] << ',' << used / secs << ','
                    << errors << ',' << *std::min_element(buckets.begin(), buckets.end()) << ','
                    << *std::max_element(buckets.begin(), buckets.end()) << ',';
                for (auto x : buckets) out << x << ';';
                out << ',' << (first_it - exits.begin()) << ','
                    << duration_cast<nanoseconds>(b.time_since_epoch()).count() << ','
                    << duration_cast<nanoseconds>(begin.time_since_epoch()).count() << ','
                    << duration_cast<microseconds>(a0 - a).count() << ','
                    << duration_cast<microseconds>(b0 - b).count() << ','
                    << times[(999 * times.size() + 999) / 1000 - 1] << ',' << hits << ',' << total
                    << ',' << 100.0 * hits / total << ',' << checked << std::endl;
                require(!errors, "invalid search");
                pin(false);
            }
        }
}

void
run_deadline_grid(const Data& data,
                  const IndexPtr& index,
                  const DiskScorer& disk,
                  const Config& config,
                  std::ostream& output) {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    require(sched_getaffinity(0, sizeof(allowed), &allowed) == 0, "cannot read container CPU mask");
    // Query workers inherit the whole search CPU pool. The producer pins itself separately.
    const auto original = allowed;
    CPU_CLR(1, &allowed);
    CPU_CLR(129, &allowed);
    CPU_CLR(64, &allowed);
    require(sched_setaffinity(0, sizeof(allowed), &allowed) == 0,
            "cannot isolate the query CPU pool from the producer");

    output << std::fixed << std::setprecision(6)
           << "repeat,target_qps,workers,seconds,start_epoch_ms,submitted,completed,"
              "succeeded_in_window,succeeded_from_submitted,queue_timeouts,search_timeouts,errors,"
              "submitted_after_window,submitted_qps,completed_qps,deadline_success_qps,success_pct,"
              "e2e_mean_ms,e2e_p50_ms,e2e_p95_ms,e2e_p99_ms,e2e_p999_ms,"
              "search_mean_ms,search_p50_ms,search_p95_ms,search_p99_ms,search_p999_ms,completed_"
              "1s,wait_avg,wait_p50,wait_p95,wait_p99,wait_p999,exec_avg,exec_p50,exec_p95,exec_"
              "p99,exec_p999,total_avg,total_p50,total_p95,total_p99,total_p999\n";
    for (int round = 1; round <= 2; ++round) {
        auto rates = config.pressure_qps_steps;
        if (round == 2)
            std::reverse(rates.begin(), rates.end());
        for (auto rate : rates) {
            output << round << ',';
            run_deadline_rate(data, index, disk, config, rate, output);
        }
    }
    require(sched_setaffinity(0, sizeof(original), &original) == 0, "cannot restore CPU pool");
}

void
run_pressure(const Config& config,
             const Data& data,
             const IndexPtr& index,
             const DiskScorer& disk,
             const std::vector<int64_t>& truth_ids,
             const std::vector<uint32_t>& truth_counts,
             const std::vector<std::vector<int64_t>>& rerank_candidates,
             uint32_t truth_width,
             bool use_disk,
             std::ostream& out) {
    ScoreGate sdk_gate(config.sdk_callback_concurrency);
    const auto* statistics = std::getenv("CONSE_BENCH_QUERY_STATS");
    const bool log_query_id = statistics && std::string_view(statistics) == "1";
    const bool query_statistics = use_disk && log_query_id;
    const bool pareto_grid = std::getenv("CONSE_BENCH_PARETO_POINTS") != nullptr;
    const auto* ingress = std::getenv("CONSE_BENCH_ASYNC_INGRESS");
    const bool async_ingress = ingress && std::string_view(ingress) == "1";
    require(!async_ingress || config.max_dispatch_lag_us == 0,
            "async ingress requires all accepted queries to execute");
    std::mutex error_gate;
    std::string first_error;
    const auto replay = [&](uint32_t seconds, bool measure, uint32_t rate) {
        const uint64_t count = uint64_t(rate) * seconds;
        std::vector<PressureSample> samples(count);
        constexpr uint64_t ns_per_second = 1000000000;
        const auto start = Clock::now() + std::chrono::milliseconds(200);
        constexpr uint64_t ticks_per_second = 1000;
        const auto tick_of = [&](uint64_t seq) {
            return ((seq + 1) * ticks_per_second - 1) / rate;
        };
        const auto due_at = [&](uint64_t seq) {
            if (async_ingress) {
                return start + std::chrono::milliseconds(tick_of(seq));
            }
            return start + std::chrono::nanoseconds(seq * ns_per_second / rate);
        };
        // Each published sequence number identifies one accepted query. The
        // executor for that number is fixed before submission.
        const auto tick_count = uint64_t(seconds) * ticks_per_second;
        std::vector<Clock::time_point> accepted_at(async_ingress ? tick_count : 0);
        std::atomic<uint64_t> accepted_until{0};
        std::mutex ingress_mutex;
        std::condition_variable ingress_ready;
        bool ingress_failed = false;
        const auto publish_batches = [&] {
            try {
                cpu_set_t cpus;
                CPU_ZERO(&cpus);
                CPU_SET(2, &cpus);
                require(pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus) == 0,
                        "cannot bind async ingress producer to CPU 2");
                uint64_t published = 0;
                for (uint64_t tick = 0; tick < tick_count; ++tick) {
                    const auto end = (tick + 1) * rate / ticks_per_second;
                    if (end == published) {
                        continue;
                    }
                    std::this_thread::sleep_until(start + std::chrono::milliseconds(tick));
                    {
                        std::lock_guard lock(ingress_mutex);
                        accepted_at[tick] = Clock::now();
                        accepted_until.store(end, std::memory_order_release);
                    }
                    ingress_ready.notify_all();
                    published = end;
                }
            } catch (...) {
                {
                    std::lock_guard lock(ingress_mutex);
                    ingress_failed = true;
                }
                ingress_ready.notify_all();
                throw;
            }
        };
#ifdef CONSE_BENCH_SPDK_TRACE
        std::future<void> live_iops;
        if (measure && use_disk && std::getenv("CONSE_CQ_LIVE_CSV")) {
            const auto start_ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch())
                    .count();
            live_iops =
                std::async(std::launch::async, conse_bench_cq_live, rate, seconds, start_ns);
        }
#endif
        if (measure) {
            const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count() +
                                  200;
            std::cerr << "Pressure window: qps=" << rate << " start_epoch_ms=" << epoch_ms
                      << " seconds=" << seconds << '\n';
        }
        // All executors share the same preloaded index and query corpus.
        std::future<void> producer;
        if (async_ingress) {
            producer = std::async(std::launch::async, publish_batches);
        }
        const auto worker = [&](uint32_t lane) {
            pin_query_worker();
            std::vector<float> replay_scores(rerank_candidates.empty() ? 0 : config.candidates);
            for (uint64_t seq = lane; seq < count; seq += config.pressure_workers) {
                const auto due = due_at(seq);
                auto& sample = samples[seq];
                if (async_ingress) {
                    if (accepted_until.load(std::memory_order_acquire) <= seq) {
                        std::unique_lock lock(ingress_mutex);
                        ingress_ready.wait(lock, [&] {
                            return ingress_failed ||
                                   accepted_until.load(std::memory_order_acquire) > seq;
                        });
                        if (ingress_failed) {
                            return;
                        }
                    }
                    sample.accepted_us = micros(start, accepted_at[tick_of(seq)]);
                } else if (Clock::now() < due) {
                    std::this_thread::sleep_until(due);
                }
                const auto begin = Clock::now();
                sample.offered_us = micros(start, begin);
                sample.start_us = std::chrono::duration<double, std::micro>(begin - due).count();
                if (config.max_dispatch_lag_us && sample.start_us > config.max_dispatch_lag_us) {
                    sample.dropped = true;
                    continue;
                }
                try {
                    const auto row = seq % data.queries;
                    const auto query = Dataset::Make();
                    query->NumElements(1)
                        ->Dim(data.dim)
                        ->Float32Vectors(&data.query[row * data.dim])
                        ->Owner(false);
                    if (!config.hierarchy.empty()) {
                        query->Paths(config.hierarchy, &data.query_paths[row]);
                    }
                    SearchRequest request;
                    request.query_ = query;
                    request.topk_ = config.top;
                    request.params_str_ = config.search;
                    Clock::time_point first_score_entry;
                    Clock::time_point last_score_exit;
                    if (use_disk) {
                        request.rerank_ =
                            disk.MakeRerank(query,
                                            metric_for(config),
                                            config.candidates,
                                            query_statistics ? &sample.sdk_query_id : nullptr);
                        auto score = std::move(request.rerank_.score);
                        request.rerank_.score = [&, score = std::move(score)](const int64_t* labels,
                                                                              uint64_t size,
                                                                              float* distances) {
                            const auto waiting = Clock::now();
                            if (sample.sdk_calls == 0) {
                                first_score_entry = waiting;
                            }
                            std::lock_guard lock(sdk_gate);
                            const auto acquired = Clock::now();
                            sample.sdk_wait_us += micros(waiting, acquired);
                            score(labels, size, distances);
                            last_score_exit = Clock::now();
                            sample.sdk_us += micros(acquired, last_score_exit);
                            ++sample.sdk_calls;
                            sample.sdk_candidates += size;
                        };
                    }
                    if (!rerank_candidates.empty()) {
                        const auto& labels = rerank_candidates[row];
                        request.rerank_.score(labels.data(), labels.size(), replay_scores.data());
                        request.rerank_.score = nullptr;
                        const auto done = Clock::now();
                        sample.success = true;
                        sample.completed_us =
                            std::chrono::duration<double, std::micro>(done - start).count();
                        sample.latency_us =
                            std::chrono::duration<double, std::micro>(done - due).count();
                        continue;
                    }
                    const auto search_start = Clock::now();
                    sample.search_started_us = micros(start, search_start);
                    const auto result = index->SearchWithRequest(request);
                    sample.search_us = micros(search_start, Clock::now());
                    if (use_disk) {
                        request.rerank_.score = nullptr;
                    }
                    const auto done = Clock::now();
                    if (sample.sdk_calls != 0) {
                        sample.query_setup_us = micros(begin, search_start);
                        sample.graph_route_us = micros(search_start, first_score_entry);
                        sample.rerank_wall_us = micros(first_score_entry, last_score_exit);
                        sample.rank_finalize_us = micros(last_score_exit, done);
                    }
                    require(result.has_value(), result.has_value() ? "" : result.error().message);
                    const auto& retrieved = result.value();
                    if (measure && pareto_grid) {
                        sample.scored_vectors =
                            use_disk ? sample.sdk_candidates : native_reorder_distances(retrieved);
                    }
                    sample.results = retrieved->GetDim();
                    require(!use_disk || sample.results == 0 || sample.sdk_calls > 0,
                            "native search returned results without calling the SDK");
                    require(
                        sample.results <= config.top && sample.sdk_candidates <= config.candidates,
                        "native candidate budget exceeded");
                    if (measure) {
                        sample.hits = hits_against_groundtruth(
                            retrieved, &truth_ids[row * truth_width], truth_counts[row]);
                    }
                    sample.success = true;
                    sample.completed_us =
                        std::chrono::duration<double, std::micro>(done - start).count();
                    sample.latency_us =
                        std::chrono::duration<double, std::micro>(done - due).count();
                } catch (const std::exception& error) {
                    std::lock_guard lock(error_gate);
                    if (first_error.empty()) {
                        first_error = error.what();
                    }
                }
            }
        };
        if (config.pressure_workers == 1) {
            worker(0);
        } else {
            std::vector<std::future<void>> workers;
            workers.reserve(config.pressure_workers);
            for (uint32_t lane = 0; lane < config.pressure_workers; ++lane) {
                workers.emplace_back(std::async(std::launch::async, worker, lane));
            }
            for (auto& task : workers) {
                task.get();
            }
        }
        if (producer.valid()) {
            producer.get();
        }
#ifdef CONSE_BENCH_SPDK_TRACE
        if (live_iops.valid())
            live_iops.get();
#endif
        return samples;
    };
    const auto backend = use_disk ? "conse" : "cpu";
    std::cerr << "Warming up " << backend << " at " << config.target_qps << " QPS\n";
    if (pareto_grid) {
        const auto full_rate = config.target_qps;
        const auto tuned_warm_rate = std::min(2000U, full_rate);
        replay(std::min(2U, config.pressure_seconds), false, tuned_warm_rate);
    } else {
        replay(std::min(5U, config.pressure_seconds), false, config.target_qps);
    }
    if (!first_error.empty()) {
        std::cerr << backend << " warmup error: " << first_error << '\n';
        first_error.clear();
    }
    std::cerr << "Measuring " << backend << " at " << config.target_qps << " QPS for "
              << config.pressure_seconds << " seconds with " << config.pressure_workers
              << " workers\n";
    const auto samples = replay(config.pressure_seconds, true, config.target_qps);
#ifdef CONSE_BENCH_SPDK_TRACE
    if (use_disk)
        conse_bench_flush_trace();
#endif
    for (size_t seq = 0; seq < samples.size(); ++seq) {
        const auto& sample = samples[seq];
        const auto row = seq % data.queries;
        out << backend << ',' << seq << ',' << row << ',' << sample.success << ','
            << sample.start_us << ',' << sample.completed_us << ',' << sample.latency_us << ','
            << sample.results << ',' << (rerank_candidates.empty() ? truth_counts[row] : 0) << ','
            << sample.hits << ',' << sample.sdk_calls << ',' << sample.sdk_candidates << ','
            << sample.sdk_wait_us << ',' << sample.sdk_us;
        if (sample.success && sample.sdk_calls != 0 && rerank_candidates.empty()) {
            out << ',' << sample.query_setup_us << ',' << sample.graph_route_us << ','
                << sample.rerank_wall_us << ',' << sample.rank_finalize_us;
        } else {
            out << ",,,,";
        }
        if (config.max_dispatch_lag_us) {
            out << ',' << sample.dropped;
        }
        if (log_query_id) {
            out << ',' << sample.sdk_query_id;
        }
        out << ',' << sample.offered_us << ',' << sample.queue_full << ',' << sample.search_us
            << ',' << sample.search_started_us << ',' << sample.accepted_us << ','
            << sample.scored_vectors << '\n';
    }
    out.flush();
    require(out.good(), "cannot finish writing pressure benchmark records");
    if (!first_error.empty()) {
        std::cerr << backend << " measurement error: " << first_error << '\n';
    }
}

void
native_search(const Config& config,
              const IndexPtr& index,
              const DiskScorer& disk,
              const DatasetPtr& query,
              uint64_t row,
              std::ostream* out,
              const int64_t* truth,
              uint32_t truth_count) {
    SearchRequest cpu_request;
    cpu_request.query_ = query;
    cpu_request.topk_ = config.top;
    cpu_request.params_str_ = config.search;

    SearchRequest conse_request = cpu_request;
    uint64_t calls = 0;
    uint64_t scored = 0;
    double sdk_elapsed = 0;
    double bind_us = 0;
    if (config.backend != "cpu") {
        const auto bind_start = Clock::now();
        conse_request.rerank_ = disk.MakeRerank(query, metric_for(config), config.candidates);
        auto sdk_score = std::move(conse_request.rerank_.score);
        conse_request.rerank_.score = [&, sdk_score = std::move(sdk_score)](
                                          const int64_t* labels, uint64_t count, float* distances) {
            const auto start = Clock::now();
            sdk_score(labels, count, distances);
            sdk_elapsed += micros(start);
            ++calls;
            scored += count;
        };
        bind_us = micros(bind_start);
    }

    const auto measured_search = [&](const SearchRequest& request, double& elapsed) {
        const auto start = Clock::now();
        const auto result = index->SearchWithRequest(request);
        elapsed = micros(start);
        require(result.has_value(), result.has_value() ? "" : result.error().message);
        return result.value();
    };
    DatasetPtr cpu, conse;
    double cpu_us = 0;
    double conse_us = 0;
    // Alternate the first backend to limit order-dependent cache effects.
    if (config.backend == "compare" && row % 2 != 0) {
        conse = measured_search(conse_request, conse_us);
        cpu = measured_search(cpu_request, cpu_us);
    } else {
        if (config.backend != "conse") {
            cpu = measured_search(cpu_request, cpu_us);
        }
        if (config.backend != "cpu") {
            conse = measured_search(conse_request, conse_us);
        }
    }
    if (!out) {
        return;
    }

    *out << row << ',';
    if (cpu) {
        *out << cpu_us << ',' << cpu->GetDim();
    } else {
        *out << ',';
    }
    *out << ',';
    if (!conse) {
        *out << ",,,,,,,,,";
        if (truth) {
            *out << truth_count << ',' << hits_against_groundtruth(cpu, truth, truth_count);
        } else {
            *out << ',';
        }
        *out << ",\n";
        return;
    }

    const auto count = conse->GetDim();
    require(count == 0 || calls > 0, "native search returned results without calling the SDK");
    require(count <= config.top && scored <= config.candidates, "native candidate budget exceeded");
    double error = 0;
    if (count > 0) {
        const auto* returned = conse->GetDistances();
        const auto exact =
            index->CalcDistancesById(query->GetFloat32Vectors(), conse->GetIds(), count, true);
        require(exact.has_value(), exact.has_value() ? "" : exact.error().message);
        const float* expected = exact.value()->GetDistances();
        for (int64_t i = 0; i < count; ++i) {
            const double difference = std::fabs(static_cast<double>(returned[i]) - expected[i]);
            require(std::isfinite(difference) && difference <= 2e-4 + 1e-5 * std::fabs(expected[i]),
                    "native SDK search returned a score differing from CPU");
            require(i == 0 || returned[i - 1] <= returned[i], "native scores are not sorted");
            error = std::max(error, difference);
        }
    }

    *out << conse_us << ',' << count << ',' << calls << ',' << scored << ',' << sdk_elapsed << ','
         << error << ',' << bind_us << ',';
    if (cpu) {
        std::unordered_set<int64_t> cpu_labels;
        for (int64_t i = 0; i < cpu->GetDim(); ++i) {
            cpu_labels.insert(cpu->GetIds()[i]);
        }
        uint64_t overlap = 0;
        bool same_order = cpu->GetDim() == count;
        for (int64_t i = 0; i < count; ++i) {
            const auto label = conse->GetIds()[i];
            overlap += cpu_labels.count(label);
            same_order = same_order && label == cpu->GetIds()[i];
        }
        *out << overlap << ',' << static_cast<int>(same_order);
    } else {
        *out << ',';
    }
    *out << ',';
    if (truth) {
        *out << truth_count << ',';
        if (cpu) {
            *out << hits_against_groundtruth(cpu, truth, truth_count);
        }
        *out << ',' << hits_against_groundtruth(conse, truth, truth_count);
    } else {
        *out << ",,";
    }
    *out << '\n';
}

void
run(const fs::path& data_dir,
    const fs::path& config_dir,
    const fs::path& result,
    const std::string& db_name) {
    const auto config = load_config(config_dir);
    if (std::getenv("CONSE_BENCH_4K_DIRECT_IO")) {
        vsag::Options::Instance().set_direct_IO_object_align_bit(12);
        std::cerr << "Benchmark direct I/O alignment: 4096 bytes\n";
    }
    const bool groundtruth_replay = config.workload == "groundtruth_replay";
    const bool rerank_replay = config.workload == "rerank_replay";
    const bool pressure = config.workload == "open_loop" || rerank_replay;
    auto data = load_data(data_dir, !groundtruth_replay && !config.hierarchy.empty());
    require(config.candidates <= data.rows, "candidate count exceeds dataset rows");
    auto base = Dataset::Make();
    base->NumElements(data.rows)
        ->Dim(data.dim)
        ->Ids(data.labels.data())
        ->Float32Vectors(data.base.data())
        ->Owner(false);
    if (!groundtruth_replay && !config.hierarchy.empty()) {
        base->Paths(config.hierarchy, data.base_paths.data());
    }
    const auto index_name = groundtruth_replay ? "brute_force" : config.index;
    const std::string build = groundtruth_replay
                                  ? "{\"dtype\":\"float32\",\"metric_type\":\"" + config.metric +
                                        "\",\"dim\":" + std::to_string(data.dim) + "}"
                                  : config.build;
    const auto created = Factory::CreateIndex(index_name, build);
    require(created.has_value(), created.has_value() ? "" : created.error().message);
    const auto index = created.value();
    const auto snapshot = config_dir / "index.snapshot";
    if (pressure) {
        std::ifstream saved(snapshot, std::ios::binary);
        require(saved.is_open(), "missing index.snapshot; run build_snapshot first");
        const auto loaded = index->Deserialize(saved);
        require(loaded.has_value(), loaded.has_value() ? "" : loaded.error().message);
        require(index->GetNumElements() == data.rows, "snapshot row count differs from the corpus");
        std::cerr << "Loaded " << index_name << " snapshot on " << data.rows << " rows\n";
    } else {
        std::cerr << "Building " << index_name << " on " << data.rows << " FP32 rows" << std::endl;
        const auto built = index->Build(base);
        std::cerr << "Index build returned" << std::endl;
        require(built.has_value(), built.has_value() ? "" : built.error().message);
        require(built.value().empty() && index->GetNumElements() == data.rows,
                "VSAG did not build all input rows");
    }
    if (config.workload == "build_snapshot") {
        const auto pending = snapshot.string() + ".pending";
        std::ofstream saved(pending, std::ios::binary);
        require(saved.is_open(), "cannot open index snapshot for writing");
        const auto serialized = index->Serialize(saved);
        require(serialized.has_value(), serialized.has_value() ? "" : serialized.error().message);
        saved.close();
        require(saved.good(), "failed to write index snapshot");
        fs::rename(pending, snapshot);
        std::cout << "PASS: built " << snapshot << '\n';
        return;
    }

    std::ofstream out(result);
    require(out.is_open(), "cannot open output CSV");
    std::vector<int64_t> truth_ids;
    std::vector<uint32_t> truth_counts;
    constexpr uint32_t kTruthWidth = 100;
    if (fs::exists(data_dir / "groundtruth.ids.i64") ||
        fs::exists(data_dir / "groundtruth.counts.u32")) {
        truth_ids =
            load_binary<int64_t>(data_dir / "groundtruth.ids.i64", data.queries * kTruthWidth);
        truth_counts = load_binary<uint32_t>(data_dir / "groundtruth.counts.u32", data.queries);
        for (auto count : truth_counts) {
            require(count <= kTruthWidth, "invalid ground truth count");
        }
    }

    require((!groundtruth_replay && config.workload != "open_loop") || !truth_ids.empty(),
            "selected workload requires validated embedded ground truth");
    const auto rerank_candidates = rerank_replay ? capture_rerank_candidates(config, data, index)
                                                 : std::vector<std::vector<int64_t>>{};
    DiskScorer disk;
    if (config.backend != "cpu") {
        require(!db_name.empty(), "provide a new temporary database name for CoNSE");
        disk.Open(db_name, data);
        std::cerr << "Temporary CoNSE database: " << db_name << '\n';
    }
    if (pressure && std::getenv("CONSE_BENCH_OPEN_DEADLINE")) {
        cpu_set_t q;
        CPU_ZERO(&q);
        for (int i = 1; i <= 60; i++) CPU_SET(i, &q);
        if (config.backend == "conse") {
            CPU_CLR(1, &q);
            CPU_CLR(60, &q);
            CPU_SET(61, &q);
        }
        require(sched_setaffinity(0, sizeof(q), &q) == 0, "validation mask");
        const auto status = index->SetImmutable();
        require(status.has_value(), status.has_value() ? "" : status.error().message);
        std::cerr << "SetImmutable succeeded" << std::endl;
        require(data.queries == 6000 && config.top == 100, "unexpected dataset");
        std::vector<int64_t> ids(data.queries * config.top);
        std::vector<float> distances(ids.size());
        std::vector<std::future<uint64_t>> checks;
        for (uint32_t lane = 0; lane < config.pressure_workers; ++lane) {
            checks.emplace_back(std::async(std::launch::async, [&, lane] {
                uint64_t hits = 0;
                for (uint32_t row = lane; row < data.queries; row += config.pressure_workers) {
                    const auto query = Dataset::Make();
                    query->NumElements(1)
                        ->Dim(data.dim)
                        ->Float32Vectors(&data.query[row * data.dim])
                        ->Owner(false);
                    SearchRequest request;
                    request.query_ = query;
                    request.topk_ = config.top;
                    request.params_str_ = config.search;
                    if (config.backend == "conse")
                        request.rerank_ =
                            disk.MakeRerank(query, metric_for(config), config.candidates);
                    auto answer = index->SearchWithRequest(request);
                    require(answer.has_value() && answer.value()->GetDim() == config.top,
                            "invalid validation result");
                    auto a = answer.value();
                    std::copy_n(a->GetIds(), config.top, ids.begin() + row * config.top);
                    std::copy_n(
                        a->GetDistances(), config.top, distances.begin() + row * config.top);
                    hits += hits_against_groundtruth(
                        a, &truth_ids[row * kTruthWidth], truth_counts[row]);
                }
                return hits;
            }));
        }
        uint64_t hits = 0, total = 0;
        for (auto& t : checks) hits += t.get();
        for (auto n : truth_counts) total += n;
        std::ofstream audit(result.string() + ".audit", std::ios::binary);
        audit.write(reinterpret_cast<const char*>(ids.data()), ids.size() * sizeof(int64_t));
        audit.write(reinterpret_cast<const char*>(distances.data()),
                    distances.size() * sizeof(float));
        audit.close();
        require(audit.good(), "cannot write validation");
        std::cerr << "verified hits=" << hits << " truth=" << total << std::endl;
        fixed_grid(data, index, disk, config, out, truth_ids, truth_counts);
        if (config.backend != "cpu")
            disk.Close();
        return;
    }
    if (pressure) {
        const auto measure_rate = [&](const Config& stage, std::ostream& records) {
            records << std::fixed << std::setprecision(3);
            records << "backend,sequence,query_row,success,queue_us,completed_us,latency_us,"
                       "results,gt_count,gt_hits,sdk_calls,sdk_candidates,sdk_wait_us,sdk_us,"
                       "query_setup_us,graph_route_us,rerank_wall_us,rank_finalize_us";
            if (stage.max_dispatch_lag_us) {
                records << ",dropped";
            }
            if (const auto* stats = std::getenv("CONSE_BENCH_QUERY_STATS");
                stats && std::string_view(stats) == "1") {
                records << ",sdk_query_id";
            }
            records << ",offered_us,queue_full,search_us,search_started_us,accepted_us,scored_"
                       "vectors\n";
            if (stage.backend != "conse") {
                run_pressure(stage,
                             data,
                             index,
                             disk,
                             truth_ids,
                             truth_counts,
                             rerank_candidates,
                             kTruthWidth,
                             false,
                             records);
            }
            if (stage.backend != "cpu") {
                run_pressure(stage,
                             data,
                             index,
                             disk,
                             truth_ids,
                             truth_counts,
                             rerank_candidates,
                             kTruthWidth,
                             true,
                             records);
            }
        };
        if (const auto* plan_path = std::getenv("CONSE_BENCH_PARETO_POINTS")) {
            require(config.workload == "open_loop" && !config.pressure_qps_steps.empty(),
                    "Pareto sweep requires open_loop with a QPS grid");
            std::ifstream points(plan_path);
            require(points.is_open(), "cannot open Pareto parameter plan");
            out.close();
            std::string name;
            std::string search_path;
            uint32_t candidates = 0;
            uint32_t preset_count = 0;
            while (points >> name >> candidates >> search_path) {
                require(config.top <= candidates && candidates <= config.candidates,
                        "invalid candidate count for Pareto stage");
                auto stage = config;
                stage.candidates = candidates;
                stage.search = read_text(search_path);
                ++preset_count;
                for (const auto rate : config.pressure_qps_steps) {
                    stage.target_qps = rate;
                    const auto full_pass_seconds = (data.queries + rate - 1) / rate;
                    stage.pressure_seconds = static_cast<uint32_t>(
                        std::max<uint64_t>(config.pressure_seconds, full_pass_seconds));
                    const auto file =
                        result.string() + "." + name + ".qps" + std::to_string(rate) + ".csv";
                    std::cerr << "Pareto point: " << name << " qps=" << rate
                              << " candidate_limit=" << candidates << '\n';
                    std::ofstream records(file);
                    require(records.is_open(), "cannot open Pareto step output");
                    measure_rate(stage, records);
                }
            }
            require(points.eof() && preset_count != 0, "invalid Pareto parameter plan");
        } else if (config.pressure_qps_steps.empty()) {
            measure_rate(config, out);
        } else {
            out.close();
            auto stage = config;
            for (const auto rate : config.pressure_qps_steps) {
                stage.target_qps = rate;
                if (std::getenv("CONSE_BENCH_FULL_QUERY_PASS")) {
                    const auto full_pass_seconds = (data.queries + rate - 1) / rate;
                    stage.pressure_seconds = static_cast<uint32_t>(
                        std::max<uint64_t>(config.pressure_seconds, full_pass_seconds));
                }
                std::ofstream records(result.string() + ".qps" + std::to_string(rate) + ".csv");
                require(records.is_open(), "cannot open pressure step output CSV");
                measure_rate(stage, records);
            }
        }
        if (config.backend != "cpu") {
            disk.Close();
        }
        std::cout << "Finished open-loop runs with " << data.rows << " base rows\n";
        return;
    }

    out << "workload,query_row,candidates,search_us,cpu_us,cpu_rank_us,"
           "map_us,conse_us,conse_rank_us,max_score_error,top_overlap\n";
    std::ofstream native(result.string() + ".native.csv");
    require(native.is_open(), "cannot open native scoring results");
    native << "query_row,cpu_search_us,cpu_results,conse_search_us,conse_results,"
              "sdk_calls,sdk_candidates,sdk_callback_us,max_score_error,conse_bind_us,"
              "top_overlap,identical_order,gt_count,cpu_gt_hits,conse_gt_hits\n";
    if (groundtruth_replay) {
        const auto replay = [&](uint64_t q) {
            const auto* start = &truth_ids[q * kTruthWidth];
            const std::vector<int64_t> labels(start, start + truth_counts[q]);
            return score(config, data, index, disk, q, labels, true);
        };
        for (uint64_t q = 0; q < std::min<uint64_t>(16, data.queries); ++q) {
            if (truth_counts[q]) {
                replay(q);
            }
        }
        for (uint64_t q = 0; q < data.queries; ++q) {
            if (truth_counts[q]) {
                emit(out, config, "groundtruth", q, truth_counts[q], 0, replay(q));
            }
        }
        out.flush();
        require(out.good(), "cannot finish writing benchmark records");
        if (config.backend != "cpu") {
            disk.Close();
        }
        std::cout << "PASS: embedded candidate scoring rows=" << data.rows
                  << " queries=" << data.queries << '\n';
        return;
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

    const auto make_query = [&](uint64_t q) {
        const auto query = Dataset::Make();
        query->NumElements(1)
            ->Dim(data.dim)
            ->Float32Vectors(&data.query[q * data.dim])
            ->Owner(false);
        if (!config.hierarchy.empty()) {
            query->Paths(config.hierarchy, &data.query_paths[q]);
        }
        return query;
    };
    for (uint64_t q = 0; q < std::min<uint64_t>(16, data.queries); ++q) {
        native_search(config, index, disk, make_query(q), q, nullptr, nullptr, 0);
    }
    for (uint64_t q = 0; q < data.queries; ++q) {
        const auto query = make_query(q);
        const auto* truth = truth_ids.empty() ? nullptr : &truth_ids[q * kTruthWidth];
        native_search(config, index, disk, query, q, &native, truth, truth ? truth_counts[q] : 0);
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
    native.flush();
    require(out.good() && native.good(), "cannot finish writing output CSV");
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
