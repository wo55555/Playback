# Playback Agent 友好控制体系设计规范（v1 / Phase 0 定稿）

> 状态：**Phase 0 定稿**（仅规范与 OpenRPC 契约；本阶段零 C++ 改动、零提交）。
> 契约文件：`schemas/agent-control-v1.openrpc.json`（OpenRPC 1.3.2，UTF-8 无 BOM）。

---

## 1. 目标与双用途定位

本体系面向两类一等消费者，共享同一套语义协议、并发模型与安全边界：

1. **调试与自动化测试（`debug` scope）**：面向开发者与自动化回归，读取流式遥测、丢弃计数器、就绪状态与按需 ImGui 语义控件树（`control.ui_tree`），替代易碎的坐标硬编码与日志刮取。
2. **未来 AI 剪辑（`edit` / `export` scopes）**：面向 MCP 客户端 / AI 助手，执行可发现、可校验、可单步撤销（`"AI: <summary>"`）的镜头、关键帧、轨道、片段与导出编排。

### 1.1 非目标（Non-Goals）

- **不**提供任意代码执行（eval / Lua / JS / shell / 任意文件读写 / 进程内存读写）。
- **不**绑定 `0.0.0.0` 或对外网/局域网暴露控制端口。
- **不**支持空 token 绕过或免鉴权“本地开发模式”。
- **不**引入第二套编辑器状态机；所有状态变更必须经由现有 `EditorContext` / `EditorController` / `CommandStack` / `RecordingViewModel` / `ExportSession` 闭环执行。
- **不**替代截图与视觉回归；着色器、叠加层、排版问题仍由第 3 层视觉回退验证。

---

## 2. 已锁定的核心架构决策

### 决策 1：默认全关（Default OFF）与分层门控

- 所有 scope（`read` / `edit` / `export` / `debug`）**默认关闭**，零监听线程、零本地端口占用、零每帧性能开销。
- **`edit` / `export`（含基础 `read`）**：用户在 Playback 设置 UI（扩展 `src/playback/core/ui/SettingsSchema.h:34-55` 与 `src/playback/configuration/Config.h:57-64`）按需切换开关，**即时启停**、写入 `config.json` 持久化、**无需重启游戏**。
- **`debug` scope**：包含原始流式遥测（`telemetry.streaming`）、丢弃计数器与 `control.ui_tree`，**独立门控**，仅通过配置文件字段 / 环境变量 / 启动参数显式 opt-in，默认不对普通用户 UI 暴露或自动开启。

### 决策 2：端口、发现文件与安全硬门禁

| 项目 | 规范 |
| --- | --- |
| 监听地址 | 仅 `127.0.0.1` 回环地址（严禁 `0.0.0.0` / `::`） |
| 端口策略 | **固定默认端口 `25695`**（可在 `1024–65535` 内配置）；端口冲突时自动回退系统分配临时端口（`0`），实际绑定端口写入发现文件；**Android 多设备场景下**，宿主机侧 `adb forward` 必须使用 `tcp:0` 动态临时端口分配（如 `adb -s <serial> forward tcp:0 tcp:<device_port>`），不得竞争固定宿主端口 `25695` |
| 发现文件 | `<playback_data_dir>/control-endpoint.json`，原子写入，仅属主可读（POSIX `0600` / Windows ACL 限当前用户）；服务关闭时删除或标记失效 |
| 鉴权 Token | **强制非空 CSPRNG Bearer Token**（24–32 字节随机数 hex 编码，即 48–64 位十六进制字符）；使用常量时间比较；空 token 一律拒绝（`AUTH_REQUIRED`） |
| 头校验 | **同时校验 `Origin` 与 `Host`**：仅允许 `localhost`、`127.0.0.1`、`[::1]`（含可选端口）；字面量 `Origin: null` **必须硬拒绝并返回 HTTP `403`（`ORIGIN_FORBIDDEN`）**，严禁继承 Vector3 的 `"null"` 放行策略（仅非浏览器客户端**完全缺失** `Origin` 头时允许通过）；`Host` 非法返回 `HOST_FORBIDDEN` |
| 资源限流 | 请求体超限返回 HTTP `413` + `PAYLOAD_TOO_LARGE`（默认上限 256 KiB / `262144` 字节）；超频返回 HTTP `429` + `RATE_LIMITED`（令牌桶限流） |
| 传输端点 | 单入口 `POST /rpc`（`Content-Type: application/json`，JSON-RPC 2.0）；MCP 桥接层遵循 **MCP `2026-07-28` 无状态核心**（无 `initialize` 握手、无 `Mcp-Session-Id`、无 HTTP `GET` 流） |

