# 云驿 REST API 手册 v1.3.0

> 这份是我给云驿前后端定的接口契约——中继服务器对外暴露哪些 HTTP 接口、前端（frontend/，Vue 3 + TypeScript）怎么调，都写在这儿。
> 所有接口统一挂 `/api/v1/` 前缀，为的是以后版本升级时新旧能并存过渡。

---

## 1. 通用约定

### 1.1 Base URL

```
http://{中继服务器IP}:{HTTP端口}/api/v1
```

HTTP 端口由配置决定（默认建议 `8080`）。中继服务器优先监听 `::`（IPv6 双栈，本机和外网的 IPv4/IPv6 都能连；系统不支持 IPv6 时回退 `0.0.0.0`），房主端只监听 `127.0.0.1`——房主那台机器上的接口不该被外面看到。两端 HTTP 服务都限制请求体 1 MiB，并设 30 秒读写超时。

### 1.2 双角色 API

云驿有两套 HTTP API，靠 `role` 字段区分：

| role | 角色 | 监听地址 | 可用端点 |
|------|------|---------|---------|
| `"relay"` | 中继服务器 | `[::]:8080`（双栈，失败回退 `0.0.0.0`） | 全部端点（rooms/stats/config/logs/ping） |
| `"host"` | 房主端 | `127.0.0.1:8081` | ping / config / POST rooms / logs / host/* / p2p/*（建房通过 ControlChannel 代理） |

房主端的 `POST /api/v1/rooms` 是走 ControlChannel 发 REGISTER 帧到中继，**等 REGISTER_ACK 回来才返回**。这样前端拿到 201 的时候，房间一定是已经就绪的，不会出现"提示创建成功但连不上"。

从房主端 `:8081` 打开的 WebUI 也能正常管理房间：启动时 `ping()` 发现同源 `/api/v1/ping` 返回 `role:"host"`，会自动把中继 API 基址切到 `http://127.0.0.1:8080/api/v1` 再 ping 一次；切通后房间管理 / 统计 / 删除等中继端点与从 `:8080` 打开完全一致，8080 不可达则还原为房主端模式（只显示房主连接状态）。

### 1.3 请求格式

- `Content-Type: application/json`
- 请求体为 JSON（除 `GET` 请求外）
- 字符编码：UTF-8

### 1.4 成功响应

HTTP 状态码在 2xx 范围内，响应体为 JSON。

### 1.5 错误响应

我让所有错误都吐同一个格式，前端只要认一个结构就行：

```json
{
  "error": {
    "code": "ROOM_NOT_FOUND",
    "message": "可读的错误描述"
  }
}
```

HTTP 状态码规则：

| 状态码 | 场景 |
|--------|------|
| `200` | 成功 |
| `201` | 创建成功 |
| `400` | 请求参数不合法 |
| `404` | 资源不存在 |
| `409` | 资源冲突（如端口池已满、已连接其他中继） |
| `500` | 服务器内部错误 |
| `502` | 房主端连接/注册中继失败 |
| `503` | 服务未启动或房主端未连接中继 |
| `504` | 等待中继确认超时 |

---

## 2. 端点清单

---

### 2.1 创建房间

```
POST /api/v1/rooms
```

**请求体**：

```json
{
  "roomName": "我的世界",
  "localMcPort": 25565
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `roomName` | string | 可选；省略或空字符串时落库为 "未命名房间"；UTF-8 最长 64 字节，超长返回 `400 INVALID_PARAMS` |
| `localMcPort` | uint16 | 可选整数，1–65535，默认 25565；非整数/越界返回 `400 INVALID_PARAMS` |

**成功响应** `201 Created`：

```json
{
  "roomId": 1,
  "roomName": "我的世界",
  "connectionCode": "1.2.3.4:40012",
  "assignedPort": 40012,
  "localMcPort": 25565,
  "status": "waiting",
  "createdAt": "2026-07-17T12:00:00Z"
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `roomId` | uint32 | 房间唯一 ID |
| `roomName` | string | 房间名 |
| `connectionCode` | string | 连接码，可直接粘贴到 MC"直接连接"框 |
| `assignedPort` | uint16 | 中继分配的公网端口 |
| `localMcPort` | uint16 | 房主本地 MC 端口 |
| `status` | string | `"waiting"` 等待房主 / `"active"` 有房主在线 / `"closed"` 已关闭 |
| `createdAt` | string | ISO 8601 创建时间 |

> 房主端（:8081）的 `POST /api/v1/rooms` 请求体可多带 `relayIp` / `controlPort`，响应字段见 2.9。

**错误响应**：

| code | HTTP | 场景 |
|------|------|------|
| `INVALID_PARAMS` | `400` | 房间名超 64 字节、端口非法或字段类型不对 |
| `PORT_POOL_EXHAUSTED` | `409` | 端口池已满 |
| `LISTEN_FAILED` / `ACCEPT_FAILED` | `409` | 分配端口监听/接受连接失败 |
| `NO_PORT_POOL` / `INTERNAL` | `500` | 内部错误 |
| `NOT_RELAY` | `503` | 中继服务未启动 |

---

### 2.2 查询房间状态

```
GET /api/v1/rooms/{roomId}
```

**路径参数**：

| 参数 | 类型 | 说明 |
|------|------|------|
| `roomId` | uint32 | 房间 ID |

**成功响应** `200 OK`：

```json
{
  "roomId": 1,
  "roomName": "我的世界",
  "connectionCode": "1.2.3.4:40012",
  "assignedPort": 40012,
  "localMcPort": 25565,
  "status": "active",
  "playerCount": 3,
  "createdAt": "2026-07-17T12:00:00Z",
  "players": [
    {
      "id": 1,
      "connectedAt": "2026-07-17T12:05:00Z",
      "bytesSent": 123456,
      "bytesRecv": 654321
    }
  ]
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `playerCount` | uint32 | 当前玩家数 |
| `players` | array | 玩家列表（含流量统计） |

**错误响应**：

| code | HTTP | 场景 |
|------|------|------|
| `ROOM_NOT_FOUND` | `404` | 房间 ID 不存在 |

---

### 2.3 查询房间玩家列表

```
GET /api/v1/rooms/{roomId}/players
```

**路径参数**：

| 参数 | 类型 | 说明 |
|------|------|------|
| `roomId` | uint32 | 房间 ID |

**成功响应** `200 OK`：

```json
{
  "roomId": 1,
  "players": [
    {
      "id": 1,
      "connectedAt": "2026-07-17T12:05:00Z",
      "bytesSent": 123456,
      "bytesRecv": 654321
    }
  ]
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `roomId` | uint32 | 所属房间 ID |
| `players` | array | 当前在线玩家列表 |
| `players[].id` | uint32 | 玩家连接编号（中继自增） |
| `players[].connectedAt` | string | ISO 8601 连接时间 |
| `players[].bytesSent` | uint64 | 该玩家已发送字节数 |
| `players[].bytesRecv` | uint64 | 该玩家已接收字节数 |

**错误响应**：

| code | HTTP | 场景 |
|------|------|------|
| `ROOM_NOT_FOUND` | `404` | 房间 ID 不存在 |

> **前端用途**：打开房间详情页时调这个接口，拿实时玩家列表和流量统计。
> 每个玩家对应一条数据隧道（`id` → `T{id}`），隧道方向是"玩家 → 中继 ↔ 房主 → MC"。

---

### 2.4 关闭房间

```
DELETE /api/v1/rooms/{roomId}
```

**成功响应** `200 OK`：

```json
{
  "roomId": 1,
  "status": "closed",
  "closedAt": "2026-07-17T13:00:00Z"
}
```

关闭后端口立即回收，该房间的连接码失效。

**错误响应**：

| code | HTTP | 场景 |
|------|------|------|
| `ROOM_NOT_FOUND` | `404` | 房间 ID 不存在或已关闭 |

---

### 2.5 列出所有房间

```
GET /api/v1/rooms
```

**成功响应** `200 OK`：

```json
{
  "rooms": [
    {
      "roomId": 1,
      "roomName": "我的世界",
      "connectionCode": "1.2.3.4:40012",
      "status": "active",
      "playerCount": 3,
      "createdAt": "2026-07-17T12:00:00Z"
    }
  ],
  "total": 1
}
```

> 已关闭的房间不在列表里。

---

### 2.6 服务器统计

```
GET /api/v1/stats
```

**成功响应** `200 OK`：

```json
{
  "uptimeSeconds": 3600,
  "activeRooms": 3,
  "totalRooms": 10,
  "activeTunnels": 12,
  "totalConnections": 25,
  "portPoolUsed": 4,
  "portPoolTotal": 1000,
  "bytesRelayed": 1234567890,
  "openSockets": 9,
  "version": "1.3.0",
  "protocolVersion": 1
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `uptimeSeconds` | uint64 | 服务运行秒数 |
| `activeRooms` | uint32 | 当前活跃房间数 |
| `totalRooms` | uint32 | 历史累计房间数（含已关闭） |
| `activeTunnels` | uint32 | 当前活跃数据隧道数 |
| `totalConnections` | uint32 | 历史累计连接数 |
| `portPoolUsed` | uint32 | 端口池已用数量（每个房间占 2 个端口：玩家端口 + 隧道端口） |
| `portPoolTotal` | uint32 | 端口池总容量（默认 40001–41000 共 1000 个） |
| `bytesRelayed` | uint64 | 累计转发字节数（含已关闭房间，不会随关房归零） |
| `openSockets` | uint32 | TransportCore 当前持有的 socket 数（排查句柄泄漏用） |
| `version` | string | 中继服务器软件版本 |
| `protocolVersion` | uint32 | 控制帧协议版本 |

---

### 2.7 查看配置

```
GET /api/v1/config
```

**成功响应** `200 OK`：

```json
{
  "role": "relay",
  "publicIp": "1.2.3.4",
  "portPoolStart": 40001,
  "portPoolEnd": 41000,
  "controlPort": 40000,
  "httpPort": 8080,
  "heartbeatIntervalMs": 25000,
  "roomGracePeriodMs": 45000,
  "maxPlayersPerRoom": 10
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `role` | string | `"relay"`（中继端）或 `"host"`（房主端），前端据此切换 UI 模式 |
| `controlPort` | uint16 | 控制连接端口（房主 TLS-PSK 连接端口） |

> 这个接口是只读的；公网 IP 走下面的 `POST /api/v1/config` 动态更新。

**更新公网 IP** `POST /api/v1/config`：

```json
// 请求体
{ "publicIp": "2408:826c:xxxx:xxxx::1" }
```

**成功响应** `200 OK`：

```json
{ "publicIp": "2408:826c:xxxx:xxxx::1", "status": "ok" }
```

`publicIp` 必须是合法 IPv4/IPv6 地址（`inet_pton` 能解析），非法或空字符串返回 `400 INVALID_PARAMS`。更新成功后会同步刷新所有已有房间的 `connectionCode`。

---

### 2.8 服务器握手

```
GET /api/v1/ping
```

**成功响应** `200 OK`：

```json
{
  "status": "ok",
  "role": "relay",
  "version": "1.3.0",
  "protocol": 1,
  "serverIp": "1.2.3.4",
  "serverTime": "2026-07-17T12:00:00Z"
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `role` | string | `"relay"` 或 `"host"` |
| `connectionState` | int | **仅 host 角色**：ControlChannel 连接状态码 |

> 新版前端按固定地址区分两套 API（中继同源 :8080、房主端 `127.0.0.1:8081`）；`ping` 只用于启动时的可用性探测和回填 `role`，不再用于切角色。

---

### 2.9 房主端控制端点（房主端 8081）

> 仅房主端（`127.0.0.1:8081`）提供；前端用它们查询房主端状态、连接/断开中继、创建远程房间。

**查询房主端状态** `GET /api/v1/host/status`：

```json
{
  "connected": true,
  "state": 3,
  "relayIp": "1.2.3.4",
  "controlPort": 40000,
  "localMcPort": 25565,
  "assignedPort": 40012
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `connected` | bool | 是否已连上中继（`state == Active`） |
| `state` | int | ControlChannel 状态码 |
| `relayIp` | string | 当前/配置的中继 IP |
| `controlPort` | uint16 | 中继控制端口 |
| `localMcPort` | uint16 | 本地 MC 端口 |
| `assignedPort` | uint16 | 中继分配的房间端口 |

**查询房主端房间列表** `GET /api/v1/host/rooms`：

```json
{
  "rooms": [
    {
      "roomId": 7,
      "roomName": "我的世界",
      "connectionCode": "1.2.3.4:40012",
      "assignedPort": 40012,
      "localMcPort": 25565,
      "status": "active",
      "playerCount": 1,
      "tunnelCount": 1,
      "bytesRelayed": 123456,
      "hostAddress": "1.2.3.4",
      "relayIp": "1.2.3.4"
    }
  ],
  "total": 1
}
```

**连接中继** `POST /api/v1/host/connect`：

```json
// 请求体
{ "relayIp": "1.2.3.4", "controlPort": 40000 }
```

成功 `200`：`{ "status": "connected", "relayIp": "1.2.3.4", "controlPort": 40000 }`
已连接到同一台中继（IP 和端口都相同）返回 `200 { "status": "already", "relayIp": "..." }`；已连接其他中继返回 `409 ALREADY_CONNECTED`，需要先断开；连接失败 `502 CONNECT_FAILED`。`controlPort` 必须是 1–65535 的整数（默认 40000），否则 `400 INVALID_PARAMS`。

**断开中继** `POST /api/v1/host/disconnect`：

```json
{ "status": "disconnected" }
```

房主端 `POST /api/v1/rooms` 请求体为 `{ roomName, localMcPort, relayIp?, controlPort? }`：带了 `relayIp` 且当前没连着或连的不是这台中继时会先自动连接；再走 ControlChannel 发 REGISTER 并等 REGISTER_ACK 后返回 `201`。响应字段：`roomId` / `roomName` / `connectionCode` / `assignedPort` / `localMcPort` / `status` / `playerCount`。

| code | HTTP | 场景 |
|------|------|------|
| `INVALID_PARAMS` | `400` | JSON 类型错误、房间名超 64 字节、端口越界 |
| `ROOM_NOT_FOUND` | `404` | 重连认领的房间在中继上已不存在 |
| `CONNECT_FAILED` | `502` | 连接中继失败 |
| `REGISTER_FAILED` | `502` | 中继返回注册失败（其他原因） |
| `NOT_CONNECTED` | `503` | 未连接到中继服务器 |
| `SEND_FAILED` | `500` | REGISTER 帧发送失败 |
| `TIMEOUT` | `504` | 等待 REGISTER_ACK 超时（ControlChannel 5 秒超时，约 5 秒返回） |

---

### 2.10 P2P 直连端点（房主端 8081）

无中继 NAT 打洞直连（双方都运行云驿，云驿后端协调）。房主端只监听 `127.0.0.1`。

**启动打洞直连** `POST /api/v1/p2p/start`：

```json
// 请求体
{
  "roomId": "abc123", "isHost": true, "localIp": "127.0.0.1", "localMcPort": 25565,
  "fallbackRelayIp": "mc.qinnai.xyz", "fallbackRelayPort": 40000
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `roomId` | string | 房间码，必填，双方需一致 |
| `isHost` | bool | true = 房主（转发到本地 MC 服务器），false = 玩家 |
| `localIp` | string | 本地 MC 地址（默认 127.0.0.1） |
| `localMcPort` | uint16 | 本地 MC 端口，1–65535 整数（默认 25565） |
| `fallbackRelayIp` | string | 打洞失败时回退的中继地址（WebUI 传 `mc.qinnai.xyz`） |
| `fallbackRelayPort` | uint16 | 回退中继的控制端口，0–65535 整数（默认 40000；填 0 关闭回退） |

参数类型不对或 `roomId` 为空返回 `400`，错误体统一为 `{ "error": { "code": "INVALID_PARAMS", "message": "..." } }`。启动失败（`success:false`）返回 `500`。

**成功响应** `200 OK`：
```json
{ "success": true, "candidateIp": "2408:abcd::1", "candidatePort": 34782 }
```

**停止直连** `POST /api/v1/p2p/stop`：
```json
{ "success": true }
```

**查询状态** `GET /api/v1/p2p/status`：
```json
{ "state": "punching", "candidateIp": "2408:abcd::1", "candidatePort": 34782, "relayCode": "" }
```

`relayCode` 只在回退成功后非空，形如 `1.2.3.4:40012`。

| `state` 值 | 说明 |
|-----------|------|
| `idle` | 未开始 |
| `gathering` | STUN 获取公网候选端点 |
| `registering` | 上报候选到云驿后端 |
| `punching` | 双向 UDP 打洞中 |
| `connected` | 直连建立，或已切换到中继并在转发 |
| `fallback` | 打洞失败，正在切到中继（房主建房 / 玩家等地址） |
| `failed` | 打洞失败且没有配置回退中继 |

---

### 2.11 错误码速查

| code | HTTP | 说明 |
|------|------|------|
| `ROOM_NOT_FOUND` | 404 | 房间不存在 |
| `PORT_POOL_EXHAUSTED` | 409 | 端口池已满 |
| `LISTEN_FAILED` / `ACCEPT_FAILED` | 409 | 监听/接受连接启动失败 |
| `ALREADY_REGISTERED` | 409 | 已注册房间 |
| `ALREADY_CONNECTED` | 409 | 房主端已连接到其他中继 |
| `INVALID_PARAMS` | 400 | 请求参数不合法 |
| `INTERNAL` / `NO_PORT_POOL` | 500 | 服务器内部错误 |
| `CONNECT_FAILED` | 502 | 房主端连接中继失败 |
| `REGISTER_FAILED` | 502 | 房主端注册房间失败 |
| `NOT_CONNECTED` | 503 | 房主端未连接中继 |
| `TIMEOUT` | 504 | 等 REGISTER_ACK 超时 |

---

## 3. 前端轮询策略

> 前端靠定时轮询跟后端同步数据，没用 WebSocket——就这么点数据量，轮询够用，也省得维护长连接。实现在 `frontend/src/pollers/index.ts`，App 挂载时启动。

### 3.1 定时器与频率

| 定时器 | 间隔 | 做什么 |
|--------|------|--------|
| 运行时长 | **1 秒** | `relay.tick()` 本地插值，不发请求 |
| 后端日志 | **2 秒** | `Promise.allSettled([relayApi.logs(), hostApi.logs()])` → `logs.ingestBackend(logs, 'relay'|'host')`（in-flight 防重入；房主端不可达静默忽略） |
| 状态同步 | **5 秒** | `syncAll()`；未启动中继（且不是 host 角色）时跳过，页面打开时立即先跑一次 |

### 3.2 syncAll() 顺序

```
syncAll():
  ├─ role == "host" → GET /api/v1/config → host.fetchStatus()
  ├─ 否则：
  │     Promise.all([GET /stats, rooms.fetchRooms(), GET /config])
  │       rooms.fetchRooms():
  │         先 GET :8080 /api/v1/rooms 作为权威房间列表
  │         host.connected 时再 GET :8081 /host/rooms，按 roomId 只补充已存在的中继房间
  │         （host 有但中继没有的房间不会加回列表；中继请求失败才回退 host 列表）
  │     host.fetchStatus() → GET :8081 /api/v1/host/status
  └─ 5s 回调里若 rooms.detailId 是合法正整数 → GET /api/v1/rooms/{id}/players
```

同一时刻只跑一轮（in-flight 标记）；任一请求失败保留上次数据。

### 3.3 房间详情按需加载

打开房间详情时登记 `rooms.detailId`（必须是正整数）；路由离开 / keep-alive 失活时清空，随后每次 5s 轮询在 id 合法时才刷新 `GET /api/v1/rooms/{id}/players`。

---

## 4. 前端数据层映射

> 这一节是 Pinia store（`frontend/src/stores/`）跟后端 JSON 字段的对照表，改字段名的时候两边一起改，省得对不上。

### 4.1 relay store（来源：GET /api/v1/stats、GET /api/v1/config）

| 前端字段 | JSON 字段 | 类型 | 默认值 |
|----------|-----------|------|--------|
| `stats.uptimeSeconds` | `uptimeSeconds` | uint64 | `0` |
| `stats.activeRooms` | `activeRooms` | uint32 | `0` |
| `stats.totalRooms` | `totalRooms` | uint32 | `0` |
| `stats.activeTunnels` | `activeTunnels` | uint32 | `0` |
| `stats.totalConnections` | `totalConnections` | uint32 | `0` |
| `stats.portPoolUsed` | `portPoolUsed` | uint32 | `0` |
| `stats.portPoolTotal` | `portPoolTotal` | uint32 | `0` |
| `stats.bytesRelayed` | `bytesRelayed` | uint64 | `0` |
| `stats.openSockets` | `openSockets` | uint32 | `0` |
| `config.role` | `role` | string | `""`（启动时由 `/ping` 回填 `"relay"` / `"host"`） |
| `config.publicIp` | `publicIp` | string | `""` |
| `config.relayIpv6` / `config.relayIpv4` | (前端) | string | 由 `publicIp` 拆分 / 保存时写入 |
| `config.relayConfigured` | (前端) | bool | `publicIp` 非空且不是 `127.0.0.1` |
| `config.portPoolStart` | `portPoolStart` | uint16 | `40001` |
| `config.portPoolEnd` | `portPoolEnd` | uint16 | `41000` |
| `config.controlPort` | `controlPort` | uint16 | `40000` |
| `config.httpPort` | `httpPort` | uint16 | `8080` |
| `config.heartbeatIntervalMs` | `heartbeatIntervalMs` | uint32 | `25000` |
| `config.roomGracePeriodMs` | `roomGracePeriodMs` | uint32 | `45000` |
| `config.maxPlayersPerRoom` | `maxPlayersPerRoom` | uint32 | `10` |

运行时长在前端以最近一次 `/stats` 的 `uptimeSeconds` 为基准，加上距那次拉取的本地秒数（1s `tick()` 驱动），两次 5 秒轮询之间平滑递增；未点“启动服务器”时显示冻结值。

### 4.2 rooms store（来源：GET /api/v1/rooms 或 GET /api/v1/host/rooms）

| 前端字段 | JSON 字段 | 类型 | 说明 |
|----------|-----------|------|------|
| `room.roomId` | `roomId` | uint32 | 房间唯一 ID |
| `room.roomName` | `roomName` | string | 房间名称 |
| `room.connectionCode` | `connectionCode` | string | `IP:端口` 格式（后端返回，前端不拼） |
| `room.assignedPort` | `assignedPort` | uint16 | 中继分配端口 |
| `room.localMcPort` | `localMcPort` | uint16 | MC 本地端口 |
| `room.status` | `status` | string | `"waiting"` / `"active"` / `"closed"`；前端断连时可能本地标 `"disconnected"` |
| `room.playerCount` | `playerCount` | uint32 | 当前玩家数（以中继 `/rooms` 为准） |
| `room.createdAt` | `createdAt` | string | ISO 8601（host 房间可能为空） |
| `room.hostAddress` | `hostAddress` / `relayIp` | string | 房主远端地址 / 中继 IP |
| `room.players` | *(前端)* | PlayerInfo[] | 后端不返回时为空数组（不再按计数伪造），详情页用 `/players` 刷新 |
| `room.tunnels` | *(前端)* | TunnelInfo[] | 由详情页 `/players` 派生（`T{id}`），列表页为空数组 |

### 4.3 房间玩家（来源：GET /api/v1/rooms/{id}/players）

| 前端字段 | JSON 字段 | 类型 |
|----------|-----------|------|
| `detailPlayers[].id` | `id` | uint32 |
| `detailPlayers[].connectedAt` | `connectedAt` | string |
| `detailPlayers[].bytesSent` | `bytesSent` | uint64 |
| `detailPlayers[].bytesRecv` | `bytesRecv` | uint64 |

### 4.4 host / p2p store

| 前端字段 | 来源 | 说明 |
|----------|------|------|
| `host.connected / state / relayIp / controlPort / localMcPort / assignedPort` | `GET /api/v1/host/status` | 8081 不可达时 `connected = false`，本地状态不清空房间列表 |
| `p2p.activeRole` | *(前端)* | `"host"` / `"client"`，最近一次启动打洞时选的角色 |
| `p2p.state / candidateIp / candidatePort / relayCode` | `GET /api/v1/p2p/status` | 启动后 1s 轮询；`gathering/registering/punching/fallback` 继续轮询，`connected/failed` 终态停止；瞬时请求失败会 1s 后重试 |

### 4.5 创建房间请求体

中继端 `POST /api/v1/rooms`（:8080）：

```json
{ "roomName": "我的世界", "localMcPort": 25565 }
```

房主端 `POST /api/v1/rooms`（:8081，前端房间管理用这个）：

```json
{ "roomName": "我的世界", "localMcPort": 25565, "relayIp": "1.2.3.4", "controlPort": 40000 }
```

> `relayIp` 为空时沿用当前已连接的中继；带了且不是同一台会先自动连接。

---

## 5. 前后端契约检查清单

> 联调开始前我会把这张单子过一遍，防止字段名对不上导致数据断层。

### 后端必须提供

- [ ] `GET /api/v1/stats` 返回全部 9 个字段（含 `openSockets`，见 4.1）
- [ ] `GET /api/v1/rooms` 返回 `{ rooms: [...], total: N }`，每个 room 含全部字段（见 4.2）
- [ ] `GET /api/v1/rooms/{id}` 返回单个房间完整信息（含 players）
- [ ] `GET /api/v1/rooms/{id}/players` 返回 `{ roomId, players: [...] }`（见 4.3）
- [ ] `POST /api/v1/rooms` 接受 `{ roomName, localMcPort }`，返回 `connectionCode` 等字段
- [ ] `DELETE /api/v1/rooms/{id}` 返回 `{ roomId, status: "closed" }`
- [ ] `GET /api/v1/config` 返回全部配置字段（见 4.1）
- [ ] 房主端 `:8081` 提供 `GET /host/status`、`GET /host/rooms`、`POST /host/connect`、`POST /host/disconnect`、`POST /rooms`、`/p2p/*`
- [ ] 两端都托管 `/app/`（`webview/index.html`），`GET /` 302 到 `/app/` 并保留 query
- [ ] 所有 JSON 响应 `Content-Type: application/json; charset=utf-8`，CORS 允许 `*`
- [ ] 错误响应统一格式 `{ error: { code, message } }`（见 1.5）；非 `/api/` 的 404 返回纯文本

### 前端必须遵循

- [ ] 所有数据初始值为 `0` / `""` / 空集合，不硬编码 mock 数据
- [ ] 5s `syncAll()` 带 in-flight 防重入，单一失败不阻塞其余并保留上次数据
- [ ] 创建房间走 `:8081 POST /api/v1/rooms`；关闭房间走 `:8080 DELETE /api/v1/rooms/{id}`，等后端成功后再从本地列表移除
- [ ] 连接码直接用后端返回的 `connectionCode`，不在前端拼 IP
- [ ] 运行时长 = `stats.uptimeSeconds + 本地增量`（1s `tick()` 本地自增）
- [ ] P2P 停止时先取消轮询定时器，再 `POST /api/v1/p2p/stop`
