# seekdb 多模数据库学习报告

## 从存储引擎到向量检索，再到多模 AI 列

> 关键词：多模数据库 · LSM 存储 · 向量检索 · HNSW / IVF / PQ · 过滤与混合检索 · AI 生成列 · 版本化派生数据
>
> 代码基线：`seekdb` 仓库 `2026-competition` 分支（提交 `5bce9e0`），辅以 `competition/ai-column`、`competition/fts-perf`、`amd-cagra-submit-v0` 等分支的实现事实；参考项目 `PowerContext`（OceanBase 开源的 Agent 上下文服务）。

---

## 摘要

这份报告试图回答一个问题：**当数据库要同时管理"结构化的行、半结构化的文本、以及几百维的浮点向量"，并且还要用大模型去"生产"其中一部分列时，内核需要多做什么？**

我的结论是：**多模数据库并没有发明新的数据库理论，而是把数据库里已有的五条主线——存储、执行、索引、事务、恢复——在"向量"和"生成"这两个新维度上重新展开。**

具体来说：

1. **存储层** 仍然是 LSM 那一套（memtable → SSTable → compaction），但向量索引引入了一个新的形态：**快照索引 + 增量索引 + 位图 + 可合并的完成态**。seekdb 里体现为每个 tablet 上四个适配器 `sn / inc / bitmp / embedded`（`src/observer/vector_index/ob_plugin_vector_index_service.h`）。这本质上是把 LSM 的"分层 + 合并"思想搬到了图索引上。
2. **索引层** 从"等值/范围查找"扩展到"相似度查找"。精确检索是 O(N·d)，在大规模高维数据上不可行，于是出现了三条近似路线：**量化（PQ/SQ/BQ）、图（HNSW/DiskANN/CAGRA）、倒排聚类（IVF）**。它们共享同一个权衡公式：**recall ↔ latency ↔ memory**。
3. **执行层** 出现了新的计划选择：过滤条件下推到底走 **pre-filter**、**post-filter** 还是 **in-filter（过滤内嵌）**。这不是一个固定答案，而是一个由选择率和基数决定的代价问题。seekdb 里有四种计划 `VEC_INDEX_PRE / VEC_INDEX_POST_WITHOUT_FILTER / VEC_INDEX_POST_ITERATIVE_FILTER / VEC_INDEX_ADAPTIVE_SCAN`（`src/query/api/query/vector/ob_vector_index_util.h`）。
4. **事务层** 遇到了"派生数据"这个新对象：AI 列的值由基础列经模型计算得到，它天然是**可重算的、易失效的、需要版本校验的**。seekdb 把它做成了事务内的即时失效 + 事务外的异步重建，并用任务表 + `rowkey_predicate` + 严格读把"半成品"挡在用户之外。
5. **恢复层** 的 ARIES 三阶段仍然成立，但新增了两类恢复：**索引重建**（从基表重放）和**派生数据重算**（从任务表重放）。前者是确定性的，后者依赖外部模型，因此必须幂等、必须能容忍乱序、必须能回滚。

---

## 目录