`control-endpoint.json` 字段约定：

```json
{
  "pid": 12345,
  "port": 25695,
  "token": "<48-64-hex-csprng>",
  "schema_version": "1.0.0",
  "scopes": ["read", "edit", "export"],
  "transport": "http-jsonrpc",
  "updated_at": "2026-12-29T07:35:00Z"
}
```

> **陈旧发现文件与存活探测**：进程异常终止（如 x86_64 AVD berberis `SIGABRT` 或原生崩溃）会在磁盘遗留陈旧的 `control-endpoint.json`（含失效 PID 与端口）。客户端**不得**仅凭文件存在判断端点存活，**必须**通过探测 `/rpc` 验证活性（明确区分连接拒绝/超时等不可达状态与 `AUTH_REQUIRED` 或正常响应）。

### 决策 3：直连拓扑（无 BeDD 代理）

```text
AI / MCP Client
   │  stdio / Streamable HTTP
   ▼
tools/playback_mcp/  (薄桥接进程，读 control-endpoint.json，转发 POST /rpc)
   │  HTTP/1.1 JSON-RPC 2.0 + Bearer Token (127.0.0.1:<port>)
   │  [Android 多设备: adb -s <serial> forward tcp:0 tcp:<device_port>]
   ▼
Playback 进程内极简控制端点 (零重型 SDK 依赖，仅 platform/ 提供 socket)
   │  线程安全队列投递 → 游戏线程 tick 消费
   ▼
EditorContext / EditorController / CommandStack / RecordingViewModel / ExportSession
```

- **不经过 BeDD 代理**：Playback 内部仅嵌入极简 `127.0.0.1` HTTP/JSON-RPC 2.0 端点，不引入重型 MCP/gRPC/WebSocket SDK 到 DLL / `.so`。
- **Android 直连**：通过 `adb forward` 映射同一端口与 token 协议；多设备时宿主机侧**必须**使用 `adb -s <serial> forward tcp:0 tcp:<device_port>` 动态分配临时端口，不竞争固定宿主端口 `25695`。
- **BeDD 保持独立零改动**：BeDD 与 Playback 为**两条独立通道**，不改动 BeDD、不经 BeDD 代理、无 Playback 耦合。若未来确需多实例 / 多 AVD 发现能力，仅作为**可选**的通用只读约定扫描 `mods/*/data/control-endpoint.json`，且**默认严禁返回明文 bearer token**。

### 决策 4：采纳 Vector3 成熟模式并对齐 MCP `2026-07-28` 与安全硬门禁

