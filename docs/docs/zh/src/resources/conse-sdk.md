# CoNSESDK 索引精排接入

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

省略 `rerank_` 时沿用 CPU 路径。HGraph 和 Pyramid 设置了 `rerank_` 后，索引先走候选遍历，再分批把外部标签交给 scorer，最后使用 scorer 返回的分数应用距离阈值和 Top K。Pyramid 沿用原有 hierarchy 和 path 路由。适配器直接返回平方 L2，并把原始内积换成 VSAG 使用的 `1 - IP` 距离。

当前支持 HGraph 和 Pyramid 的单查询 KNN。精排回调与遍历算分回调分别设置，当前不支持与迭代搜索、reasoning 或 HGraph conjugate graph 增强一起使用。HGraph 盘上精排走普通图遍历。SDK 出错或标签映射缺失时，请求返回错误。请求期间应保持映射稳定并保持 SDK 会话有效。建库、上传以及索引更新时的数据同步由调用方管理。
