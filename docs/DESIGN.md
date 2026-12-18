# 云驿 · 设计与开发说明

> 这份是给想看代码、自己编译、或者想弄清我为什么这么写的人看的。
> 只想用软件的话，回 [README](../README.md) 就够了。

---

## 一、架构

两层库 + 两个可执行程序，依赖单向：**Engine ← App**。

```
┌──────────────────────────────────────────────────────────┐
│  WebUI（frontend/，Vue 3 + Vite）  顶部模块：联机/云盘/... │
└──────────────────────┬───────────────────────────────────┘
                       │ HTTP /api/v1
┌──────────────────────▼───────────────────────────────────┐
│  App 层（闭源）                                           │
│  relay/   RelayApp · RelayServer · RoomRegistry · RelayHttpApi │
│  host/    HostAgent · PrewarmPool · P2PController · HostHttpApi │
│  common/  Config · ProcessLog            gui/  云驿GUI.exe │
└──────────────────────┬───────────────────────────────────┘
                       │ 直接持有引擎模块（无全局门面）
┌──────────────────────▼───────────────────────────────────┐
│  Engine 层（开源 MIT，engine/ → Engine.lib）              │
│  TransportCore(IOCP) · TlsChannel/TlsPskContext ·         │
│  Session · Scheduler · Tunnel/TunnelManager ·             │
│  PortPool · FrameCodec/FrameDispatcher · P2PTunnel        │
└──────────────────────────────────────────────────────────┘
```

| 层 | 目录 | 是什么 | 开源 |
|---|---|---|---|
| Engine | `engine/` → Engine.lib | IOCP、TLS-PSK、帧编解码、Session/隧道、调度器、P2P 打洞 | ✅ MIT |
| App | `app/` | 中继业务（RelayServer / RoomRegistry）、房主端（HostAgent）、HTTP API、GUI | ❌ 闭源 |
| Frontend | `frontend/` | Vue 3 + TypeScript + Vite 网页界面（模板与 CSS 沿用旧单页 `yunyi.html`，构建产物复制到 `webview/`） | ❌ 闭源 |

原先的全局单例门面 `Director` 已删除：`RelayServer` 和 `HostAgent` 各自持有 `TransportCore` / `Scheduler` 等模块，房间表、连接码、预热隧道、P2P 回退这些业务分别放在 `app/relay/` 和 `app/host/`。开源范围与许可证见根目录 `LICENSE`（MIT）和 `NOTICE`。

---

## 二、几个我做的取舍

**每个玩家一条独立 TCP 隧道，不做多路复用。**
多路复用会有队头阻塞——一个人的流量能拖慢同一条隧道里所有人，游戏延迟抖得很明显。独立隧道多一次握手，一个 RTT、几十毫秒，一次性开销，我觉得值。

**TLS 用 memory BIO 对接 IOCP。**
IOCP 只管字节收发，OpenSSL 只管内存里的加解密，两边互不干涉。收到的密文塞进 BIO，`SSL_read` 出明文；`SSL_write` 写明文，从 BIO 取出密文再 `WSASend`。

**TLS 握手/解密/解帧只有一份实现。**
四条连接（房主→中继的控制连接两头、数据隧道两头）原本各抄了一遍几乎相同的循环，改了其中一处忘了另外三处是常事。现在全部走 `TlsChannel`：握手、加解密、按 16 KiB 切片、可选的帧解析都在里面，调用方只管 `setFrameHandler` 或 `setBytesHandler`。控制帧的回复也不再靠"当前正在处理的会话"这种全局字段，而是把 `ControlLink` 直接交给处理器。

**所有 TCP socket 都关 Nagle（`TCP_NODELAY`）。**
转发的是小块游戏数据，让 Nagle 攒包等于给每个包平白加几十毫秒。这一句在 `bindToIocp` 里统一设，accept、ConnectEx、外部同步 connect 三条路径都覆盖到。

**发送按 16 KiB 切片，同一时刻只有一个 WSASend 在途。**
`IoContext::buffer` 就 16 KiB —— 和 TLS 单条记录上限一致，上层按这个粒度切片后不需要更大的缓冲，而 64 KiB 的上下文每个要吃 64 KB 内存，几千个在途 I/O 就是几百 MB。`Session::send` 负责切片和排队：队列空闲时立刻发，忙时只入队，严格保证先后顺序；队列超过 1 MiB 说明对端读不动了，直接断开。超过上限的 `postSend` 会写日志并返回 false，不会静默丢数据。

