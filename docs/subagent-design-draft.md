# Pike Subagent 设计方案草案（讨论稿）

- **状态**：Draft / 供讨论，未形成 ADR
- **日期**：2026-12-20
- **涉及 ADR**：可能重开 [ADR-0002](./adr/0002-codemode-parity-boundaries.md)（当前明确“Pike 不内置会话内 subagent 工具，委派交由 External Host MCP 层”）；关联 [ADR-0004](./adr/0004-execution-policy-and-tool-approval-gate.md)、[ADR-0007](./adr/0007-session-lifecycle-branching-and-hydration.md)、[ADR-0011](./adr/0011-synchronous-command-execution-and-background-job-removal.md)

---

## 1. 背景与目标

### 1.1 要解决的问题
在脱离 External Host（如 T3 Code）的纯 CLI / TUI / Daemon 场景下，Pike 目前缺少模型自主委派的子任务能力。引入 Subagent 的核心目标不是“多开几个 AI 进程”，而是：

1. **上下文压缩（Context Compression）**：让子 Agent 在隔离上下文中消耗大量 token 进行探索、搜索或验证，只把高信噪比的结论带回父会话，避免中间试错污染父上下文。
2. **结构化并发（Structured Concurrency）**：支持单次委派、并行扇出、Map-Reduce 等编排模式，同时保证子任务生命周期可预测、可取消、无孤儿任务。
3. **保持极简工具面与缓存友好**：不破坏 Pike 的 Session Genesis 前缀稳定性与 KV Cache 复用能力，不引入沉重的多工具协作协议。

### 1.2 非目标（Non-Goals，至少 MVP 阶段）
- 子 Agent 之间的点对点网状通信（如 IRC / 共享消息板）。
- 复杂的多 Agent 自动合并冲突解决（复杂写冲突交由 git worktree patch 或人工仲裁）。
- 跨机器 / 跨进程的分布式 Agent 调度（先立足单进程单 Reactor）。

---

## 2. 同类 Coding Agent 实现调研

以下引用均基于本地相邻仓库源码（相对 Pike 根目录）：

### 2.1 OpenCode：直接调用走后台唤醒，CodeMode 走结构化 `await`
- **源码引用**：
  - `../opencode/packages/core/src/tool/plugin/subagent.ts`
  - `../opencode/packages/core/src/session/subagent-report.ts`、`subagent-completion.ts`、`compaction-subagents.ts`
  - `../opencode/packages/core/src/codemode/agents.ts`
- **做法**：
  - 顶层 `subagent` 工具是**异步后台任务**：调用即返回 `{ sessionID, status: "running" }`，子会话 idle 后注入 `<background-result kind="subagent">` 合成消息唤醒父会话；支持传 `sessionID` 追问/切换模型；嵌套深度默认 2（`subagent-depth.ts`）。
  - `codemode` 内提供 `await agent(prompt, { schema, agent, model, retries })`：无父历史的阻塞式子调用，通过注入 `structured_output` 工具强制按 JSON Schema 返回；另有 `agent.start()` 支持可复用 `Worker`。
  - 会话压缩时通过 `compaction-subagents.ts` 写入 `<subagents>` 检查点，防止父会话压缩后遗忘运行中的子 Agent。
- **借鉴与教训**：CodeMode `agent(schema)` 原语非常优雅；但后台唤醒的竞态与恢复逻辑复杂（`subagent-report.ts` 约 587 行）。

### 2.2 Codex：重型多工具协作协议 + 全局并发槽位
- **源码引用**：
  - `../codex/codex-rs/core/src/tools/handlers/multi_agents*.rs`、`multi_agents_v2/`
  - `../codex/codex-rs/core/src/thread_spawn.rs`、`core/src/agent/child_config.rs`
  - `../codex/codex-rs/prompts/src/multi_agent_instructions.rs`
