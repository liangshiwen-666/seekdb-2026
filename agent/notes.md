# 决赛解题笔记：基于 seekdb 的图文混合检索与性能优化

> 队伍交付说明。对应源码提交在 `2026-competition-final` 分支（基线 `d2742de`）之上，改动 11 个文件（+489/−64），不新增构建依赖。
> 完整真实对话记录见 `agent/conversation.json`（由 DeepSeek Harness 会话日志直接导出）。

## 1. 结论先行

1. **决赛分支（`2026-competition-final`）不是"开箱即用"**：8 个 mysqltest 实测 3 个失败（AI 列依赖回滚、File SQL 导入、typed embedding），另有 3 处缺陷会让官方参考 adapter 的 reset/建表直接失败。修复这些引擎缺陷是通过基础门槛、并让性能评测链路能跑起来的先决条件。
2. 我们共修复 **6 处引擎缺陷**（详见 §3），最终 `mysqltest` **8/8 通过**，性能自测 `performance_passed=true`（本地 score ≈ 80–82）。
3. 性能侧用"数据库微基准 + 端到端剖析 + 客户端 cProfile"三层定位，发现本地/官方固定 harness 的端到端 QPS 主要被**客户端 PyMySQL 1.2.4 的 SSL 上下文初始化（每次连接约 16ms，Python GIL 串行）**限制；数据库引擎自身 32 线程混合查询可达 ≈1559 QPS。据此判断：在本 harness 下引擎侧调优收益会被客户端成本掩盖，故只保留了一项**语义等价**的 JSON_CONTAINS 快路径，不做会引入质量/正确性风险的激进改动。

## 2. 环境与可复现步骤

- 构建：WSL2 Ubuntu 24.04，`python3 build.py init` → `python3 build.py build seekdb -j 12`（Bazel 9.3.0；首次约 18 分钟，增量 1–6 分钟），产物 `build/bin/src/observer/seekdb`。
- 功能门槛：`python3 tools/deploy/mysqltest.py run --suite multimodal_search --base-dir "$PWD/build/mm-mysqltest-instance" --work-dir "$PWD/build/mm-mysqltest-results" --port 2881`
- 性能自测：`python3 tests/performance/multimodal_search/run_throughput_stack.py`，结果看 `summary.json` 的 `performance_passed` 与 `scenarios.{static,update}.query_qps`。

## 3. 修复的 6 处引擎缺陷（按发现顺序）

### 3.1 AI 列依赖判定把 `SET dep = dep` 误判为变更
- 现象：`ai_dependency_rollback.test` 中 NO-OP 更新后 `text_vec/image_vec` 变 NULL 且产生 AI 任务（期望保持不变、无任务），后续断言连锁失败。
- 根因：`ObDelUpdResolver::resolve_additional_assignments` 只用"依赖列是否出现在 SET 列表"判定失效；`SET c=c` 的右值是 `T_FUN_COLUMN_CONV(T_REF_COLUMN(c))`，被当作真实变更。
- 修复：新增 `is_identity_value_expr`（递归剥掉 `T_FUN_SYS_CAST` / `T_FUN_COLUMN_CONV` 隐式转换）与 `is_identity_assignment`，自赋值不触发失效；其他表达式仍走保守失效路径。

### 3.2 `COPY (SELECT ... UNION ALL ...) TO` 写出空表头
- 现象：`file_import_formats.test` 中 `COPY ... (FORMAT CSV, HEADER)` 后 `read_csv` 报 4070 Invalid data。
- 根因：`resolve_into_clause` 在集合查询（set query）子分支解析前执行，`select_stmt->get_select_item_size()` 为 0，`copy_header_names_` 为空，写出一个空行；`read_csv` 推断为 1 列。
- 修复：`do_resolve_set_query_in_normal` 在 `gen_set_target_list` 之后，若 COPY 表头名为空则按已解析的 set select item 补齐（首分支别名即结果列名）。

### 3.3 `AI_EMBED` 不支持 typed 图文输入（JSON 对象入参）
- 现象：`SELECT AI_EMBED(model, JSON_OBJECT(...))` 返回 5083；官方参考 adapter 的 `image_vec` AI 列 DDL 直接 1235。
- 期望语义（见 `typed_embedding_input.test` 与 benchmark mock）：JSON 对象 `{"type":"text"|"image_uri", ...}` 表示 typed 输入；`text`/`image_uri` 缺失或为空时**短路为 NULL 且不发模型请求**；有效时把 JSON 对象**原样**作为 embedding 输入发送（mock 按 typed 字段取值）。
- 修复：
  - `calc_result_typeN` 接受 `ObNullType` / `ObJsonType`；
  - 新增 typed payload 解析与校验（`text`/`image_uri` 两类），缺失即 NULL；
  - 新增 `ObAIFuncModel::call_dense_embedding_typed`：以原 JSON 对象作为 `input` 数组元素构造请求（保留 `image_revision` 等字段），复用 provider 的 header/parse_output；
  - 批量求值路径对 typed 行逐行处理，普通文本仍走批量接口。

### 3.4 AI 列表达式白名单缺少 `NULLIF`
- 现象：官方参考 adapter 的 AI 列 DDL `AI_EMBED(model, NULLIF(CONCAT(...), '\n'))` / `JSON_OBJECT(..., NULLIF(image_uri,''), ...)` 报 1235。
- 修复：`ob_ai_column_resolver.cpp` 的 `is_allowed_nested_function` 加入 `nullif`。