1. **修复 Vector3 安全缺口（含 `Origin: null` 硬拒绝）**：强制非空 CSPRNG Bearer Token（禁用免密空 token）；执行 `Origin` + `Host` 双校验（防 DNS rebinding 与跨站 CSRF），且**字面量 `Origin: null` 必须返回 HTTP `403`（`ORIGIN_FORBIDDEN`）**——严禁继承 Vector3 对 `"null"` 的放行，仅非浏览器客户端缺失 `Origin` 头时允许。
2. **设置 UI 安全展示**：token 默认脱敏显示为 `********`；提供一键 **复制地址** / **复制 AI 指令** / **复制 MCP 添加命令**（仅在复制瞬间写入真实 token，不常驻明文渲染）。
3. **MCP `2026-07-28` 无状态核心、Resources 与模板**：
   - **无状态核心**：移除对 `initialize` 握手、`Mcp-Session-Id` 与 HTTP `GET` 事件流的依赖；每个请求必须携带头 `MCP-Protocol-Version: 2026-07-28` 与 `Mcp-Method`，对 `tools/call`、`resources/read`、`prompts/get` 还必须携带 `Mcp-Name`。
   - **确定性 `tools/list` 排序**：返回顺序严格确定且与连接状态无关，仅受当前 auth scope 裁剪。为节省上下文 token，`tools/list` **默认省略 `outputSchema`**（工具响应仍保留完整 `structuredContent`）；需要 JSON Schema 输出校验的客户端可通过 `--include-output-schema` 显式开启。
   - **断连即取消（未来可选）**：若后续 Streamable HTTP 桥接引入 SSE 响应流，建议在断连时取消对应的在途请求；当前桥接返回同步 JSON 响应，未实现 SSE 断连取消。
   - **只读 Resources + `resources/templates/list` + Annotations**：所有资源均附带 `audience`（`user` / `assistant`）与 `priority`（`0.0–1.0`）注解；静态资源包括：
     - `playback://guide`（操作指南、工作流与安全约束；`audience: ["assistant", "user"]`, `priority: 0.9`）
     - `playback://replays`（`replay.list` 回放浏览器条目列表，已脱敏；`audience: ["assistant"]`, `priority: 0.7`）
     - `playback://state/summary`（当前编辑器/回放/导出摘要；`audience: ["assistant"]`, `priority: 0.9`）
     - `playback://telemetry/streaming`（`debug` scope 原始流式遥测；`audience: ["assistant", "user"]`, `priority: 0.5`）
     - `playback://audit/recent`（`debug` scope 近期控制调用审计记录，底层调用 `control.audit`；`audience: ["user", "assistant"]`, `priority: 0.4`）
     资源模板（经 `resources/templates/list` 暴露）：
     - `playback://keyframes/{camera_id}`（指定镜头关键帧只读快照；`audience: ["assistant"]`, `priority: 0.7`）
     - `playback://tracks/{track_id}`（指定轨道只读快照；`audience: ["assistant"]`, `priority: 0.6`）
   - 引导规范（先查 schema 与 summary、变更带 `expected_revision`、遇 `EXPORT_ACTIVE` 查 `export.status`）通过 `playback://guide` 资源与静态工具说明下发，**不再依赖 `initialize` 握手**。
4. **不可信 `.playback` 数据隔离（Prompt Injection 卫生规范）**：来自 `.playback` 文件的回放文件名、玩家名、聊天消息与任意元数据均属**不可信数据**，**严禁**拼接/插值进 `tools/list` 描述、工具说明或系统指令；必须隔离在 `structuredContent` 字段内，剥离/转义控制字符，并强制长度上限截断。
5. **Schema-first + RFC 7396 JSON Merge Patch（含数组警示）**：通过 `schema.list_keyframe_types` / `schema.describe_keyframe_type` 动态暴露字段类型、范围与默认值；关键帧/对象属性更新采用 **RFC 7396 JSON Merge Patch**（字段省略=不变，字段为 `null`=删除/清空可选字段）。**RFC 7396 注意**：JSON Merge Patch 会**整体替换数组**；关键帧、轨道与片段集合**必须**通过基于 ID 或 tick 的语义命令（`upsert` / `remove` / `delete`）操作，**严禁**对集合使用数组 Merge Patch。
6. **单步 `"AI: <summary>"` 撤销事务**：批量或单条 AI 编辑在 `CommandStack` 中合并为单条 `IEditCommand`，`label()` 固定格式 `"AI: <summary>"`（见 `src/playback/state/editing/models/IEditCommand.h:16`、`src/playback/state/editing/commands/CommandStack.h:16-18`），用户在历史面板可一键整步回滚。
7. **显式拒绝静默丢弃**：修复现有 `src/playback/state/EditorController.cpp:265-269` 在 `mExport.isExportActive()` 时对非导出相关 action 直接 `continue` 静默丢弃的问题。控制层必须返回 `EXPORT_ACTIVE` 并在 `next_action` 中明确指向 `export.status`（以及可选 `export.pause` / `export.cancel`）。

---

## 3. 三层控制栈