- **做法**：
  - 提供 7 个协作工具：`spawn_agent`、`send_message`/`send_input`、`followup_task`、`wait_agent`、`interrupt_agent`/`close_agent`、`list_agents`、`resume_agent`。
  - V2 引入**全局并发槽位**（含主 Agent 在内同时活跃数受限），系统提示明确“所有 Agent 共享同一文件系统与 cwd”。
  - 支持 `fork_turns` / `fork_context` 全量历史复制；子 Agent 继承父会话当前步的 provider、审批策略、沙箱与 cwd（`child_config.rs`），角色来自 `agent-roles` crate。
  - 默认禁止在 `functions.exec`（CodeMode）内嵌套调用协作工具（`DIRECT_ONLY_USAGE_HINT`）。
- **借鉴与教训**：并发槽位与共享工作区提示词值得借鉴；但 7 个工具面过重，不符合 Pike 精简工具面的哲学。

### 2.3 Kimi Code：单工具 `Agent` + `resume` + 克制的提示词 + 事件溯源
- **源码引用**：
  - `../kimi-code/packages/agent-core-v2/src/features/subagent/tools/agent/agentTool.ts`、`agent.md`、`agent-background-enabled.md`
  - `../kimi-code/packages/agent-core-v2/src/features/subagent/session/subagentService.ts`、`mirrorAgentRun.ts`
  - `../kimi-code/packages/agent-core-v2/src/app/agentProfileCatalog/profile-shared.ts`
- **做法**：
  - 单一 `Agent` 工具：`prompt`、`description`、`subagent_type`（默认 `coder`）、`resume`、`run_in_background`、`model`。
  - 提示词明确限制：“除非用户明确要求（或 AGENTS.md / skill 授权），否则不要启动 subagent”；强调“不要把理解外包”。
  - 子 Agent 继承调用者 `PermissionMode` 与 `UserTools`，通过 Profile 的 `subagents` 白名单过滤可委派目标。
  - 全生命周期事件持久化（`subagent.spawned/started/completed/failed/cancelled`），支持重启后 `rebuildSubagent`；失败/超步时返回 `partialOutput` + `stop_reason` + `resume_hint`。
- **借鉴与教训**：`resume` 与失败交接（`stop_reason` + `resume_hint`）成本低、收益高；克制的委派提示词能有效防止滥用。

### 2.4 oh-my-pi：与 Pike 同源的“完全体”子 Agent 系统
- **源码引用**：
  - `../oh-my-pi/packages/coding-agent/src/task/types.ts`、`src/prompts/tools/task.md`
  - `../oh-my-pi/packages/coding-agent/src/task/yield-driver.ts`、`structured-subagent.ts`
  - `../oh-my-pi/packages/coding-agent/src/internal-urls/agent-protocol.ts`
  - `../oh-my-pi/packages/coding-agent/src/task/prompt-cache-fanout.ts`
  - `../oh-my-pi/packages/coding-agent/src/task/workpool.ts`、`isolation-runner.ts`、`spawn-policy.ts`
  - `../oh-my-pi/docs/agent-hub.md`
- **做法**：
  - `task` 支持批量 `tasks[]` + 共享 `context`，强制填写 `solutionSpace`（描述任务开放度），支持 `wake: "each" | "all"` 和分阶段 `steps`。
  - 结构化输出使用 `yield` 工具 + 提醒阶梯（最多 3 次提醒、6 次工具错误熔断），不依赖特定 Provider 的 Constrained Decoding。
  - 产出落盘为 `agent://<id>` URI，支持跨级读取与 JSON 路径提取，`write agent://<id>` 可追问或纠偏。
  - `PromptCacheFanout` 与 Pike `AgentPool::warm_prefix_cache` 思路一致，但**在 leader 收到首个输出 token 时即放行兄弟节点**（而非等第一轮结束），并带 25 分钟新鲜度 TTL。
  - 支持 `workpool()` 常驻工人池、`budget()` Token 预算门禁、CoW worktree 隔离与 delta patch 回传（`isolation-runner.ts`）、TUI Agent Hub 实时聚焦 steer / revive（`docs/agent-hub.md`）。
- **借鉴与教训**：`yield` 阶梯、`solutionSpace`、`agent://` 引用和首 token 放行均值得吸收；但 `executor.ts` 膨胀至约 282 KB，是全能 God Object 的典型教训，Pike 必须坚持组合而非堆积。

---

## 3. Pike 现有底座与可复用能力

