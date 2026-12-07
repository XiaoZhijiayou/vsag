"""Export aligned dense vectors from a vecbase-style HDF5 benchmark."""

import argparse
from pathlib import Path

import h5py
import numpy as np

CHUNK = 4096


def matrix(dataset, limit, output):
    if dataset.ndim != 2 or dataset.dtype.kind != "f" or dataset.dtype.itemsize != 4:
        raise ValueError(f"{dataset.name}: expected a dense FP32 matrix")
    rows = min(limit, len(dataset)) if limit else len(dataset)
    with output.open("wb") as stream:
        for first in range(0, rows, CHUNK):
            data = np.asarray(dataset[first : min(rows, first + CHUNK)], dtype="<f4")
            if not np.isfinite(data).all():
                raise ValueError(f"{dataset.name}: contains NaN or infinity")
            data.tofile(stream)
    return rows, dataset.shape[1]


def export_paths(group, prefix, rows, output):
    offsets = np.asarray(group[f"{prefix}_offsets"][: rows + 1])
    if offsets.ndim != 1 or len(offsets) != rows + 1 or offsets.dtype.kind not in "iu":
        raise ValueError(f"{group.name}: expected integer path offsets")
    data = group[f"{prefix}_data"]
    if (
        offsets[0] < 0
        or offsets[-1] > len(data)
        or np.any(offsets[1:] < offsets[:-1])
        or data.ndim != 1
        or data.dtype.itemsize != 1
    ):
        raise ValueError(f"{group.name}: invalid byte paths or offsets")
    with output.open("w", encoding="utf-8") as stream:
        for first in range(0, rows, CHUNK):
            end = min(rows, first + CHUNK)
            start_offset = int(offsets[first])
            raw = data[start_offset : int(offsets[end])].tobytes()
            for begin, finish in zip(offsets[first:end], offsets[first + 1 : end + 1]):
                path = raw[int(begin) - start_offset : int(finish) - start_offset]
                if b"\n" in path or b"\r" in path or b"\0" in path:
                    raise ValueError(f"{group.name}: path contains a record delimiter")
                stream.write(path.decode("utf-8") + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--base", default="/train")
    parser.add_argument("--ids", default="/base/ids")
    parser.add_argument("--queries", required=True, help="HDF5 query matrix path")
    parser.add_argument("--base-path-group", help="HDF5 group with paths_data and paths_offsets")
    parser.add_argument("--query-path-group", help="HDF5 group containing query paths")
    parser.add_argument("--query-path-prefix", default="path", help="query path dataset prefix")
    parser.add_argument("--base-limit", type=int, default=0, help="take this many initial rows")
    parser.add_argument("--query-limit", type=int, default=0, help="take this many initial rows")
    args = parser.parse_args()
    if min(args.base_limit, args.query_limit) < 0:
        parser.error("limits must be nonnegative")
    if bool(args.base_path_group) != bool(args.query_path_group):
        parser.error("both path groups are required when exporting paths")

    args.output.mkdir()
    with h5py.File(args.source, "r") as source:
        rows, dim = matrix(source[args.base], args.base_limit, args.output / "base.f32")
        queries, query_dim = matrix(
            source[args.queries], args.query_limit, args.output / "queries.f32"
        )
        if not rows or not queries or dim != query_dim or not 128 <= dim <= 8192 or dim % 64:
            raise ValueError("base and query shapes must match a CoNSE FP32 dimension")
        ids = source[args.ids]
        if ids.ndim != 1 or len(ids) != len(source[args.base]) or ids.dtype.kind not in "iu":
            raise ValueError("expected one integer document ID per base vector")
        values = ids[:rows]
        if values.min() < 0 or values.max() > np.iinfo(np.int64).max:
            raise ValueError("document IDs must be nonnegative signed 64-bit values")
        np.asarray(values, dtype="<i8").tofile(args.output / "ids.i64")
        if args.base_path_group:
            export_paths(source[args.base_path_group], "paths", rows, args.output / "base.paths")
            export_paths(
                source[args.query_path_group],
                args.query_path_prefix,
                queries,
                args.output / "queries.paths",
            )
    (args.output / "shape.txt").write_text(f"{rows} {queries} {dim}\n", encoding="ascii")
    print(f"rows={rows} queries={queries} dim={dim}")


if __name__ == "__main__":
    main()