| 层级 | 能力 | 适用场景 | 开关/开销 |
| --- | --- | --- | --- |
| 第 1 层（主路径） | 语义命令 API（OpenRPC JSON-RPC 2.0） | 回放控制、剪辑、轨道编辑、导出、状态/遥测查询 | 按需开启；未开启零开销 |
| 第 2 层（辅助定位） | 只读语义控件树 `control.ui_tree`（`ImGuiTestRef` 风格，含稳定 ID / 类型 / 文本 / 状态 / 屏幕矩形） | `debug` scope 自动化测试、验证布局与交互可达性 | 独立 `debug` 门控；**关闭时每帧零开销** |
| 第 3 层（视觉回退） | 截图 / 像素输入 | 着色器、叠加层、透明渲染、文字裁剪与跨端视觉回归 | 外部工具或测试框架触发，不取代 API |

---

## 4. 仓库现状映射（精确路径与行号）

| 控制域 | 现有实现入口 | 说明 |
| --- | --- | --- |
| 域动作枚举 | `src/playback/state/EditorAction.h:18-235`（`EditorActionType`）、`:243-287`（`EditorAction`） | 语义命令应映射到现有域动作或 `CommandStack` 命令，不绕开状态层 |
| 域状态队列 | `src/playback/state/EditorContext.h:19-63`（`snapshot()` `:27`、`submit()` `:45`、`undo`/`redo` `:47-49`、`takeActions()` `:51`） | 控制线程投递动作、游戏线程 `EditorController::tick()` `:248` 消费 |
| 导出静默丢弃点 | `src/playback/state/EditorController.cpp:264-269`；`src/playback/state/EditorControllerProject.cpp:160-163` | 导出激活时除 `CancelExport`/`PauseExport`/`ResumeExport`/`StopReplay` 外均 `continue`；控制层需前置拦截并返回 `EXPORT_ACTIVE` |
| 编辑器状态快照 | `src/playback/state/EditorState.h:34-39`（`EditorCapabilities`）、`:81-128`（`EditorState`） | 映射至 `control.snapshot(section="summary")` 与 `control.features` |
| 撤销栈与单调修订 | `src/playback/state/editing/commands/CommandStack.h:14-56`（`revision()` `:39`）；`src/playback/state/EditorControllerActions.cpp:151-186` | `revision()` 每次生效变更递增（含 undo/redo），直接作为编辑修订基线 |
| UI 动作变体 | `src/playback/state/editor/EditorUiAction.h:19-313`、`315-391` | 供少数视图偏好/UI 状态命令复用，不暴露纯渲染细节 |
| 录制弹窗 ViewModel | `src/playback/state/RecordingViewModel.h:67-96`（`dispatch()` `:82`、`snapshotState()` `:87`） | 线程安全录制对话框控制入口 |
| 关键帧与轨道模型 | `src/playback/core/model/CameraKeyframeMode.h:7-11`；`src/playback/state/editing/models/CameraKeyframe.h:12-65`；`src/playback/state/editing/models/Track.h:19-160`；`src/playback/core/model/FreezeTrack.h:11-27`；`src/playback/state/editing/models/EditorStateExt.h:16-75` | `schema.list_keyframe_types` / `schema.describe_keyframe_type` 单一事实源 |
| 导出控制与状态 | `src/playback/exporting/ExportSession.h:22-124`（`exportStatus()` `:36`、`startExport()` `:42-46`、`cancelExport`/`pauseExport`/`resumeExport` `:48-51`、`isExportActive()` `:57`）；`src/playback/exporting/ExportTypes.h:131-174`、`194-243` | 映射 `export.*` 与 `EXPORT_ACTIVE` 状态判定 |
| 流式遥测与丢弃计数 | `src/playback/core/replay/WorldDriver.h:184`、`WorldDriver.cpp:1400`；`src/playback/core/replay/PacketStreamer.h:180-193`、`247`、`253-254`、`264`；`src/playback/core/replay/ChunkInjectionQueue.h:150` | 映射 `telemetry.streaming`（`debug` scope）与 `control.wait` 的 `settled` 判定。**线程红线**：`WorldDriver::telemetry()` 与 `ChunkInjectionQueue::dirtyColumnCount()` **仅限游戏线程调用**；Phase 2 HTTP 线程只读由游戏线程发布的不可变 CQRS `ControlSnapshot` 投影 |
| 幂等账本提取边界 | `src/playback/state/EditorContext.h:75-89`、`EditorContext.cpp:152-268` | 现有 `mInFlightIdempotencyKeys` / `mIdempotencyCache` / `cacheIdempotencyLocked` 内嵌于 `EditorContext` 且未做请求指纹校验、可能缓存瞬态 `Rejected`；需抽取为独立 `CommandLedger`（`core/control/`），`EditorContext` 仅保留线程安全队列与快照发布职责 |
| 配置与设置 Schema | `src/playback/configuration/Config.h:57-64`；`src/playback/configuration/ConfigStore.h:11-15`；`src/playback/core/ui/SettingsSchema.h:34-55`；`src/playback/core/ui/SettingsSchema.cpp:5-117` | 承载开关、端口、可选 `debug` opt-in 与设置 UI 元数据 |
| 架构门禁脚本 | `scripts/check_arch.py:25-30`、`59-64`、`149-185`、`1600-1627` | 共享/core 层严禁包含 `winsock2.h`、`Windows.h`、`jni.h`、`imgui.h`、`mc/`、`ll/` |