Pike 已具备支撑 Subagent 的核心基础设施，无需引入额外线程或子进程池：

1. **单 Reactor 多会话并发**：`pike::agents::AgentPool`（`include/pike/agents/AgentPool.hpp`、`src/agents/AgentPool.cpp`）已支持在单个 `EventLoop` 上通过 `SessionChannel::OpenOnLoop` 并发运行多个内存态 `PromptRun`，并带有按模型分组的 `warm_prefix_cache` 预热逻辑。
2. **C++20 协程与取消原语**：`pike::Task<T>`、`pike::WhenAll`（`include/pike/support/Task.hpp`）与 `AsyncOpAwaiter`（`include/pike/support/AsyncOpAwaiter.hpp`）已提供同步完成快路径、至多一次恢复、`CancelToken` 级联取消和 RAII 析构解绑。
3. **非阻塞工具批处理**：`PromptRun` 在 `src/session/PromptRun.cpp:1119` 通过 `co_await host->pipeline.ExecuteBatch(...)` 挂起；`ToolPipeline`（`src/tools/ToolPipeline.cpp:594-598`）对同一批并发工具使用 `pike::WhenAll` 执行，天然支持非阻塞并发子任务。
4. **工具暴露层级**：`ToolExposure`（`include/pike/tools/ToolPipeline.hpp:35-41`）已区分 `kDirect`、`kDeferred`、`kCodemode`、`kHidden`、`kModelOnly`；`CodemodeMode` 支持 `kOn` / `kOnly`。
5. **统一安全门禁**：`ExecutionPolicy` + `ToolApprovalHandler` + `InteractionRequest` 已在 Tool Pipeline 层生效，子会话可直接复用。

---

## 4. 核心设计提案

### 4.1 领域模型：子运行（Child Run）与记录边界
- 每次委派启动一个独立的**子会话分支**（拥有独立的 Conversation History 与 Session Locator），其完整推理和工具调用记录**不进入**父会话的 `Context Compiler` 输入。
- 父会话 Conversation Record 中仅追加一条 `SubagentRecord`（或扩展 Tool Result 元数据），包含：委派参数、最终结构化报告、`TokenUsage` 汇总、子会话引用（`agent://<id>` 或 Session Locator）以及终态原因。
- 子会话持久化到 Session Store，支持事后审计、展开查看、单独恢复（`resume`）和接管。

### 4.2 工具原语与暴露策略：一个 `AgentRunner`，两种视图
- **底层只实现一个 `AgentRunner`**（位于 Headless Core 侧，不依赖 TUI），负责子会话生命周期、权限交集、并发闸门、深度限制、结构化输出收集和用量归集。
- **顶层只定义一个 `agent` 工具**，参数草案：
  ```json
  {
    "profile": "explore",
    "task": "定位鉴权中间件的 token 刷新逻辑",
    "context": "背景：...（可选共享上下文）",
    "solution_space": "open-ended investigation / single fix",
    "resume": "<agent_id，可选>",
    "context_mode": "fresh | fork",
    "isolation": "shared | worktree",
    "output_schema": { "...": "可选 JSON Schema" }
  }
  ```
- **暴露方式通过 `ToolExposure` 切换**：
  - **模式 A（默认推荐，`kDirect` 或 `kDeferred` + codemode 可用）**：单次简单委派直接 JSON 调用；复杂并行/循环编排走 `codemode` 内的 `agent()`。若使用 `kDeferred`，平时不占顶层 Schema，经 `tool_search` 发现。
  - **模式 B（极简省 Token，`ToolExposure::kCodemode` 或 `codemode.mode = "only"`）**：顶层不声明 `agent`，仅在 `codemode` 描述中暴露，供 `await agent(...)` 调用。
- **结构化输出**：优先采用 `yield` 工具 + 提醒阶梯（借鉴 omp / OpenCode），在子会话结束时注入，避免强依赖特定 Provider 的 `OutputSchema` 能力。

### 4.3 运行时模型：非阻塞挂起点 + 双层状态机
区分两种“非阻塞”语义：

