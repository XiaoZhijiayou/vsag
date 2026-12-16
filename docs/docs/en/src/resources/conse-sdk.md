# CoNSESDK traversal and reranking

Build VSAG on Linux x86-64 with the external SDK directory and the matching C++ ABI.

```bash
cmake -S . -B build -DENABLE_CXX11_ABI=OFF \
  -DVSAG_CONSE_SDK_ROOT=/absolute/path/to/consesdk
cmake --build build --target vsag_conse --parallel
```

Link the application to the in-tree `vsag_conse` target and include `<vsag/conse_sdk.h>`. The normal VSAG build does not require the SDK. Rebuild consumers against the matching `SearchRequest` header and VSAG library.

An application can use `ConseSdk::OpenDatabase` to open an existing FP32 database. To create a database, use `CreateDatabase` and `Upload`. For each upload, pair the application's external labels in row order with the sequential SDK IDs starting from the first ID returned by `Upload`. Persist that mapping alongside the application data if the database is reused across processes.

```cpp
vsag::SearchRequest request;
request.query_ = query;
request.topk_ = 10;
request.params_str_ = search_parameters;
if (score_backend == "conse") {
    request.rerank_ = sdk.MakeRerank(query, label_to_disk_id,
                                     vsag::ConseMetric::InnerProduct, 100, 128);
}
auto result = index->SearchWithRequest(request);
```

Leaving `rerank_` unset selects the existing CPU path. When it is set on a HGraph or Pyramid request, the index runs its candidate traversal, batches the surviving external labels through the scorer and applies the KNN threshold and Top K to the returned scores. Pyramid retains the normal hierarchy and path routing. The adapter returns squared L2 directly and converts raw IP to VSAG's lower-is-better `1 - IP` distance.

The external reranker supports single-query KNN on HGraph and Pyramid. Only HGraph supports pairing it with the traversal-distance callback. It cannot be combined with iterator search, reasoning or HGraph conjugate-graph enhancement. It uses the ordinary HGraph traversal in place of MCI and brute-force routing. An SDK error or missing mapping fails the request. Keep mappings stable across search and do not close the SDK session during a request. Database creation, uploads and mutation synchronization are controlled by the caller.

## Synchronous HGraph traversal and reranking

Open a low-precision traversal database and a separate FP32 rerank database in one SDK session. Compare native and offloaded search on the same built graph for each encoding. The host keeps the graph, visited set and heaps. A local copy configured with `precise_io_type=block_memory_io` stays allocated even when the callbacks bypass native scoring.

This example assumes a 1,024-dimensional inner product index with `max_degree=36`, two immutable external-label to device-ID maps and one FP32 query.

```cpp
vsag::ConseSdk sdk;
sdk.OpenDatabase("precise_fp32");
sdk.OpenCoarseDatabase("base_fp16", vsag::ConseCoarseFormat::Float16);

// The application owns the index, the FP32 query and both immutable mappings.
{
    vsag::SearchRequest request;
    request.query_ = query;
    request.topk_ = 100;
    request.params_str_ = R"({"hgraph":{"ef_search":200,"parallelism":1}})";
    sdk.ConfigureFullPushdown(request, coarse_ids, precise_ids,
                              vsag::ConseMetric::InnerProduct, 200);
    auto result = index->SearchWithRequest(request);
    // Check result.has_value() before reading result.value().
}
sdk.Close();
```

Use one request per query and share the session across workers. Score each entry point separately. Submit all eligible new neighbors in one synchronous call per nonempty expansion (at most 18 IDs in routing layers and 36 in the bottom layer here). Duplicate labels share their representative's traversal distance. Set `candidates` to the native rerank candidate limit, here 200. Rerank the selected labels against the independent FP32 map before taking the best 100. The SDK accepts at most 16,000 IDs per call.

For new databases use `CreateCoarseDatabase(name, dim, format)` and `CreateDatabase(name, dim)`. Pass the same FP32 rows to `UploadCoarse` and `Upload`. Build each map from its own returned first ID plus the row offset. `CoarseUploadLimit()` and `SingleUploadLimit()` are byte limits after encoding. At 1,024 dimensions FP16/BF16, FP8 and FP32 use 2,048, 1,024 and 4,096 bytes per row respectively.

Match `fp16`, `bf16` or `fp8` to `Float16`, `BFloat16` or `Float8`. Uploads and queries share the CPU quantizer's encoding. CoNSE E4M3 uses a minimum positive value of 9/1024, nearest-even rounding and finite saturation at 448. Do not reuse E4M3FN indexes or databases.

Keep intra-query parallelism at one. Optional statistics span both callbacks and end when the last request copy is released. `MakeRerank` retains rerank-only behavior. Pyramid does not support both callbacks. With `ENABLE_TESTS` and the SDK configured, build and run `vsag_conse_test` to exercise the adapter against an in-process device double.
