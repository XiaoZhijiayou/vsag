# CoNSE disk scoring benchmark

This opt-in executable compares VSAG CPU scoring with the CoNSESDK score API. It uses the same FP32 query, candidate labels and metric for both calls. A separate ANN workload times candidate generation once per query and then reranks the same labels with the selected backend.

`score_backend` in `scoring.conf` controls the run.

| Value | Behavior |
| --- | --- |
| `cpu` (default) | Calls VSAG `CalcDistanceById` for one candidate or `CalcDistancesById` for a batch. Does not open the SDK or a device. |
| `conse` | Opens the CoNSESDK, uploads FP32 rows to a new temporary database, maps each document label to the SDK ID returned for its upload batch and calls `database_context_cal`. |
| `compare` | Runs the two scoring APIs on the same input and checks the scores within FP32 tolerance. For ANN candidates it also counts matching Top K labels. |

A successful disk run deletes its temporary database. If a disk run fails after creation, inspect that database and the reported outcome before retrying. Use an idle test device. The adapter accepts FP32 dense data for squared L2 and inner product. It converts CoNSE raw inner product to VSAG's lower-is-better `1 - IP` distance before comparison and ranking.

## Index coverage

- HGraph uses its existing VSAG candidate search and exact FP32 by-ID scoring.
- Pyramid supplies a document path and a query path for its configured hierarchy, then uses the same label mapping and disk scorer.
- The standalone executable accepts another dense VSAG index with compatible candidate search and exact FP32 by-ID scoring, given equivalent build and search JSON. The Vecbase YAML adapter currently prepares HGraph and Pyramid cases.
- Sparse SINDI/SINDIv2 and multi-vector SIMQ/WARP require their own score semantics. This adapter does not prepare them.

The Vecbase adapter preserves the case's query selection and ANN graph/search parameters where supported. It uses FP32 base codes, disables the index's internal rerank and duplicate collapsing, and records the resulting JSON. This keeps the compared scorer symmetric and exposes the precision change relative to cases configured with quantized internal reranking.

## Build and run

Build VSAG with `ENABLE_CXX11_ABI=OFF` on Linux x86-64. Provide the matching VSAG headers and shared library and an external CoNSESDK distribution. Keep SDK binaries, credentials and datasets outside Git.

```bash
cmake -S tools/conse_benchmark -B /absolute/build/conse -DCMAKE_BUILD_TYPE=Release \
  -DVSAG_INCLUDE_DIR=/absolute/vsag/include \
  -DVSAG_LIBRARY=/absolute/vsag-build/src/libvsag.so \
  -DCONSE_SDK_ROOT=/absolute/consesdk
cmake --build /absolute/build/conse --parallel
```

For Vecbase data, install `h5py`, `numpy` and `PyYAML`. The preparation tool checks the HDF5 SHA-256 against the selected YAML definition, exports aligned vectors and IDs, then writes `scoring.conf`, `build.json` and `search.json`. Limit options select the initial rows in the original dataset order. Use a new output directory for each prepared case.

```bash
python3 tools/conse_benchmark/prepare_vecbase.py \
  /absolute/vecbase/benchs/datasets/vecbase-3m.yml vec_v1_hgraph_fp32 \
  /absolute/data/dense.hdf5 /absolute/work/hgraph \
  --metric ip --score-backend compare --base-limit 32768 --query-limit 128 --candidates 150
```

Edit `score_backend` in the prepared directory to switch backends without re-exporting the vectors. Run the binary on the host or use the supplied Docker launcher. The launcher expects an image and a host mount root containing the binary, datasets, configs and output files. Its UIO mode additionally needs the target PCI address, the matching UIO device and host hugepages.

```bash
export CONSE_WORK_ROOT=/absolute/work
export CONSE_DOCKER_IMAGE=your-vsag-image:tag
export CONSE_SPDK_BDFS=your-pci-bdf
export CONSE_UIO_DEVICE=/dev/your-uio-device
tools/conse_benchmark/run_docker.sh \
  /absolute/work/build/vsag_conse_scoring /absolute/work/hgraph/data \
  /absolute/work/hgraph /absolute/work/hgraph/scores.csv
python3 tools/conse_benchmark/summarize.py \
  /absolute/work/hgraph/scores.csv /absolute/work/hgraph/summary.csv
```

`run_vecbase.sh` performs prepare, Docker run, and summary in one command. Run it without arguments for syntax. Set `CONSE_PYTHON` if preparation uses a separate Python interpreter.

## Metrics

The CSV records one row per measured request. Random scoring draws distinct candidate IDs at each batch size (1, 32, 100 and 512 where available), skips the first 100 requests per size, and includes independent ANN-candidate rows with actual candidate counts. Reported stages are candidate search, label mapping, backend scoring and Top K selection. The summary reports mean/P50/P95 and the sum of measured search, mapping, scoring and ranking stages for ANN queries. The harness uses a single synchronous caller. It excludes build, vector upload, query parsing, segment merge, I/O from the input HDF5, and IndexLib service overhead. The Top K match measures agreement on identical candidates; dataset ground truth may include documents outside a selected subset.