---

## 5. 核心契约设计

### 5.1 并发、IETF `Idempotency-Key` draft-09 与回执（`CommandReceipt`）

- **`revision`**：单调递增 `uint64`（编辑类直接联动 `CommandStack::revision()`，并涵盖跨场景/回放会话切换计数）。
- **`expected_revision`**：所有 `edit` / `export` 变更请求推荐携带；若与当前 `revision` 不一致，立即拒绝并返回 `REVISION_CONFLICT`（附最新 `revision` 与 `next_action`）。
- **`Idempotency-Key`（IETF draft-09）判定顺序**：支持 HTTP 头 `Idempotency-Key` 或参数 `idempotency_key`（由独立 `CommandLedger` 管理，从 `EditorContext.h:75-89` / `EditorContext.cpp:152-268` 抽取）。变更请求按以下严格顺序校验：
  1. **缺失必需键**：HTTP **`400`**（`INVALID_PARAMS`）
  2. **同键异载荷（请求指纹不匹配）**：HTTP **`422`**（`IDEMPOTENCY_PAYLOAD_MISMATCH`）
  3. **同键在途重复（in-flight duplicate）**：HTTP **`409`**（`IDEMPOTENCY_CONFLICT`）
  4. **命中已缓存结果**：重放首次确定性 **`Executed`** 结果（`replayed: true`）；**严禁缓存瞬态 `Rejected` 结果**（如 `NOT_READY`、`EXPORT_ACTIVE`、`RATE_LIMITED`、`REVISION_CONFLICT`）
- **`request_id` 与 `CommandReceipt`**：每个变更命令返回：
  `{ request_id, ok, applied, revision, undo_label?, replayed, warnings[], settled, duration_ms }`。

### 5.2 SEP-1303 错误二分法与 RFC 9457 对齐

协议层与业务层错误严格二分（**SEP-1303**）：

1. **业务 / 参数校验失败**（如越界 tick、未知关键帧类型、缺失必需业务字段）：返回工具调用结果 **`isError: true`**，并在 `content` 中给出可读的自纠错文本（提示有效范围/选项）；**省略或留空 `structuredContent`**。
2. **协议 / 非法句柄 / 鉴权 / 冲突错误**：返回 JSON-RPC 错误对象（非法句柄或协议参数错误使用 **`-32602`**），`error.data` 对齐 **RFC 9457 Problem Details** 并兼容 4 段式自纠错上下文：

```json
{
  "type": "urn:playback:error:EXPORT_ACTIVE",
  "status": 409,
  "instance": "req_01j...",
  "retryable": false,
  "hint": "Call export.status to monitor progress, or pause/cancel before editing.",
  "code": "EXPORT_ACTIVE",
  "reason": "Cannot mutate timeline while an export job is Running.",
  "valid_options": ["export.status", "export.pause", "export.cancel"],
  "next_action": "Call export.status to monitor progress, or pause/cancel before editing."
}
```

### 5.3 错误分类表（15 个规范错误码）

与 `schemas/agent-control-v1.openrpc.json` 顺序与枚举完全一致：

