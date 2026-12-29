# Playback MCP Bridge (`tools/playback_mcp`)

零外部依赖（仅 Python 3 标准库）的无状态 **MCP `2026-07-28`** 薄桥接层，直接读取 Playback 的 `control-endpoint.json` 并转发 `POST /rpc`（不经过 BeDD 代理，无重复状态机）。

## 特性 / Features

- **无状态 MCP `2026-07-28` 核心**：支持 `stdio`（无 `initialize` 握手、无 `Mcp-Session-Id`）与仅回环 `127.0.0.1` 的 Streamable HTTP（`POST /mcp`）。
- **严格安全校验**：
  - 上游请求仅携带 `Authorization: Bearer <token>` 与干净的回环 `Host`，不发送 `Origin`。
  - HTTP 模式强制校验 `MCP-Protocol-Version: 2026-07-28`、`Mcp-Method`、`Mcp-Name`（`tools/call` / `resources/read` / `prompts/get`）、`Host` 与 `Origin`，**字面量 `Origin: null` 硬拒绝 `403`**。
  - 连接前探测 `/rpc` 以识别崩溃遗留的陈旧 `control-endpoint.json`（区分 `STALE_ENDPOINT` 与 `AUTH_REQUIRED`）。
- **确定性 `tools/list`**：按工具名严格排序，仅受当前 auth scope（`debug`）裁剪。
- **SEP-1303 错误二分**：业务/参数校验失败返回 `isError: true` + 4 段自纠错文本（省略 `structuredContent`）；协议/非法句柄错误返回 JSON-RPC `-32602` + RFC 9457 `data`。
- **SEP-2663 Tasks 适配**：`tasks/get` 与 `tasks/cancel` 封装 `export.status` / `export.cancel`（`isError: true` 仍保持 `completed`，不标记为 `failed`）。
- **Resources 与模板**：5 个静态资源（`playback://guide`、`playback://features`、`playback://state/summary`、`playback://telemetry/streaming`、`playback://audit/recent`）+ 2 个模板（`playback://keyframes/{camera_id}`、`playback://tracks/{track_id}`），均含 `audience`/`priority` 注解。
- **防提示注入**：不可信 `.playback`/玩家/世界字符串仅做控制字符清理与长度截断，且仅写入 `structuredContent` / JSON 资源文本，永不拼入工具描述或指南。

## 快速使用 / Quick Start

### Windows 本地（stdio）

```powershell
py -3 tools/playback_mcp/server.py --data-dir "E:\LeviInstances\<instance>\mods\Playback\data"
```

### Android 直连（自动 `adb forward tcp:0` 并在退出时清理）

```powershell
py -3 tools/playback_mcp/server.py --android-serial emulator-5554
```

如远端路径非默认位置，附加 `--android-endpoint-path /storage/emulated/0/.../control-endpoint.json`。

### Streamable HTTP（仅 `127.0.0.1`）

```powershell
py -3 tools/playback_mcp/server.py --transport http --http-port 25696 --data-dir "<playback_data_dir>"
```

请求示例（必带 `MCP-Protocol-Version` 与 `Mcp-Method`；`tools/call` / `resources/read` 必带 `Mcp-Name`）：

```http
POST /mcp HTTP/1.1
Host: 127.0.0.1:25696
MCP-Protocol-Version: 2026-07-28
Mcp-Method: tools/list
Content-Type: application/json
```

### Claude Code `mcp add` 示例

Windows:

```powershell
claude mcp add playback -- py -3 D:\path\to\repo\tools\playback_mcp\server.py --data-dir "E:\LeviInstances\<instance>\mods\Playback\data"
```

Android:

```powershell
claude mcp add playback-android -- py -3 D:\path\to\repo\tools\playback_mcp\server.py --android-serial emulator-5554
```

## 测试 / Tests

```powershell
py -3 -m py_compile tools/playback_mcp/client.py tools/playback_mcp/server.py tools/playback_mcp/test_mcp_bridge.py
py -3 -m unittest discover -s tools/playback_mcp -v
```