1. **对 Reactor 线程非阻塞（前台 Attached，MVP 默认）**
   - 父 `PromptRun` 在 `co_await pipeline.ExecuteBatch(...)` 处挂起；`AgentRunner` 在同一个 `EventLoop` 上运行子 `PromptRun`。
   - 父协程挂起期间，Reactor 继续处理父子双方的 SSE 流、UI 事件与工具审批；子任务结束后在原线程恢复父协程。
   - 禁止使用 CLI 边界外的阻塞式 `AgentPool::Drain()`。

2. **对父 LLM Turn 非阻塞（后台 Detached，P1/P2 可选）**
   - `agent` 工具立即返回 `agent_id`，父回合正常结束；子任务在父 `SessionCoordinator` 注册表中独立运行。
   - 完成后向父会话 `PromptQueue` 投递完成事件，仅当父会话空闲（`active_run == nullptr && !HasActiveWork()`，参考 `SessionCoordinator.cpp:1611`）时启动唤醒回合。
   - 为避免 ADR-0011 移除后台作业时的历史复杂度，后台模式需作为独立可选项，不作为 MVP 前提。

3. **内部状态机（拆分而非巨型状态机）**
   - **执行生命周期**（`AgentRunner` 持有）：
     `kPending`（等并发槽位）→ `kPreparing` → `kRunning` ⇄ `kAwaitingApproval` → `kReporting` → `kCompleted | kFailed | kCancelled`。
     任意活跃状态响应 `CancelToken`（采用 `kGracefulSettle` 等待清理）。
   - **父子投递关系**（父 `SessionCoordinator` 持有）：
     `Attached`（协程持有句柄，父中断则级联取消）或 `Detached`（注册表持有，终态后投递唤醒事件）。
   - 流程用线性协程编写，状态机仅用于可观测性、TUI 投影与后台恢复，避免回调地狱。

### 4.4 上下文交接与 KV Cache 优化
- **默认 `fresh` 模式**：子会话与父会话共享字节级一致的公共系统前缀（Session Genesis），目录与任务细节放在缓存断点之后；父 Agent 通过 `context` 和 `solution_space` 显式交接任务包，不默认复制父历史。
- **可选 `fork` 模式**：需要完整前因后果时，基于不可变快照复制父会话历史（`context_mode: "fork"`）。
- **缓存预热升级**：将 `AgentPool` 现有的 `warm_prefix_cache` 从“等待 leader 第一轮结束”优化为**“收到首个 output delta 即放行兄弟节点”**，并增加按 `(provider, model, system_head, tools, reasoning)` 索引的短 TTL。

### 4.5 权限、安全与写隔离
- **权限交集**：子会话有效策略 = `Intersect(父会话 ExecutionPolicy, Profile 策略)`，只窄不宽；触发 `ask` 时，审批请求携带子 Agent 标识冒泡到父会话 `pending_interactions`。
- **递归与扇出防护**：默认最大嵌套深度为 1；禁止自递归；按 Profile 配置 `spawns` 白名单；`AgentRunner` 入口设每会话并发信号量（如默认 4）。
- **提示词约束**：参考 Kimi Code 与 omp，在工具描述中要求“像给刚进屋的同事写交接文档”、“不要把理解外包”，除非用户明确要求或任务确实可并行拆解，否则不滥用委派。
- **写隔离**：只读任务直接在 `shared` 工作区并发；并行写任务支持 `isolation: "worktree"`（Copy-on-Write worktree），完成后以 delta patch 形式交接，由父 Agent 或用户决定合并。

### 4.6 可观测性与人工接管
- **ReadModel / TUI 投影**：主时间线上仅显示可折叠的 `agent` 卡片（状态、耗时、当前动作、tokens），不刷入子会话内部工具调用；卡片可展开查看实时 transcript。
- **成本归集**：父会话 `TokenUsage` 累加所有子 Agent 的 `input` / `output` / `cache_read` / `cache_write`。
- **人机协同（P2）**：支持在 TUI 中聚焦子 Agent 会话并直接输入纠偏（steer）、中断（kill）或从磁盘记录恢复（revive）。

---

## 5. 待讨论的开放问题（Open Questions）

