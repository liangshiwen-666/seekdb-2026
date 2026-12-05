# agent/conversation.json 说明

本文件由 `OB决赛-build-conversation.py` 直接解析 DeepSeek Harness 会话日志生成，**不是手写**。

## 生成方式

```bash
python3 OB决赛-build-conversation.py
```

脚本读取 `%USERPROFILE%\.dsh\sessions\<workspace-hash>\session-<id>\session.v4.jsonl.zstd`，
解压后按事件流还原 user / assistant 消息，剔除系统提示、时间戳注入与只含工具调用的空步骤。

## 规模

| 项 | 值 |
|---|---|
| 会话 | 1（规划会话 `session-0a1897df`） |
| 总轮次 | 200 |
| 用户消息 | 15（原话，未改写） |
| 助手消息 | 185 |
| 文件大小 | 约 190 KB |

## 内容真实性

- 每一条 `content` 都是日志里的原文，**没有补写、润色或编造**。
- 助手消息附 `tool_calls` 字段，只记录**工具名**，不包含参数与返回，避免泄漏密钥或灌入无关数据。
- 未收录实践子 Agent 的会话日志：它在同一 harness 内运行，结果已汇总在
  [`executor-final-report.md`](../executor-final-report.md)，重复收录会造成同一事实两份表述。

## 关键决策在文件中的位置（轮次索引）

方便评委定位，以下轮次包含本场比赛最关键的判断：

| 主题 | 轮次 | 说明 |
|---|---|---|
| 赛题理解与仓库侦察 | 4–20 | 发现性能测试代码在官方分支而不在本地 |
| Bazel 构建系统纠正 | 57–58 | 实践 Agent 指出 `build.sh` 不存在，改用 `build.py` |
| 分支基线决策 | 60–64 | 从官方 `c41d1c5` 拉分支，不 merge 旧分支 |
| 四个内核缺陷定位 | 75–90 | `AI_EMBED` 类型推导 / `NULLIF` 白名单 / `read_json` 数组 / typed input |
| **拦截错误方案（1）** | 79–80 | 拒绝"以 `{` 开头就解析为 JSON"的方案，避免破坏 `text_vec` |
| 向量路径误判与纠正 | 126–134 | 先误信 `EST.TIME`，后由实测推翻 |
| `EST.TIME` 是估算而非实测 | 183–190 | 关键方法论纠正 |
| PRE-FILTER 实为最优解 | 183–190 | 数据 2000 行 ≪ 阈值 20000，暴力扫描快 13–23 倍 |
| 冷启动假设被证伪 | 189–193 | 只解释 15% 的慢查询 |
| 官方打包缺陷 | 110–120 | manifest 哈希与数据文件不符，导致 update 本地不可跑 |

## 这份记录体现的协作模式

规划 Agent 负责事实核查、方向判断与**风险拦截**；实践 Agent 负责执行、验证与**独立纠错**。
双方均有明确的否决权，几次关键失误都是被对方用实验数据推翻的：

- 规划 Agent 误判"PRE-FILTER 是瓶颈" → 实践 Agent 用实测耗时推翻
- 规划 Agent 误判"连无关列更新也清空向量" → 实践 Agent 用隔离实验推翻
- 实践 Agent 提出"`{` 嗅探"修复 → 规划 Agent 用 fixture 契约拦截
- 实践 Agent 误改 `throughput.py` 先斩后奏 → 规划 Agent 要求回滚并改为最小可审计补丁

所有方向调整都以**可复现的实验数据**为依据，而非主观判断。
