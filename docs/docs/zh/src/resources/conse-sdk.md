# CoNSESDK 粗排与精排

在 Linux x86-64 上构建 VSAG 时，传入外部 CoNSESDK 目录和匹配的 C++ ABI。

```bash
cmake -S . -B build -DENABLE_CXX11_ABI=OFF \
  -DVSAG_CONSE_SDK_ROOT=/absolute/path/to/consesdk
cmake --build build --target vsag_conse --parallel
```

应用链接源码树中的 `vsag_conse` 目标，并包含 `<vsag/conse_sdk.h>`。常规 VSAG 构建无需 SDK。调用方应使用同版本的 `SearchRequest` 头文件和 VSAG 库重新编译。

已有 FP32 库可用 `ConseSdk::OpenDatabase` 打开。建新库时用 `CreateDatabase` 和 `Upload`，每批按上传行序把外部标签与 SDK 返回的连续 ID 对应起来，起点是 `Upload` 返回的首 ID。跨进程复用数据库时，由应用保存映射。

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

两个回调都不设置时沿用原生路径。HGraph 和 Pyramid 设置了 `rerank_` 后，索引先走候选遍历，再分批把外部标签交给 scorer，最后使用 scorer 返回的分数应用距离阈值和 Top K。Pyramid 沿用原有 hierarchy 和 path 路由。适配器直接返回平方 L2，并把原始内积换成 VSAG 使用的 `1 - IP` 距离。

当前支持 HGraph 和 Pyramid 的单查询 KNN。精排回调与遍历算分回调分别设置，当前不支持与迭代搜索、reasoning 或 HGraph conjugate graph 增强一起使用。HGraph 盘上精排走普通图遍历。SDK 出错或标签映射缺失时，请求返回错误。请求期间应保持映射稳定并保持 SDK 会话有效。建库、上传以及索引更新时的数据同步由调用方管理。

## HGraph 同步全下推

同一进程共享一个 SDK 会话，分别打开低精度粗排库和 FP32 精排库。每种编码使用同一份已构建的 HGraph 对比原生搜索和全下推。保留原来的图、入口、Visited 和两个堆。`precise_io_type=block_memory_io` 控制索引快照中本地精排副本的存储，全下推请求跳过本地向量算分，但不会释放副本。

以下示例使用 1,024 维内积、`max_degree=36` 和单查询 KNN。先加载索引、两份外部标签到盘上 ID 的映射以及 FP32 查询向量。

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

每条 Query 独立创建请求，线程间只共享只读映射、索引和会话。层入口单独算 1 条。每次扩展同步提交本轮未访问且通过筛选的邻居，不补齐、不跨轮合批。空批次不提交。上层最多 18 个 ID，底层最多 36 个。重复向量在粗排复用代表节点的距离。示例中精排最多取 200 个标签，按独立映射用 FP32 算分后返回前 100 个。`candidates` 应显式设置成普通路径的精排候选上限。SDK 单次上限 16,000 个 ID。

新库用 `CreateCoarseDatabase(name, dim, format)` 和 `CreateDatabase(name, dim)` 创建。将同一份 FP32 行数据分别交给 `UploadCoarse` 和 `Upload`，用各自返回的首 ID 加批内行号生成两份映射。`CoarseUploadLimit()`、`SingleUploadLimit()` 返回编码后的字节上限。1,024 维 FP16/BF16、FP8、FP32 每行分别占 2,048、1,024、4,096 字节。

`fp16`、`bf16`、`fp8` 分别对应 `Float16`、`BFloat16`、`Float8`。上传和查询与 CPU 量化器共用编码。`fp8` 采用 CoNSE E4M3（最小正值 9/1024，有限值饱和到 448，最近偶数舍入），与 E4M3FN 不兼容。请勿混用其他编码的快照或库。

查询内并行度保持 1。使用可选统计 ID 时，两个阶段共用一次统计，释放所有请求副本后结束统计。`MakeRerank` 保持仅精排下推。Pyramid 不支持同时设置两个回调。启用 `ENABLE_TESTS` 和 SDK 后可构建并运行 `vsag_conse_test`，用 C 接口模拟设备验证调用。