**IoContext 按线程本地缓存。**
每个 IOCP 工作线程自己留 8 个上下文复用，正常收发路径上不碰任何全局锁。

**accept 直接在 IOCP 完成回调里处理。**
以前要绕一圈主循环的 10 ms 队列，只是因为当时连接还是手工引用计数。换成 `shared_ptr` 之后没有这个必要了，玩家连进来少了一次主循环等待。

**每条通道限速 15 Mbps，超了就反压而不是丢包。**
中继是别人的机器，一个人跑满上行就可以拖垮同房间所有人。令牌桶按通道算，超速的数据进队列，队列积压到 512 KB 就暂停读源端，让 TCP 自己收窗口。`--max-rate` 可以调，0 表示不限。15 Mbps 是 CLI 和作者服务器的默认值；GUI 拉起的中继显式传 `--max-rate 0`，自己家的机器不设限。

**玩家那一跳是明文。**
不是省事，是没得选——玩家要能拿原生 MC 客户端直接粘连接码进来，就不能给他套一层自定义加密。所以中继不是"纯转发的哑管道"，而是协议边界：一头收玩家明文，另一头用 TLS 隧道转给房主。

**房主提前备两条空隧道。**
玩家进房本来要现拨 TCP + TLS，两个 RTT 打底。房主注册完房间就知道了隧道端口，于是提前拨 2 条空隧道备着；玩家进来时中继直接把玩家编号发过去，房主接上 MC 就能转发。空隧道闲置 60 秒会重建，防止 NAT 映射过期。

**每个房间分一个独立端口。**
端口从 40001–41000 的池子里自动取。这样连接码就是最朴素的 `IP:端口`，直接粘进 MC 的"直接连接"框就能用，不需要 DNS 解析。

**房主和中继之间挂一条常驻控制连接。**
25 秒一次心跳。除了确认对方还活着，更重要的作用是**别让家用路由器把长时间没数据的 NAT 映射悄悄清掉**。断线后带原房间号重连，中继给 45 秒宽限期，避免网络抖一下房间就被误杀。

**P2P 打洞打不通就回退中继，这条链是自动的。**
对称 NAT 就是打不通，这没什么办法。所以打洞（或者 STUN、协调服务）任何一步失败，都会退到我自己的中继服务器上：房主自动在 `mc.qinnai.xyz` 建一个房间、把连接码登记到协调服务；玩家从协调服务取到地址后，把自己本地的监听端口接到那个房间。玩家侧体验不变，还是连本机的端口。中继那边每条通道限速 15 Mbps。

---

## 三、构建

需要 Visual Studio 2022（v143）、Windows SDK 10.0、C++17。OpenSSL 的头文件和库放在 `third_party/openssl/`。

```powershell
# 一键编三个工程（Engine / 云驿 / 云驿GUI）
powershell -ExecutionPolicy Bypass -File tools\build.ps1

# 或者单独编
MSBuild Engine.vcxproj    /p:Configuration=Release /p:Platform=x64
MSBuild 云驿.vcxproj      /p:Configuration=Release /p:Platform=x64
MSBuild 云驿GUI.vcxproj   /p:Configuration=Release /p:Platform=x64

# 前端（Node 20+）：构建产物在 frontend/dist，构建 C++ 时会复制到 webview
cd frontend
npm install
npm run build
```

Release 用 `/MT` 静态链接 CRT，分出来的 exe 只依赖：

- `libssl-4-x64.dll`、`libcrypto-4-x64.dll`（OpenSSL，随包发）
- `WebView2Loader.dll`（GUI 要，随包发）
- `KERNEL32.dll`、`WS2_32.dll`（系统自带）

---

## 四、我验证了什么，没验证什么

### 已验证

