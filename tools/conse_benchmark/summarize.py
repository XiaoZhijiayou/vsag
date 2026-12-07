"""Summarize the paired per-request CSV emitted by the scoring benchmark."""

import argparse
import csv
import math
from collections import defaultdict
from pathlib import Path
from statistics import mean


def percentile(values, fraction):
    return sorted(values)[math.ceil(len(values) * fraction) - 1]


def timings(values):
    if not values:
        return ("", "", "")
    return (f"{mean(values):.3f}", f"{percentile(values, 0.50):.3f}",
            f"{percentile(values, 0.95):.3f}")


def summarize(source, out):
    grouped = defaultdict(list)
    empty = 0
    with source.open(newline="") as stream:
        for row in csv.DictReader(stream):
            if row["workload"] == "empty":
                empty += 1
                continue
            key = (row["workload"], row["candidates"] if row["workload"] == "random" else "varies")
            grouped[key].append(row)
    if not grouped:
        raise ValueError("no scored requests in the benchmark record")

    columns = [
        "workload", "batch", "requests", "scores", "empty_queries",
        "cpu_mean_us", "cpu_p50_us", "cpu_p95_us",
        "conse_mean_us", "conse_p50_us", "conse_p95_us", "conse_over_cpu_p50",
        "map_p50_us", "search_p50_us", "cpu_pipeline_p50_us", "conse_pipeline_p50_us",
        "max_score_error", "matched_top_labels",
    ]
    writer = csv.writer(out)
    writer.writerow(columns)
    for (workload, batch), rows in grouped.items():
        def values(field):
            return [float(row[field]) for row in rows if row[field]]

        cpu = timings(values("cpu_us"))
        conse = timings(values("conse_us"))
        ratio = f"{float(conse[1]) / float(cpu[1]):.2f}" if cpu[1] and conse[1] else ""
        cpu_end_to_end = []
        conse_end_to_end = []
        if workload == "ann":
            for row in rows:
                if row["cpu_us"]:
                    cpu_end_to_end.append(sum(float(row[k]) for k in (
                        "search_us", "cpu_us", "cpu_rank_us",
                    )))
                if row["conse_us"]:
                    conse_end_to_end.append(sum(float(row[k]) for k in (
                        "search_us", "map_us", "conse_us", "conse_rank_us",
                    )))
        errors = values("max_score_error")
        overlap = values("top_overlap")
        writer.writerow([
            workload, batch, len(rows), sum(int(row["candidates"]) for row in rows),
            empty if workload == "ann" else 0, *cpu, *conse, ratio,
            timings(values("map_us"))[1], timings(values("search_us"))[1],
            timings(cpu_end_to_end)[1], timings(conse_end_to_end)[1],
            f"{max(errors):.9g}" if errors else "",
            int(sum(overlap)) if workload == "ann" and overlap else "",
        ])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    with args.output.open("w", newline="") as out:
        summarize(args.source, out)


if __name__ == "__main__":
    main()
