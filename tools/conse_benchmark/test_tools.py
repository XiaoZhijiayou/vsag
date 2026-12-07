"""Tests for the HDF5 adapter and scoring report."""

import csv
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import h5py
import numpy as np
import yaml

from summarize import summarize


class ScoringToolsTest(unittest.TestCase):
    def test_pyramid_adapter_keeps_source_ids_and_paths(self):
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            source = root / "data.hdf5"
            with h5py.File(source, "w") as hdf5:
                hdf5["train"] = np.zeros((4, 128), np.float32)
                hdf5["base/ids"] = [101, 205, 309, 403]
                hdf5["base/paths_data"] = np.frombuffer(b"/a/a/b/c", dtype=np.uint8)
                hdf5["base/paths_offsets"] = [0, 2, 4, 6, 8]
                hdf5["queries/pyramid_path/vectors"] = np.zeros((1, 128), np.float32)
                hdf5["queries/pyramid_path/path_data"] = np.frombuffer(b"/a", dtype=np.uint8)
                hdf5["queries/pyramid_path/path_offsets"] = [0, 2]

            config = root / "case.yml"
            config.write_text(yaml.safe_dump({
                "global": {"datasets": {"dense": {
                    "sha256": hashlib.sha256(source.read_bytes()).hexdigest(),
                    "dimension": 128,
                }}},
                "PYRAMID": {
                    "id": "pyramid",
                    "dataset": "dense",
                    "dtype": "float32",
                    "index_name": "pyramid",
                    "query_set": ["pyramid_path"],
                    "topk": 2,
                    "create_params": json.dumps({
                        "index_params": {"hierarchies": ["documents"], "use_reorder": True},
                    }),
                    "search_params": '{"ef_search": 32}',
                },
            }))
            output = root / "output"
            script = Path(__file__).with_name("prepare_vecbase.py")
            subprocess.run([
                sys.executable, str(script), str(config), "pyramid", str(source), str(output),
                "--score-backend", "conse", "--metric", "ip", "--base-limit", "3",
            ], check=True, capture_output=True)
            data = output / "data"
            self.assertEqual((data / "shape.txt").read_text(), "3 1 128\n")
            self.assertEqual((data / "base.paths").read_text(), "/a\n/a\n/b\n")
            self.assertEqual((data / "queries.paths").read_text(), "/a\n")
            self.assertEqual(np.fromfile(data / "ids.i64", dtype="<i8").tolist(), [101, 205, 309])
            self.assertIn("score_backend=conse\n", (output / "scoring.conf").read_text())
            options = json.loads((output / "build.json").read_text())["index_param"]
            self.assertEqual(options["base_quantization_type"], "fp32")
            self.assertFalse(options["use_reorder"])

    def test_report_keeps_score_and_pipeline_latency_separate(self):
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "scores.csv"
            source.write_text(
                "workload,query_row,candidates,search_us,cpu_us,cpu_rank_us,map_us,"
                "conse_us,conse_rank_us,max_score_error,top_overlap\n"
                "random,0,1,0,2,0,1,60,0,0,0\n"
                "ann,0,32,100,10,2,3,65,4,0,5\n"
                "empty,1,0,80,,,,,,,\n"
            )
            result = io.StringIO()
            summarize(source, result)
            random, ann = list(csv.DictReader(io.StringIO(result.getvalue())))
            self.assertEqual(random["conse_over_cpu_p50"], "30.00")
            self.assertEqual(random["cpu_pipeline_p50_us"], "")
            self.assertEqual(ann["cpu_pipeline_p50_us"], "112.000")
            self.assertEqual(ann["conse_pipeline_p50_us"], "172.000")
            self.assertEqual(ann["empty_queries"], "1")
            self.assertEqual(ann["matched_top_labels"], "5")


if __name__ == "__main__":
    unittest.main()