| 错误码 | JSON-RPC code | HTTP | 触发场景与典型 `next_action` |
| --- | --- | --- | --- |
| `AUTH_REQUIRED` | `-32001` | 401 | 缺失、为空或无效 Bearer Token；重新读取 `control-endpoint.json` |
| `ORIGIN_FORBIDDEN` | `-32002` | 403 | `Origin` 非回环域或为字面量 `Origin: null`（硬拒绝）；移除或改用 `http://127.0.0.1` |
| `HOST_FORBIDDEN` | `-32003` | 403 | `Host` 非 `localhost`/`127.0.0.1`/`[::1]`；修正请求目标 |
| `SCOPE_DENIED` | `-32004` | 403 | 当前端点未启用该方法所需 scope（如 `debug` 未 opt-in） |
| `INVALID_PARAMS` | `-32602` | 400 | 协议参数/类型/非法句柄或缺失必需 `Idempotency-Key`；提示调用对应 `schema.*` |
| `REVISION_CONFLICT` | `-32005` | 409 | `expected_revision` 过期；先调 `control.snapshot(section="summary")` 重读最新 `revision` |
| `EXPORT_ACTIVE` | `-32006` | 409 | 导出进行中拒绝非导出变更（修复 `EditorController.cpp:265-269` 静默丢弃） |
| `NOT_READY` | `-32007` | 409 | 未打开回放、世界未就绪或仍处于跳转 drain 中；调用 `control.wait` |
| `IDEMPOTENCY_PAYLOAD_MISMATCH` | `-32012` | 422 | 复用 `Idempotency-Key` 但请求方法或载荷指纹不一致；生成新键或核对原请求 |
| `IDEMPOTENCY_CONFLICT` | `-32013` | 409 | 相同 `Idempotency-Key` 的首次请求仍在执行中（in-flight）；稍后重试查询结果 |
| `UNSUPPORTED_CAPABILITY` | `-32008` | 501 | 当前平台/游戏版本/编码器不支持；查 `control.features` |
| `RATE_LIMITED` | `-32009` | 429 | 超出令牌桶速率限制；按建议退避后重试 |
| `PAYLOAD_TOO_LARGE` | `-32010` | 413 | 请求体超出限制（默认 256 KiB / `262144` 字节）；拆分批量操作 |
| `WAIT_TIMEOUT` | `-32011` | 504 | `control.wait` 在超时内未达到目标条件；附当前状态摘要 |
| `INTERNAL_ERROR` | `-32603` | 500 | 未预期内部错误；记录 `request_id` 与诊断日志 |

### 5.4 长耗时任务扩展（`io.modelcontextprotocol/tasks`, SEP-2663）

- 适用于长耗时操作 **`export.start`** 与 **`control.wait`**。
- 使用 **`tasks/get`** + **`tasks/update`** 进行**非阻塞轮询**（**严禁**使用阻塞式 `tasks/result`）。
- 取消任务使用协作式 **`tasks/cancel`**（**不使用** `notifications/cancelled`）。
- 任务以业务错误 **`isError: true`** 结束时，其任务状态仍必须标记为 **`completed`**（**严禁**标记为 `failed`；`failed` 仅保留给协议级/传输级错误）。

### 5.5 Scopes 与 MCP `ToolAnnotations`

| Scope | 覆盖能力 | 默认状态 |
| --- | --- | --- |
| `read` | `control.info`/`features`/`wait`/`snapshot`/`receipt`、`recording.status`、`schema.*`、`state.*`、`export.status` | 随服务启用自动开启 |
| `edit` | `control.dispatch`（编辑动作）、`replay.*`、`edit.*`（含 `edit.batch`、撤销/重做、项目保存/加载） | 设置 UI 开关（默认关） |
| `export` | `control.dispatch`（导出动作）、`export.start`/`pause`/`resume`/`cancel` | 设置 UI 开关（默认关） |
| `debug` | `telemetry.streaming`、`control.ui_tree`、`control.audit`（已移除冗余别名 `state.summary` 与 `control.audit_recent`） | 独立配置/环境变量/标志 opt-in（默认关） |

