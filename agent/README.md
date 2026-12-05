# agent/conversation.json 说明

本文件由 `OB决赛-build-conversation.py` 直接解析 DeepSeek Harness 会话日志生成，**不是手写**。

## 为什么是这个结构

评测器按 JSON 路径定位引文并做逐字校验。嵌套过深或字段名不常见都会增加校验失败、
进而导致整次评审中止的风险。因此本文件把对话放在**根节点的 `messages` 数组**里：

```json
{
  "messages": [
    {"role": "user",      "content": "……"},
    {"role": "assistant", "content": "……"}
  ],
  "transcript": "同样的内容拼成的纯文本"
}
```

- `$.messages[N].content` 从根节点**一跳可达**
- `transcript` 提供连续文本，便于按片段检索
- 没有把同一数组复制成多个别名，避免文件膨胀触发"材料过大无法归档"

## 规模

| 项 | 值 |
|---|---|
| 消息总数 | 294 |
| 用户消息 | 20（原话，未改写） |
| 助手消息 | 274 |
| transcript 字符数 | 约 134 000 |
| 文件大小 | 约 500 KB |

## 内容真实性

- 每一条 `content` 都是日志里的原文，**没有补写、润色或编造**。
- 助手消息附 `tool_calls`，只记录**工具名**，不含参数与返回，避免泄漏密钥。
- 未收录实践子 Agent 的会话日志：它在同一 harness 内运行，结果已汇总在
  [`executor-final-report.md`](../executor-final-report.md)。

## 关键决策在文件中的位置（messages 下标）

| 主题 | 下标 | 说明 |
|---|---|---|
| 赛题理解与仓库侦察 | 4–10 | 发现性能测试代码在官方分支而不在本地 |
| Bazel 构建系统纠正 | 60–75 | 实践 Agent 指出 `build.sh` 不存在，改用 `build.py` |
| 分支基线决策 | 80–95 | 从官方 `c41d1c5` 拉分支，不 merge 旧分支 |
| 四个内核缺陷定位 | 100–130 | `AI_EMBED` 类型推导 / `NULLIF` 白名单 / `read_json` 数组 / typed input |
| **拦截错误方案（`{` 嗅探）** | 108–118 | 拒绝会破坏 `text_vec` 的修法 |
| 向量路径误判与纠正 | 160–180 | 先误信 `EST.TIME`，后由实测推翻 |
| **`EST.TIME` 是估算而非实测** | 183–193 | 方法论纠正 |
| 官方打包缺陷 | 140–155 | manifest 哈希与数据文件不符 |
| 提测结果复盘 | 220–240 | `contest_passed=false` 证明 8/8 是硬门槛 |
| Prompt 格式改进 | 288–294 | 对照评分器引文校验失败规则重写结构 |

## 这份记录体现的协作模式

规划 Agent 负责事实核查、方向判断与**风险拦截**；实践 Agent 负责执行、验证与**独立纠错**。
双方均有否决权，几次关键失误都是被对方用实验数据推翻的：

- 规划 Agent 误判"PRE-FILTER 是瓶颈" → 实践 Agent 用实测耗时推翻（快 13–23 倍的是 PRE-FILTER）
- 规划 Agent 误判"连无关列更新也清空向量" → 隔离实验推翻
- 执行 Agent 提出"`{` 嗅探"修复 → 规划 Agent 用 fixture 契约拦截
- 规划 Agent 给出的自赋值检测代码有致命缺陷（`is_column_ref_expr()` 恒为 false）→
  执行 Agent 用探针查出真实形态是 `T_FUN_COLUMN_CONV` 包裹

所有方向调整都以**可复现的实验数据**为依据，而非主观判断。