- [第一部分 数据库基础：数据的存放、执行、并发与恢复](#第一部分-数据库基础数据的存放执行并发与恢复)
- [第二部分 向量数据库：语义检索的数据结构与算法](#第二部分-向量数据库语义检索的数据结构与算法)
- [第三部分 多模 AI：让数据库开始"生产"数据](#第三部分-多模-ai让数据库开始生产数据)
- [第四部分 综合：一个多模检索系统的参考架构](#第四部分-综合一个多模检索系统的参考架构)
- [第五部分 性能、容量与运维](#第五部分-性能容量与运维)
- [第六部分 学习心得与常见误区](#第六部分-学习心得与常见误区)
- [附录](#附录)

---

# 第一部分 数据库基础：数据的存放、执行、并发与恢复

数据库内核可以被压缩成一句话：**在易失的内存和不易失的磁盘之间，维护一份可并发访问、可崩溃恢复的有序视图。** 这句话里的每个词，都对应一条技术主线。

## 1.1 存储与持久化：从页到 LSM

### 1.1.1 访问模式的物理约束

所有存储优化的第一性原理只有一条：**让访问模式匹配介质特性**。

| 介质 / 操作 | 延迟量级 | 带宽 / IOPS |
| --- | --- | --- |
| L1/L2 cache | 1–10 ns | — |
| 内存随机访问 | 50–100 ns | 10–50 GB/s（顺序可达数十 GB/s） |
| NVMe SSD 4K 随机读 | 80–150 µs | 500K–1.5M IOPS |
| NVMe SSD 顺序读 | 10–30 µs | 3–7 GB/s |
| HDD 顺序读 | 1–5 ms | 150–250 MB/s |
| HDD 随机寻道 | **8–12 ms** | **100–200 IOPS** |
| 企业级 SSD `fsync`（带掉电保护） | 100 µs–1 ms | 10K–100K IOPS |
| 同机房 RPC | 0.1–0.5 ms | 10–100 Gbps |

三个直接推论：

1. **HDD 上随机与顺序差约 1000 倍，NVMe 上只差 10–50 倍。** 这解释了为什么 LSM 在机械盘时代赢了写密集场景，而在 NVMe 时代 B+ 树重新有了竞争力——随机写的相对代价下降了。
2. **一次 `fsync` 是事务提交延迟的地板。** 单次 1 ms 意味着串行提交上限约 1000 TPS；只有靠**组提交（group commit）**把 N 个事务的日志合并成一次 `fsync`，才能把吞吐推到几万 TPS，代价是单事务延迟略增。
3. **内存容量决定读放大的经济性。** 10 GB 索引、128 GB 内存时 B+ 树三层几乎全命中；4 GB 内存时同样查询可能退化为三次随机 IO。

### 1.1.2 页、缓冲池与缓存策略

**页（page）** 是数据库把文件切成的定长块（8/16/32/64 KB），它同时是**磁盘 IO 单位、缓存单位、日志保护单位**。页太小则寻址与页头开销占比高；页太大则读一个 100 字节的行要拖 16 KB。InnoDB 16 KB、PostgreSQL 8 KB、OceanBase 微块默认 16 KB，是工业界长期收敛的结果。

**缓冲池（buffer pool）** 把磁盘页变成内存对象，核心操作是 pin/unpin、脏标记、写回、淘汰。LRU 的致命缺陷是**扫描污染**（scan pollution）：一次全表扫描会把热点页全部冲掉。工业界的修正：

| 策略 | 做法 | 代表 |
| --- | --- | --- |
| LRU-K | 第 K 次访问后才进"热"集合 | IBM DB2 |
| CLOCK-Pro | 用访问位近似 LRU，省内存 | 学术 |
| 分段 LRU | young/old 两段，新页插 old 段头 | InnoDB（`innodb_old_blocks_pct=37`） |
| ARC / LIRS / TinyLFU | 自适应或频率感知 | 缓存库 |

命中率是最敏感的指标：**平均 IO 放大 ≈ 1/(1−命中率)**。命中率从 99% 掉到 90%，IO 量直接翻十倍。

### 1.1.3 行存 vs 列存

| 维度 | 行存 | 列存 |
| --- | --- | --- |
| 适合 | 点查、整行更新（OLTP） | 大范围聚合、少列扫描（OLAP） |
| 单查询 IO | 读整行 | 只读用到的列 |
| 压缩 | 差（跨列相邻） | 好（同列同类型，可做 RLE/字典/Delta） |
| 写入放大 | 小 | 大（需维护多列 + 小批量） |

多模数据库的特殊之处：**同一张表里，标量列是行存友好的，向量列是列存/数组友好的，文本列适合倒排**。这就是为什么 seekdb 要在同一行里同时维护多种索引——它必须让不同列的访问模式各自最优。

### 1.1.4 B+ 树存储

B+ 树的结构特点决定了它的性能画像：

- **非叶节点只存键 + 指针**，因此扇出（fanout）大，树高低。16 KB 页、100 字节键 → 扇出约 160；1 亿行只需 3~4 层。
- **所有数据在叶子层，叶子用双向链表相连**，因此范围扫描和排序是顺序 IO。
- **写放大**：一次插入可能触发分裂，向上传播；随机插入导致页分裂与碎片。
- **读放大**：一次点查 = 树高次 IO；缓存命中则接近 0。

B+ 树是"读优化的数据结构"：读路径短，但写路径会随机改页，且页分裂与碎片需要后台整理。

### 1.1.5 LSM-tree：seekdb / OceanBase 的骨架

**LSM-tree（Log-Structured Merge-tree）** 把随机写变成顺序写：

```
写入 → WAL（顺序追加，持久化）
     → MemTable（内存中的有序结构，通常是跳表）
     → 写满后冻结为 Immutable MemTable
     → 落盘为 SSTable（不可变、有序、带索引与布隆过滤器）
     → 后台 Compaction 合并多层 SSTable
```

三个放大（trade-off 的核心语言）：

![LSM-tree 的写入、读取与合并](images/01-lsm-storage.png)

<p align="center"><sub>图 1　LSM-tree：写入路径（WAL → MemTable → SSTable）、分层结构、Compaction 与读取路径</sub></p>


| 放大 | 含义 | LSM 的表现 |
| --- | --- | --- |
| 写放大 | 写入磁盘的字节 / 用户写入的字节 | **大**（compaction 反复重写） |
| 读放大 | 读一次要访问的字节 / 用户数据字节 | **中**（可能查多层 SSTable + 布隆过滤器） |
| 空间放大 | 占用空间 / 有效数据 | **中**（旧版本未回收） |

Compaction 策略：

| 策略 | 做法 | 写放大 | 读放大 | 空间放大 |
| --- | --- | --- | --- | --- |
| Leveled | 每层容量递增（通常 ×10），层内有序不重叠 | 高 | 低 | 低 |
| Tiered / Size-Tiered | 同层累积多个 run，达到阈值后合并 | 低 | 高 | 高 |
| Universal | 按总大小与 run 数联合决策 | 中 | 中 | 中 |

**布隆过滤器（Bloom filter）** 是每个 SSTable 必备的"负查询加速器"：不存在一定不存在，存在则可能。它把一个"多查几层"的读放大问题，变成一次常数次的内存位运算。

### 1.1.6 OceanBase / seekdb 的具体形态

seekdb 的存储层继承 OceanBase 的 LSM 形态，可以这样对应：

| 通用概念 | OceanBase / seekdb 中的对应物 |
| --- | --- |
| 表 / 存储单元 | **Tablet**（表或索引分片的物理承载单元）+ 多副本 |
| 页（IO 单位） | **微块 Micro Block（默认 16 KB）**，多个微块组成 2 MB **宏块 Macro Block** |
| 内存表 | **MemTable**（内存 B+ 树 / 跳表）+ MemStore |
| 刷脏 / checkpoint | **转储（minor freeze）** 冻结 memtable |
| 合并 | **合并（major freeze / compaction）** |
| 有序表文件 | **SSTable（Mini / Minor / Major 三类）** |
| 预写日志 | **clog**，通过 **PALF**（Paxos-backed Append-only Log File）落盘 |
| 复制 | **Paxos 复制组**（多数派提交，租约选主） |

关键点：**memtable 的可见性由事务快照（SCN）决定，而不是由"是否落盘"决定。** 这意味着一次查询总能读到自己需要的最新版本，同时旧版本在后台被 compaction 逐步回收——这就是 MVCC 与 LSM 的结合点（见 1.4）。

### 1.1.7 数据存储的持久化保证

数据存储（data storage）与持久化（durability）不是"写了文件"就够了，要回答三个问题：

1. **什么时候真正落盘？** `write()` 只进 OS page cache；`fsync()` 才保证落盘。文件系统元数据（如文件大小变化）也需要 fsync 目录。
2. **掉电时可能出现什么？** 部分写（torn page）、写重排（write reordering）、元数据与数据不一致。防护手段是 **checksum（检测 torn page）+ 双写/原子写（避免半页）+ WAL（重做完整页）**。
3. **如何证明数据是对的？** 页头存 page LSN，redo 时比较页 LSN 与日志 LSN，只重做"日志比页新"的记录——这是 ARIES 的核心技巧（见 1.5）。

## 1.2 SQL 执行：从 SQL 文本到结果集

**SQL 执行**是把一条声明式的 SQL 语句变成结果集的全过程，它由下面四个阶段组成。理解 SQL 执行的关键在于：**优化器决定"怎么取"，执行引擎决定"多快取完"。**

### 1.2.1 生命周期

```
SQL 文本
  → Parser        语法分析 → AST（抽象语法树）
  → Resolver      语义分析：表/列是否存在、类型、权限
  → Rewriter      视图展开、子查询展开、常量折叠、谓词下推（逻辑层）
  → Optimizer     代价估算 → 物理执行计划（Plan）
  → Executor      火山模型 / 向量化 / 编译执行
  → Result        结果集返回
```

### 1.2.2 优化器：RBO vs CBO

- **RBO（Rule-Based）**：按固定启发式规则，如"能用索引就用索引""小表驱动大表"。简单、可预测，但容易选错。
- **CBO（Cost-Based）**：为每个候选计划估算代价，选最小的。代价 = **IO + CPU + 网络**，依赖**统计信息**。

CBO 的输入是统计信息：

| 统计量 | 用途 |
| --- | --- |
| 行数 / 页数 | 扫描代价 |
| NDV（distinct 值数量） | 选择率、聚合代价 |
| 直方图（等宽 / 等高 / 混合） | 范围谓词选择率 |
| min / max | 分区裁剪、范围估算 |
| 相关性（correlation） | 多列联合选择率修正 |

**代价模型的核心公式**（简化）：

```
cost(scan)  = pages × cost_io + rows × cost_cpu
cost(join)  = cost(left) + cost(right) + cost(match)
cost(sort)  = n log n × cost_cpu + spill_cost
```

CBO 的经典难题：

1. **统计信息过期** → 选择率算错 → 计划劣化。对策：自动统计信息收集、反馈修正（feedback）。
2. **多表连接顺序**是 NP-hard，用动态规划（小表数）或贪心 + 基因算法（大表数）。
3. **参数化查询**（prepared statement）的"通用计划 vs 定制计划"之争：通用计划复用 plan cache，但对倾斜参数可能选错；定制计划准确但编译开销大。

### 1.2.3 执行引擎

| 模型 | 做法 | 优点 | 缺点 |
| --- | --- | --- | --- |
| 火山模型（Volcano / Iterator） | 每个算子实现 `next()`，逐行拉取 | 简单、可组合、易于并行 | 每行一次虚函数调用，CPU 分支预测差 |
| 向量化（Vectorized） | 每次处理一批（如 1024 行） | 函数调用摊薄、SIMD 友好、缓存友好 | 实现复杂，算子边界需物化 |
| 编译执行（Codegen） | 把计划编译成机器码 | 消除解释开销，寄存器分配好 | 编译耗时，动态类型不友好 |

现代分析型引擎（如 OceanBase 的 OLAP 路径、ClickHouse、DuckDB）普遍采用**向量化 + 编译执行**的组合。

### 1.2.4 分布式执行

- **并行度（DOP）**：一个算子被拆成多个 worker。
- **数据交换（Exchange）**：shuffle（按 key 重分布）、broadcast（小表广播）、repartition（按分区裁剪）。
- **数据倾斜**：某个 key 的行数远超其他，导致单个 worker 拖尾。对策：加盐（salting）、两阶段聚合、倾斜 key 单独处理。
- **两阶段聚合**：先本地部分聚合（partial agg），再全局归并（final agg），减少网络传输。

### 1.2.5 与向量检索的接口

向量检索在执行层是一个**新的访问路径（access path）**：

```sql
SELECT id, l2_distance(emb, [0,0,0,0]) AS distance
FROM docs
ORDER BY distance APPROXIMATE
LIMIT 3;
```

这里的 `APPROXIMATE` 关键字告诉优化器：**这个排序不需要精确，可以走近似索引**。优化器于是把"排序 + 全表扫"替换为一个"向量索引扫描算子 + 截断"，代价模型也随之变化——从"扫 N 行算距离"变成"遍历图/聚类 × ef_search"。

## 1.3 索引：从 B+ 树到倒排

### 1.3.1 索引家族总览

| 索引 | 支持谓词 | 结构 | 典型场景 |
| --- | --- | --- | --- |
| B+ 树 | 等值、范围、排序、前缀 | 有序树 | 主键、二级索引 |
| 哈希 | 等值 | 哈希表 | 点查（不支持范围） |
| 位图（Bitmap） | 等值、与/或/非 | 位向量 | 低基数（性别、状态） |
| R 树 / GeoHash | 空间范围 | 包围盒树 / 空间曲线 | GIS |
| 倒排（Inverted） | 关键词、短语 | 词典 + posting list | 全文检索 |
| 向量（Vector） | 相似度 top-k | 图 / 聚类 / 量化 | 语义检索 |

### 1.3.2 B+ 树索引的进阶概念

- **聚簇索引 vs 二级索引**：聚簇索引的叶子就是整行；二级索引的叶子是"键 + 主键"。因此二级索引查到主键后，如果需要的列不在索引里，就要**回表**（再查一次聚簇索引）。
- **覆盖索引（covering index）**：索引包含了查询需要的所有列，无需回表。这是最廉价、最可靠的优化。
- **最左前缀原则**：复合索引 `(a, b, c)` 能服务 `a`、`a,b`、`a,b,c` 的等值/范围查询，但不能单独服务 `b`。
- **索引条件下推（ICP, Index Condition Pushdown）**：把能在索引上判断的 WHERE 条件下推到存储引擎层，减少回表次数。
- **索引失效的常见场景**：对列做函数运算、隐式类型转换、`LIKE '%x'` 前置通配、违反最左前缀、优化器判断全表更便宜。

### 1.3.3 倒排索引：全文检索的核心

倒排索引把"文档 → 词"的关系反转成"词 → 文档"：

```
正向：doc1 → {我, 爱, 数据库}
倒排：我 → [doc1, doc2]
      爱 → [doc1]
      数据库 → [doc1, doc3]
```

一个完整的倒排索引包含：

| 组件 | 内容 | 作用 |
| --- | --- | --- |
| 词典（term dictionary） | 所有词 + 指向 posting list 的指针 | 快速定位词 |
| 倒排表（posting list） | 文档 ID 列表（+ 词频） | 求交/求并 |
| 位置表（position list） | 每个词在文档中的位置 | 短语查询、邻近查询 |
| 长度信息 | 每个文档的长度 | BM25 归一化 |

**词典结构选型**：

| 结构 | 查找 | 内存 | 适合 |
| --- | --- | --- | --- |
| 哈希表 | O(1) | 大（指针开销） | 词少、内存充足 |
| B+ 树 | O(log n) | 中 | 磁盘词典 |
| 排序数组 + 二分 | O(log n) | 小 | 静态词典 |
| **FST（有限状态转换器）** | O(len) 且与词典大小无关 | 极小（共享前后缀） | Lucene / 大规模 |
| Double-Array Trie | O(len) | 中 | 中文分词词典 |

**打分模型**：

- **TF-IDF**：`score = tf(t,d) × log(N / df(t))`，核心是"词在本文档出现多、在全部文档中出现少"则重要。
- **BM25**（现代默认）：
  ```
  score(D,Q) = Σ_t IDF(t) · [ f(t,D)·(k1+1) ] / [ f(t,D) + k1·(1 − b + b·|D|/avgdl) ]
  ```
  `k1` 控制词频饱和（通常 1.2–2.0），`b` 控制文档长度归一化（通常 0.75）。
- **查询剪枝**：WAND / MaxScore / Block-Width WAND 通过"当前 top-k 的最小分数"作为阈值，提前终止不可能进入 top-k 的文档。

**位置表的代价**：位置表通常是倒排索引里最大的部分（**估算占 60%–80% 体积**），因为每个 posting 都要存多个位置。这就是为什么位置表的压缩（delta + varint、PForDelta、bit-packing）对全文索引的构建时间与存储空间都至关重要——这一点在第三部分的全文索引优化里还会展开。

### 1.3.4 索引的代价模型与选择

优化器要为"是否用索引、用哪个索引"打分，核心是**选择率（selectivity）**：

```
选择率 = 满足条件的行数 / 总行数
```

- 选择率很低（如主键等值）→ 索引扫描绝对划算。
- 选择率很高（如超过 20%–30%）→ 全表顺序扫描往往更便宜，因为回表的随机 IO 比顺序扫描贵得多。
- 这个"阈值"不是固定的，取决于表大小、索引是否覆盖、缓冲池命中率、以及**返回多少列**。

**这正是向量索引过滤问题的同一类问题**（见 2.5）：`WHERE category = 'news'` 的选择率决定了应该先过滤再检索，还是先检索再过滤。

## 1.4 事务与并发控制：ACID 的工程实现

### 1.4.1 ACID 的四种实现手段

| 性质 | 主要手段 |
| --- | --- |
| 原子性 A | undo log（回滚） |
| 一致性 C | 约束（主键/唯一/外键/CHECK）+ 应用逻辑 |
| 隔离性 I | 锁（2PL）或 MVCC |
| 持久性 D | WAL（redo log）+ fsync |

**一句话记忆：A 靠 undo，I 靠锁或版本，D 靠 WAL，C 靠 A+I+D 加上约束。**

### 1.4.2 隔离级别与异常

| 隔离级别 | 脏读 | 不可重复读 | 幻读 | 写偏斜 |
| --- | --- | --- | --- | --- |
| Read Uncommitted | 可能 | 可能 | 可能 | 可能 |
| Read Committed | 否 | 可能 | 可能 | 可能 |
| Repeatable Read | 否 | 否 | 可能* | 可能 |
| Serializable | 否 | 否 | 否 | 否 |

\* 在 MVCC 实现下，RR 通常通过快照读避免幻读；但在"当前读"（`SELECT ... FOR UPDATE`）路径下，仍需**间隙锁/临键锁**来阻止其他事务插入。

关键概念：

- **快照读（consistent read）**：读一个历史版本，不加锁，不阻塞写。
- **当前读（current read）**：读最新版本并加锁（`FOR UPDATE`、`UPDATE`、`DELETE`）。
- **写偏斜（write skew）**：两个事务各自读同一批数据、各自做不冲突的更新，但合起来违反约束。MVCC 的快照隔离**不能**阻止它，需要 SSI 或显式锁。

### 1.4.3 MVCC：版本链与可见性

MVCC 的核心是"同一行有多个版本"：

```
行头：[trx_id, roll_pointer] → undo1 → undo2 → undo3
```

- **trx_id**：创建该版本的事务 ID。
- **roll_pointer**：指向 undo log 中的上一版本。
- **Read View（可见性视图）**：记录"此刻活跃的事务集合"，用于判断某个版本对本事务是否可见。

可见性判断（简化）：

```
若 trx_id < min_active_trx      → 可见（在我开始前已提交）
若 trx_id >= max_active_trx     → 不可见（在我开始后才开始）
若 trx_id 在活跃集合中          → 不可见（并发未提交）
否则                            → 可见（已提交）
```

**RC 与 RR 的差别只在于 Read View 的创建时机**：

- **RC**：每条语句开始时创建新 Read View → 能看到别人已提交的修改 → 不可重复读。
- **RR**：事务第一次读时创建 Read View，之后复用 → 整个事务看到同一个快照 → 可重复读。

**MVCC 的代价**：旧版本不能立刻删。需要一个后台 **purge/GC** 线程，扫描没有事务能看到的旧版本并回收。长事务会阻止 purge，导致 undo 膨胀——这是生产环境最常见的"回滚段暴涨"根因。

### 1.4.4 锁

| 锁 | 作用 |
| --- | --- |
| 共享锁 S / 排他锁 X | 读写互斥 |
| 意向锁 IS / IX | 表级锁与行级锁的协议，避免每次都要逐行检查 |
| 记录锁 Record Lock | 锁单行 |
| 间隙锁 Gap Lock | 锁索引记录之间的"间隙"，阻止插入 |
| 临键锁 Next-Key Lock | 记录锁 + 间隙锁，RR 下防幻读的标准做法 |

**死锁**：两个事务互相等待对方的锁。检测方式有两种：

- **等待图（wait-for graph）** 找环 → 选一个牺牲者回滚（innodb_deadlock_detect）。
- **超时（lock wait timeout）** 兜底。

**2PL / S2PL / OCC / SSI 的取舍**：

| 协议 | 思想 | 优点 | 缺点 |
| --- | --- | --- | --- |
| 2PL | 加锁、两阶段释放 | 实现直接 | 死锁、并发度低 |
| S2PL（严格两阶段） | 事务提交后才释放写锁 | 可回滚、简单 | 写热点冲突 |
| OCC（乐观） | 读时不加锁，提交时校验版本 | 读多写少时快 | 写冲突时重试成本高 |
| SSI | 快照读 + 检测危险依赖（rw-antidependency） | Serializable 且不阻塞读 | 实现复杂、误判回滚 |

### 1.4.5 分布式事务

单机的 redo/undo 无法覆盖跨节点提交，因此需要：

- **2PC（两阶段提交）**：prepare（各参与者写 redo 并锁定）→ commit（协调者广播）。缺点：协调者故障会阻塞参与者（"悬挂"）。
- **3PC**：加入超时与预提交，减少阻塞，但网络分区下仍不安全。
- **Percolator**（Google）：用时间戳 + 主锁/从锁实现快照隔离；主锁所在行是提交点。
- **Paxos / Raft 提交**：把日志复制到多数派，多数派持久化即提交。OceanBase 采用这一路线：日志通过 **Paxos 复制组**同步，多数派落盘后本地提交。

### 1.4.6 回滚的正确顺序

回滚不是"把旧值写回去"这么简单，而是**按日志的逆序逐条 undo**，并且每一条 undo 都要记录一条 **CLR（Compensation Log Record）**，以便在 undo 过程中再次崩溃时，不需要重新 undo 已经 undo 过的操作。

这一点在 3.2 的 AI 列回滚里会再次出现：AI 列的回滚不是"把旧向量写回去"，而是**回滚到事务内的旧状态**——包括恢复被置 NULL 的旧向量、删除本次新建的任务行、并保证已发出的模型请求不会污染最终状态。

## 1.5 日志与故障恢复：WAL、ARIES、Paxos

### 1.5.1 WAL 协议

**WAL（Write-Ahead Logging）**：**先写日志，再写数据。** 精确地说：

1. 修改页 P 前，必须先让对应的 redo 日志落盘（日志的 LSN 要覆盖页的 page LSN）。
2. 日志按 LSN 单调递增追加，顺序写。
3. 提交时，先把提交记录 fsync，再返回成功。

**组提交（group commit）**：多个事务的提交请求先攒在一个组里，由一个线程统一 fsync，从而把 N 次 fsync 摊薄成 1 次。这是数据库能上 TPS 的关键。

**日志记录类型**：

| 类型 | 内容 |
| --- | --- |
| Redo | 物理或逻辑地重做某页的修改 |
| Undo | 撤销某事务的修改 |
| CLR | 补偿记录，标记"已 undo 到哪一步" |
| Checkpoint | 记录此刻活跃事务与脏页信息 |

### 1.5.2 ARIES 三阶段

ARIES（Algorithms for Recovery and Isolation Exploiting Semantics）是事实标准，恢复分三步：

```
1. Analysis（分析）
   从最近的 checkpoint 开始扫描，重建：
   - 脏页表（DPT, Dirty Page Table）：哪些页可能没写回
   - 事务表（Transaction Table）：哪些事务在崩溃时是活跃的

2. Redo（重做）
   从最小 recLSN 开始正向扫描日志：
   - 若 pageLSN(页) < log.LSN → 该修改可能没落盘 → 重做
   - 若 pageLSN(页) >= log.LSN → 已经落盘 → 跳过
   这一步是幂等的，重复执行无害。

3. Undo（回滚）
   对所有活跃（未提交）事务，按 LSN 逆序 undo；
   每 undo 一条就写一条 CLR；
   遇到 CLR 则跳过（表示该操作已被补偿）。
```

**关键设计**：redo 的幂等性来自 **page LSN 与日志 LSN 的比较**。这解决了"日志落盘了但页也落盘了"的重复重做问题。

**Checkpoint 的类型**：

| 类型 | 做法 | 恢复速度 | 运行开销 |
| --- | --- | --- | --- |
| Sharp（一致性检查点） | 暂停写入，刷所有脏页，写 checkpoint | 快 | 大（停顿） |
| Fuzzy（模糊检查点） | 记录 DPT 与事务表，不刷脏页 | 慢（redo 范围大） | 小 |

### 1.5.3 崩溃恢复的两种场景

| 场景 | 恢复对象 | 机制 |
| --- | --- | --- |
| 进程崩溃（如 mysqld 挂掉） | 内存中的脏页 + 未提交事务 | redo + undo（ARIES） |
| 节点宕机（整机掉电） | 同上，且需要副本接管 | Paxos/Raft 选主 + 日志回放 |

**RTO（恢复时间目标）** 主要由"需要 redo 的日志量"决定，而日志量由 checkpoint 频率决定。这是"checkpoint 太频繁影响性能、太稀疏拖慢恢复"的经典权衡。

### 1.5.4 复制与一致性

| 模式 | 提交条件 | RPO | 性能 |
| --- | --- | --- | --- |
| 异步复制 | 本地落盘即提交 | 可能丢数据 | 高 |
| 半同步 | 至少一个备库确认 | 通常不丢 | 中 |
| 多数派（Paxos） | 多数副本持久化 | 不丢（容忍少数故障） | 中 |

**RPO（恢复点目标）**：最多能丢多少数据；**RTO（恢复时间目标）**：多久能恢复服务。

### 1.5.5 OceanBase / seekdb 的日志与复制

- **clog**：事务日志，通过 **PALF** 落到磁盘。PALF 是 Paxos-backed Append-only Log File，日志流本身就是一个复制组的状态机复制日志。
- **Paxos 复制组**：每个 tablet 有多个副本（P/F/L），多数派持久化即提交。租约（lease）用于选主，避免每次读都要确认。
- **备库回放**：备库持续拉取日志并重放，重放同样遵循 redo/undo 语义。
- **恢复来源**：本地 clog + 备库日志 + 备份（PITR）。

## 1.6 小结：五条主线如何在一个查询里汇合

考虑一个看似普通的查询：

```sql
SELECT id, title, l2_distance(emb, :q) AS d
FROM docs
WHERE status = 'active' AND MATCH(content) AGAINST ('数据库')
ORDER BY d APPROXIMATE
LIMIT 10;
```

它同时触发了五条主线：

1. **存储**：从 SSTable 中按主键/索引定位候选行；memtable 与 SSTable 的合并视图保证读到最新版本。
2. **执行**：解析 → 重写（视图/子查询）→ CBO 决定"先倒排过滤还是先向量检索"→ 向量化执行。
3. **索引**：倒排索引（MATCH）与向量索引（APPROXIMATE）同时可用，优化器要选**连接顺序**。
4. **事务**：整个查询在一个 Read View 下执行，读到的是一致快照；如果期间有并发写，旧版本仍可见。
5. **恢复**：如果此刻崩溃，redo 会重放日志，undo 会回滚未提交事务，向量索引与倒排索引都从基表重放重建。

**这就是为什么"多模数据库"不是把三个数据库拼起来：** 拼起来的话，三个系统各有一份事务、各有一份恢复、各有一份可见性，无法保证"同一行的向量和标量在同一时刻一致"。而 seekdb 把它们放在同一个 ACID 事务域内，这是它与"MySQL + 向量库 + ES"拼装方案的本质差别。

---




# 第二部分 向量数据库：语义检索的数据结构与算法

本部分按 **embedding 与向量空间 → 相似度计算 → 精确与近似检索 → 向量索引 → 过滤与混合检索 → Recall/QPS/P99** 的顺序展开，正好对应题目给出的学习主线。

## 2.1 Embedding 与向量空间

### 2.1.1 从"符号匹配"到"语义匹配"

传统数据库的索引回答的是"相等/大于/前缀匹配"——这些谓词都是**离散的、精确的**。而向量检索回答的是"哪个东西更像这个"——这是一个**连续的、近似的、有程度差异**的问题。

**Embedding** 就是把一个对象（文本、图片、音频、用户行为）映射成 $\mathbb{R}^d$ 中的一个点：

$$
\phi: \mathcal{X} \to \mathbb{R}^d
$$

这个映射的关键性质是：**语义相近的对象，在向量空间中距离也相近**。这条假设是向量检索全部有效性的前提，也是它的全部脆弱性来源。

### 2.1.2 稠密 vs 稀疏

| 类型 | 形态 | 例子 | 检索方式 |
| --- | --- | --- | --- |
| 稠密（dense） | 大部分维度非零，d 通常 128–4096 | BGE、GTE、OpenAI text-embedding-3、CLIP | ANN（HNSW/IVF/PQ） |
| 稀疏（sparse） | 只有少量维度非零，维度等于词表大小 | BM25 向量、SPLADE | 倒排 + 剪枝 |

稀疏向量与倒排索引是同一数据结构的两种视角：**稀疏向量即倒排表**。BM25 检索之所以高效，是由于它只需遍历查询词对应的少量 posting list，而无需扫描整个向量空间。

### 2.1.3 维度、归一化与各向异性

**维度的意义**：维度 d 决定了表达能力与存储/计算成本。

| d | 典型模型 | 1M 条向量的 fp32 内存 |
| --- | --- | --- |
| 128 | 早期 ResNet / 小模型 | 512 MB |
| 384 | MiniLM、bge-small | 1.5 GB |
| 768 | BERT base、bge-base | 3 GB |
| 1024 | bge-large、text-embedding-3-small | 4 GB |
| 1536 | OpenAI text-embedding-ada-002 / 3-small | 6 GB |
| 3072 | text-embedding-3-large | 12 GB |
| 4096 | seekdb 的上限（`MAX_DIM_LIMITED = 4096`，见 `src/query/api/query/vector/ob_vector_index_util.h`） | 16 GB |

**归一化（L2 normalization）**：把向量缩放到单位球面：

$$
\hat{x} = \frac{x}{\|x\|_2}
$$

归一化之后，**内积、余弦相似度、L2 距离三者单调等价**（见 2.2）。这就是为什么很多系统会"先归一化再算内积"——它把三种度量的实现统一成了一种，并且让距离的取值范围变成 $[-1, 1]$ 或 $[0, 2]$，便于阈值过滤。

**各向异性（anisotropy）**：未经训练/微调的 embedding 往往分布在一个狭窄的锥形里（所有向量彼此都很相似，余弦相似度普遍偏高），这会导致"区分度差"。对策包括白化（whitening）、对比学习微调、温度缩放。

**维度灾难（curse of dimensionality）**：在高维空间里，最近邻与最远邻的距离比趋于 1：

$$
\lim_{d \to \infty} \frac{\max_i \|x - q_i\| - \min_i \|x - q_i\|}{\min_i \|x - q_i\|} \to 0
$$

直观理解：**高维空间里"近"和"远"失去区别**。这带来两个后果：

1. **空间划分类索引失效**：KD-tree、Ball-tree、R-tree 这类基于"把空间切成块"的结构，在高维下切块没有意义（每个块里都有差不多多的点），退化为全扫描。
2. **精确检索也不便宜**：即使暴力扫，$O(N \cdot d)$ 的乘法在高 d 下也很贵。

**但要注意**：真实的 embedding 并非均匀分布在整个超立方体里，而是集中在低维流形（manifold）上。这是 ANN 仍然有效的根本原因——**ANN 算法利用的是"数据实际占据的低维结构"，而不是名义维度**。

## 2.2 相似度度量

### 2.2.1 三种度量的数学定义

**相似度计算**（similarity computation）是向量检索的度量层：先确定用什么度量，再谈怎么算得快。

设查询 $q$，数据向量 $x$：

| 度量 | 定义 | 取值范围 | 越小越近？ |
| --- | --- | --- | --- |
| L2（欧氏距离） | $\|q - x\|_2 = \sqrt{\sum_i (q_i - x_i)^2}$ | $[0, \infty)$ | 是 |
| 内积 IP（Inner Product） | $q \cdot x = \sum_i q_i x_i$ | $(-\infty, \infty)$ | **否，越大越近** |
| 余弦相似度 Cosine | $\cos(q, x) = \dfrac{q \cdot x}{\|q\|\,\|x\|}$ | $[-1, 1]$ | **否，越大越近** |

**关键恒等式**：如果 $\|q\| = \|x\| = 1$（已归一化），则

$$
\|q - x\|_2^2 = \|q\|^2 + \|x\|^2 - 2\,q\cdot x = 2 - 2\cos(q,x)
$$

所以**归一化之后，L2 距离与余弦相似度一一对应**，排序结果完全相同：

$$
\|q - x\|_2^2 = 2 - 2\cos(q,x) \quad\Longrightarrow\quad \text{argsort 一致}
$$

这也解释了 PowerContext 里那句"把 L2 距离换算成语义相似度"的代码：

```
greatest(-1.0, least(1.0, 1.0 - distance * distance / 2.0)) >= :min_semantic_similarity
```

它把 L2 距离 $d$ 换算成 $\cos = 1 - d^2/2$（归一化向量的恒等式），再用一个余弦阈值过滤。这是**工程上很常见但容易写错**的一步——如果向量没有归一化，这个换算就是错的。

### 2.2.2 seekdb 的三种度量

seekdb 在 `ObVectorIndexDistAlgorithm` 中定义三种：

```cpp
enum ObVectorIndexDistAlgorithm {
  VIDA_L2 = 0,   // "l2"
  VIDA_IP = 1,   // "ip"
  VIDA_COS = 2,  // "cosine"
};
```

对应 SQL 里的 `DISTANCE=L2 / INNER_PRODUCT / COSINE`（`src/observer/vector_index/ob_vector_index_util.cpp`）。注意 DDL 里写的是 `INNER_PRODUCT`，但存成 `ip`。

**选择建议**：

| 场景 | 推荐 | 原因 |
| --- | --- | --- |
| 向量已归一化，且语义相似度用余弦 | COSINE 或 IP | 等价，IP 少一次除法，更快 |
| 向量未归一化，且"长度"本身有含义（如推荐系统的偏好强度） | IP | 保留模长信息 |
| 纯几何距离（如坐标、图像特征） | L2 | 有明确的物理意义 |

## 2.3 精确检索与近似检索：为什么精确不够

### 2.3.1 暴力检索的复杂度

**精确检索**（exact search / brute-force）保证结果一定是真正的 top-k；**近似检索**（approximate search, ANN）用一点点召回率换数量级的延迟下降。两者不是替代关系，而是按数据规模与精度要求分工。

精确 top-k 检索就是**线性扫描**：

```
for x in database:
    d = distance(q, x)
    maintain top-k by d
```

- **时间复杂度**：$O(N \cdot d)$ 次乘加。
- **空间**：$O(N \cdot d \cdot 4)$ 字节（fp32）。
- **SIMD 优化**：AVX2 一次 8 个 float，AVX-512 一次 16 个；用 FMA 指令可以进一步提速。GPU 上则是几千核并行，配合显存带宽。

**具体算一笔账**：1 亿条 768 维向量，fp32 占 **约 300 GB**，根本放不进单机内存。即使能放进去，每次查询要算 768 亿次乘加——单核 AVX-512 每秒约 100 GFLOPS 的话，也要 **约 0.8 秒**，还没算内存带宽。而用户期望是 **毫秒级**。

结论：**规模一大，精确检索在经济上不可行**。这不是工程问题，是物理问题。

### 2.3.2 近似检索的评价指标

近似检索（ANN）用"可能漏掉一些结果"换取速度，所以必须有一套指标来量化"漏了多少"和"快了多少"：

| 指标 | 定义 | 说明 |
| --- | --- | --- |
| **Recall@k** | $\dfrac{|\text{ANN 返回的 top-k} \cap \text{精确的 top-k}|}{k}$ | 最常用；也叫 recall@k |
| **Recall@R** | 前 R 个精确结果中被召回的比例 | 用于"候选集召回"场景 |
| **QPS** | 每秒查询数 | 吞吐 |
| **Latency P50/P90/P99/P999** | 延迟分位数 | 尾延迟才是用户体验 |
| **Build time** | 建索引耗时 | 影响上线速度 |
| **Memory / Disk** | 索引占用 | 影响单机容量与成本 |
| **Update cost** | 插入/删除/合并的代价 | 影响写入型业务 |

**为什么用 P99 而不是平均值**：向量检索的延迟分布是**长尾**的。平均延迟 10 ms 可能意味着 P99 是 200 ms——1% 的用户等了 200 ms。这在推荐/搜索场景是不可接受的。**工程上真正要优化的是尾延迟**。

### 2.3.3 精确检索什么时候仍然该用

不要教条地说"ANN 一定比暴力好"。以下场景暴力检索反而更优：

1. **数据量小**（如 < 10 万条），图索引的构建成本摊不平。
2. **维度极低**（如 d ≤ 8），距离计算极便宜，索引的遍历开销占比高。
3. **需要 100% 精确**，且候选集已被其他条件大幅缩小（如先按 `category` 过滤到 5000 行，再在这 5000 行里精确算距离）。
4. **向量分布极差**（如随机均匀），图索引的连通性优势消失。

seekdb 里就有这个判断：`MAX_HNSW_BRUTE_FORCE_SIZE = 20000`——当过滤后候选行数少于这个阈值时，直接暴力算距离比走图更划算。

## 2.4 近似最近邻的四条技术路线

ANN 算法可以粗分为四条路线，它们**不是互斥的**，实际系统往往是组合：

| 路线 | 核心思想 | 代表 | 优点 | 缺点 |
| --- | --- | --- | --- | --- |
| 空间划分 | 把空间切成块，只搜几个块 | KD-tree、Ball-tree、Annoy、R-tree | 精确性好、实现简单 | 高维退化、更新贵 |
| 量化 | 压缩向量，用近似距离 | PQ、OPQ、SQ、BQ、RQ、RaBitQ | 内存小、距离计算快 | 有量化误差，需精排 |
| 图 | 构建"邻居图"，贪心/束搜索 | HNSW、NSG、DiskANN、CAGRA、RoarGraph | 召回高、查询快、支持高维 | 构建贵、内存大、更新复杂 |
| 倒排聚类 | k-means 分桶，只搜几个桶 | IVF、IVFADC、IVF-PQ | 构建快、易并行、易过滤 | 边界样本易漏、聚类不平衡 |

### 2.4.1 空间划分与 IVF

**IVF（Inverted File Index）** 是最简单也最实用的 ANN 结构之一：

1. **训练**：对全量向量跑 k-means，得到 `nlist` 个聚类中心（centroid）。
2. **分配**：每个向量找到最近的中心，归入对应的倒排列表。
3. **查询**：查询向量找到最近的 `nprobe` 个中心，只在这些列表里搜。

```
训练：k-means → 中心 c1..c_nlist
建库：x → argmin_j ||x - c_j|| → list_j
查询：q → 取最近的 nprobe 个 list → 在这些 list 里算距离 → top-k
```

**关键参数**：

| 参数 | 含义 | 调参规律 |
| --- | --- | --- |
| `nlist` | 聚类中心数量 | 经验值 $\approx \sqrt{N}$ 到 $4\sqrt{N}$；太小则每个桶太大，太大则训练慢、桶太小 |
| `nprobe` | 查询时探测的桶数 | 越大 recall 越高、QPS 越低；典型 1–64 |
| `sample_per_nlist` | 每个中心用于训练的样本数 | 影响 k-means 收敛质量 |

**k-means 的加速**：

- **Elkan 加速**：利用三角不等式，跳过不可能更新中心的样本对，通常能快 2–3 倍。seekdb 里显式提供了 `KAT_ELKAN`（`ObKmeansAlgoType`，`src/query/api/query/vector/ob_vector_index_util.h`）。
- **小批量（MiniBatch）k-means**：用采样降低每轮计算量。
- **分层 k-means**：先粗聚类，再在簇内细分，降低 O(N·k·d) 的常数。

**IVF 的问题**：

1. **边界问题**：如果查询正好在两个簇的边界上，真正的近邻可能在另一个簇里，nprobe 不够就漏了。
2. **聚类不平衡**：某些簇特别大（数据分布倾斜），导致这些簇的扫描时间远超平均。
3. **训练与数据分布漂移**：数据分布变了，旧的聚类中心就不合适了，需要重训。
4. **删除**：删除一个向量只是从列表里移除，但列表会变长变短，需要周期性重建。

**IVFADC**：IVF + PQ。先用粗量化器（IVF）把搜索范围缩小，再用 PQ 压缩每个桶内的向量，从而在保持召回的同时大幅降低内存。这是 FAISS 里最经典的组合（`IndexIVFPQ`）。

### 2.4.2 量化：以 Product Quantization 为核心

量化是"用更少的比特表示向量"的技术。它的价值在于：

1. **内存**：fp32 → M 字节（M = 子空间数），压缩 `4d/M` 倍。
2. **距离计算**：预先算好查表，查询时只需 M 次查表 + M 次加法。

#### 2.4.2.1 Product Quantization（PQ）原理

PQ 的核心洞察是：**高维向量的最近邻，可以在"子空间分解"后分别近似，再把误差加起来**。

设向量 $x \in \mathbb{R}^d$，把它切成 $M$ 段：

$$
x = [u_1, u_2, \dots, u_M], \quad u_j \in \mathbb{R}^{d^*}, \quad d^* = d/M
$$

对**每一段**单独训练一个码本（codebook）$C_j = \{c_{j,0}, \dots, c_{j,k^*-1}\}$，$k^* = 256$（所以一个索引正好 1 字节）。

编码时，每段找到最近的质心：

$$
i_j = \arg\min_{i} \|u_j - c_{j,i}\|^2
$$

于是整个向量被压缩成 $M$ 个字节的**编码**：

$$
x \approx [c_{1,i_1}, c_{2,i_2}, \dots, c_{M,i_M}]
$$

**压缩率**：fp32 原向量 $4d$ 字节 → $M$ 字节。例如 $d=768, M=96$：$3072 \to 96$ 字节，压缩 **32 倍**。

#### 2.4.2.2 非对称距离计算（ADC）

PQ 最漂亮的地方是**如何快速算距离**。展开平方 L2：

$$
\|q - x\|^2 = \sum_{j=1}^{M} \|u_j - v_{j}\|^2
$$

其中 $q$ 被切成 $u_1..u_M$，$x$ 的近似是 $v_j = c_{j,i_j}$。

**ADC（Asymmetric Distance Computation）**：**不量化查询**，只量化数据库向量。

1. 对每个子空间 $j$、每个质心 $i$，预计算 $d_{j,i} = \|u_j - c_{j,i}\|^2$，得到一个 $M \times 256$ 的**查找表（LUT）**。
2. 对数据库中的每个编码 $(i_1, \dots, i_M)$，距离就是：

$$
\text{dist}(q, x) \approx \sum_{j=1}^{M} \text{LUT}[j][i_j]
$$

**复杂度**：建表 $O(M \cdot 256 \cdot d^*)$ = $O(256 d)$；每个候选 $O(M)$ 次查表 + 加法。**M 通常远小于 d，所以每个候选的距离计算从 $O(d)$ 降到 $O(M)$。**

![Product Quantization 与 ADC](images/03-pq-adc.png)

<p align="center"><sub>图 3　PQ：子空间划分 + 码本量化得到 M 字节编码；ADC 用查表把每个候选的距离计算降到 O(M)</sub></p>


对比 **SDC（Symmetric Distance Computation）**：查询也量化，用质心之间的距离表。SDC 更快（表更小），但**有偏**（查询被量化引入了额外误差），所以实践中 **ADC 更常用**。

#### 2.4.2.3 量化误差的来源

PQ 的误差来自两处：

1. **量化误差**：质心不能完全表示原始子向量。子空间越小（$d^*$ 越小），越容易量化准确，但 M 越大、编码越长。
2. **近似误差**：用近似距离排序，可能把真正的近邻排到后面。

**关键权衡**：

| 调整 | recall | 内存 | 距离计算 |
| --- | --- | --- | --- |
| M 增大（子空间更细） | ↑ | ↑ | ↑ |
| k* 增大（质心更多） | ↑ | 编码不变（log k* 比特） | 建表 ↑ |
| 精排（refine） | ↑↑ | 需保留原始向量 | ↑ |

#### 2.4.2.4 OPQ：让 PQ 更好

标准 PQ 有个问题：**它假设各子空间独立且方差相近**，但实际上各维度的方差差异很大（有的维度变化剧烈，有的几乎恒定）。把高方差和低方差的维度混在同一个子空间里，量化误差会很大。

**OPQ（Optimized Product Quantization）** 的做法：先学一个旋转矩阵 $R$，把向量旋转一下，让能量在各子空间上尽量均匀分布，再做 PQ：

$$
\tilde{x} = R x, \quad \text{然后对 } \tilde{x} \text{ 做 PQ}
$$

旋转是正交变换，**不改变欧氏距离**（$\|Rq_1 - Rq_2\| = \|q_1 - q_2\|$），所以是"无损"的。查询时也用同一个 $R$ 变换。

这是"用一点查询侧的计算，换巨大的编码质量提升"的经典例子。

#### 2.4.2.5 其它量化方案

| 方案 | 每个维度的比特 | 特点 |
| --- | --- | --- |
| **SQ8** | 8 bit（1 字节） | 每维独立量化到 256 个桶，实现极简，压缩 4 倍，精度损失小 |
| SQ6 / SQ4 | 6 / 4 bit | 更激进，精度损失明显 |
| **BQ（Binary Quantization）** | 1 bit | 每维只保留符号位，压缩 32 倍；距离用 popcount，极快；精度损失大，需要 refine |
| **RQ（Residual Quantization）** | 可变 | 多级量化，每级量化残差，逐级细化 |
| **RaBitQ** | 1–9 bit | 基于随机变换 + 标量量化，有理论保证的误差界，支持精确精排 |

**seekdb 的量化选项**对应到索引类型：

| 索引类型 | 量化方式 | 适用 |
| --- | --- | --- |
| `HNSW` | 不量化（fp32） | 精度优先、内存充足 |
| `HNSW_SQ` | 标量量化（SQ8） | 内存敏感、精度要求中等 |
| `HNSW_BQ` | 二值量化（BQ） | 内存极敏感、可接受精排 |
| `IVF_FLAT` | 不量化 | 中等规模、精度优先 |
| `IVF_SQ8` | SQ8 | 内存敏感 |
| `IVF_PQ` | PQ | 超大规模、内存极限 |

#### 2.4.2.6 精排（refine / rerank）

量化的误差可以通过**两阶段检索**来补偿：

```
第一阶段：用量化向量快速找出 top-k'（k' > k，比如 k'=4k）
第二阶段：用原始 fp32 向量对 k' 个候选精确算距离，重新排序，取 top-k
```

seekdb 的 `refine_k_` 默认值就是 **4.0**（`DEFAULT_REFINE_K = 4.0`），`refine_type_ = 0` 表示 `FP32` 精排。

**这是所有量化方案的标准配套**：不精排的 PQ 是"便宜但粗糙"，加了精排才是"便宜且够用"。

### 2.4.3 图索引：以 HNSW 为核心

#### 2.4.3.1 HNSW 的结构

HNSW（Hierarchical Navigable Small World）是一种**多层可导航小世界图**：

```
Layer 2:  A ---------> D
          |            ^
          v            |
Layer 1:  A --> B --> D --> F
          |     ^      |
          v     |      v
Layer 0:  A-B-C-D-E-F-G-H-I-J-K-L-M-N-O-P  (所有点)
```

- **第 0 层**：包含所有向量，是"精搜层"。
- **更高层**：是第 0 层的**稀疏子图**，用于"快速导航"。
- **每个节点在第 l 层出现的概率**按指数衰减：$p_l = p_0 \cdot (1/M)^l$ 之类的几何分布。所以层数约 $O(\log N)$。

![HNSW 分层可导航小世界图](images/02-hnsw-layers.png)

<p align="center"><sub>图 2　HNSW：上层稀疏负责跳跃导航，第 0 层稠密负责精搜；ef_search 控制束搜索宽度</sub></p>


**为什么这样设计**：单层小世界图（如 NSW）已经有"长边快速跳转 + 短边精细搜索"的特性，但长边会破坏局部性。分层之后，**高层只负责跳跃，低层负责精搜**，兼顾了速度与精度。

#### 2.4.3.2 搜索过程

```
1. 从顶层（最稀疏）的入口点 entry 出发
2. 在当前层做贪心搜索：不断移动到"离查询更近"的邻居，直到无法改进
3. 下降一层，用当前层的局部最优作为下一层的入口
4. 重复直到第 0 层
5. 在第 0 层做束搜索（beam search），维护一个大小为 efSearch 的候选集，
   返回其中最近的 k 个
```

**`efSearch` 的作用**：它控制第 0 层束搜索的宽度。

- `efSearch` 小 → 探索少 → 快，但可能错过近邻 → recall 低。
- `efSearch` 大 → 探索多 → 慢，但更可能找到近邻 → recall 高。

**recall 随 efSearch 上升是"先快后慢"的曲线**，存在收益递减点。这就是调参的核心：**找到 recall 曲线开始变平的 efSearch**。

#### 2.4.3.3 构建过程

```
for each new vector x:
    从顶层 entry 贪心下降到第 1 层，得到各层入口
    for l from min(level(x), top) down to 0:
        在第 l 层以 efConstruction 为宽度做束搜索，得到候选邻居集 W
        用"邻居选择启发式"从 W 中选 M 个邻居
        为 x 与这些邻居建立双向边
        如果邻居的边数超过上限（第 0 层 2M，上层 M），则修剪
```

**邻居选择启发式（neighbor selection heuristic）**：不是简单地"选最近的 M 个"，而是要**保证方向多样性**：

```
if 候选 p 到 x 的距离 < 已选邻居 q 到 p 的距离:
    选择 p（因为 p 提供了一条"独立于 q"的方向）
else:
    跳过 p
```

这个启发式很关键：如果只选最近的 M 个，它们可能都挤在同一个方向上（"冗余邻居"），导致图在某些方向上"没有出口"，搜索会卡住。

#### 2.4.3.4 参数与复杂度

| 参数 | 含义 | 典型值 | 影响 |
| --- | --- | --- | --- |
| `M` | 每个节点的最大邻居数（第 0 层为 2M） | 8–64 | 越大 recall 越高、内存越大、构建越慢 |
| `efConstruction` | 构建时的候选集宽度 | 100–500 | 越大图质量越高、构建越慢 |
| `efSearch` | 查询时的候选集宽度 | 50–500 | 越大 recall 越高、延迟越高 |

**内存估算**：

$$
\text{Mem} \approx N \times (2M) \times 4 \text{ bytes} + N \times d \times 4 \text{ bytes}
$$

前一项是图结构（邻居 ID），后一项是原始向量。对 $N = 10^8, M = 32, d = 768$：

- 图结构：$10^8 \times 64 \times 4 = 25.6$ GB
- 原始向量：$10^8 \times 768 \times 4 = 307$ GB

**原始向量才是大头**。这就是为什么几乎所有大规模系统都要做量化：**图结构相对小，向量本身才是内存瓶颈**。

#### 2.4.3.5 删除与更新

HNSW 的删除是公认的难点：

| 方案 | 做法 | 优点 | 缺点 |
| --- | --- | --- | --- |
| 软删除（tombstone） | 标记删除，查询时跳过 | 简单、O(1) | 内存不回收，图逐渐"空洞化" |
| 修复邻居 | 删除节点后，把它的邻居互相连起来 | 保持图连通性 | 实现复杂，可能破坏可达性 |
| 重建 | 定期全量重建 | 图质量最好 | 代价高 |

**工程上的常见折中**：软删除 + 定期合并重建。这和 LSM 的"墓碑 + compaction"是同一个思路。

#### 2.4.3.6 DiskANN / Vamana：把图放到磁盘

当向量放不进内存时，DiskANN 的思路是：

- **图结构和压缩向量（PQ）放内存**，原始向量放 SSD。
- 搜索时先在内存里用压缩距离遍历图，找到候选；再用 SSD 上的原始向量做精排。
- 用**缓存**（把访问频繁的节点留在内存）减少 SSD 随机读。

Vamana 是 DiskANN 的图构建算法，它的关键改进是**在构建时也考虑"查询分布"**（用查询集引导图结构），以及**鲁棒的邻居剪枝（robust prune）**。

#### 2.4.3.7 CAGRA：GPU 上的图索引

CAGRA（CUDA Graph）是 NVIDIA cuVS/RAFT 里的 GPU ANN 算法：

- **构建**：先用 NN-Descent 构建一个中间 k-NN 图（degree 较大，如 128），再用**排序剪枝（rank-based pruning）+ 反向边**优化成最终图（degree 如 32–64）。
- **搜索**：整个图在 GPU 显存里，用**大规模并行**的束搜索：一次迭代同时扩展所有 frontier 节点。
- **过滤**：支持 GPU 上的过滤 UDF（按 tenant/ACL/时间戳），也支持位图过滤。

CAGRA 的优势是**吞吐极高**（适合批量查询），劣势是**显存受限**且**单查询延迟不一定最优**。

seekdb 在 `amd-cagra-submit-v0` 分支上实现了 GPU CAGRA 的支持（`perf(vector): scale CAGRA NN-Descent iterations with dimension`、`fix(vector): build and persist GPU CAGRA on offline vector index DDL`），说明它把 GPU 作为可选的构建/检索后端。

#### 2.4.3.8 RoarGraph：跨模态检索的特殊图

本报告调研的论文中，RoarGraph 的分析最为深入完整。

**论文**：RoarGraph: A Projected Bipartite Graph for Efficient Cross-Modal Approximate Nearest Neighbor Search，Meng Chen, Kai Zhang, Zhenying He, Yinan Jing, X. Sean Wang（复旦大学），**VLDB 2024**（PVLDB Vol.17, pp.2735–2749），[arXiv:2408.08933](https://arxiv.org/abs/2408.08933)。

**问题**：跨模态检索（cross-modal ANNS）——用**一个模态**的向量作查询，检索**另一个模态**的向量。

- 例：文本 query → 图片库（以文搜图）；图片 query → 文本库。
- 多模态模型（CLIP 等）把不同模态映射到**同一个**向量空间，所以"理论上"可以用同一套 ANN。
- **但实际上**：不同模态的 embedding 存在**分布差异（distribution gap）**。文本向量和图片向量虽然在同一空间，但各自占据不同的区域。

**关键发现（OOD 现象）**：论文把跨模态查询称为 **Out-of-Distribution（OOD）** 查询——相对于底库数据而言，查询是"分布外"的。并量化分析出两个性质：

1. **OOD 查询在空间中偏离底库数据**（spatially deviate）。
2. **OOD 查询的 k 近邻彼此之间距离很远**（k-nearest neighbors are distant from each other）。

**为什么这破坏了现有 ANN**：HNSW/NSG/DiskANN 的设计假设是：

- 查询与底库同分布（所以从底库中的入口点出发能"走向"查询）；
- 近邻彼此聚集（所以局部贪心能收敛）。

而 OOD 查询同时违反了这两条：**入口点在错误的地方，近邻又彼此分散**，导致贪心搜索要么走不到，要么走偏。

**RoarGraph 的思路**：**pRojected bipartite Graph**——在"查询分布"的引导下构建图：

- **二部图（bipartite）**：图上的节点分成两类——**数据侧**（底库向量）与**查询侧**（可能的查询向量/查询分布）。
- **投影（projected）**：把"数据侧 ↔ 查询侧"的跨模态关系，投影成数据侧内部的"可导航边"。也就是说，**用查询分布来决定数据点之间怎么连边**，而不是用底库自身的近邻关系来连边。
- 这样，查询（OOD）从进入图的那一刻起，就能沿着"朝查询方向"的边快速接近目标。

**效果**：论文报告在多个跨模态数据集上，**90% recall 下检索速度最高提升 3.56 倍**，同时索引内存保持较小。

**对"多模数据库"的启示**（核心三点）：

1. **"同一向量空间"不等于"同一分布"**。多模态 embedding 即使维度相同、余弦可比，模态间的分布差异依然会让标准 ANN 退化。**这是多模数据库必须正视的工程现实。**
2. **索引结构应该对"查询分布"负责，而不只是对"数据分布"负责。** 传统 ANN 只建一次图、对所有查询一视同仁；跨模态场景下，查询分布是**已知且可采样**的（比如线上真实 query 日志），完全可以把它纳入索引设计。
3. **这为"多模数据库的向量索引"提供了一个新维度**：不仅要支持"稠密/稀疏""精确/近似"，还要支持"单模态/跨模态"的索引策略选择。

### 2.4.4 稀疏向量与倒排索引

稀疏向量（如 SPLADE、BM25）在 seekdb 里由 `SPIV`（sparse inverted vector）和 `SINDI`（sparse inverted index）承担，对应算法类型 `VIAT_SPIV` / `VIAT_IPIVF`。

**为什么稀疏向量需要专门的索引**：

- 维度等于词表大小（几万到几十万），但每个向量只有几十到几百个非零值。
- 稠密 ANN 无法处理这种"超高维稀疏"。
- 倒排索引天然适配：**只对非零维度建 posting list**。

**seekdb 的稀疏参数**（`ObVectorIndexParam` 中）：

| 参数 | 含义 |
| --- | --- |
| `PRUNE` | 是否在构建时剪枝（去掉低权重的维度） |
| `REFINE` | 是否精排 |
| `DROP_RATIO_BUILD` | 构建时丢弃的权重比例 |
| `DROP_RATIO_SEARCH` | 查询时丢弃的比例 |
| `SIMILARITY` | 相似度阈值 |

这些参数说明了一件事：**稀疏向量检索的核心矛盾是"召回 vs 噪声"**——BM25/SPLADE 的权重分布很长尾，保留多少尾部维度直接决定 precision。




## 2.5 过滤与混合检索

这是"向量数据库"与"多模数据库"分野的地方。**纯向量库只需要回答"最相似的是什么"；多模数据库必须回答"在满足条件的那些行里，最相似的是什么"。**

### 2.5.1 三种过滤策略

设查询为 `WHERE <标量谓词> ORDER BY <向量距离> APPROXIMATE LIMIT k`。

| 策略 | 做法 | 优点 | 缺点 |
| --- | --- | --- | --- |
| **Pre-filter（前置过滤）** | 先用标量索引/全表扫找出满足条件的行集合，再在这个集合里做精确/近似检索 | 结果**绝对正确**（不会漏掉满足条件的近邻） | 候选集大时等于全表扫；候选集小时要重建/裁剪图 |
| **Post-filter（后置过滤）** | 先在全库做 ANN 得到 top-k'，再用标量条件过滤，不足 k 条就扩大 k' 重试 | 实现简单、ANN 结构不动 | 如果满足条件的行很少，可能"翻遍很多页"才凑够 k 条；有**召回上限** |
| **In-filter（过滤内嵌 / filtered ANN）** | 把谓词下推进 ANN 的遍历过程：遍历到节点时先判断它是否满足条件，不满足就跳过，但**仍然继续探索** | 兼顾正确性与效率，是图索引的主流做法 | 图连通性被破坏时可能"走不到"满足条件的区域；需要特殊处理 |

**三者的适用区间（关键直觉）**：

- **选择率极低**（比如 `WHERE id = 42`）→ 直接用主键/唯一索引，根本不需要向量索引。
- **选择率低**（1%–10%）→ **pre-filter** 通常最优：候选集小，扫描便宜，还能保证正确。
- **选择率中等**（10%–50%）→ **in-filter** 通常最优：既不让候选集爆炸，又不至于让图走不到。
- **选择率高**（>50%）→ **post-filter** 或干脆全库 ANN：过滤条件几乎不过滤掉什么。

### 2.5.2 为什么 in-filter 会破坏图连通性

这是理解过滤检索的关键。

HNSW 的搜索是"贪心走向离查询更近的邻居"。如果某些节点被谓词**禁止访问**，那么：

1. 原本用来"跨越大跳跃"的长边可能连接到一个被过滤的节点 → 走不通。
2. 结果就是搜索被困在一个小区域里，**永远找不到满足条件的近邻**（即使它们存在）。
3. 极端情况下，**满足条件的节点在图中形成孤岛**，从入口点无法到达。

![过滤策略与选择率的关系](images/07-filter-strategies.png)

<p align="center"><sub>图 4　选择率决定过滤策略：主键等值走标量索引，窄选择率 pre-filter，中等 in-filter，宽选择率 post-filter</sub></p>


**学术界的应对**：

| 方案 | 思路 |
| --- | --- |
| **ACORN** | 在遍历时维护"已访问但被过滤"的节点，允许**两段跳**（two-hop）绕过被过滤节点；并自适应地在 in-filter 与 post-filter 之间切换 |
| **UNIFY** | 构建一个统一的图，把标量属性编码进图结构（如按属性分区的多层图） |
| **Filtered-DiskANN** | 把过滤属性作为图的"分区键"，保证同属性的节点在图上是连通的 |
| **位图加速** | 用 Roaring Bitmap 表示"满足条件的 vid 集合"，遍历时 O(1) 判断 |

### 2.5.3 seekdb 的四种向量扫描计划

seekdb 把上述策略实现为四种 `ObVecIndexType`（`src/query/api/query/vector/ob_vector_index_util.h:149`）：

```cpp
enum ObVecIndexType : uint8_t {
  VEC_INDEX_INVALID = 0,
  VEC_INDEX_POST_WITHOUT_FILTER = 1,  // 无过滤的纯向量扫描
  VEC_INDEX_PRE = 2,                  // 先走普通索引取候选，再向量精排
  VEC_INDEX_POST_ITERATIVE_FILTER = 3,// 过滤下推进 hnsw iterator
  VEC_INDEX_ADAPTIVE_SCAN = 4         // 自适应：在 pre/post/in-filter 之间选
};
```

对应四条"尝试路径"（`ObVecIdxAdaTryPath`）：

```cpp
VEC_INDEX_PRE_FILTER = 1,       // 前置过滤
VEC_INDEX_ITERATIVE_FILTER = 2, // 迭代过滤（in-filter）
VEC_INDEX_IN_FILTER = 3,        // 内嵌过滤
VEC_INDEX_POST_FILTER = 4       // 后置过滤
```

**注意 `VEC_INDEX_ADAPTIVE_SCAN` 的存在**：这说明 seekdb 认为"选哪种过滤策略"是一个**运行时才知道答案**的问题——因为真实的选择率取决于数据分布和谓词。所以它会在多个路径之间尝试，选第一个满足 `LIMIT` 的路径。

### 2.5.4 代价模型与那些"魔数"

seekdb 在 `ObVecIdxExtraInfo`（同文件 `:314`）里定义了一组阈值：

```cpp
static constexpr double DEFAULT_SELECTIVITY_RATE = 0.3;            // 30%
static constexpr double DEFAULT_PRE_RATE_FILTER_WITH_ROWKEY = 0.35;// 35%
static constexpr double DEFAULT_PRE_RATE_FILTER_WITH_IDX = 0.15;   // 15%
static constexpr double DEFAULT_SINDI_SELECTIVITY_RATE = 0.1;      // 10%
static const uint64_t MAX_HNSW_BRUTE_FORCE_SIZE = 20000;           // 2 万
static const uint64_t MAX_HNSW_PRE_ROW_CNT_WITH_ROWKEY = 1000000;  // 100 万
static const uint64_t MAX_HNSW_PRE_ROW_CNT_WITH_IDX = 300000;      // 30 万
static constexpr double DEFAULT_IVFPQ_SELECTIVITY_RATE = 0.9;      // 90%
```

这些数字可以这样解读：

| 常量 | 含义 | 工程逻辑 |
| --- | --- | --- |
| `DEFAULT_SELECTIVITY_RATE = 0.3` | 通用选择率阈值 | 选择率低于 30% 时，认为"过滤有效"，值得走 pre-filter |
| `PRE_RATE_FILTER_WITH_ROWKEY = 0.35` | 用主键做过滤时的阈值 | 主键过滤效率最高（可以直接定位），所以阈值放宽到 35% |
| `PRE_RATE_FILTER_WITH_IDX = 0.15` | 用普通二级索引过滤时的阈值 | 二级索引要回表，代价更高，所以阈值收紧到 15% |
| `SINDI_SELECTIVITY_RATE = 0.1` | 稀疏索引的选择率 | 稀疏索引的 posting list 很长，10% 就该走过滤 |
| `MAX_HNSW_BRUTE_FORCE_SIZE = 20000` | 候选行数低于 2 万时直接暴力 | 2 万 × 768 维的距离计算比遍历图便宜 |
| `MAX_HNSW_PRE_ROW_CNT_WITH_ROWKEY = 1e6` | 主键 pre-filter 的上限 100 万行 | 超过这个量级，pre-filter 的候选集太大，不如 in-filter |
| `MAX_HNSW_PRE_ROW_CNT_WITH_IDX = 3e5` | 二级索引 pre-filter 的上限 30 万行 | 回表代价高，上限更低 |
| `IVFPQ_SELECTIVITY_RATE = 0.9` | IVF-PQ 的选择率阈值是 90% | 因为 PQ 本身有量化误差，IVF 的桶又可能漏，所以对"过滤"更保守——几乎总是走过滤，让倒排来保证召回 |

**该表给出向量检索部分的定量结论**：**不存在"最优的过滤策略"，只有"在当前选择率、索引类型与基数下代价最低的过滤策略"。**

### 2.5.5 混合检索（Hybrid Search）

"混合检索"有两个含义，都要掌握：

#### 含义一：结构化过滤 + 向量排序（上面讲的那种）

这是"标量条件 + 向量相似度"的融合，属于**同一行内不同列**的协同。

#### 含义二：多路召回 + 分数融合（不同索引/不同模态）

这是"关键词检索 + 语义检索"的融合，属于**不同检索通道**的协同。

**为什么要融合**：

- **关键词检索（BM25/倒排）** 擅长精确匹配：产品型号、人名、专有名词、罕见词。
- **向量检索（ANN）** 擅长语义匹配：同义、改写、跨语言、模糊描述。
- 两者**互补**：只用关键词会漏掉"换个说法"的结果；只用向量会漏掉"必须精确命中"的结果。

**融合方法**：

| 方法 | 公式 / 做法 | 优点 | 缺点 |
| --- | --- | --- | --- |
| **加权求和（weighted sum）** | $s = \alpha \cdot s_{\text{vec}} + (1-\alpha) \cdot s_{\text{lex}}$ | 直观、可调 | 需要把两路分数**归一化到同一量纲**，否则不可比 |
| **RRF（Reciprocal Rank Fusion）** | $s(d) = \sum_{c} \dfrac{w_c}{k + \text{rank}_c(d)}$ | **只用排名，不用分数**，天然无量纲问题；鲁棒 | 丢弃了分数强度信息 |
| **ColBERT / MaxSim（后期交互）** | 每个 token 一个向量，query token 与 doc token 做最大相似度求和 | 细粒度语义匹配，精度接近 cross-encoder | 存储与计算成本高 |
| **Cross-encoder 重排** | 把 query+doc 拼起来过一个模型打分 | 精度最高 | 太慢，只能用于 top-100 重排 |

**RRF 是工程上最常用的**，因为：

1. 它**不需要调分数权重**（只需要一个排名常数 $k$，通常 60）。
2. 它对两路分数的分布差异**天然免疫**（只用排名）。
3. 它可以**方便地加通道**（多模态、多索引、多版本）。

**PowerContext 的实现**：它的 `Topic Memory` 检索就是一个**四通道 RRF**：

```python
TOPIC_MODE_CHANNELS = {
    "fts":    ("topic_fts", "detail_fts"),
    "vector": ("topic_vector", "detail_vector"),
    "hybrid": ("topic_fts", "topic_vector", "detail_fts", "detail_vector"),
}
```

即：`topic_fts`（主题全文）、`topic_vector`（主题向量）、`detail_fts`（明细全文）、`detail_vector`（明细向量）四个通道，每个通道给出一个排名，再用 RRF 融合：

$$
\text{score}(d) = \sum_{c \in \text{channels}} \frac{w_c}{k + \text{rank}_c(d)}, \quad k = 60
$$

（见 `src/powercontext/artifacts/fusion.py` 的 `fuse_rrf`，`rank_constant` 默认 60，并做了 `Fraction`/`Decimal` 的精确累加以避免浮点溢出。）

**这个实现里有两个细节值得学习**：

1. **`upper` 归一化**：RRF 的原始和会随通道数变化，所以它把结果除以"所有通道都把 d 排在第 1 位"时的理论上限 $\sum_c w_c/(k+1)$，使分数落在 $[0,1]$，**跨配置可比**。
2. **精确累加**：用 `Fraction`/`Decimal` 而非 float，避免大量小分数累加时的精度损失——这是"工程级"和"能跑就行"的区别。

## 2.6 Recall、QPS、P99 的工程三角

### 2.6.1 三角关系

```
                召回率 (Recall)
                    /\
                   /  \
                  /    \
                 /      \
                /        \
          QPS /__________\ P99 延迟
```

**三者的关系不是线性的，而是 Pareto 前沿**：

- 提高 recall（增大 efSearch / nprobe / refine_k）→ 延迟上升 → QPS 下降。
- 降低延迟（减小 efSearch）→ recall 下降。
- 提高 QPS（加机器、加缓存、降 efSearch）→ 单查询资源减少 → 可能 recall 下降。

**没有"三赢"的方案，只有"在某个 recall 目标下，延迟最低"的方案。**

### 2.6.2 如何调参：找 Pareto 拐点

标准做法：

1. **固定一个 recall 目标**（业务能接受的最低值，比如 95%）。
2. **扫描参数**（efSearch / nprobe / refine_k），每个参数组合测一遍。
3. **画 recall–latency 曲线**，找"recall 达到目标且延迟最低"的那个点。
4. **验证 P99**（不是平均值！），确认尾延迟可接受。

**经验规律**：

- HNSW 的 recall–efSearch 曲线是**先陡后平**的：efSearch 从 50 增到 200 可能 recall 从 90% 到 98%，但从 200 到 800 只从 98% 到 99.5%，延迟却翻 4 倍。
- IVF 的 recall–nprobe 曲线类似，但更"线性"一些，且**有天花板**（受聚类边界影响）。
- **加精排（refine）通常是最划算的 recall 提升手段**：多算 k' 个精确距离，比把 efSearch 调大便宜得多。

![Recall 与延迟的 Pareto 前沿](images/06-recall-latency.png)

<p align="center"><sub>图 5　Recall–Latency 的 Pareto 前沿（示意曲线）：找到 recall 开始变平的拐点，而不是一味增大 ef_search</sub></p>


### 2.6.3 P99 尾延迟的来源

向量检索的 P99 往往比 P50 差一个数量级，原因通常是：

| 来源 | 机制 | 对策 |
| --- | --- | --- |
| **缓存未命中** | 图节点/向量在磁盘上，第一次访问要 IO | 预热、缓存热点、内存索引 |
| **页错误（page fault）** | mmap 的向量文件被换出 | 锁定内存、预读 |
| **锁竞争** | 并发查询/更新争用索引锁 | 读写分离、无锁结构、分片 |
| **合并/compaction** | 后台任务抢占 CPU/IO | 限速、错峰、资源隔离 |
| **GC / 内存分配** | 大对象分配、内存池 | 对象池、arena 分配器 |
| **NUMA 效应** | 跨 socket 访问内存 | NUMA 绑定、本地分配 |
| **CPU 频率波动** | 睿频、功耗墙 | 性能模式、绑核 |
| **查询倾斜** | 某些查询的候选集特别大 | 查询分类、超时降级 |
| **批处理排队** | 请求在队列里等待 | 队列长度上限、快速拒绝 |
| **日志/持久化** | 索引刷盘阻塞查询 | 异步刷盘、双缓冲 |

**P99 优化的核心思想**：**P50 靠算法，P99 靠工程。**

### 2.6.4 基准测试的方法学（常见误差来源）

| 常见错误 | 正确做法 |
| --- | --- |
| 用训练集当测试集 | 训练/测试严格分离（尤其 PQ 的码本训练） |
| 不算 ground truth 就报 recall | 用精确暴力检索算出真实 top-k 作为 ground truth |
| 只测冷启动 | 先 warmup 若干轮，再测稳态 |
| 只测单线程 | 测不同并发梯度（1/4/8/16/32/64），画 QPS–延迟曲线 |
| 只报平均延迟 | 必须报 P50/P90/P99/P999 |
| 用 `LIMIT 1` 测 | 至少 `LIMIT 10`/`100`，因为 top-k 越大，recall 越难 |
| 忽略索引构建时间 | 构建时间是"上线速度"的核心指标 |
| 不测内存 | 内存决定单机容量，进而决定总成本 |

## 2.7 seekdb 的向量能力全景

### 2.7.1 数据类型与函数

| 类型 / 函数 | 说明 | 代码位置 |
| --- | --- | --- |
| `VECTOR(d)` | 稠密向量，d 为维度 | `src/oblib/common/udt/ob_vector_type.h` |
| `SPARSE VECTOR` | 稀疏向量 | `src/storage/vector_type/ob_sparse_vector_ip_distance.*` |
| `L2_DISTANCE(a,b)` | 欧氏距离 | `src/storage/vector_type/ob_vector_l2_distance.*` |
| `IP_DISTANCE(a,b)` | 内积距离 | `ob_vector_ip_distance.*` |
| `COSINE_DISTANCE(a,b)` | 余弦距离 | `ob_vector_cosine_distance.*` |
| `L1_DISTANCE(a,b)` | 曼哈顿距离 | `ob_vector_l1_distance.*` |
| `NORM(x)` | 向量模长 | `ob_vector_norm.*` |
| `ADD / SUB / DIV` | 向量算术 | `ob_vector_add.*` / `ob_vector_div.*` |
| `EMBED(model, text)` | 调用模型生成向量 | `src/sql/engine/expr/ob_expr_ai/ob_expr_ai_embed.*` |
| `RERANK(model, ...)` | 调用重排模型 | `ob_expr_ai_rerank.*` |

**维度上限**：`MAX_DIM_LIMITED = 4096`（`src/query/api/query/vector/ob_vector_index_util.h:135`）。

### 2.7.2 索引类型与参数

**索引类型**（`ObVectorIndexAlgorithmType`）：

| 类型 | 全称 | 量化 | 结构 |
| --- | --- | --- | --- |
| `HNSW` | Hierarchical Navigable Small World | 无（fp32） | 分层图 |
| `HNSW_SQ` | HNSW + Scalar Quantization | SQ8 | 分层图 + 标量量化 |
| `HNSW_BQ` | HNSW + Binary Quantization | BQ（1 bit） | 分层图 + 二值量化 |
| `HGRAPH` | 分层图（VSAG 内部类型） | 可变 | 图 |
| `IVF_FLAT` | IVF + 原始向量 | 无 | 倒排聚类 |
| `IVF_SQ8` | IVF + SQ8 | SQ8 | 倒排聚类 |
| `IVF_PQ` | IVF + PQ | PQ | 倒排聚类 + 乘积量化 |
| `SPIV` / `SINDI` | Sparse Inverted Vector Index | — | 稀疏倒排 |
| `IPIVF` | Inner-Product IVF | — | 稀疏内积倒排 |

**DDL 参数全集**（`src/observer/vector_index/ob_vector_index_util.cpp:245-480`）：

| 参数 | 取值 | 作用 |
| --- | --- | --- |
| `DISTANCE` | `L2` / `INNER_PRODUCT` / `COSINE` | 距离度量 |
| `LIB` | `VSAG` / `OB` | 使用哪个索引实现库 |
| `TYPE` | 上表九种 | 索引算法 |
| `M` | 整数 | HNSW 每节点邻居数 |
| `EF_CONSTRUCTION` | 整数 | HNSW 构建时的候选宽度 |
| `EF_SEARCH` | 整数 | HNSW 查询时的候选宽度（可被查询级 `PARAMETERS(ef_search=...)` 覆盖） |
| `NLIST` | 整数 | IVF 聚类中心数 |
| `SAMPLE_PER_NLIST` | 整数 | IVF 每个中心的训练样本数 |
| `REFINE_TYPE` | `FP32` | 精排时使用原始向量的精度 |
| `REFINE_K` | 浮点，默认 4.0 | 精排倍率（粗筛 k×refine_k 个） |
| `REFINE` | `TRUE` / `FALSE` | 是否开启精排 |
| `NBITS` | 整数 | 量化比特数 |
| `BQ_BITS_QUERY` | 整数，默认 32 | BQ 查询的位宽 |
| `BQ_USE_FHT` | `TRUE` / `FALSE` | BQ 是否使用快速 Hadamard 变换 |
| `PRUNE` | `TRUE` / `FALSE` | 稀疏向量是否剪枝 |
| `DROP_RATIO_BUILD` | 浮点 | 构建时丢弃的权重比例 |
| `DROP_RATIO_SEARCH` | 浮点 | 查询时丢弃的比例 |
| `SIMILARITY` | 浮点 | 相似度阈值 |
| `SYNC_MODE` | `IMMEDIATE` / `MANUAL` / `ASYNC` | 索引与数据的同步方式 |
| `SYNC_INTERVAL` | 时间字符串 | 同步周期（`ASYNC` 时有效） |
| `MODEL` | 模型名 | 用于 `EMBED` 的模型 |
| `DIM` | 整数 | 向量维度 |

**查询级参数**（`ObVectorIndexQueryParam`）：

```cpp
int32_t ef_search_;                    // 覆盖索引默认的 ef_search
float   refine_k_;                     // 覆盖 refine_k
float   ob_sparse_drop_ratio_search_;  // 稀疏查询丢弃率
float   similarity_threshold_;         // 相似度阈值
```

对应 SQL：

```sql
SELECT id FROM docs
ORDER BY l2_distance(emb, :q) APPROXIMATE
LIMIT 10
PARAMETERS(ef_search = 200, similarity = 0.8);
```

### 2.7.3 索引实现的双后端

seekdb 支持两个向量索引库（`ObVectorIndexAlgorithmLib`）：

| 库 | 含义 | 特点 |
| --- | --- | --- |
| `VSAG` | 外部向量索引库 | 提供 HGRAPH、SINDI 等高级索引 |
| `OB` | seekdb 自研 | 与内核深度集成 |

从 `ob_vector_index_util.cpp` 可以看到，选择 `HNSW_SQ` 时，实际构建类型会映射为 `obvsag::HGRAPH_TYPE`——也就是说，**seekdb 在 VSAG 后端里用 HGRAPH 来表达带量化的分层图**。

**GPU 后端**：`amd-cagra-submit-v0` 分支提供了 CAGRA 的构建与持久化（`fix(vector): build and persist GPU CAGRA on offline vector index DDL`），说明 GPU 是一个可插拔的构建/检索后端，而不是替代关系。

### 2.7.4 稀疏向量索引

稀疏向量（SPLADE 等）的检索本质是**倒排求交 + 权重求和**。seekdb 用 `SINDI` / `SPIV` 表达，并提供了三个稀疏特有参数（`PRUNE`、`DROP_RATIO_BUILD/SEARCH`），它们的存在说明了一个工程现实：

> **稀疏向量检索的精度问题，主要不是"找不到"，而是"匹配到太多不相关的"。**

因为稀疏向量的维度是词表大小，任何两个文档只要共享几个词就会有非零内积。**剪枝（prune）是稀疏检索的核心调参手段**，而不是像稠密向量那样调 efSearch。

## 2.8 seekdb 向量索引的构建与刷新

这是把"向量索引"从"一个算法"变成"一个数据库对象"的关键部分。

### 2.8.1 四个适配器：把 LSM 思想搬到图索引上

seekdb 的 `ObVectorIndexAdapterCandiate` 里持有四个适配器（`src/observer/vector_index/ob_plugin_vector_index_service.h:73-76`）：

```cpp
ObPluginVectorIndexAdapterGuard inc_adatper_guard_;    // 增量
ObPluginVectorIndexAdapterGuard bitmp_adatper_guard_;  // 位图
ObPluginVectorIndexAdapterGuard sn_adatper_guard_;     // 快照
ObPluginVectorIndexAdapterGuard embedded_adatper_guard_;// 内嵌（hybrid）
```

| 适配器 | 存什么 | 作用 |
| --- | --- | --- |
| **sn（snapshot）** | 完整、不可变的索引快照 | 查询的主路径，读放大低 |
| **inc（incremental）** | 新写入、尚未合并进快照的向量 | 保证"写完能立刻查到" |
| **bitmp（bitmap）** | 已删除行的位图 | 查询时跳过已删除的 vid |
| **embedded** | hybrid 模式下的内嵌表 | 支持"向量在另一张表"的形态 |

**这个结构和 LSM 是同构的**：

| LSM | 向量索引 |
| --- | --- |
| SSTable（不可变、有序） | sn（不可变快照） |
| MemTable（可变、内存） | inc（增量） |
| 墓碑 / delete bitmap | bitmp |
| Compaction | 合并 inc 进 sn，生成新的 sn |

**查询时要同时读 sn + inc，并用 bitmp 过滤掉已删除的 vid**。当 inc 攒到一定量，后台触发合并，把 inc 合并进 sn 并生成新的快照——这就是 `check_and_merge_partial_inner` / `replace_with_complete_adapter` 在做的事。

**为什么要这么设计**：

1. **HNSW 是静态结构**，增量插入会破坏图的连通性质量；批量合并比逐条插入更可控。
2. **删除不能直接改图**（会破坏连通性），用位图标记 + 定期重建是最稳妥的做法。
3. **查询要读到最新数据**，所以必须有 inc 这条"快路径"。
4. **快照不可变**，意味着可以无锁读、可以安全地被多个查询共享。

![seekdb 向量索引的 sn/inc/bitmp 合并](images/04-vec-index-merge.png)

<p align="center"><sub>图 6　seekdb 向量索引：sn（快照）+ inc（增量）+ bitmp（删除位图），后台合并后原子替换适配器</sub></p>


### 2.8.2 异步任务框架

seekdb 把向量索引的构建拆成了**异步任务**（`src/observer/vector_index/`）：

**任务类型**（`ObVecIndexAsyncTaskType`）：

```cpp
OB_VECTOR_ASYNC_INDEX_BUILT = 0,               // 构建
OB_VECTOR_ASYNC_INDEX_OPTINAL = 1,             // 可选/优化
OB_VECTOR_ASYNC_INDEX_IVF_LOAD = 2,            // IVF 加载（centroid 缓存）
OB_VECTOR_ASYNC_INDEX_IVF_CLEAN = 3,           // IVF 清理
OB_VECTOR_ASYNC_HYBRID_VECTOR_EMBEDDING = 4,   // hybrid 模式的 embedding 刷新
```

**任务状态**（`ObVecIndexAsyncTaskStatus`）：

```cpp
OB_VECTOR_ASYNC_TASK_PREPARE = 0,
OB_VECTOR_ASYNC_TASK_RUNNING = 1,
OB_VECTOR_ASYNC_TASK_PENDING = 2,   // reserved
OB_VECTOR_ASYNC_TASK_FINISH = 3,
OB_VECTOR_ASYNC_TASK_INVALID
```

**调度层次**：

```
DDL（创建向量索引）
  → 异步任务入队（按 tablet 维度）
  → ObVectorIndexAsyncTaskScheduler 调度
  → ObVecIndexIAsyncTaskExecutor 执行
      ├─ IVF 任务：训练 kmeans → 写 centroid 表 → 加载 centroid 缓存
      ├─ HNSW 任务：构建图 → 持久化
      └─ Hybrid 任务：扫描待刷新的 vid → 调 embedding 模型 → 写回向量 → 刷索引
  → 任务完成 → 清理任务行
```

**关键点**：**任务是有状态的、可恢复的、按 tablet 并行的**。这意味着：

- **tablet 迁移/分裂时**，任务跟着 tablet 走，或者在新副本上重新调度。
- **observer 重启时**，scheduler 重新扫描未完成任务，继续执行。
- **并发度**由 LS（log stream）级别的调度控制，避免一次建索引把机器打满。

### 2.8.3 IVF 的构建细节

从 `ob_ivf_async_task.cpp` 与 `ob_ivf_async_task_executor.cpp` 可以看到：

```
IVF_LOAD 任务：
  1. 打开 IVF cache mgr（per tablet）
  2. 获取/创建 IVF_CENTROID_CACHE 节点
  3. scan_and_write_ivf_cent_cache()  → 从 centroid 表读中心，写入缓存
  4. 若是 IVF_PQ，还要加载 IVF_PQ_CENTROID_CACHE（PQ 码本）
```

**为什么需要 centroid cache**：IVF 查询的**第一步**就是"找最近的 nprobe 个中心"，这需要把**所有**中心都算一遍距离。如果中心在磁盘上，每次查询都要 IO，延迟不可接受。所以**中心必须常驻内存**——这就是 `IVF_CENTROID_CACHE` 的存在理由。

**IVF_CLEAN 任务**：当索引被删除或重建时，清理旧的缓存与 centroid 数据。

### 2.8.4 HNSW 的构建与 embedding 刷新

`ob_hybrid_vector_refresh_task.h` 定义了一个**状态机**：

```cpp
enum ObHybridVectorRefreshTaskStatus {
  INVALID_TASK_STATUS = 0,
  TASK_PREPARE = 1,
  PREPARE_EMBEDDING = 2,
  WAITING_EMBEDDING = 3,
  TASK_FINISH = 4,
};
```

流程：

```
TASK_PREPARE
  → 扫描 idx 表，找出 vid 状态不是"已完成"的行
  → 分离出 embedding_vids_（需要生成向量）和 delete_vids_（需要删除）
  → PREPARE_EMBEDDING：调模型批量生成向量（BATCH_CNT = 2000）
  → WAITING_EMBEDDING：等待模型返回
  → 写回向量 → after_embedding → 刷索引
  → TASK_FINISH
```

**`BATCH_CNT = 2000` 这一常量表明向量索引刷新采用批处理**，而非逐行调用模型。模型调用由**网络 IO 与 GPU 推理**构成，批量处理可摊薄网络开销并提高 GPU 利用率。

### 2.8.5 事务性刷新：`ObVectorRefreshTransaction`

seekdb 有一个专门的类（`src/data_plane/api/data_plane/vector/ob_vector_refresh_transaction.h`）：

```cpp
// Transactional inner-SQL session used by vector refresh/rebuild. Observer
// owns the native connection and lock implementation; Storage sees only the
// transaction lifecycle, SQL-client interface, and vector-domain lock intent.
class ObVectorRefreshTransaction final : public common::ObSingleConnectionProxy {
  int start(sql::ObSQLSessionInfo *session_info, common::ObISQLClient *sql_client);
  int end(bool commit);
  int lock_domain_table(uint64_t domain_table_id, bool try_lock = false);
};
```

**它解决什么问题**：

1. **刷新必须在一个事务里**：刷新过程要写向量表、写索引表、改任务状态，这些必须原子。
2. **需要锁 domain 表**：防止两个刷新任务同时改同一批数据（`lock_domain_table`）。
3. **需要独立的 SQL 会话**：刷新是后台任务，不能复用用户会话，否则会污染用户的会话状态（`ObSessionParamSaved` 负责保存/恢复 `is_inner_` 和 `autocommit_`）。

**这就是"后台任务如何做事务"的标准答案**：独立连接 + 独立事务 + 显式的表锁 + 提交/回滚。

### 2.8.6 同步模式

`SYNC_MODE` 有三个取值（`ob_vector_index_mode.cpp`）：

| 模式 | 语义 | 索引与数据的一致性 |
| --- | --- | --- |
| `IMMEDIATE` | 同步维护 | **强一致**：写完数据，索引立即可见 |
| `MANUAL` | 手动触发 | 需要 `DBMS_VECTOR` 手动刷新 |
| `ASYNC` | 异步刷新 | **最终一致**：数据先可见，索引稍后追上 |

**一个重要细节**：`is_vector_index_sync_mode_async()` 里有一条特殊逻辑：

```cpp
} else if (is_hnsw_heap_table) {
  // HNSW heap tables default to asynchronous maintenance.
  is_async = true;
}
```

**HNSW 的堆表（heap table）默认走异步**。其原因在于**HNSW 的插入代价较高**（需要维护图的连通性）：若每次插入都同步更新图，写入吞吐会显著下降。因此 HNSW 以"异步合并"换取写入性能，这与 LSM 遵循同一权衡。

`SYNC_INTERVAL` 则控制异步刷新的周期（`VSIT_IMMEDIATE` / `VSIT_MANUAL` / `VSIT_NUMERIC`）。

## 2.9 向量索引的并发、版本与故障恢复

### 2.9.1 并发模型

seekdb 的向量索引维护同时存在三类并发：

| 并发源 | 争用什么 | 如何解决 |
| --- | --- | --- |
| 多个用户事务写同一张表 | 行锁 + 索引适配器 | 行锁保证数据一致性；适配器用读写锁保护 |
| 多个后台刷新任务 | domain 表锁 | `lock_domain_table(try_lock)` |
| 查询 vs 刷新 | 快照隔离 | 查询读旧的不可变快照，刷新生成新快照，原子切换引用 |

**最后一条是核心**：查询**永远不会看到"半成品"索引**，因为：

1. 查询通过 `get_adapter_inst_guard()` 拿到一个**适配器守卫**（guard）。
2. 守卫持有对当前快照的引用，保证在查询期间快照不被释放。
3. 刷新构建好新快照后，**原子地替换**适配器指针（`replace_with_complete_adapter`）。
4. 老查询继续用老快照，新查询用新快照。**无锁读，无等待。**

这和 **RCU（Read-Copy-Update）** 是同一个模式，也和 LSM 的"不可变 SSTable"是同一个模式。

### 2.9.2 版本校验与乱序任务

**这是最容易出错的地方**。考虑这个场景：

```
T0: 行 R 的向量是 v1
T1: 用户更新 R，发起刷新任务 A（要生成 v2）
T2: 用户再次更新 R，发起刷新任务 B（要生成 v3）
T3: 任务 A 的模型调用很慢，还没返回
T4: 任务 B 的模型调用很快，先返回，写入 v3
T5: 任务 A 终于返回，写入 v2  ← 错误！v2 覆盖 v3
```

**这就是"乱序任务"（out-of-order task）问题**。

seekdb 在测试 `ai_column_worker.test` 里专门验证了这一点（`late_old_result_cannot_overwrite`）：

```sql
-- 插入一行，模型延迟返回
insert into docs(id, content) values(4, 'slow-old');
-- 立刻更新，新任务应该更快返回
update docs set content = 'fast-new' where id = 4;
-- 等待两个 AI 列都完成
-- 验证：最终值必须是 'fast-new'，而不是 'slow-old'
select json_unquote(json_extract(tags, '$.input')) = 'Classify: fast-new'
   and score = 7 as late_old_result_cannot_overwrite
from docs where id = 4;
```

**防止乱序覆盖的机制**：

| 机制 | 做法 |
| --- | --- |
| **版本号 / SCN** | 每个任务携带"我基于哪个版本"的标记；写入时校验"当前版本是否还是我预期的版本" |
| **条件更新（CAS）** | `UPDATE ... SET result = v2 WHERE id = 4 AND version = 1`；如果 version 已变，更新失败，丢弃结果 |
| **任务表 + 状态机** | 任务有状态（PREPARE/RUNNING/FINISH），只有当前有效任务的结果才被接受 |
| **请求组（request group）** | 同一行的多个 AI 列共享一个 `request_id`，要么全部可见，要么全部不可见 |

**seekdb 的实现细节**（从测试可见）：

- 任务表 `oceanbase.__all_ai_column_task` 有 `rowkey_predicate`（如 `` `id` = 4 ``）、`state`、`retry_count`、`eligible_ts`、`request_id`。
- 更新基础列时，**旧结果被置 NULL**，新任务入队。
- 任务完成时，**只有当前有效的任务**才能写回结果；旧任务的结果被丢弃。
- 旧任务完成后，任务行被清理（`count(*) = 0`）。

### 2.9.3 事务回滚

AI 列/向量刷新的事务回滚是**双层**的：

**第一层：数据库事务回滚（undo）**

```
BEGIN;
UPDATE docs SET content = 'new' WHERE id = 1;   -- AI 列被置 NULL，任务入队
ROLLBACK;
-- 结果：content 恢复为 'old'，AI 列恢复为原来的值，任务被删除
-- 并且：没有发出任何模型请求（因为任务被回滚了）
```

测试验证：

```sql
rollback;
select content = 'dependency-update' and tags is not null as rollback_restores_row from docs where id = 2;
select count(*) = 0 as rollback_removes_task from oceanbase.__all_ai_column_task ...;
-- 等待 2 秒，确认 mock 服务没有收到任何请求
--exec ... assert no-rollback-value
```

**关键点**：**回滚不仅要恢复数据，还要"撤销"已经产生的副作用（任务行）**。而如果模型请求已经发出去了，那么结果回来时必须能被识别为"过期结果"并丢弃——这又回到版本校验。

**第二层：索引回滚**

向量索引的回滚要恢复**旧向量在 ANN 图/倒排中的存在**。seekdb 的做法是：

- 更新时**立即把旧向量从 ANN 中移除**（测试 `old_vector_removed_from_ann` 验证：`count(*) = 2 and sum(id = 2) = 0`，即被更新的行 id=2 已经不在 ANN 结果里）。
- 回滚时**把旧向量重新加回**（测试 `rollback_vector_still_visible_to_ann` 验证：回滚后 id=3 又能被 ANN 检索到）。
- 同时确认**没有发出多余的模型请求**（`assert no-requests`）。

这说明 seekdb 的向量索引维护是**事务性**的：ANN 的增删与数据库事务的提交/回滚绑定，而不是"先写数据库，再异步补索引"。

### 2.9.4 删除重建

**删除重建**是向量索引特有的维护闭环：删除走"软删除 + 延迟物理清理"，重建走"离线构建 + 原子替换"。两者必须配套，否则图会被墓碑逐渐掏空。

**删除**：

- 用户 `DELETE` 一行 → 向量索引的 `bitmp` 位图置位（软删除）。
- 查询时跳过该 vid。
- 定期 compaction 时，真正从图/倒排中移除。

**重建**：

- `DBMS_VECTOR.REBUILD_INDEX(...)` 触发全量重建。
- 重建流程：扫描基表 → 重新构建索引 → 原子替换旧快照。
- 重建期间**旧索引仍然可查**（不阻塞读）。

seekdb 的 `dbms_vector` 包（`src/pl/sys_package/ob_dbms_vector_mysql.cpp`）提供了管理接口，并且会校验索引类型：

```cpp
if (idx_type_str.case_compare("HNSW") == 0
    || idx_type_str.case_compare("HNSW_SQ") == 0
    || idx_type_str.case_compare("HNSW_BQ") == 0
    || idx_type_str.case_compare("SINDI") == 0) {
  // 图/稀疏类型
} else if (idx_type_str.case_compare("IVF_FLAT") == 0
           || idx_type_str.case_compare("IVF_SQ8") == 0
           || idx_type_str.case_compare("IVF_PQ") == 0) {
  // IVF 类型
}
```

**为什么按类型分支**：图索引和 IVF 的重建逻辑完全不同——图要重新连边，IVF 要重新训练 kmeans。

### 2.9.5 崩溃恢复

向量索引的恢复有三个来源：

| 来源 | 作用 | 特点 |
| --- | --- | --- |
| **基表（持久化的向量列）** | 重建索引的唯一权威来源 | 慢，但最终一致 |
| **索引快照（sn）** | 避免全量重建 | 可能落后于基表 |
| **任务表** | 重放未完成的刷新任务 | 幂等性要求最高 |

**恢复流程（推断）**：

```
observer 重启
  → 加载索引快照（sn）
  → 扫描 inc（可能有未合并的增量）
  → 扫描 bitmp（恢复删除状态）
  → scheduler 扫描未完成的任务，重新入队
  → 任务执行时，用版本校验判断"是否还有必要执行"
  → 若索引与基表差异过大，触发全量重建
```

**幂等性是恢复正确性的基石**：同一个任务被执行两次，结果必须相同。seekdb 通过 `rowkey_predicate` + 版本校验 + 条件更新来保证这一点。

### 2.9.6 可观测性

seekdb 提供了若干系统视图来观察向量索引状态：

| 视图 | 用途 |
| --- | --- |
| `oceanbase.__all_virtual_vector_index_info` | 向量索引元信息 |
| `oceanbase.__all_virtual_vector_mem_info` | 向量索引内存占用 |
| `oceanbase.__all_ai_column` | AI 列元信息（含 3 个隐藏列） |
| `oceanbase.__all_ai_column_task` | AI 列任务状态 |

这些视图的价值不止于调试：**在生产环境中，它们是容量规划与故障定位的唯一入口**。例如：

- `vector_mem_info` 给出索引的内存占用，用于判断是否需要启用量化。
- `ai_column_task` 给出任务积压量，用于判断是否需要扩容模型服务。
- `ai_column` 给出 AI 列的分布与未生成行数，用于支持严格读。

---




# 第三部分 多模 AI：让数据库开始"生产"数据

## 3.1 多模态数据模型

### 3.1.1 三种"多模"

"多模"这个词在数据库语境里有三层含义，必须分清：

| 层次 | 含义 | 例子 |
| --- | --- | --- |
| **多模态数据** | 一行里同时有结构化列、文本、向量、JSON、空间 | `docs(id, title, content, emb vector(768), tags json)` |
| **多模态索引** | 同一张表上同时有 B+ 树、倒排、向量、空间索引 | 主键 + `MATCH` + `APPROXIMATE` + `ST_` 函数 |
| **多模态生成** | 数据库不仅存数据，还**用模型生产**某些列 | `emb AI COLUMN (AI_EMBED('bge', content))` |

**这三层是递进的**：第三层（生成）建立在前两层之上。这也是为什么第三部分必须放在第一、二部分之后讲。

### 3.1.2 为什么"生成列"是多模数据库的分水岭

传统数据库的列是**用户提供的**：用户 `INSERT` 什么，数据库就存什么。

多模数据库的 AI 列是**数据库推导的**：

```sql
CREATE TABLE docs (
  id BIGINT PRIMARY KEY,
  content VARCHAR(200),
  emb VECTOR(4) AI COLUMN (AI_EMBED('bge-m3', content))
    WITH (sync_mode='async', max_retries=2)
);
```

用户只写 `content`，`emb` 由数据库**调用模型**算出来。这带来了四个全新问题：

1. **什么时候算？**（同步会让 INSERT 慢到不可用，异步会让数据"暂时不一致"）
2. **算错了怎么办？**（模型超时、限流、返回非法 JSON）
3. **基础数据变了怎么办？**（失效、重算、旧结果怎么处理）
4. **算到一半崩溃了怎么办？**（任务重放、幂等性、避免覆盖新结果）

**这四个问题分别对应：调度、容错、失效、恢复。它们恰好是数据库内核最擅长的领域。**

## 3.2 AI 列：声明式派生列

### 3.2.1 语法与语义

seekdb 的 AI 列语法（从 `tools/deploy/mysql_test/test_suite/ai_column/` 的测试用例可确认）：

```sql
CREATE TABLE docs (
  id       BIGINT PRIMARY KEY,
  category VARCHAR(20),
  status   VARCHAR(20),
  content  VARCHAR(200),

  -- 文本生成列：调用 completion 模型
  result VARCHAR(400) AI COLUMN (
    AI_COMPLETE('retry_strict_model', content)
  ) WITH (sync_mode='async', max_retries=0),

  -- 向量生成列：调用 embedding 模型
  emb VECTOR(4) AI COLUMN (
    AI_EMBED('p0_vector_embed', content)
  ) WITH (sync_mode='async', max_retries=2)
);
```

**支持两种 AI 函数**：

| 函数 | 用途 | 输出类型 |
| --- | --- | --- |
| `AI_COMPLETE(model, expr)` | 调用大模型生成文本 | `VARCHAR` / `JSON` |
| `AI_EMBED(model, expr)` | 调用 embedding 模型生成向量 | `VECTOR(d)` |
| `AI_RERANK(model, ...)` | 调用重排模型 | 分数 |

**`WITH` 子句的参数**：

| 参数 | 含义 |
| --- | --- |
| `sync_mode` | `'async'`（异步）或同步 |
| `max_retries` | 失败重试次数；`0` 表示不重试 |

**约束**（从测试反推）：

- **AI 列不能依赖另一个 AI 列**：
  ```sql
  -- 报错 1235
  create table bad_dependency(
    content varchar(20),
    first_ai varchar(200) AI COLUMN (AI_COMPLETE('m', content)),
    second_ai varchar(200) AI COLUMN (AI_COMPLETE('m', first_ai))  -- 不允许
  );
  ```
  原因很清楚：如果允许链式依赖，失效传播就变成了**图上的递归**，且容易产生环。把它限制成"只依赖基础列"，让依赖图变成**一层星形**，失效分析就退化成"看基础列有没有变"。

- **维度必须匹配**：
  ```sql
  -- 报错 7600
  create table bad_dimension(
    content varchar(20),
    emb vector(4) AI COLUMN (AI_EMBED('m', content, 3))  -- 模型输出 3 维，列声明 4 维
  );
  ```

- **可以 `ALTER TABLE ADD COLUMN`**：
  ```sql
  alter table docs add column tags json AI COLUMN (
    AI_COMPLETE('m', content)
  ) WITH (sync_mode='async', max_retries=1);
  ```

### 3.2.2 元数据：三个隐藏列

seekdb 为每个 AI 列在物理上创建 **4 个列**：

```
1 个用户可见的结果列（如 tags）
3 个隐藏列（is_hidden = 1）：
  - state_column_id        状态
  - request_column_id      请求信息
  - result_spec_column_id  结果规格
```

测试验证：

```sql
select count(*) = 6 as three_hidden_columns_per_ai_column
from oceanbase.__all_ai_column a
join oceanbase.__all_column c
  on c.table_id = a.table_id
 and c.column_id in (a.state_column_id, a.request_column_id, a.result_spec_column_id)
where ... and c.is_hidden = 1;
```

**为什么要三个隐藏列**：因为 AI 列的"状态"不是简单的 NULL/非 NULL，而是需要记录：

| 隐藏列 | 存什么 | 用途 |
| --- | --- | --- |
| state | 该行的 AI 列当前状态（READY / FAILED / 未生成） | 严格读、重试 |
| request | 发出去的请求快照（prompt、模型、参数） | 幂等重试、去重、审计 |
| result_spec | 期望的结果规格（JSON schema / 维度） | 校验模型输出是否合法 |

**这个设计非常关键**：它把"派生数据"的**元数据**和**数据本身**放在同一行里，因此：

- 读取时**无需额外查询**就知道这一行能不能用。
- 事务回滚时**元数据和数据一起回滚**，不会出现"数据回滚了但状态没回滚"的不一致。
- 严格读只需检查 state 列，代价极低。

### 3.2.3 依赖分析与派生更新

**这是 AI 列最核心的机制：什么情况下触发派生更新（derived update，即由基础列变化驱动 AI 列重算）？**

测试 `ai_column_t1_dml.test` 给出了精确答案：

```sql
-- 场景 1：插入 → 需要计算
insert into docs(id, title, content) values(1, 'title-1', 'initial');
select tags is null as result_hidden_until_t2;   -- 结果为 NULL（未生成）

-- 场景 2：更新"无关列"（title）→ 不需要重算
update docs set title = 'title-2' where id = 1;
select tags is not null as unrelated_update_keeps_result;  -- 结果保留
select count(*) = 0 as unrelated_update_creates_no_task;   -- 不创建任务

-- 场景 3：更新"依赖列"（content）→ 需要重算
update docs set content = 'dependency-update' where id = 1;
select tags is null as dependency_update_invalidates;      -- 结果被置 NULL
select count(*) = 1 as dependency_update_task;             -- 创建 1 个任务
```

**规则总结**：

| 操作 | 是否失效 | 是否创建任务 |
| --- | --- | --- |
| `INSERT` 新行 | 是（AI 列初始为 NULL） | 是 |
| `UPDATE` 不依赖的列 | **否** | **否** |
| `UPDATE` 依赖的列 | 是 | 是 |
| `UPDATE` 主键 | 是（行身份变了） | 是（任务用**新主键**） |
| `DELETE` | 是（行没了） | 否（清理已有任务） |

**主键变更的处理**很讲究：

```sql
update docs set id = 2 where id = 1;
select count(*) = 1 as task_uses_new_primary_key
from oceanbase.__all_ai_column_task ...
where task.rowkey_predicate = '`id` = 2';   -- 任务用新主键
```

这说明**任务不是绑定"旧行"，而是绑定"逻辑行的当前身份"**。实现上应该是：主键变更时，旧任务被删除，新任务用新主键重新入队。

### 3.2.4 任务表与状态机

seekdb 用一个内部表 `oceanbase.__all_ai_column_task` 管理所有待处理任务：

| 列 | 含义 |
| --- | --- |
| `table_id` | 所属表 |
| `rowkey_predicate` | 行定位谓词，如 `` `id` = 2 `` |
| `request_id` | 请求组 ID（同一行的多个 AI 列共享） |
| `state` | 任务状态 |
| `retry_count` | 已重试次数 |
| `eligible_ts` | 最早可执行时间（用于退避/重试） |
| `result` / 其它 | 结果或错误信息 |

**任务的生命周期**：

```
[创建] 事务内插入任务行（对当前事务可见，eligible_ts 立即）
   ↓
[可执行] 事务提交后，worker 扫描 eligible_ts <= now() 的任务
   ↓
[执行中] 调用模型（可重试）
   ├─ 成功 → 写回结果 → 任务行删除
   ├─ 失败且 retry_count < max_retries → state=重试，eligible_ts 延后（退避）
   └─ 失败且达到上限 → state=FAILED，任务行删除（结果保持 NULL）
   ↓
[清理] 任务行删除，AI 列变为 READY 或 FAILED
```

**关键测试证据**：

```sql
-- 插入后，任务立即可执行
select count(*) = 1 and max(task.eligible_ts <= now(6)) = 1 as insert_task_eligible_immediately
from oceanbase.__all_ai_column_task ...;

-- 失败重试：state = 3，retry_count = 1
select count(*) > 0
from oceanbase.__all_ai_column_task ...
where task.state = 3 and task.retry_count = 1;

-- 终态失败：任务行被清理，结果保持 NULL
select result is null as terminal_failure_keeps_null from docs where id = 3;
select count(*) = 0 as terminal_failure_removes_task from ...;
```

**`eligible_ts` 的存在说明有退避（backoff）机制**：失败后不是立刻重试（否则会把模型服务打死），而是延后一个递增的时间。这是**标准的分布式任务队列设计**。

![AI 列的生命周期](images/05-ai-column-lifecycle.png)

<p align="center"><sub>图 7　AI 列的生命周期：事务内失效 → 任务入队 → 异步生成 → 条件写回；回滚撤销副作用，严格读拦截未就绪</sub></p>


### 3.2.5 请求组：多个 AI 列要么全可见，要么全不可见

**该设计约束容易被忽略，但对一致性语义至关重要。**

同一行如果有两个 AI 列（比如 `tags` 和 `score`），它们可能用**同一个模型**或**同一个 prompt 模板**。seekdb 会把它们合并成**一个请求**：

```sql
create table docs(
  id bigint primary key,
  content varchar(200),
  tags json AI COLUMN (AI_COMPLETE('m', concat('Classify: ', content))) WITH (...),
  score bigint AI COLUMN (AI_COMPLETE('m', concat('Score: ', content))) WITH (...)
);

insert into docs(id, content) values(1, 'typed-prompts');

-- 验证：两个任务共享一个 request_id
select count(*) = 2 and count(distinct task.request_id) = 1
       as one_request_group_for_two_columns
from oceanbase.__all_ai_column_task ...;
```

**为什么重要**：如果两个 AI 列分别调用模型、分别返回，用户可能看到"tags 有值但 score 是 NULL"的**部分可见**状态。这在语义上是错的——它们应该是一个原子结果。

测试用"轮询直到只观察到 0 个或 2 个非空"来验证：

```sql
select ifnull((tags is not null) + (score is not null), 0) from docs where id = 1;
-- 期望：要么 0，要么 2，永远不会是 1
eval select $partial = 0 as no_partial_visibility;
```

**实现上这意味着**：请求组的所有结果**一起写回、一起可见**。可以是：

- 单请求返回多个结果（如一次调用返回 JSON 数组），然后一次事务写入；
- 或多个请求并行，但**最后一个返回时**才统一提交。

**这是"派生数据"与普通缓存的关键区别**：普通缓存可以部分失效；**派生数据必须作为一个整体提交，否则会破坏用户看到的一致性**。

### 3.2.6 乱序任务：迟到结果不能覆盖新结果

前面 2.9.2 已经讲了向量索引的乱序问题，AI 列是同一个问题的另一个实例。测试 `ai_column_worker.test` 的验证逻辑：

```sql
-- 让 mock 服务第一次调用慢（返回 'slow-old'）
insert into docs(id, content) values(4, 'slow-old');
-- 立刻更新为新值（返回 'fast-new'）
update docs set content = 'fast-new' where id = 4;
-- 等两个都完成
-- 再等 2 秒，确保慢请求已经返回
select json_unquote(json_extract(tags, '$.input')) = 'Classify: fast-new'
   and score = 7 as late_old_result_cannot_overwrite
from docs where id = 4;
```

**可能的错误实现与正确实现**：

| 实现 | 结果 |
| --- | --- |
| 慢请求返回后直接写 `tags = 'slow-old'` | ❌ 覆盖了新值，测试失败 |
| 写回时检查"当前行是否还是我请求时的那个版本" | ✅ 版本不匹配，丢弃 |
| 写回时用 `WHERE ... AND state = 'RUNNING'` 做条件更新 | ✅ 状态不匹配，更新 0 行 |

**核心原则**：**异步任务的结果写入必须是"条件写"（compare-and-swap），而不是"无条件写"。**

条件可以是：

- 版本号（SCN / 行版本）；
- 状态（任务是否仍是当前有效任务）；
- 请求 ID（结果是否属于当前请求组）；
- 内容哈希（基础列是否还是我读到的那个值）。

**seekdb 用的是任务表 + 行状态**：任务完成写回时，只有"当前有效任务"的结果会被接受，其余被丢弃，任务行随即清理。

### 3.2.7 事务回滚：撤销数据 + 撤销副作用

AI 列的回滚测试（`ai_column_t1_dml.test`）：

```sql
start transaction;
update docs set content = 'rollback-value' where id = 2;
-- 事务内可见：基础列已改，AI 列为 NULL，任务已创建
select content = 'rollback-value' and tags is null as transaction_sees_invalidation;
select count(*) = 1 as transaction_sees_task from ...;
rollback;
-- 回滚后：基础列恢复，AI 列恢复，任务被删除
select content = 'dependency-update' and tags is not null as rollback_restores_row from docs where id = 2;
select count(*) = 0 as rollback_removes_task from ...;
-- 且 mock 服务没有收到任何请求
--exec ... assert no-rollback-value
```

**这验证了三个重要性质**：

1. **事务内可见性**：`UPDATE` 之后，在**同一事务内**就能看到"AI 列已失效 + 任务已创建"。这说明失效和入队是**事务的一部分**，不是提交后才做的。
2. **回滚撤销副作用**：回滚时，任务行被删除。这是必须的——否则回滚后会留下"幽灵任务"，去请求一个已经不存在的值。
3. **未提交不触发外部调用**：回滚事务**不应该**发出模型请求。这要求 worker 只扫描**已提交**的任务。

**第 3 点是怎么做到的？** 关键在于 `eligible_ts <= now()` 这个条件——任务虽然被创建了，但在事务提交前不可见给 worker。worker 看到的是**已提交版本的任务**。这本质上是 **MVCC 的可见性规则在任务表上的应用**。

**向量索引的回滚**同理（2.9.3）：旧向量被移除 → 回滚 → 旧向量重新可见 → 且无多余模型请求。

### 3.2.8 删除重建

**删除**：

```sql
-- 批量插入两个任务，再删除
insert into docs(id, title, content) values (10, 'batch-10', 'batch-10'), (11, 'batch-11', 'batch-11');
select count(*) = 2 as batch_insert_creates_two_tasks from ...;
delete from docs where id in (10, 11);
select count(*) = 0 as delete_cleans_pending_tasks from ...;   -- 任务被清理

-- 直接删除一行
delete from docs where id = 2;
select count(*) = 0 as delete_removes_row from docs;
select count(*) = 0 as delete_leaves_no_task from ...;
```

**规则**：删除行时，**该行的待处理任务必须被清理**。否则 worker 会拿着一个已不存在的 `rowkey_predicate` 去请求模型，浪费算力，还可能写回一个"幽灵行"。

**重建**：

```sql
-- 手动重试某个 AI 列（可带谓词）
alter table docs retry ai column result where id in (1, 3);
alter table docs retry ai column result where status = 'FAILED' and category = 'news';
alter table docs retry ai column result;   -- 全表重试
```

`RETRY` 的语义（从 `ai_column_retry_strict.test` 反推）：

- **目标列只能是 AI 列**（`retry ai column content` 报错 1235）。
- **不能和其它 ALTER 动作混用**（`retry ai column result where id = 1, add column extra_col int` 报错 1235）。
- **谓词可以是任意普通 SQL 谓词**，包括业务字段。
- **`status` 是伪列**，表示 AI 列状态（`READY` / `FAILED`），可以和业务字段组合。
- **反引号 `` `status` `` 访问的是物理列**，不是伪列。
- **零行匹配是 no-op**：不创建任务，不改变任何结果。

这个设计很实用：**运维可以按业务条件重跑失败的 AI 列**，而不需要全表重算。

### 3.2.9 严格读（strict read）

这是 AI 列最容易被忽略、但设计上最"数据库"的一个特性。

**问题**：AI 列是异步生成的，所以在"数据已写入、AI 还没生成"的窗口期内，AI 列是 NULL。如果用户直接 `SELECT emb FROM docs`，会看到一堆 NULL，可能误以为是"数据没有"。

**seekdb 的方案**：一个会话变量 `ai_column_strict_read`。

```sql
set session ai_column_strict_read = on;
select result from docs where id = 2;   -- 报错 11120
```

**严格读的精确语义**（从测试反推）：

| 行为 | 说明 |
| --- | --- |
| **只检查语句实际引用的 AI 列** | `select id, category from docs` 不引用 AI 列，**不报错** |
| **列级检查，不是行级** | 即使 `where id = 2` 只选一行，只要**列上还有任何一行**是 FAILED/未生成，就报错 |
| **各种语句都检查** | `SELECT`、`WHERE` 子句引用、`UPDATE SET`、`DELETE WHERE`、子查询——全部报错 |
| **关闭时放行** | `set session ai_column_strict_read = off` 后正常返回 NULL |

测试证据：

```sql
set session ai_column_strict_read = on;
select id, category from docs order by id;              -- OK，未引用 AI 列
select count(*) = 3 from docs where label is not null;   -- OK（label 已生成）

-- 以下全部报错 11120：
select result from docs where id = 2;                    -- 行 2 是 READY，但列上还有 FAILED 行
select id, result from docs order by id;
select id from docs where result is null;
select id from docs where id in (select id from docs where result is null);
update docs set category = category where result is null;
delete from docs where result is null;
```

**"列级而不是行级"这个设计非常关键**，它体现了一个深刻的观点：

> **AI 列不是"这一行的属性"，而是"整个列的派生属性"。**

如果只检查被查询的行，那么"部分生成"的表在不同查询下会返回**不一致的语义**——同一列，有的行能读、有的行报错，用户无法建立稳定的心智模型。列级检查保证了：**要么这一列整体可用，要么整个语句失败**，语义清晰。

**错误码**：

| 错误码 | 含义 |
| --- | --- |
| 11112 | DROP_AI_MODEL_ENDPOINT 时不存在 |
| 11118 | DROP_AI_MODEL 时不存在 |
| 11120 | 严格读失败（AI 列未就绪） |
| 1235 | 语法/语义不支持（链式 AI 列、RETRY 混用） |
| 7600 | 维度不匹配 |

### 3.2.10 与向量索引的联动

AI 列的向量列可以直接建向量索引：

```sql
create table docs(
  id bigint primary key,
  content varchar(200),
  emb vector(4) AI COLUMN (AI_EMBED('m', content)) WITH (sync_mode='async', max_retries=2)
);

create vector index idx_emb on docs(emb)
  with(distance=l2, type=hnsw, lib=vsag, m=10, ef_construction=12, ef_search=40);

select id, l2_distance(emb, [0,0,0,0]) as distance
from docs
order by distance approximate limit 3;
```

**这就是"多模 AI 列 + 向量检索"的完整闭环**：

```
用户写文本 → AI 列异步生成向量 → 向量索引异步刷新 → 用户按向量检索
```

**这条链路上的每个环节都有独立的异步任务**，而且每个环节都有版本校验和回滚。这就是为什么 seekdb 需要一个**统一的异步任务框架**，而不是"每个功能各写一套"。

## 3.3 图文向量生成、索引、过滤与融合

### 3.3.1 图文向量生成

**图文向量生成**（image-text vector generation）是跨模态检索的起点：用同一个多模态模型，把**不同模态**映射到**同一个向量空间**。

```
图片 → [ViT / CLIP image encoder] → 向量 v_img ∈ R^d
文本 → [Text encoder]             → 向量 v_txt ∈ R^d
```

训练目标通常是**对比学习**：让配对的图文向量靠近，不配对的推远。

$$
\mathcal{L} = -\log \frac{\exp(\text{sim}(v_{\text{img}}, v_{\text{txt}}^+)/\tau)}{\sum_{j} \exp(\text{sim}(v_{\text{img}}, v_{\text{txt}}^j)/\tau)}
$$

其中 $\tau$ 是温度系数。

**常见模型**：

| 模型 | 特点 |
| --- | --- |
| CLIP（OpenAI） | 图文对比学习的开山之作，4 亿图文对 |
| ALIGN | 更大的数据规模 |
| SigLIP | 用 sigmoid 替代 softmax，训练更稳 |
| BGE-VL / GME | 中文多模态 embedding |
| BLIP-2 / LLaVA | 图文-to-文本（生成式，不是 embedding） |

### 3.3.2 跨模态检索的两个陷阱

**陷阱一：分布差异（distribution gap）**

即使在同一向量空间，图片向量和文本向量也**各自占据不同的区域**。这导致：

- 标准 ANN（假设查询与底库同分布）**效果退化**。
- 需要一个**共同的"锚点"**（如用同一批图文对训练出的均值向量）来对齐。

**陷阱二：OOD 查询（RoarGraph 的发现）**

跨模态查询相对于底库是"分布外"的，表现为：

1. 查询在空间上**偏离**底库数据；
2. 查询的 k 近邻**彼此远离**。

这两条都破坏了 ANN 的假设。RoarGraph 的方案（2.4.3.8）是**用查询分布引导图结构**。

**对数据库的启示**：

- 向量索引的 `DISTANCE` 参数（L2/IP/COSINE）**不能解决分布差异**，它只是度量方式。
- 真正的解法在**索引结构**或**查询预处理**（如把查询向底库质心方向"校正"）。
- 这就是为什么"多模数据库"的向量索引需要支持**不同的索引策略**，而不是只有 HNSW/IVF 两种。

### 3.3.3 过滤：图文检索里的标量条件

图文检索几乎总是带过滤条件：

```sql
-- 在"在售"且"类目=电子产品"的商品里，找与这张图最像的
SELECT id, l2_distance(img_emb, :query_img) AS d
FROM products
WHERE status = 'active' AND category = 'electronics'
ORDER BY d APPROXIMATE
LIMIT 20;
```

这里的过滤选择率决定了策略（2.5）：

- `status='active'` 通常选择率很高（>50%）→ post-filter 或 in-filter。
- `category='electronics'` 选择率可能 1%-10% → pre-filter 更优。

**关键洞察**：**过滤条件越"窄"，向量索引的价值越低**。因为当候选集只有几百行时，精确暴力检索比走 HNSW 图更快（seekdb 的 `MAX_HNSW_BRUTE_FORCE_SIZE = 20000` 就是这个道理）。

### 3.3.4 融合：多路召回的分数合并

图文检索的典型架构是**多路召回 + 融合重排**：

```
查询（文本或图片）
  ├─ 通道 A：文本 BM25 / 关键词
  ├─ 通道 B：稠密向量 ANN
  ├─ 通道 C：图片向量 ANN（若以图搜图）
  └─ 通道 D：业务规则 / 热度
        ↓
     RRF / 加权融合
        ↓
     Cross-encoder 重排（可选）
        ↓
     top-k 返回
```

**RRF 的优势在这个场景下特别明显**：

- 各通道的分数**量纲完全不同**（BM25 分数是 0-30，余弦相似度是 0-1，热度是 0-10000）。
- 加权求和需要先归一化，而归一化方法（min-max / z-score / sigmoid）本身会影响结果。
- **RRF 只用排名，天然免疫量纲问题**。

$$
\text{score}(d) = \sum_{c} \frac{w_c}{k + \text{rank}_c(d)}
$$

**PowerContext 的四通道实现**就是这条思路的工业级范例（2.5.5）：`topic_fts` / `topic_vector` / `detail_fts` / `detail_vector`。

## 3.4 PowerContext：把上下文变成带版本的 Artifact

### 3.4.1 它是什么

**PowerContext** 是 OceanBase 开源的**面向 AI Agent 的上下文服务**（[GitHub](https://github.com/oceanbase/powercontext)，[文档](https://powercontext.oceanbase.io/)）。

它要解决的问题是：**工作很少由开始它的人或 Agent 独自完成。** 推理过程和当前状态常常留在某次对话里。PowerContext 把它们从对话里搬出来，变成**可查看、带版本号的 Artifact**。

**三层结构**：

| 层 | 负责什么 | 适合什么时候用 |
| --- | --- | --- |
| **Core protocol** | `Source`、`Artifact`、`Trigger` 抽象契约 | 嵌入 PowerContext 或扩展组件 |
| **Builtin runtime** | Memory、Handoff、Experience、Skill 服务，调度、推理、存储 | 运行标准本地 Server |
| **Server & integrations** | HTTP/MCP、Python Client、CLI、Dashboard、Agent 插件 | 接入 Agent 或应用 |

**Scope 的概念**：每个 Scope 是一套隔离的容器：

```
Scope
├── Source journal    # 证据：输入、文档、工作契约、任务结果
├── Memory            # atomic-memory/ARTIFACT_ID@REVISION —— 决定、约束、下一步
├── Review Inbox      # 等待评审的 Experience 与 Skill 候选
├── Handoff history   # handoff/ARTIFACT_ID@REVISION —— 跨会话的工作接续
└── Topic Memory      # 由符合条件的 Source 后台提取
```

### 3.4.2 版本化：一切皆 Artifact

**这是 PowerContext 与"普通缓存/向量库"最大的区别。**

每个 Artifact 都用 `家族/ARTIFACT_ID@REVISION` 寻址：

```
atomic-memory/dec-7f3a@12
handoff/ho-2b1c@3
skill/sk-9d4e@7
```

**关键性质**：

| 性质 | 含义 |
| --- | --- |
| **Artifact ID 不变** | 后续 revision 不改变 ID，只推进版本号 |
| **精确引用返回历史快照** | 读 `@12` 永远返回第 12 版的快照，即使 head 已经是 15 |
| **不可变** | 一旦写入，revision 的内容不可修改 |
| **可回滚** | 通过"复制历史版本为新 revision"实现回滚 |

**为什么这很重要**：AI Agent 的工作是**长期、跨会话、多人协作**的。如果没有版本：

- 其他协作者修改 Memory 后，变更内容不可追溯；
- 需要引用"三天前的决定"时，该版本已被覆盖；
- 回滚只能依赖备份，而备份与当前状态是两套独立系统。

版本化让"引用""审计""回滚"变成**同一个机制**。

### 3.4.3 乐观并发控制：`expected_version`

**问题**：两个 Agent 同时修改同一个 Artifact，怎么办？

**PowerContext 的方案**：写入时携带 `expected_version`：

```
写入请求：{ artifact_id, content, expected_version: 12 }
服务端：如果当前 head 是 12 → 接受，生成 revision 13
        如果当前 head 不是 12（比如已经 13）→ 拒绝，返回冲突
```

这就是**CAS（Compare-And-Swap）** 在应用层的实现，和数据库的乐观锁、Git 的 `git push` 冲突检测是同一个思想。

**优点**：

- 读的时候不加锁，并发度高。
- 冲突是"显式失败"，而不是"静默覆盖"。
- 冲突后由调用方决定：重新读取、合并、还是放弃。

**与数据库的对应**：

| PowerContext | 数据库 |
| --- | --- |
| `expected_version` | 乐观锁的版本列 / `SELECT ... FOR UPDATE` |
| 冲突返回 | 更新失败 / 死锁回滚 |
| 重新读取后重试 | 事务重试 |

### 3.4.4 回滚 = 复制历史版本为新版本

PowerContext 的回滚**不是**"把旧值写回去"，而是：

```
1. 读取历史 revision R_old 的内容
2. 校验提交的内容 == R_old 的内容（内容一致性检查）
3. 创建一个新的 revision R_new，内容等于 R_old
4. 记录 reason（必填）
5. R_new 成为新的 head
```

代码见 `src/powercontext/builtin/persistence/rollback.py`：

```python
ROLLBACK_FAMILIES = frozenset({"profile", "prompt", "experience", "skill", "handoff", "topic-memory"})

async def require_matching_source(...):
    if source_revision == current.revision:
        raise InvalidBaseAccessRequestError("restored_from_revision", "is the current head")
    historical = await artifacts.get(connection, scope_id,
        ArtifactRef(family=family, artifact_id=artifact_id, revision=source_revision))
    submitted = await _submitted_body(...)
    if submitted != _stored_body(family, historical.content):
        raise InvalidBaseAccessRequestError("content", "does not match the restored revision")
    if submitted == _stored_body(family, current.content):
        raise InvalidBaseAccessRequestError("content", "matches the current head")
```

**这段代码有三个校验**：

1. **不能回滚到当前版本**（`is the current head`）——否则就是 no-op。
2. **提交的内容必须等于历史版本的内容**（`does not match the restored revision`）——防止"假回滚"（声称回滚但塞了别的内容）。
3. **提交的内容不能等于当前版本**（`matches the current head`）——防止"假变更"。

**这是"不可变 + 新版本"设计的美妙之处**：回滚不需要"撤销"任何东西，只需要"重新表达"一个旧状态。**历史永远不会被改写**，所以审计链永远完整。

**与数据库回滚的对比**：

| 维度 | 数据库回滚（undo） | PowerContext 回滚（restore） |
| --- | --- | --- |
| 机制 | 按日志逆序 undo，写 CLR | 复制历史 revision 为新 revision |
| 历史 | 被"撤销"（逻辑上消失） | **永久保留**（追加新版本） |
| 审计 | 依赖日志 | 版本链本身就是审计 |
| 适用 | 事务内、短时间 | 长期、跨会话、需要审计 |

**两者不是替代关系，而是不同时间尺度的工具**：数据库回滚解决" milliseconds 级的事务失败"；PowerContext 回滚解决" weeks 级的决策变更"。

### 3.4.5 派生索引与投影版本

PowerContext 有一个**搜索投影（search projection）** 系统：

```
pc_artifact_heads           -- Artifact 的当前 head
  ↓ 派生
pc_lexical_projection_versions  -- 记录每个投影的 analyzer 版本
pc_artifact_fts                 -- 全文索引
  + 向量索引（embedding）
```

**核心机制**：每个派生索引都记录一个**版本号**（`LEXICAL_ANALYZER_VERSION`、`APPROVED_ARTIFACT_PROJECTION_VERSION`）。启动/升级时校验：

```python
expected = {
    "pc_atomic_memory_current": LEXICAL_ANALYZER_VERSION,
    "pc_topic_memory_active_topics": LEXICAL_ANALYZER_VERSION,
    "pc_topic_memory_active_chunks": LEXICAL_ANALYZER_VERSION,
    "pc_artifact_heads": APPROVED_ARTIFACT_PROJECTION_VERSION,
}
actual = dict(connection.exec_driver_sql(
    "SELECT projection, analyzer_version FROM pc_lexical_projection_versions").tuples().all())
if actual != expected:
    raise MigrationError("projection_migration_required",
        "The registered search projections are not current.")
```

**这就是"派生数据的版本校验"**：

- 如果**分词器版本变了**（比如加了新的停用词），旧的倒排索引就过期了，必须重建。
- 如果**embedding 模型变了**（维度或语义变了），旧的向量就过期了，必须重建。
- 如果**排名/融合逻辑变了**，投影版本也要推进。

**为什么不能"自动重建"**：因为重建是**昂贵的**（要重新分词、重新调模型），而且**需要停机或限流**。所以设计上选择：**检测到版本不一致就明确报错，要求运维显式执行重建**。

这是一个**非常重要的工程判断**：**"自动修复"不是万能的；有些操作必须由人显式触发，因为它的代价和 blast radius 太大。**

### 3.4.6 派生重建：`refresh` vs `rebuild`

PowerContext 区分两类操作：

| 操作 | 语义 | 触发 |
| --- | --- | --- |
| **refresh（刷新）** | 增量更新：只处理新增/变更的数据 | 写入时、定期 |
| **rebuild（重建）** | 全量重算：从权威数据重新生成 | 版本升级、结构变更 |

代码里的对应：

```python
finish(refresh_lexical_projections(async_connection, atomic_memory_current_table()))
finish(rebuild_experience_projections(async_connection))
finish(rebuild_skill_projections(async_connection))
```

**`refresh` 是常态，`rebuild` 是异常**。这个区分在数据库里也是一样的：LSM 的 compaction 是 refresh，索引重建是 rebuild。

### 3.4.7 向量配置的离线变更

PowerContext 处理"向量维度变了"的方式（`src/powercontext/builtin/persistence/oceanbase/atomic_memory_index.py`）：

```python
async def reconfigure_vector_column(self, connection, /):
    """Offline derived-schema operation, followed by authoritative vector rebuild."""
    if await connection.scalar(_INDEX_EXISTS, {"index_name": _VECTOR_INDEX_NAME}):
        await connection.exec_driver_sql(f"DROP INDEX {_VECTOR_INDEX_NAME} ON pc_atomic_memory_current")
    ...
    await connection.exec_driver_sql(
        f"ALTER TABLE pc_atomic_memory_current MODIFY COLUMN embedding VECTOR({self.profile.dimension}) NULL")
    ...
```

**关键注释**："invalidated vectors are never retained as a historical cache."

**这句话的含义**：当向量配置改变时，**旧向量不是"缓存"，而是"错误数据"**——因为它们的语义已经变了。所以必须：

1. `DROP INDEX`（删掉旧索引）
2. `ALTER TABLE MODIFY COLUMN ... VECTOR(new_dim)`（改列定义）
3. **重建所有向量**（重新调模型）

**这是"派生数据"与"缓存"的本质区别**：

| 维度 | 缓存 | 派生数据 |
| --- | --- | --- |
| 数据来源 | 权威数据的副本 | 权威数据 + 计算逻辑 |
| 失效原因 | 源数据变了 | 源数据变了 **或** 逻辑变了 |
| 重建方式 | 重新拉取 | 重新执行计算 |
| 是否可丢弃 | 可以（miss 就回源） | **不可以**（丢了就永远没有） |

**很多人把 AI 列当"缓存"来做，这是根本性的错误**：缓存可以 miss，AI 列不能 miss——因为它的"源"不是一次查询，而是一次**模型调用**，代价是钱和时间。

### 3.4.8 PowerContext 的检索：四通道 RRF + 字节预算

**召回流程**（`PreparedContext`）：

```
1. 从配置好的 section 选择候选
2. 对每个 section 做多通道检索（FTS / Vector / Hybrid）
3. RRF 融合，得到排序
4. 应用字节预算（byte budget）：按顺序填充，直到超预算
5. 返回 ready 或 empty
```

**字节预算（byte budget）是一个很重要的设计**：

- LLM 的上下文窗口有限，不能无限塞内容。
- 不同内容的价值不同（决定 > 约束 > 证据 > 闲聊）。
- 所以召回不是"返回所有匹配"，而是"**在预算内返回最有价值的**"。

**这和多模数据库的 `LIMIT k` 是同构的**：都是"在资源约束下做选择"。区别在于：

| 维度 | 数据库 `LIMIT k` | LLM 上下文预算 |
| --- | --- | --- |
| 约束 | 行数 | 字节数 / token 数 |
| 排序 | 距离 / 分数 | 相关性 + 重要性 + 时效性 |
| 截断 | 简单截断 | 需要"分块 + 摘要" |

## 3.5 RAG 的检索侧工程

### 3.5.1 RAG 的标准流程

```
文档 → 切分（chunking）→ 向量化（embedding）→ 入库（向量索引 + 元数据）
                                                      ↓
用户提问 → 向量化 → 检索（ANN + 过滤）→ 重排（rerank）→ 拼 prompt → LLM → 回答
```

**每个环节都有工程坑**：

| 环节 | 坑 | 对策 |
| --- | --- | --- |
| 切分 | 切太大 → 噪声多；切太小 → 语义不完整 | 按语义边界切（段落/标题），保留重叠（overlap） |
| 向量化 | 模型不匹配领域 | 领域微调 / 选择合适模型 |
| 检索 | 只靠向量会漏精确匹配 | 混合检索（BM25 + 向量） |
| 过滤 | 过滤太严 → 召回不足；太松 → 噪声 | 分层过滤：先粗后细 |
| 重排 | cross-encoder 太慢 | 只对 top-50 重排 |
| 拼 prompt | 上下文太长 → "中间遗忘"（lost in the middle） | 重排 + 压缩 + 分块摘要 |
| 引用 | 无法追溯 | 保留 `chunk_id` / `doc_id` / 位置偏移 |

### 3.5.2 "中间遗忘"与重排

LLM 对 prompt 中**开头和结尾**的信息更敏感，中间的信息容易被忽略（Liu et al., "Lost in the Middle"）。

**对策**：

1. **重排（rerank）**：用 cross-encoder 把最相关的放在最前面。
2. **压缩（compression）**：用 LLM 或规则把每个 chunk 压缩到几句话。
3. **结构化**：用 XML/JSON 标签把不同 chunk 分隔开。

**这与数据库的 ORDER BY 是同构的**：都是"决定返回顺序"。区别在于：**数据库按"距离"排序，RAG 按"对生成的价值"排序**——而后者是**不可知的**，只能用模型近似。

### 3.5.3 RAG 的评测

| 指标 | 含义 |
| --- | --- |
| **Context Recall** | 检索到的内容覆盖了 ground truth 的比例 |
| **Context Precision** | 检索到的内容中相关的比例 |
| **Faithfulness** | 回答是否忠实于检索内容（不编造） |
| **Answer Relevancy** | 回答是否切题 |

**关键洞察**：**RAG 的瓶颈通常在"检索"而不是"生成"**。如果检索不到正确的上下文，再强的 LLM 也只能编造。这也是为什么"多模数据库的检索质量"直接决定了 RAG 的上限。

---




# 第四部分 综合：一个多模检索系统的参考架构

## 4.1 把三条主线叠起来

前面三部分分别讲了**数据库基础**、**向量检索**、**多模 AI**。现在把它们叠在一起，看一个完整的系统长什么样。

```
┌─────────────────────────────────────────────────────────────────────┐
│                        接入层                                        │
│   MySQL 协议 / HTTP / MCP / Python SDK / Agent 插件                  │
└──────────────────────────────┬──────────────────────────────────────┘
                               │
┌──────────────────────────────▼──────────────────────────────────────┐
│                        SQL 层                                        │
│  Parser → Resolver → Rewriter → CBO → Plan Cache → Executor          │
│                                                                     │
│  新增算子：                                                           │
│   • Vector Index Scan (APPROXIMATE)                                 │
│   • Full-Text Match (BM25 + WAND)                                   │
│   • AI Column Evaluation (异步派生)                                  │
└──────────────────────────────┬──────────────────────────────────────┘
                               │
┌──────────────────────────────▼──────────────────────────────────────┐
│                      索引层（多模）                                    │
│                                                                     │
│  B+ 树（标量）  │  倒排（全文）  │  图（HNSW）  │  倒排（稀疏）        │
│   ↓              ↓               ↓              ↓                   │
│  标量过滤       MATCH 查询       APPROXIMATE    稀疏相似度            │
│                                                                     │
│  向量索引内部：sn（快照）+ inc（增量）+ bitmp（位图）+ embedded      │
└──────────────────────────────┬──────────────────────────────────────┘
                               │
┌──────────────────────────────▼──────────────────────────────────────┐
│                      存储层（LSM）                                    │
│                                                                     │
│  MemTable → Minor Freeze → SSTable(Mini/Minor/Major) → Compaction   │
│   Tablet（分区）+ 多副本（Paxos）                                     │
│   clog / PALF 日志                                                    │
└──────────────────────────────┬──────────────────────────────────────┘
                               │
┌──────────────────────────────▼──────────────────────────────────────┐
│                      事务层                                          │
│  MVCC（版本链 + Read View） / 行锁 / 2PC 或 Paxos 提交                │
│  异步任务框架（AI 列 / 向量刷新 / FTS 构建）                            │
│   → 每个任务：rowkey_predicate + 版本校验 + 幂等 + 回滚               │
└──────────────────────────────┬──────────────────────────────────────┘
                               │
┌──────────────────────────────▼──────────────────────────────────────┐
│                      恢复层                                          │
│  WAL + ARIES（redo/undo/checkpoint）                                 │
│  索引恢复：基表重放 + 快照加载 + 任务重放                              │
│  派生恢复：任务表重放 + 版本校验                                      │
└─────────────────────────────────────────────────────────────────────┘
```

**这个图想说明的是**：**多模不是一个"新层"，而是每一层都多了一个维度。**

![多模数据库的分层架构](images/08-architecture.png)

<p align="center"><sub>图 8　多模数据库分层架构：接入层、SQL 层、索引层、存储层、事务层、恢复层各自多出的维度</sub></p>


| 层 | 传统数据库 | 多模数据库 |
| --- | --- | --- |
| 存储 | 行 / 页 / LSM | + 向量列 / 稀疏列 / JSON |
| 索引 | B+ 树 / 哈希 / 位图 | + 图 / 倒排 / 量化 |
| 执行 | 扫描 / 连接 / 聚合 | + 向量扫描 / 全文匹配 / 融合 |
| 事务 | 行锁 / MVCC | + 异步派生任务 / 版本校验 |
| 恢复 | redo / undo | + 索引重建 / 派生重算 |

## 4.2 一个端到端的例子

**场景**：一个电商商品库，支持"以文搜图""以图搜商品""关键词 + 语义混合检索"。

### 4.2.1 表结构

```sql
CREATE TABLE products (
  id          BIGINT PRIMARY KEY,
  title       VARCHAR(200),
  category    VARCHAR(50),
  status      VARCHAR(20),
  price       DECIMAL(10,2),
  description TEXT,

  -- 文本向量（由 AI 列生成）
  text_emb    VECTOR(1024) AI COLUMN (
    AI_EMBED('bge-m3', concat(title, ' ', description))
  ) WITH (sync_mode='async', max_retries=3),

  -- 图片向量（由 AI 列生成，这里假设已有一个图片 URL 列）
  img_emb     VECTOR(768) AI COLUMN (
    AI_EMBED('clip-vit-l14', image_url)
  ) WITH (sync_mode='async', max_retries=3),

  -- 全文索引
  FULLTEXT INDEX ft_title (title) WITH PARSER ik,
  FULLTEXT INDEX ft_desc (description) WITH PARSER ik,

  -- 标量索引
  KEY idx_category (category),
  KEY idx_status (status),

  -- 向量索引
  VECTOR INDEX idx_text_emb (text_emb)
    WITH (distance=cosine, type=hnsw, lib=vsag, m=32, ef_construction=200, ef_search=100),
  VECTOR INDEX idx_img_emb (img_emb)
    WITH (distance=cosine, type=hnsw_sq, lib=vsag, m=32, ef_construction=200, ef_search=100)
);
```

**注意这里的设计选择**：

| 选择 | 理由 |
| --- | --- |
| 文本向量用 `hnsw`（不量化） | 文本 embedding 精度要求高，且 1024 维不算太大 |
| 图片向量用 `hnsw_sq`（SQ8 量化） | 图片库通常更大，SQ8 压缩 4 倍且精度损失小 |
| 全文索引用 `ik` 分词 | 中文电商文本需要中文分词 |
| AI 列 `max_retries=3` | 模型调用可能限流，需要重试 |
| `sync_mode='async'` | 商品写入不能等 embedding（否则上架会变慢） |

### 4.2.2 三条查询路径

**路径 1：以文搜图**

```sql
-- 先用文本找相似的商品，再取它们的图
SELECT p.id, p.title, l2_distance(p.text_emb, :q_text) AS d
FROM products p
WHERE p.status = 'active'
ORDER BY d APPROXIMATE
LIMIT 20;
```

- 过滤：`status='active'` 选择率很高 → in-filter 或 post-filter。
- 向量：文本 embedding。

**路径 2：以图搜商品**

```sql
SELECT p.id, p.title, l2_distance(p.img_emb, :q_img) AS d
FROM products p
WHERE p.category = 'electronics'      -- 选择率低 → pre-filter
ORDER BY d APPROXIMATE
LIMIT 20;
```

- 过滤：`category='electronics'` 选择率低 → **pre-filter**（先用 `idx_category` 取出候选，再在这些行里跑向量检索）。
- 如果候选少于 2 万行 → 直接暴力算距离（`MAX_HNSW_BRUTE_FORCE_SIZE`）。

**路径 3：关键词 + 语义混合**

```sql
-- 关键词召回
SELECT id, title, MATCH(title) AGAINST ('蓝牙耳机') AS score
FROM products
WHERE MATCH(title) AGAINST ('蓝牙耳机')
LIMIT 100;

-- 向量召回
SELECT id, 1 - l2_distance(text_emb, :q) AS score
FROM products
ORDER BY l2_distance(text_emb, :q) APPROXIMATE
LIMIT 100;

-- 应用层 RRF 融合
```

**为什么融合放在应用层**：因为 seekdb 目前没有一个统一的"多路召回 + RRF"的 SQL 算子（这需要一个新的执行器算子）。应用层做融合的好处是**灵活**（可以加任意通道、任意权重），坏处是**多一次网络往返**。

**未来的方向**：把 RRF 做成 SQL 算子（如 `FUSE(...)`），让数据库内部完成融合，减少数据传输。

## 4.3 一致性模型的选择

**这是多模数据库最容易被忽视、但最重要的问题。**

| 方案 | 一致性 | 复杂度 | 适用 |
| --- | --- | --- | --- |
| **全同步** | 强一致（写完立即可查） | 写入慢（要等模型） | 小批量、低频写 |
| **异步 + 严格读** | 最终一致 + 显式感知 | 中 | **大多数场景（推荐）** |
| **异步 + 静默** | 最终一致但用户无感知 | 低 | 危险（用户会看到 NULL） |
| **双写** | 需要自己保证 | 高 | 不推荐 |

**seekdb 的选择是第二种**：异步生成 + `ai_column_strict_read` 严格读。

**为什么"静默"是危险的**：

```
用户：UPDATE products SET description = '...' WHERE id = 1;
用户：SELECT text_emb FROM products WHERE id = 1;   -- 返回 NULL
用户：？？？我的向量呢？？？
```

**严格读的价值**：它把"暂时不可用"变成一个**明确的错误**，而不是一个**模糊的 NULL**。用户能区分"这一列还没生成"和"这一列的值是空"。

**这是一个通用的设计原则**：

> **区分"不知道"和"没有"。**

在数据库里，`NULL` 已经被重载了太多含义（未知、不适用、未设置、未生成……）。当引入异步派生时，**必须有一个机制来区分"还没算"和"算出来是空"**。

---

# 第五部分 性能、容量与运维

## 5.1 向量索引的容量模型

### 5.1.1 内存估算公式

设 $N$ 条向量、维度 $d$、HNSW 参数 $M$：

| 组成 | 公式 | 说明 |
| --- | --- | --- |
| 原始向量（fp32） | $N \cdot d \cdot 4$ 字节 | 最大头 |
| 图结构 | $N \cdot 2M \cdot 4$ 字节（第 0 层）+ 上层少量 | 通常占 5%–15% |
| 量化码（若用 PQ） | $N \cdot M_{\text{pq}}$ 字节 | 替代原始向量 |
| 量化码（若用 SQ8） | $N \cdot d$ 字节 | 压缩 4 倍 |
| 量化码（若用 BQ） | $N \cdot d / 8$ 字节 | 压缩 32 倍 |
| centroid（IVF） | $nlist \cdot d \cdot 4$ 字节 | 需常驻内存 |

**算例**：1 亿条 768 维向量

| 方案 | 内存 | 相对 |
| --- | --- | --- |
| HNSW + fp32 | 307 GB + 26 GB ≈ **333 GB** | 1× |
| HNSW + SQ8 | 77 GB + 26 GB ≈ **103 GB** | 0.31× |
| HNSW + BQ | 9.6 GB + 26 GB ≈ **36 GB** | 0.11× |
| IVF + PQ(96) | 9.6 GB + centroid ≈ **10 GB** | 0.03× |

**结论**：**图结构在小规模下可忽略，但在大规模下（N 很大）与量化码同量级**。真正决定成本的是**量化方案**，而不是图。

### 5.1.2 磁盘估算（DiskANN 风格）

如果内存放不下：

- 图结构 + PQ 码在内存（热数据）。
- 原始向量在 SSD（冷数据）。
- 磁盘占用 = $N \cdot d \cdot 4$ 字节 + 图的邻接表。

**关键权衡**：SSD 随机读延迟（~100 µs）比内存（~100 ns）高 3 个数量级。所以 DiskANN 的查询次数必须**很少**（比如 1–3 次），否则延迟不可接受。这就是为什么它要用"内存里的 PQ 距离"做大部分遍历，只在最后精排时读盘。

## 5.2 全文索引构建：另一个"多模"维度

> 这部分对应竞赛的另一道题「全文索引构建性能优化」，也是理解"多模"如何落地的另一个切面。

### 5.2.1 倒排索引构建的端到端流程

```
扫描基表（并行、分区并行、快照读）
   ↓
解析 / 分词（每文档 → term 流）
   ↓
局部倒排（per-partition / per-thread 的内存 posting list）
   ↓
局部排序（按 term 排序）
   ↓
归并（多路归并）
   ↓
全局词典构建
   ↓
落盘（SSTable 风格、不可变、压缩）
   ↓
增量（memtable 风格）→ 定期 merge 到主索引
```

### 5.2.2 六个优化方向的原理

| # | 方向 | 问题 | 优化原理 | 收益 | 陷阱 |
| --- | --- | --- | --- | --- | --- |
| 1 | **分词器热路径** | 逐字符处理中的内存分配、函数调用、string 拷贝 | arena 分配器、栈上小缓冲、避免虚函数、内联、查表（CJK 直接码表）、SIMD、批量 | 分词通常是构建的最大 CPU 项，5%–30% 提升 | 缓存/查表要控制内存；SIMD 要注意字符集 |
| 2 | **排序框架重构** | 单体排序难以复用、难优化 | 模块化策略（policy/strategy），SQL 层与存储层共享排序原语 | 减少重复代码、统一优化点 | 抽象过度会引入虚函数开销 |
| 3 | **构建流水线重设计** | 全局归并是串行瓶颈 | **分区本地构建**（每分区独立建局部倒排，避免 shuffle）+ **多阶段 DAG 任务图**（scan → tokenize → local index → merge → publish） | 并行度接近线性；失败可重试；可观测 | DAG 调度复杂；分区倾斜会拖尾 |
| 4 | **Sort Key 编码** | 比较排序 O(n log n)，比较器开销大 | **encoded sortkey**：编码后的字节序与逻辑序一致（order-preserving），从而用 **O(n) 基数排序** | 大 key 集排序显著加速；缓存友好 | 编码要处理变长整数、负数、NULL、多列、精度 |
| 5 | **PositionList 编解码** | 位置表体积大（常占 60%–80%） | delta + varint / PForDelta / bit-packing / FOR；块压缩支持随机访问 | 减少 I/O 与内存；加快构建 | 解码复杂度上升；块大小影响随机访问 |
| 6 | **DDL DAG 监控** | 构建过程不可观测，故障难定位 | 每个 stage 埋点（开始/结束、行数、字节数、耗时）；暴露为虚拟表/系统视图/日志 | 运维可定位瓶颈；可自动调参 | 埋点本身有开销；指标要低基数 |

### 5.2.3 为什么这些优化"跨领域通用"

**关键洞察**：这六个优化**不是 FTS 专属的**，它们对任何"大规模数据构建索引"的任务都适用：

| FTS 的优化 | 向量索引的对应 |
| --- | --- |
| 分词热路径优化 | 距离计算 SIMD 优化、量化编码优化 |
| 排序框架重构 | 统一的 Top-K 堆 / 归并排序框架 |
| 分区本地构建 | 每个 tablet 独立建图 / 独立训练 kmeans |
| 排序键编码 + 基数排序 | 按 vid 排序的基数排序 |
| PositionList 编解码 | PQ 码 / 图邻接表的压缩 |
| DAG 监控 | 任务状态机 + 虚拟表监控 |

**这就是为什么"数据库内核工程师"可以跨领域工作**：**底层的性能工程方法论是相通的**——减少分配、提高局部性、并行化、批量化、可观测。

### 5.2.4 倒排构建的性能瓶颈定位

| 阶段 | 典型瓶颈 | 定位方法 |
| --- | --- | --- |
| 扫描 | I/O 带宽、反序列化 | `iostat`、perf 的 `block` 事件 |
| 分词 | CPU、内存分配 | perf 的 `cycles`、`page fault`、火焰图 |
| 局部倒排 | 内存容量、哈希冲突 | 内存分析、cache miss |
| 排序 | 比较次数、内存带宽 | perf 的 `cache-misses`、分支预测失败 |
| 归并 | 串行化、随机 I/O | 并行度分析、锁竞争 |
| 落盘 | I/O 带宽、压缩 CPU | `iostat`、压缩比 |

**通用方法论**：

1. **先测量再优化**（不要用猜的）。
2. **找"最大的一块"**（Amdahl 定律：优化非瓶颈部分没有意义）。
3. **优化后重新测量**（确认收益，避免"看起来更快"）。
4. **关注 P99 而不是平均值**（长尾才是用户体验）。

## 5.3 容量规划与成本控制

| 资源 | 决定因素 | 优化手段 |
| --- | --- | --- |
| 内存 | 索引类型 + 量化 + 图参数 | SQ8/BQ/PQ、减小 M、分片 |
| 磁盘 | 原始向量 + 图 + WAL | 压缩、冷热分离、分层存储 |
| CPU | QPS × 每查询计算量 | 量化、SIMD、GPU、缓存 |
| GPU | 构建/检索吞吐 | CAGRA、批处理 |
| 网络 | 分布式查询/复制 | 分区裁剪、本地性 |

**一个实用的估算方法**：

```
成本 ≈ (内存 GB × 内存单价) + (磁盘 GB × 磁盘单价) + (QPS × 每查询 CPU 成本) + (模型调用次数 × 单价)
```

**注意最后一项**：在多模数据库里，**模型调用的成本往往是最高的**。比如 1 亿条商品，每条调用一次 embedding 模型（假设 $0.0001/次），就是 **$10,000**。这还没算重试。

**所以"批量 + 缓存 + 增量"是成本控制的关键**：

- **批量**：一次请求处理多条（seekdb 的 `BATCH_CNT = 2000`）。
- **缓存**：相同文本不重复调用（hash 去重）。
- **增量**：只重算变化的行（依赖分析）。

## 5.4 运维要点

| 场景 | 检查项 | 工具 |
| --- | --- | --- |
| 索引积压 | `__all_ai_column_task` 的任务数、最老任务的年龄 | SQL 查询 |
| 索引内存 | `__all_virtual_vector_mem_info` | SQL 查询 |
| 索引状态 | `__all_virtual_vector_index_info` | SQL 查询 |
| 构建进度 | DAG 监控（stage 进度、吞吐） | 虚拟表 / 日志 |
| 查询性能 | P50/P90/P99、recall 抽样 | APM + 抽样 ground truth |
| 模型健康 | 错误率、超时率、限流 | 模型服务监控 |

**故障应急预案**：

| 故障 | 应急 |
| --- | --- |
| 模型服务挂了 | 任务进入重试队列，`eligible_ts` 退避；恢复后自动继续 |
| 索引构建卡住 | 检查 DAG 的当前 stage；必要时重启任务 |
| 索引内存暴涨 | 检查量化配置；考虑切换 SQ8/BQ |
| 查询延迟飙升 | 检查是否有 compaction 抢占资源；检查 P99 的慢查询 |
| 数据不一致 | 用严格读拦截；触发重建 |

---

# 第六部分 学习心得与常见误区

## 6.1 十条核心认知

### 1. 多模数据库不是"三个数据库拼起来"

**拼装方案**（MySQL + 向量库 + ES）的问题：

- 三套事务，无法保证"同一行的标量和向量在同一时刻一致"。
- 三套恢复，故障时可能部分恢复。
- 三套可见性，写入后读到的是"部分可见"。
- 三倍的运维成本。

**seekdb 的方案**是把它们放进**同一个 ACID 事务域**。代价是实现复杂度高，收益是**一致性**。

### 2. 向量索引的本质是"用内存换时间，用近似换空间"

- **内存换时间**：把图/码本放内存，避免 I/O。
- **近似换空间**：量化压缩，牺牲一点精度。
- **空间换时间**：预计算 LUT，用查表代替计算。

**这三句话解释了所有 ANN 算法的设计动机。**

### 3. Recall 不是一个数，是一条曲线

"recall 95%" 这句话没有意义，除非同时说：

- 在什么数据集上？
- 用什么 ground truth？
- 用什么参数？
- 什么并发？
- P99 是多少？

**只报一个 recall 数字的 benchmark，基本不可信。**

### 4. 过滤策略的选择是一个代价问题，不是一个正确性问题

- **pre-filter** 和 **post-filter** 都可以是"正确"的（如果 post-filter 不断扩大 k' 直到凑够 k）。
- 区别是**代价**：pre-filter 的代价在"候选集扫描"，post-filter 的代价在"重复检索"。
- **选择率决定谁更便宜。**

### 5. 派生数据不是缓存

| | 缓存 | 派生数据 |
| --- | --- | --- |
| 丢了会怎样 | 回源，慢一点 | **永远没了** |
| 失效原因 | 源变了 | 源变了 **或** 逻辑变了 |
| 重建代价 | 一次查询 | 一次模型调用（钱） |

**把 AI 列当缓存做，迟早会出事。**

### 6. 异步系统必须处理"乱序"

只要涉及"异步任务 + 结果写回"，就必须有**版本校验**或**条件写**。否则：

- 旧结果覆盖新结果；
- 重复执行产生副作用；
- 回滚后留下幽灵数据。

**这是分布式系统的第一课，也是最容易忘的一课。**

### 7. 严格读是"区分不知道和没有"的机制

`NULL` 在 SQL 里已经被重载了。异步派生引入了新的"不知道"（还没算）。**必须有一个机制把两者分开。**

### 8. LSM 的思想无处不在

| LSM 概念 | 出现在哪 |
| --- | --- |
| MemTable + SSTable | 存储层 |
| 增量 + 合并 | 向量索引（inc + sn） |
| 墓碑 | 向量索引（bitmp）、全文索引（删除） |
| Compaction | 向量索引合并、倒排合并 |
| 不可变快照 | 索引快照（无锁读） |

**学会 LSM，就学会了一半的数据库工程。**

### 9. 性能优化是"测量 → 定位 → 优化 → 再测量"的循环

**不要猜**。用 perf、火焰图、计数器、阶段耗时分解。**优化非瓶颈部分是浪费生命。**

### 10. 简单的东西最可靠

- 不可变快照 + 原子替换 > 复杂的读写锁。
- 条件写（CAS） > 复杂的版本管理。
- 异步 + 严格读 > 同步阻塞。
- 批量 > 逐条。

**能简单就不要复杂，因为复杂的系统更难调试、更难恢复、更容易在极端情况下出错。**

## 6.2 常见误区

| 误区 | 事实 |
| --- | --- |
| "向量越大越准" | 维度高不一定准，取决于模型；维度高只是更贵 |
| "HNSW 一定比 IVF 好" | HNSW 查询快但构建贵、内存大；IVF 易并行、易过滤 |
| "PQ 压缩就是丢精度" | 加精排（refine）后，PQ 的精度可以接近原始向量 |
| "recall 95% 很高了" | 要看数据集和 ground truth；有些场景 99.9% 都不够 |
| "P99 不重要" | P99 决定用户体验；平均值会骗人 |
| "异步就是最终一致，可以不管" | 最终一致必须配合"严格读"或"版本号"，否则用户会看到脏数据 |
| "AI 列是缓存" | 是派生数据，丢了要重算，要花钱 |
| "索引越多越好" | 每个索引都有写入成本和存储成本 |
| "向量索引可以随便建" | 建索引要训练（kmeans）或构建图，代价很高 |
| "RAG 的关键是 LLM" | 90% 的效果取决于检索质量 |

## 6.3 后续学习计划

本报告整理过程中存在若干只能给出区间估计、尚未获得一手验证的结论。后续学习围绕这些结论展开，按"补齐理论 → 验证机制 → 量化取舍 → 延伸设计"四个阶段推进，每一阶段都设定产出物与验收标准。

### 阶段一：补齐理论缺口（论文原文级）

**出发点**：本报告对若干机制的描述建立在二手资料交叉印证之上，尚未回到原文逐条核对。

| 学习对象 | 需解决的问题 | 产出物 |
| --- | --- | --- |
| 《数据库系统概念》或 CMU 15-445 | LSM、MVCC、WAL、索引的系统化表述 | 与第一部分各节的技术点对照表 |
| PQ 原文（Jégou et al., TPAMI 2011） | SDC 与 ADC 的偏差方向及其对排序的影响 | ADC 误差推导复现 |
| HNSW 原文（Malkov & Yashunin, TPAMI 2020） | 邻居选择启发式在高 recall 区间的收益来源 | 启发式与朴素 top-M 的对比分析 |
| DiskANN（NeurIPS 2019）、RoarGraph（VLDB 2024） | 磁盘布局与跨模态分布偏移的量化边界 | 适用条件判定清单 |

**验收标准**：能对上述每一项给出公式级或实验级的依据，而非概念级描述。

### 阶段二：验证本报告提出的机制判断

**出发点**：本报告对 seekdb 的部分行为判断来自测试用例反推，需在真实实例上验证。

| 待验证判断 | 验证方式 | 判定依据 |
| --- | --- | --- |
| 向量索引 sn + inc + bitmp 的合并阈值 | 构造增量写入并观察合并触发点 | 合并前后查询路径差异 |
| HNSW / IVF 的默认同步模式与写入吞吐的关系 | 同一数据集分别以同步、异步写入 | 写入吞吐与索引可见延迟曲线 |
| AI 列的失效粒度由依赖列决定 | 分别更新依赖列与非依赖列 | 任务表增量 |
| 严格读在未就绪时的报错行为 | 关闭后台 worker 后查询 | 错误码与可见列的一致性 |
| 事务回滚后是否留下残留任务 | 回滚后检查任务表与 ANN 可见性 | 任务数归零且旧向量可检索 |

**验收标准**：每一项结论都有可重复的 SQL 与观测数据支撑。

### 阶段三：量化 recall、QPS、P99 三者关系

**出发点**：本报告给出的是定性结论与区间估计，缺少自采数据。

| 实验 | 目标 | 交付图表 |
| --- | --- | --- |
| FAISS 对比 Flat / IVF / HNSW / IVFPQ | 四种路线的取舍边界 | recall–latency 曲线 |
| 扫描 `efSearch`（50→500） | 定位 recall 拐点 | recall vs efSearch |
| 扫描 `nprobe`（1→64） | 量化倒排扫描比例的影响 | recall vs nprobe |
| 对比 PQ 的 M（32 / 64 / 96 / 128） | 压缩率与精度的权衡曲线 | recall vs 压缩率 |
| 对比启用与不启用 refine | 精排带来的 recall 增益 | recall–latency 双线 |
| 构造不同选择率的过滤查询 | 验证 pre / post / in-filter 的切换阈值 | 三种策略延迟对比 |
| 测量 P99 随并发度的变化 | 尾延迟的主要来源 | QPS–P99 曲线 |

**验收标准**：得到与报告 §2.5、§2.6 论断一致或能修正其阈值的实测数据。

### 阶段四：延伸设计问题

**出发点**：本报告梳理的现象引出了若干尚未进入 seekdb 的设计问题。

1. **磁盘级向量索引**：SPANN、DiskANN 在"内存受限 + 高召回"目标下的取舍，对照 OB 宏块顺序读特性评估可行性。
2. **有误差界的量化**：RaBitQ 类方法对 `IVF_SQ8`、`HNSW_BQ` 之外量化选型的补充价值。
3. **跨模态索引**：RoarGraph 的查询分布引导思路在"图文互搜"场景中的适用边界与代价。
4. **派生数据的运维闭环**：AI 列与向量索引的失效—重建—观测三者如何统一到一套任务与监控体系中。

**验收标准**：对每一项给出可落地的设计草案，包含不变量、代价模型与失败模式分析。

### 阶段划分与依赖

```
阶段一 理论补齐 ──┐
                  ├─→ 阶段三 量化实验 ──→ 阶段四 延伸设计
阶段二 机制验证 ──┘
```

阶段一与阶段二可并行：前者补齐论文原文级的理论依据，后者在真实实例上确认报告的机制判断。阶段三的实验对象取自阶段二的结论（真实行为而非假设），阶段四依赖前三阶段的结果。

---

# 附录

## 附录 A 术语表

| 术语 | 全称 / 英文 | 含义 |
| --- | --- | --- |
| ANN | Approximate Nearest Neighbor | 近似最近邻 |
| ADC | Asymmetric Distance Computation | 非对称距离计算 |
| BM25 | Best Matching 25 | 一种基于概率的检索打分函数 |
| BQ | Binary Quantization | 二值量化 |
| CAGRA | CUDA Graph | NVIDIA 的 GPU 图索引 |
| CAS | Compare-And-Swap | 比较并交换 |
| CLR | Compensation Log Record | 补偿日志记录 |
| CBO | Cost-Based Optimizer | 基于代价的优化器 |
| DPT | Dirty Page Table | 脏页表 |
| FST | Finite State Transducer | 有限状态转换器 |
| HNSW | Hierarchical Navigable Small World | 分层可导航小世界图 |
| IVF | Inverted File Index | 倒排文件索引 |
| LSM | Log-Structured Merge-tree | 日志结构合并树 |
| LSN | Log Sequence Number | 日志序列号 |
| MVCC | Multi-Version Concurrency Control | 多版本并发控制 |
| OPQ | Optimized Product Quantization | 优化乘积量化 |
| PQ | Product Quantization | 乘积量化 |
| QPS | Queries Per Second | 每秒查询数 |
| RAG | Retrieval-Augmented Generation | 检索增强生成 |
| RRF | Reciprocal Rank Fusion | 倒数排名融合 |
| RTO | Recovery Time Objective | 恢复时间目标 |
| RPO | Recovery Point Objective | 恢复点目标 |
| SQ | Scalar Quantization | 标量量化 |
| SSI | Serializable Snapshot Isolation | 可串行化快照隔离 |
| SSTable | Sorted String Table | 有序字符串表 |
| WAL | Write-Ahead Logging | 预写日志 |

## 附录 B seekdb 关键代码地图

| 主题 | 文件 |
| --- | --- |
| 向量索引参数与枚举 | `src/query/api/query/vector/ob_vector_index_util.h` |
| 向量索引参数解析 | `src/observer/vector_index/ob_vector_index_util.cpp` |
| 向量索引模式（sync mode） | `src/share/vector/ob_vector_index_mode.{h,cpp}` |
| 向量类型 | `src/oblib/common/udt/ob_vector_type.h` |
| 向量距离/相似度 | `src/storage/vector_type/ob_vector_*_distance.*` |
| 稀疏向量距离 | `src/storage/vector_type/ob_sparse_vector_ip_distance.*` |
| PQ 编码器 | `src/data_plane/api/data_plane/vector/ob_vector_pq_coder.h` |
| 向量刷新事务 | `src/data_plane/api/data_plane/vector/ob_vector_refresh_transaction.h` |
| 索引适配器管理 | `src/observer/vector_index/ob_plugin_vector_index_service.h` |
| 索引适配器实现 | `src/observer/vector_index/ob_plugin_vector_index_adaptor.cpp` |
| IVF 异步任务 | `src/observer/vector_index/ob_ivf_async_task.{h,cpp}` |
| IVF 任务执行器 | `src/observer/vector_index/ob_ivf_async_task_executor.{h,cpp}` |
| Hybrid 刷新任务 | `src/observer/vector_index/ob_hybrid_vector_refresh_task.{h,cpp}` |
| 异步任务调度 | `src/observer/vector_index/ob_vector_index_async_task_scheduler.{h,cpp}` |
| 异步任务工具（状态机） | `src/observer/vector_index/ob_vector_index_async_task_util.h` |
| IVF 缓存管理 | `src/observer/vector_index/ob_vector_index_ivf_cache_mgr.cpp` |
| 索引模式判断 | `src/share/vector/ob_vector_index_mode.cpp` |
| AI 表达式 | `src/sql/engine/expr/ob_expr_ai/ob_expr_ai_embed.{h,cpp}` |
| AI 重排 | `src/sql/engine/expr/ob_expr_ai/ob_expr_ai_rerank.{h,cpp}` |
| AI 服务代理 | `src/observer/ai_service/ob_ai_service_proxy.{h,cpp}` |
| AI 服务执行器 | `src/observer/ai_service/ob_ai_service_executor.{h,cpp}` |
| AI 服务结构 | `src/share/ai_service/ob_ai_service_struct.{h,cpp}` |
| DBMS_VECTOR 包 | `src/pl/sys_package/ob_dbms_vector_mysql.cpp` |
| 全文索引结构 | `src/storage/fts/ob_fts_struct.{h,cpp}` |
| 全文索引分词器 | `src/storage/fts/ob_ik_ft_parser.*`、`ob_ngram_ft_parser.*`、`ob_beng_ft_parser.*` |
| 全文索引查询迭代器 | `src/storage/fts/ob_fts_doc_word_iterator.*` |
| AI 列测试 | `tools/deploy/mysql_test/test_suite/ai_column/` |
| 向量虚拟表 | `src/observer/virtual_table/ob_all_virtual_vector_index_info.*` |

## 附录 C 参考文献

### 论文

1. **Jégou, H., Douze, M., Schmid, C.** Product Quantization for Nearest Neighbor Search. *IEEE TPAMI*, 2011. — PQ 的原始论文。
2. **Malkov, Y., Yashunin, D.** Efficient and Robust Approximate Nearest Neighbor Search Using Hierarchical Navigable Small World Graphs. *IEEE TPAMI*, 2018. — HNSW。
3. **Chen, M., Zhang, K., He, Z., Jing, Y., Wang, X. S.** RoarGraph: A Projected Bipartite Graph for Efficient Cross-Modal Approximate Nearest Neighbor Search. *PVLDB*, 2024. [arXiv:2408.08933](https://arxiv.org/abs/2408.08933) — 跨模态 ANN。
4. **Ge, T., He, K., Ke, Q., Sun, J.** Optimized Product Quantization. *CVPR*, 2013. — OPQ。
5. **Gao, J., Jagadish, H. V.** Contemporary Search Engine Techniques and Their Performance Evaluation. *ICDE*, 2010. — 倒排与 WAND 综述。
6. **Malkov, Y., Ponomarenko, E., Logvinov, A., Gredel, A.** Approximate Nearest Neighbor Search Based on Navigable Small World Graphs. *Information Systems*, 2014. — NSW（HNSW 的前身）。
7. **Subramanya, S. J. et al.** DiskANN: Fast Accurate Billion-point Nearest Neighbor Search on a Single Node. *NeurIPS*, 2019. — 磁盘图索引。
8. **Gao, J., Long, C.** High-Dimensional Indexable Neural Network Codes. *KDD*, 2020. — 图索引的图构建理论。
9. **Malkov, Y. et al.** CAGRA: Highly Parallel Graph Construction and Approximate Nearest Neighbor Search for GPUs. *VLDB*, 2024. — GPU 图索引。
10. **Gao, J., et al.** RaBitQ: Quantizing High-Dimensional Vectors with a Theoretical Error Bound for Approximate Nearest Neighbor Search. *SIGMOD*, 2024. — 有误差界的量化。

### 书籍

11. **Silberschatz, A., Korth, H. B., Sudarshan, S.** *Database System Concepts*（数据库系统概念）。
12. **Garcia-Molina, H., Ullman, J. D., Widom, J.** *Database Systems: The Complete Book*。
13. **Mohan, C. et al.** ARIES: A Transaction Recovery Method Supporting Fine-Granularity Locking and Partial Rollbacks Using Write-Ahead Logging. *ACM TODS*, 1992.
14. **O'Neil, P. et al.** The Log-Structured Merge-Tree (LSM-Tree). *Acta Informatica*, 1996.

### 课程

15. **CMU 15-445/645 Database Systems**（Andy Pavlo）。
16. **MIT 6.5830 Database Systems**。

### 开源项目

17. **FAISS**（Facebook AI Similarity Search）— 向量检索的参考实现。
18. **Milvus** — 开源向量数据库。
19. **Qdrant** — Rust 实现的向量数据库。
20. **Vespa** — 搜索引擎 + 向量检索。
21. **PowerContext**（[GitHub](https://github.com/oceanbase/powercontext)）— OceanBase 的 Agent 上下文服务。
22. **seekdb**（OceanBase AI-native 搜索数据库）。

## 附录 D 可复现实验清单

下列实验用于验证本报告中的结论，每一项都对应一个具体机制：

| 实验 | 验证对象 | 预期图表 |
| --- | --- | --- |
| 用 FAISS 对比 Flat / IVF / HNSW / IVFPQ | 四种技术路线的取舍关系 | recall–latency 曲线 |
| 扫描 HNSW 的 `efSearch`（50→500） | recall 的拐点位置 | recall vs efSearch |
| 扫描 IVF 的 `nprobe`（1→64） | `nprobe` 对召回与延迟的影响 | recall vs nprobe |
| 对比 PQ 的 M（32/64/96/128） | 压缩率与精度的权衡 | recall vs 压缩率 |
| 对比有无 refine | 精排对 recall 的收益 | recall–latency 双线 |
| 构造不同选择率的过滤查询 | pre / post / in-filter 的适用边界 | 三种策略的延迟对比 |
| 测量 P99 随并发度的变化 | 尾延迟的来源 | QPS–P99 曲线 |

上述实验均可用 FAISS 的 Python 绑定完成，成本较低，但对建立 recall、QPS、P99 三者关系的定量认识有直接帮助。

---

> **结语**
>
> 本报告将"数据库基础 → 向量检索 → 多模 AI"三条线串联起来，核心结论是：
>
> **多模数据库没有发明新理论，而是把数据库的经典问题（存储、索引、事务、恢复）在"高维向量"和"模型生成"这两个新维度上重新问了一遍。**
>
> 回答这些问题的工具仍然是经典工具：LSM 的分层与合并、B+ 树的有序性、WAL 的持久化、MVCC 的快照、两阶段提交、代价模型，以及"简单优于复杂"的工程判断。

---

*报告完*