1. **默认工具暴露模式**：Pike 默认采用模式 A（`kDirect`/`kDeferred` 双入口）还是模式 B（默认 `kCodemode` 隐藏顶层声明，仅 `codemode` 暴露）？对于非 `codemode` 激活的会话是否完全禁用子 Agent？
2. **后台唤醒（Detached）是否进入首期范围**：还是严格限定 MVP 只有 Attached 前台并发（父回合挂起等待），待 Inbox 机制成熟后再引入后台唤醒？
3. **子会话存储位置**：子会话是复用父会话的 Session Store 文件作为嵌套分支（类似 `fork_session`），还是独立的 JSONL 文件并通过 `parent_session_id` + `parent_tool_call_id` 关联？
4. **MCP 资源隔离**：当前每个 `SessionCoordinator` 会创建独立 `McpHost`（`SessionCoordinator.cpp:838`），并发子 Agent 直接复用会导致 stdio MCP server 进程翻倍。MVP 是否默认禁止子 Agent 自动发现项目 MCP，仅保留内置工具 + 显式授权的工具？
5. **自定义 Agent Profile 的格式与缓存边界**：Profile 是否采用 `.pike/agents/*.md` + frontmatter？不同 Profile 的系统提示差异应放在公共缓存前缀之后，还是为每个 Profile 维护独立的 Genesis 前缀？
6. **Token 预算门禁**：是否需要全局/单回合子 Agent Token 预算上限，防止模型在多轮扇出中失控消耗？

---

## 6. 分阶段实施建议

- **P0（MVP 核心闭环）**
  - 提取/复用 `AgentPool` 单任务逻辑为 Headless Core 的 `AgentRunner`。
  - 实现 `agent` 工具、Attached 前台并发挂起、权限交集、审批冒泡、`CancelToken` 级联取消、深度限制。
  - 实现 `yield` 结构化输出与结果落盘引用、usage 归集。
  - 优化缓存预热为“首 token 放行”。
- **P1（编排与体验增强）**
  - 打通 `codemode` 内的 `agent()` 与 `workpool()`，支持 `budget()` 预算门禁。
  - 支持项目级 Agent Profile 资源文件（受 Project Trust 管控）。
  - TUI/ReadModel 折叠进度卡片与实时状态展示；可选 Detached 后台模式。
- **P2（高级隔离与接管）**
  - CoW worktree 写隔离与 delta patch 回传。
  - 子会话聚焦接管（steer）、中断与复活（revive）。

---

## 7. 参考索引

### Pike 内部
- `include/pike/agents/AgentPool.hpp`、`src/agents/AgentPool.cpp`、`src/cli/AgentsMode.cpp`
- `include/pike/frontend/SessionChannel.hpp`
- `include/pike/tools/ToolPipeline.hpp`、`src/tools/ToolPipeline.cpp`
- `include/pike/tools/CodemodeWorker.hpp`
- `include/pike/support/Task.hpp`、`include/pike/support/AsyncOpAwaiter.hpp`
- `src/session/PromptRun.cpp`、`src/session/SessionCoordinator.cpp`
- `docs/adr/0002-codemode-parity-boundaries.md`、`docs/adr/0004-execution-policy-and-tool-approval-gate.md`、`docs/adr/0007-session-lifecycle-branching-and-hydration.md`、`docs/adr/0011-synchronous-command-execution-and-background-job-removal.md`

### 外部对标仓库
- OpenCode：`../opencode/packages/core/src/tool/plugin/subagent.ts`、`../opencode/packages/core/src/codemode/agents.ts`、`../opencode/packages/core/src/session/subagent-report.ts`
- Codex：`../codex/codex-rs/core/src/tools/handlers/multi_agents*.rs`、`../codex/codex-rs/core/src/agent/child_config.rs`、`../codex/codex-rs/prompts/src/multi_agent_instructions.rs`
- Kimi Code：`../kimi-code/packages/agent-core-v2/src/features/subagent/tools/agent/agentTool.ts`、`../kimi-code/packages/agent-core-v2/src/features/subagent/session/subagentService.ts`
- oh-my-pi：`../oh-my-pi/packages/coding-agent/src/task/`、`../oh-my-pi/docs/agent-hub.md`
