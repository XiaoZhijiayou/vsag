# CoNSESDK final reranking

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

The external reranker supports single-query KNN on HGraph and Pyramid. It is separate from the traversal-distance callback, and cannot be combined with iterator search, reasoning or HGraph conjugate-graph enhancement. It uses the ordinary HGraph traversal in place of MCI and brute-force routing. An SDK error or missing mapping fails the request. Keep mappings stable across search and do not close the SDK session during a request. Database creation, uploads and mutation synchronization are controlled by the caller.
