"""Prepare a paired scoring run from a dense Vecbase benchmark case."""

import argparse
import hashlib
import json
import subprocess
import sys
from pathlib import Path

import h5py
import yaml


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("yaml", type=Path)
    parser.add_argument("case", help="case ID from the benchmark YAML")
    parser.add_argument("source", type=Path, help="local HDF5 from the benchmark dataset")
    parser.add_argument("output", type=Path)
    parser.add_argument("--score-backend", choices=("cpu", "conse", "compare"), default="cpu")
    parser.add_argument("--metric", choices=("l2", "ip"), help="required if HDF5 has no distance attribute")
    parser.add_argument("--query-set", help="specific case query set, for cases with multiple sets")
    parser.add_argument("--base-limit", type=int, default=0)
    parser.add_argument("--query-limit", type=int, default=0)
    parser.add_argument("--candidates", type=int, default=0, help="default: case topk")
    parser.add_argument("--random-requests", type=int, default=1000)
    parser.add_argument("--build-threads", type=int, default=8)
    args = parser.parse_args()
    if min(args.base_limit, args.query_limit, args.candidates) < 0:
        parser.error("limits and candidates must be nonnegative")
    if min(args.random_requests, args.build_threads) <= 0:
        parser.error("request and thread counts must be positive")

    config = yaml.safe_load(args.yaml.read_text())
    cases = [case for case in config.values() if isinstance(case, dict) and
             case.get("id") == args.case]
    if len(cases) != 1:
        parser.error("expected exactly one matching case ID")
    case = cases[0]
    if case.get("dataset") != "dense" or case.get("dtype") != "float32":
        parser.error("this adapter requires a dense FP32 benchmark case")
    index = case["index_name"]
    if index not in ("hgraph", "pyramid"):
        parser.error("this Vecbase YAML adapter currently handles HGraph and Pyramid")

    sets = case["query_set"]
    if isinstance(sets, str):
        sets = [sets]
    query_set = args.query_set or sets[0]
    if query_set not in sets:
        parser.error(f"choose one of the case query sets: {sets}")
    query_group = f"/queries/{query_set}"
    dataset = config["global"]["datasets"]["dense"]
    expected_sha = dataset["sha256"].lower()
    digest = hashlib.sha256()
    with args.source.open("rb") as stream:
        for block in iter(lambda: stream.read(8 * 1024 * 1024), b""):
            digest.update(block)
    if digest.hexdigest() != expected_sha:
        parser.error("input HDF5 SHA-256 differs from the selected Vecbase benchmark dataset")

    with h5py.File(args.source, "r") as source:
        dim = source["/train"].shape[1]
        metric = source.attrs.get("distance", args.metric)
        if isinstance(metric, bytes):
            metric = metric.decode("ascii")
        if metric not in ("l2", "ip"):
            parser.error("specify --metric l2 or ip when the HDF5 has no supported distance attribute")
        if args.metric and metric != args.metric:
            parser.error("--metric does not match the HDF5 distance attribute")
        if dim != dataset["dimension"]:
            parser.error("HDF5 dimension differs from the benchmark YAML")
        paths = "path" if f"{query_group}/path_offsets" in source else "paths"

    build_options = json.loads(case["create_params"])["index_params"]
    # Use exact FP32 on the CPU side, with no internal rerank before the compared phase.
    build_options.update(
        base_quantization_type="fp32",
        use_reorder=False,
        support_duplicate=False,
        build_thread_count=args.build_threads,
    )
    for key in ("precise_quantization_type", "rabitq_bits_per_dim_base"):
        build_options.pop(key, None)
    search = json.loads(case["search_params"])
    search.update(json.loads(case.get("query_params", "{}")))
    hierarchy = ""
    if index == "pyramid":
        hierarchies = build_options.get("hierarchies", [])
        if len(hierarchies) != 1 or not isinstance(hierarchies[0], str):
            parser.error("expected a single named Pyramid hierarchy in the Vecbase case")
        hierarchy = hierarchies[0]

    top = int(case["topk"])
    candidates = args.candidates or top
    if not top <= candidates <= 16000:
        parser.error("candidate count must be at least case topk and at most 16000")
    args.output.mkdir()
    data_dir = args.output / "data"
    command = [
        sys.executable, str(Path(__file__).with_name("export_hdf5.py")),
        str(args.source), str(data_dir), "--queries", f"{query_group}/vectors",
        "--base-limit", str(args.base_limit), "--query-limit", str(args.query_limit),
    ]
    if hierarchy:
        command += [
            "--base-path-group", "/base", "--query-path-group", query_group,
            "--query-path-prefix", paths,
        ]
    subprocess.run(command, check=True)
    (args.output / "scoring.conf").write_text(
        f"index={index}\nmetric={metric}\nscore_backend={args.score_backend}\n"
        f"hierarchy={hierarchy}\ncandidates={candidates}\ntop={top}\n"
        f"random_requests={args.random_requests}\n"
    )
    (args.output / "build.json").write_text(json.dumps(
        {"dtype": "float32", "dim": dim, "metric_type": metric, "index_param": build_options},
        indent=2,
    ) + "\n")
    (args.output / "search.json").write_text(json.dumps({index: search}, indent=2) + "\n")
    (args.output / "dataset.json").write_text(json.dumps(
        {"source_sha256": expected_sha, "case": args.case, "query_set": query_set},
        indent=2,
    ) + "\n")


if __name__ == "__main__":
    main()