所有工具在 OpenRPC 中通过 `x-mcp-annotations` 声明 `readOnlyHint`、`destructiveHint`、`idempotentHint`、`openWorldHint`，由 `tools/playback_mcp/` 透传给 MCP 客户端（所有本地工具 `openWorldHint: false`）。

---

## 6. 模块边界与分阶段路线图

遵守 `scripts/check_arch.py`（`core/` 与共享层零 `winsock2.h` / `Windows.h` / `jni.h` / `imgui.h`）：

- **`src/playback/core/control/`**（纯 C++ 共享层）：JSON-RPC 协议解析/校验、SEP-1303/RFC 9457 错误构造、Token 常量时间比较、RateLimiter、审计环形缓冲区、**`CommandLedger`**（从 `EditorContext` 抽取，执行 IETF `Idempotency-Key` draft-09 指纹校验且仅缓存确定性 `Executed`）、不可变 **`ControlSnapshot`** CQRS 投影类型、抽象 `IControlTransport` 接口。
- **`src/playback/state/`**：`ControlDispatcher`（仅负责把语义命令翻译为 `EditorAction` / `CommandStack` 单步 `"AI: <summary>"` 事务，并前置 `EXPORT_ACTIVE` 拦截；游戏线程发布只读 `ControlSnapshot`，HTTP 线程严禁直调 `WorldDriver::telemetry()` / `ChunkInjectionQueue::dirtyColumnCount()`）。
- **`src/playback/platform/{windows,android}/control/`**：最小 loopback HTTP/1.1 socket 实现（Winsock / POSIX），原子写入受权限保护的 `control-endpoint.json`。
- **`src/playback/editor/ui/`**：设置 UI 开关 + 脱敏 token + 一键复制按钮；以及 `debug` 门控下按需采集的 `control.ui_tree`。
- **`tools/playback_mcp/`**：外部薄桥接（Python/Node 或轻量脚本，零 DLL 依赖），实现 MCP **`2026-07-28` 无状态核心**（无 `initialize`/`Mcp-Session-Id`/HTTP `GET` 流、必带 `MCP-Protocol-Version`/`Mcp-Method`/`Mcp-Name`、确定性 `tools/list` 排序；SSE 断连取消在途请求为未来可选扩展，当前 HTTP 响应体上限 256 KiB）、`io.modelcontextprotocol/tasks`（SEP-2663）、Resources + `resources/templates/list`（含 `audience`/`priority` 注解）与不可信 `.playback` 数据隔离。

| 阶段 | 交付内容 | 验收标准 |
| --- | --- | --- |
| **Phase 0（当前）** | `docs/design/agent-control-v1.md` + `schemas/agent-control-v1.openrpc.json` | JSON 校验通过、15 错误码顺序一致、行号核实、零 C++ 改动 |
| **Phase 1** | `core/control/` 协议核 + `CommandLedger` + 单测（鉴权/`Origin: null` 403/双头校验/限流/draft-09 幂等/SEP-1303 & RFC 9457 错误/Merge Patch/数据隔离） | `playback_unit_tests` 全绿、`check_arch.py` 0 违规 |
| **Phase 2** | Win/Android loopback 传输 + `control-endpoint.json` + CQRS `ControlSnapshot` 投影 + 设置 UI（默认关、脱敏复制）+ `read`/`debug` 遥测 | 开关即时启停零重启；HTTP 零直调游戏线程遥测；PC + Android `adb forward` 实机连通 |
| **Phase 3** | `edit`/`export` 语义命令 + 单步 `"AI: <summary>"` 事务 + 修复导出期 `EXPORT_ACTIVE` 显式拒绝 + `schema.*` | 端到端编辑/撤销/冲突/导出拒绝回归全绿 |
| **Phase 4** | `debug` scope 只读 `control.ui_tree`（关闭每帧零开销）+ `control.wait` | 自动化测试可定位关键控件且零帧耗回归 |
| **Phase 5** | `tools/playback_mcp/` 薄桥接（MCP `2026-07-28` 无状态核心、SEP-2663 Tasks、5 个 Resources + `resources/templates/list`）；可选通用只读发现约定说明（默认不返回明文 token，BeDD 零改动） | MCP 客户端免硬编码直连、完整 AI 剪辑与调试演示 |