- **三个工程 Release|x64 编译零错误**（Engine / 云驿 / 云驿GUI）
- **前端构建通过**：`cd frontend && npm run build` 产出 `frontend/dist`，由中继 / 房主端 HTTP 服务托管在 `/app/`
- **relay / host 能正常启动**，启动日志和 REST API 返回与基线一致
- **端到端建房通**：REGISTER → REGISTER_ACK 走完整条控制链路
- **MC 客户端能通过中继连到房主本地的 MC 服务端**（v1.0.1 实机验证）
- **心跳长时间稳定**：连续跑 5 分钟以上无崩溃（v1.0.1）
- **端到端冒烟测试可重复通过**：`powershell -File tools\run_smoke.ps1` 会拉起假 MC 服务、真中继、真房主和裸 TCP 玩家，1 B / 17 B / 4 KiB 回显逐字节一致；加 `-Full` 后 16 KiB / 64 KiB / 65537 B / 2 MiB 也全部一致。
- **两玩家并发各传 2 MiB** 字节一致。
- **反复接入/断开 100 轮**：中继的 socket 数始终是 9（v1.3.0 冒烟基线），线程数不变；句柄总数只有小幅爬升且趋向平稳，不是每连接一条的泄漏。
- 打洞相关的并发问题（自 join 崩溃、use-after-free、数据竞争）已定位并修掉，编译通过

### 没有验证

- **P2P 打洞没在真实双 NAT 环境里完整走查过。** 代码路径和状态机是通的，但我没拿两台真实 NAT 后的机器做过端到端验证。
- **打洞成功后对端掉线的情况**，修复后还没实测过（应该走 `_onClose` 正常收尾，不再崩）。
- **Linux / macOS 完全没碰。** 只有 Windows IOCP 后端，epoll / kqueue 只是留了接口。

### 已知限制

- P2P 直连没有在两台真实 NAT 后的机器上做过端到端验证；本轮修了 STUN 复用打洞 socket 和 IPv4-mapped 地址转换，但真实网络环境还是没条件实测
- P2P 回退通道和主控制连接共用部分 HostAgent 状态，极端并发下还可能互相影响
- 可靠 UDP 没有拥塞控制；重传按自适应 RTO + 指数退避，封顶 2 秒、最多 30 次，对端完全失联时判死要几十秒
- 日志没有轮转，日志目录会一直长（可用 `--log-path` 换盘、`--log-level 0` 关闭诊断日志）
- Linux / macOS 后端没有实现（只有 Windows IOCP）

---

## 五、目录结构

```
云驿/
├─ engine/                       Engine.lib（开源 MIT）— 原 core + framework 合并
│  ├─ include/yunyi/
│  │  ├─ eventloop/  tls/  protocol/  net/  pool/  log/  util/
│  │  ├─ engine/                 Scheduler.h, FrameDispatcher.h
│  │  ├─ session/                Session.h, Tunnel.h, TunnelManager.h, RateLimiter.h
│  │  ├─ channel/                TlsChannel.h, ControlLink.h, ControlChannel.h
│  │  ├─ p2p/                    P2PTunnel.h, P2PCoordinator.h
│  │  └─ udp/                    ReliableUdpChannel.h
│  └─ src/
│
├─ app/                          业务层（闭源）
│  ├─ common/                    Config, ProcessLog
│  ├─ relay/                     RelayApp, RelayServer, RoomRegistry, RelayHttpApi, RelayTypes
│  ├─ host/                      HostAgent, PrewarmPool, P2PController, HostHttpApi, P2PCoordinatorWinHttp
│  ├─ gui/                       WebView2 桌面壳
│  └─ main.cpp                   --relay / --host 入口
│
├─ frontend/                     Vue 3 + TypeScript + Vite 前端（闭源），构建到 frontend/dist
│
├─ Engine.vcxproj                静态库（开源 MIT）
├─ 云驿.vcxproj                  主 exe（链接 Engine.lib）
├─ 云驿GUI.vcxproj               GUI
│
├─ tools/                        开发工具（不进产物）
│  ├─ build.ps1                  一键构建三个工程
│  ├─ run_smoke.ps1              端到端冒烟测试
│  ├─ p2p_fallback_check.sh      P2P 回退中继的本地验证
│  ├─ gitgraph.py                把提交历史渲染成本地网页
│  └─ smoke/                     冒烟测试工程（假 MC + 真中继/房主 + 裸 TCP 玩家）
│
├─ docs/                         设计文档
├─ SVG/                          架构图 / 接口蓝图
├─ LICENSE / NOTICE              开源协议（MIT）与授权范围 / 第三方声明
├─ webview2-sdk/                 WebView2 SDK（GUI 编译用）
└─ third_party/                  OpenSSL / cpp-httplib / nlohmann_json
```

include 前缀统一是 `yunyi/<域>/xxx.h`。

---

## 六、开发路线

已经做完的打勾，还没做的空着。