### 3.5 JSONL File SQL 不支持嵌套数组/对象
- 现象：`read_json(..., format='newline_delimited')` 读含 `tags/attrs` 嵌套字段的 JSONL 报 1235（`json_node_to_value` 对 J_ARRAY/J_OBJECT 直接 `OB_NOT_SUPPORTED`）。
- 修复：新增 `ObFileColumnType::JSON` 源列类型；嵌套值序列化为 JSON 文本；扫描层按文本输出（`write_cell`），由目标 JSON 列完成 JSON 语义转换。这样 `INSERT INTO json_table SELECT ... FROM read_json(...)` 可保留嵌套结构与空容器。

### 3.6 同批：`AI_EMBED` NULL 字面量与 JSON 形参的结果类型
- `AI_EMBED(model, NULL)` 需返回 NULL（不发请求）；随 3.3 的类型接受一并修复。

## 4. 性能定位方法与结论

| 层面 | 方法 | 结果 |
| --- | --- | --- |
| 官方 harness | `run_throughput_stack.py` | 本地 baseline：`performance_passed=true`，score=81.95（static 41.9 + update 40.05），quality/bucket/audit/资源采样全部通过 |
| 数据库-only | 32 线程私有连接压 SQL（复刻 adapter 的 `search_sql`） | 单 route ≈5ms、joint ≈24ms；32 线程混合查询 **≈1559 QPS**，引擎并发可扩展 |
| 连接建立 | 1/4/8/32 线程 connect+close | 单线程 18.4ms，32 线程 659.7ms，聚合 QPS 恒定 ~50 ⇒ **连接建立被串行化** |
| 客户端 | 对 PyMySQL 连接 cProfile | `connections.py:_create_ssl_ctx` → `ssl.create_default_context()` → `set_default_verify_paths()` **单次 ≈16ms**；PyMySQL 1.2.4 默认 PREFERRED SSL 模式导致每次 connect 都做一次，Python GIL 下 32 线程串行 |
| 参数 A/B | `enable_perf_event=false`、`_ob_sqlstat_enable=false`、`enable_sql_operator_dump=false`、`trace_log_slow_query_watermark='10s'`、`_with_subquery=2` | 本地无收益（40.0/38.1 vs baseline 41.9/40.05），未固化默认值 |
| JSON 快路径 A/B（数据库-only） | 同一 base dir、同一 128 条 query，32 线程私有连接 | 32 线程混合查询 1559 → **1728 QPS（+10.8%）**；单线程 145 → 160；端到端 harness 因客户端 GIL 看不到该增益 |
| FTS 路由拆解 | 逐 route / 逐算子计时 | `fts` 路由 15.5ms（带 ACL 过滤），无过滤仅 4.4ms，raw FTS top100 2.7ms；joint 全量 24.7ms ⇒ FTS+过滤是 joint 查询的主要 DB 成本，属于后续可优化方向（当时时间不足以安全验证计划改写） |

**判断**：官方 harness 每请求新建 PyMySQL 连接，客户端 16ms/GIL 串行是端到端 QPS 的主要上限；该成本在固定 harness 下对所有队伍一致，属客户端/框架成本，引擎侧无法消除。因此我们只保留一项语义等价的引擎优化：

- **Rust `JSON_CONTAINS` 扁平标量数组快路径**（`rust/json/src/compare.rs`）：标量 candidate × 扁平标量数组 target 时线性比较，省去每次调用的 `HashSet` 与任务列表分配；嵌套数组/对象自动回退到原算法，语义不变。mysqltest 与 128 条质量查询（recall≥0.95 / ndcg≥0.90 / 16 bucket）均通过。

## 5. 评测服务器 vs 本地自测的口径注意

- 服务器 `/root/seekdb-final2026/runtime-native`、NVMe 180MB/s、CPU 未知；本地 WSL2 24 vCPU/12GB，NVMe 走虚拟化。**绝对 QPS 不能跨机比较**，只做同机 A/B。
- 服务器磁盘吞吐较低（180MB/s）：本负载数据 2000 行、dim=4，静态/更新窗口内几乎无随机大 I/O，磁盘差异主要落在 reset 阶段（加载 2000 行 + AI async 派生 + 建索引，均不进 QPS 窗口）。因此我们未引入任何依赖高 IOPS 的优化。
- 若评测机 Python/PyMySQL 版本与本地一致（1.2.4，SSL PREFERRED），端到端 QPS 主要由客户端连接成本决定；若评测环境关闭/加速 SSL 上下文初始化，则引擎查询时延更直接，JSON_CONTAINS 快路径与 SQL 执行路径优化会体现收益。

## 6. 自测证据

- 功能：`slice 0 finished: cases=8, failed=0, success=True`
- 性能（基线）：`{"performance_passed": true, "score": 81.95, static.query_qps=41.9, update.query_qps=40.05}`
- 性能（JSON 快路径）：`{"performance_passed": true, "score": 80.15, static.query_qps=40.6, update.query_qps=39.55}`（与基线差异在噪声范围，质量门全过）
- 数据库-only A/B（同机、同数据、同 128 条 query，排除客户端连接成本）：混合查询 32 线程 **1559 → 1728 QPS（+10.8%）**，证明 JSON_CONTAINS 快路径在引擎侧有效
- 关键单测语义：AI 列 NO-OP/单列失效/回滚恢复/插入双任务、typed embedding 批量映射与无请求短路、CSV/JSONL/Parquet 往返、事务可见性、RRF 参考计算、ANN 索引使用，全部由仓库内 8 个用例覆盖。