- [x] 项目结构 + 架构设计
- [x] Engine 全部模块（原 Core + Framework 合并）
- [x] TLS-PSK 加密控制信道
- [x] 控制帧协议（REGISTER / HEARTBEAT / OPEN_STREAM 等）
- [x] 双端口隧道架构（玩家 → 中继 → TLS 隧道 → 房主 → MC）
- [x] 前端迁移到 Vue 3 + TypeScript + Vite（frontend/）
- [x] 引擎开源协议 MIT（LICENSE / NOTICE）
- [x] WebView2 桌面 GUI
- [x] 中继 + 房主双模式 GUI
- [x] 房间心跳 + 超时清理
- [x] 连接码生成（IPv4 / IPv6 两种格式）
- [x] 流量统计 + WebUI 实时展示
- [x] 多玩家同房间支持（上限 10 人）
- [x] 主页设备信息卡片
- [x] 主题自定义（透明度 / 模糊 / 背景图 / 背景色，持久化）
- [x] NAT 打洞 P2P 直连（UDP 打洞 + 可靠传输，无中继）
- [x] 玩家断线检测 + 隧道自动清理
- [x] 统一 TLS 通道（TlsChannel）+ ControlLink，删掉四处复制的握手循环
- [x] 连接所有权换成 shared_ptr，端口/隧道反复接入不泄漏
- [x] 预热隧道池（进房省两个 RTT）
- [x] 每条通道 15 Mbps 限速 + 端到端反压
- [x] 端到端冒烟测试（字节级比对 + 并发 + 泄漏 + 限速）
- [x] 房间玩家列表随断线同步移除
- [x] 房主认领已有房间
- [x] P2P 打洞失败自动回退中继（每条通道限速 15 Mbps）
- [ ] `tunnel accept` TLS 握手偶发崩溃（AcceptEx 错误处理和地址族已修，真实并发下还要继续观察）
- [ ] Linux epoll 后端

---

## 七、命令行参数

GUI 本质上是把这些参数包了一层并带上 WebUI。想直接跑后端（比如挂在路由器上当中继）就用命令行：

GUI 启动时会为本次拉起的 relay / host 子进程随机生成一个 PSK 并同时传进去，不再用可执行文件里写死的固定密钥。命令行直接运行时 `--psk` 必须显式给够 16 字节，不够会直接报错退出。

```
云驿.exe --relay --http-port 8080 --psk <至少16字节密钥> --public-ip <IP>
云驿.exe --host  --http-port 8081 --psk <至少16字节密钥> --no-auto-connect
```

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `--relay` | 以中继模式运行 | — |
| `--host` | 以房主模式运行 | — |
| `--public-ip <ip>` | 中继公网 IP（房主模式填中继地址） | 无（GUI 会检测公网 IP；命令行需显式传） |
| `--psk <key>` | TLS-PSK 预共享密钥（必填，至少 16 字节） | 必填 |
| `--psk-identity <id>` | PSK 身份标识 | `yunyi` |
| `--control-port <port>` | 控制连接端口 | 40000 |
| `--port-start <port>` | 端口池起始 | 40001 |
| `--port-end <port>` | 端口池结束 | 41000 |
| `--http-port <port>` | HTTP / WebUI 端口 | 8080（GUI 拉起房主端时传 8081） |
| `--no-auto-connect` | 房主启动时不自动连中继 | false |
| `--local-mc-port <port>` | 房主本地 MC 默认端口（建房时 `localMcPort` 优先） | 25565 |
| `--max-players <n>` | 每房间最大玩家数 | 10 |
| `--max-rate <mbps>` | 每条通道限速，0 = 不限（GUI 拉起的中继传 0） | 15 |
| `--room-grace <ms>` | 房间宽限期（1000–86400000） | 45000 |
| `--log-level <0-5>` | 全局诊断日志（`yunyi.log`）级别：0 关闭、1 error、2 warn、3 info、4 debug、5 trace；不影响 WebUI 事件日志 | 3 |
| `--log-path <dir>` | 日志目录：事件日志 `yunyi_relay_*.log` / `yunyi_host_*.log` 和全局 `yunyi.log` 都写到这里；空 = 默认（事件日志 `./logs`，全局 `./yunyi.log`） | 空 |
| `-h`, `--help` | 打印用法 | — |

---

相关文档：[控制帧协议](protocol.md) · [REST API](rest-api.md)
