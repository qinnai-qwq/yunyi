/**
 * @file TransportCore.cpp
 * @brief Windows IOCP 异步网络传输核心实现
 *
 * 核心架构:
 *   1. init() 加载 AcceptEx/ConnectEx/GetAcceptExSockaddrs 扩展函数指针
 *   2. 创建 IOCP + 启动工作线程池
 *   3. workerLoop() 循环调用 GetQueuedCompletionStatus
 *   4. handleCompletion() 按 IoOpType 分发到对应回调
 *   5. IoContext 走线程本地缓存复用
 */
#include "yunyi/eventloop/TransportCore.h"
#include "yunyi/log/Logger.h"
#include "yunyi/net/NetUtil.h"
#ifdef _WIN32
#include <windows.h>
#include <mstcpip.h>
#endif
#include <cassert>
#include <cstring>
#include <iostream>

namespace yunyi {

/**
 * @brief 线程局部 IoContext 缓存
 *
 * 每个 IOCP 工作线程自己攒几个上下文复用，正常收发路径上不再碰全局锁。
 * 缓存上限 8 个（16 KiB 一个，单线程最多占 128 KB），超出的直接 delete。
 */
constexpr size_t kIoCachePerThread = 8;

struct IoContextCache {
    std::vector<IoContext*> free;
    ~IoContextCache() {
        for (auto* c : free) delete c;
        free.clear();
    }
};

IoContext* acquireIoContext() {
    thread_local IoContextCache cache;
    if (!cache.free.empty()) {
        IoContext* ctx = cache.free.back();
        cache.free.pop_back();
        ctx->reset();
        return ctx;
    }
    auto* ctx = new IoContext();
    ctx->reset();
    return ctx;
}

void releaseIoContext(IoContext* ctx) {
    if (!ctx) return;
    thread_local IoContextCache cache;
    ctx->reset();
    if (cache.free.size() < kIoCachePerThread) {
        cache.free.push_back(ctx);
    } else {
        delete ctx;
    }
}

/** TransportCore 创建、尚未关闭的 socket 数（诊断用） */
static std::atomic<int> s_openSockets{0};

int TransportCore::openSocketCount() {
    return s_openSockets.load(std::memory_order_relaxed);
}

TransportCore::TransportCore() = default;

TransportCore::~TransportCore() {
    shutdown();
}

bool TransportCore::init(uint32_t ioThreads) {
    if (_running.load(std::memory_order_acquire)) return true;

    // 初始化 Winsock
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) return false;

    // 创建 IOCP
    _iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    if (!_iocp) { WSACleanup(); return false; }

    // 加载 AcceptEx / GetAcceptExSockaddrs / ConnectEx 扩展函数指针
    SOCKET tmp = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (tmp == INVALID_SOCKET) {
        CloseHandle(_iocp);
        _iocp = nullptr;
        WSACleanup();
        return false;
    }

    GUID g1 = WSAID_ACCEPTEX;
    GUID g2 = WSAID_GETACCEPTEXSOCKADDRS;
    GUID g3 = WSAID_CONNECTEX;
    DWORD bytes = 0;

    WSAIoctl(tmp, SIO_GET_EXTENSION_FUNCTION_POINTER,
        &g1, sizeof(g1), &_fnAcceptEx, sizeof(_fnAcceptEx),
        &bytes, nullptr, nullptr);
    WSAIoctl(tmp, SIO_GET_EXTENSION_FUNCTION_POINTER,
        &g2, sizeof(g2), &_fnGetAcceptExSockaddrs,
        sizeof(_fnGetAcceptExSockaddrs), &bytes, nullptr, nullptr);
    WSAIoctl(tmp, SIO_GET_EXTENSION_FUNCTION_POINTER,
        &g3, sizeof(g3), &_fnConnectEx, sizeof(_fnConnectEx),
        &bytes, nullptr, nullptr);

    closesocket(tmp);

    if (!_fnAcceptEx || !_fnGetAcceptExSockaddrs || !_fnConnectEx) {
        CloseHandle(_iocp);
        _iocp = nullptr;
        WSACleanup();
        return false;
    }

    // 自动检测线程数
    if (ioThreads == 0) {
        ioThreads = std::thread::hardware_concurrency();
        if (ioThreads == 0) ioThreads = 2;
    }

    // 启动工作线程
    _running.store(true, std::memory_order_release);
    for (uint32_t i = 0; i < ioThreads; ++i) {
        _workers.emplace_back(&TransportCore::workerLoop, this);
    }
    return true;
}

void TransportCore::shutdown() {
    if (!_running.load(std::memory_order_acquire)) return;
    _running.store(false, std::memory_order_release);

    // 向每个工作线程发送退出信号
    for (size_t i = 0; i < _workers.size(); ++i) {
        PostQueuedCompletionStatus(_iocp, 0, 0, nullptr);
    }
    for (auto& t : _workers) {
        if (t.joinable()) t.join();
    }
    _workers.clear();

    if (_iocp) {
        CloseHandle(_iocp);
        _iocp = nullptr;
    }
    WSACleanup();
}

void TransportCore::workerLoop() {
    while (_running.load(std::memory_order_acquire)) {
        DWORD bt = 0;
        ULONG_PTR ck = 0;
        OVERLAPPED* ov = nullptr;

        // 100ms 超时，确保能及时响应 shutdown()
        BOOL ok = GetQueuedCompletionStatus(
            _iocp, &bt, &ck, &ov, 100);
        if (!ov) continue;

        // 从 OVERLAPPED 反查 IoContext
        IoContext* ctx = CONTAINING_RECORD(ov, IoContext, overlapped);
        handleCompletion(ctx, bt, ok ? 0 : WSAGetLastError());
    }
}

void TransportCore::handleCompletion(IoContext* ctx, DWORD bt, int err) {
    switch (ctx->opType) {
    case IoOpType::Accept:
        onAcceptComplete(ctx, bt, err);
        break;

    case IoOpType::Connect:
        onConnectComplete(ctx, bt, err);
        break;

    case IoOpType::Recv: {
        // 回调跟着本次操作走，不再按 socket 查表（socket 句柄可能已被复用）
        OnRecvCallback cb = std::move(ctx->onRecv);
        if (cb) {
            // len == 0 / err != 0 也要回调，否则对端关闭永远没人知道
            cb(ctx->socket, reinterpret_cast<const char*>(ctx->buffer), bt, err);
        }
        break;
    }

    case IoOpType::Send: {
        OnSendCallback cb = std::move(ctx->onSend);
        if (cb) cb(ctx->socket, err);
        break;
    }

    case IoOpType::RecvFrom: {
        OnRecvFromCallback cb = std::move(ctx->onRecvFrom);
        if (cb) {
            // 错误/零长度也回调：上层要据此续投下一次 WSARecvFrom，
            // 否则一次 ICMP 端口不可达或超长 datagram 就把接收循环打没了
            cb(ctx->socket, reinterpret_cast<const char*>(ctx->buffer), bt,
               ctx->peerAddr, err);
        }
        break;
    }

    case IoOpType::SendTo: {
        OnSendToCallback cb = std::move(ctx->onSendTo);
        if (cb) cb(ctx->socket, err);
        break;
    }
    }
    releaseIoContext(ctx);
}

SOCKET TransportCore::createListenSocket(uint16_t port, const char* bindIp, SOCKET* outIpv4Sock) {
    (void)outIpv4Sock;  // 保留参数兼容性，实际由调用方自行创建双 socket
    const char* ip = (bindIp && bindIp[0]) ? bindIp : "::";
    SOCKET sock = NetUtil::createSocket(ip);
    if (sock == INVALID_SOCKET) return INVALID_SOCKET;

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
        reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_storage addr{};
    int addrLen = sizeof(addr);

    if (NetUtil::isIPv6(ip)) {
        auto* a6 = reinterpret_cast<sockaddr_in6*>(&addr);
        a6->sin6_family = AF_INET6;
        a6->sin6_port   = htons(port);
        inet_pton(AF_INET6, ip, &a6->sin6_addr);
        addrLen = sizeof(sockaddr_in6);
    } else {
        auto* a4 = reinterpret_cast<sockaddr_in*>(&addr);
        a4->sin_family = AF_INET;
        a4->sin_port   = htons(port);
        inet_pton(AF_INET, ip, &a4->sin_addr);
        addrLen = sizeof(sockaddr_in);
    }

    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), addrLen)
        == SOCKET_ERROR) {
        if (NetUtil::isIPv6(ip)) {
            closesocket(sock);
            sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (sock == INVALID_SOCKET) return INVALID_SOCKET;
            setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
                reinterpret_cast<const char*>(&opt), sizeof(opt));
            sockaddr_in a4{};
            a4.sin_family = AF_INET;
            a4.sin_port   = htons(port);
            a4.sin_addr.s_addr = INADDR_ANY;
            if (bind(sock, reinterpret_cast<sockaddr*>(&a4), sizeof(a4)) == SOCKET_ERROR) {
                closesocket(sock);
                return INVALID_SOCKET;
            }
        } else {
            closesocket(sock);
            return INVALID_SOCKET;
        }
    }
    if (listen(sock, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(sock);
        return INVALID_SOCKET;
    }
    if (!bindToIocp(sock)) {
        closesocket(sock);
        return INVALID_SOCKET;
    }
    s_openSockets.fetch_add(1, std::memory_order_relaxed);
    return sock;
}

bool TransportCore::startAccept(SOCKET listenSock, OnAcceptCallback onAccept) {
    if (listenSock == INVALID_SOCKET) return false;

    CB cbs;
    cbs.onAccept = std::move(onAccept);
    setCallbacks(listenSock, cbs);

    // AcceptEx 需要预先创建好客户端 socket；地址族必须和监听 socket 一致
    // （监听 :: 双栈时用 AF_INET 的 accept socket 会被 AcceptEx 拒绝）
    IoContext* ctx = acquireIoContext();
    ctx->opType = IoOpType::Accept;
    ctx->listenSocket = listenSock;
    int listenFamily = NetUtil::getSocketFamily(listenSock);
    if (listenFamily != AF_INET && listenFamily != AF_INET6) listenFamily = AF_INET;
    ctx->socket = socket(listenFamily, SOCK_STREAM, IPPROTO_TCP);
    if (ctx->socket == INVALID_SOCKET) {
        releaseIoContext(ctx);
        return false;
    }

    // 预留 buffer 空间: 2 * (取 IPv4/IPv6 较大值 + 16)，兼容双栈
    DWORD addrLen = NetUtil::kAcceptAddrLen;
    DWORD br = 0;
    BOOL ok = _fnAcceptEx(listenSock, ctx->socket,
        ctx->buffer, 0, addrLen, addrLen, &br, &ctx->overlapped);
    if (!ok && WSAGetLastError() != ERROR_IO_PENDING) {
        closesocket(ctx->socket);
        ctx->socket = INVALID_SOCKET;
        releaseIoContext(ctx);
        return false;
    }
    s_openSockets.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void TransportCore::onAcceptComplete(IoContext* ctx, DWORD /*bt*/, int err) {
    SOCKET ls = ctx->listenSocket;
    CB cb = copyCallbacks(ls);

    // 失败也先续投 AcceptEx，避免一个异常连接把监听彻底停掉
    auto rearm = [&]() {
        if (ls != INVALID_SOCKET && cb.onAccept) {
            if (!startAccept(ls, cb.onAccept)) {
                CC_LOG("TransportCore: AcceptEx 重投递失败 listen=" + std::to_string(ls));
            }
        }
    };

    if (err != 0) {
        // AcceptEx 失败：预先创建的 socket 还没交给任何人，直接关掉并扣减计数
        if (ctx->socket != INVALID_SOCKET) {
            closesocket(ctx->socket);
            ctx->socket = INVALID_SOCKET;
            s_openSockets.fetch_sub(1, std::memory_order_relaxed);
        }
        CC_LOG("TransportCore: AcceptEx 完成失败 err=" + std::to_string(err));
        rearm();
        return;
    }

    // 从 AcceptEx buffer 提取客户端地址
    sockaddr* localAddr = nullptr;
    sockaddr* remoteAddr = nullptr;
    int localAddrLen = 0, remoteAddrLen = 0;

    DWORD addrLen = NetUtil::kAcceptAddrLen;
    _fnGetAcceptExSockaddrs(
        ctx->buffer, 0, addrLen, addrLen,
        &localAddr, &localAddrLen,
        &remoteAddr, &remoteAddrLen);

    // 更新客户端 socket 的 accept 上下文
    setsockopt(ctx->socket, SOL_SOCKET,
        SO_UPDATE_ACCEPT_CONTEXT,
        reinterpret_cast<char*>(&ctx->listenSocket),
        sizeof(ctx->listenSocket));
    bindToIocp(ctx->socket);

    // 转换为 sockaddr_storage 调用上层回调
    sockaddr_storage clientAddr{};
    if (remoteAddr && remoteAddrLen > 0) {
        size_t copyLen = (static_cast<size_t>(remoteAddrLen) < sizeof(clientAddr))
            ? static_cast<size_t>(remoteAddrLen) : sizeof(clientAddr);
        std::memcpy(&clientAddr, remoteAddr, copyLen);
    }

    SOCKET accepted = ctx->socket;
    ctx->socket = INVALID_SOCKET;  // 所有权交给上层，防止上下文复用时被误关

    // 先重新投递 AcceptEx，再回调上层：上层回调可能耗时（TLS 初始化等），
    // 提前投递能少一个连接的空窗
    rearm();

    if (cb.onAccept) {
        cb.onAccept(accepted, clientAddr);
    } else {
        closeSocket(accepted, nullptr);
    }
}

bool TransportCore::startConnect(
    const char* host, uint16_t port, OnConnectCallback onConnect) {
    SOCKET sock = NetUtil::createSocket(host);
    if (sock == INVALID_SOCKET) return false;
    bindToIocp(sock);

    // 自动适配 IPv4/IPv6 本地绑定
    sockaddr_storage local{};
    int localLen = sizeof(sockaddr_in);
    if (NetUtil::isIPv6(host)) {
        auto* a6 = reinterpret_cast<sockaddr_in6*>(&local);
        a6->sin6_family = AF_INET6;
        a6->sin6_port   = 0;
        a6->sin6_addr   = in6addr_any;
        localLen = sizeof(sockaddr_in6);
    } else {
        auto* a4 = reinterpret_cast<sockaddr_in*>(&local);
        a4->sin_family = AF_INET;
        a4->sin_port   = 0;
        a4->sin_addr.s_addr = INADDR_ANY;
    }
    if (bind(sock, reinterpret_cast<sockaddr*>(&local), localLen)
        == SOCKET_ERROR) {
        closesocket(sock);
        return false;
    }

    // 填充目标地址
    sockaddr_storage remote{};
    int remoteLen = NetUtil::fillAddr(host, port, remote);
    if (remoteLen == 0) {
        removeCallbacks(sock);
        closesocket(sock);
        return false;
    }

    IoContext* ctx = acquireIoContext();
    ctx->opType = IoOpType::Connect;
    ctx->socket = sock;
    ctx->onConnect = std::move(onConnect);

    BOOL ok = _fnConnectEx(sock,
        reinterpret_cast<sockaddr*>(&remote), remoteLen,
        nullptr, 0, nullptr, &ctx->overlapped);
    if (!ok && WSAGetLastError() != ERROR_IO_PENDING) {
        removeCallbacks(sock);
        closesocket(sock);
        ctx->socket = INVALID_SOCKET;
        releaseIoContext(ctx);
        return false;
    }
    s_openSockets.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void TransportCore::onConnectComplete(IoContext* ctx, DWORD, int err) {
    OnConnectCallback cb = std::move(ctx->onConnect);

    if (err == 0) {
        setsockopt(ctx->socket, SOL_SOCKET,
            SO_UPDATE_CONNECT_CONTEXT, nullptr, 0);
    } else {
        // 连接失败：socket 归调用方之前先关掉，避免句柄泄漏
        SOCKET failed = ctx->socket;
        ctx->socket = INVALID_SOCKET;
        removeCallbacks(failed);
        closesocket(failed);
        s_openSockets.fetch_sub(1, std::memory_order_relaxed);
    }

    if (cb) {
        cb(ctx->socket, err);
    }
    // ctx 由 handleCompletion 统一释放
}

bool TransportCore::postRecv(SOCKET sock, OnRecvCallback onRecv) {
    if (sock == INVALID_SOCKET) return false;

    IoContext* ctx = acquireIoContext();
    ctx->opType = IoOpType::Recv;
    ctx->socket = sock;
    ctx->onRecv = std::move(onRecv);

    DWORD flags = 0;
    int ret = WSARecv(sock, &ctx->wsaBuf, 1,
        nullptr, &flags, &ctx->overlapped, nullptr);
    if (ret == SOCKET_ERROR && WSAGetLastError() != ERROR_IO_PENDING) {
        releaseIoContext(ctx);
        return false;
    }
    return true;
}

bool TransportCore::postSend(
    SOCKET sock, const char* data, size_t len, OnSendCallback onSend) {
    if (sock == INVALID_SOCKET || !data || len == 0) {
        return false;
    }
    if (len > kMaxSendBytes) {
        // 以前这里是静默 return false，数据面 6 个调用点又都不看返回值，
        // 结果大块数据整块消失。现在至少留一条日志
        CC_LOG("TransportCore::postSend 超限: len=" + std::to_string(len)
            + " > " + std::to_string(kMaxSendBytes) + "，数据未发送");
        return false;
    }

    IoContext* ctx = acquireIoContext();
    ctx->opType = IoOpType::Send;
    ctx->socket = sock;
    ctx->onSend = std::move(onSend);
    memcpy(ctx->buffer, data, len);
    ctx->wsaBuf.buf = reinterpret_cast<CHAR*>(ctx->buffer);
    ctx->wsaBuf.len = static_cast<ULONG>(len);

    DWORD sent = 0;
    int ret = WSASend(sock, &ctx->wsaBuf, 1,
        &sent, 0, &ctx->overlapped, nullptr);
    if (ret == SOCKET_ERROR && WSAGetLastError() != ERROR_IO_PENDING) {
        releaseIoContext(ctx);
        return false;
    }
    return true;
}

SOCKET TransportCore::createUdpSocket(uint16_t localPort, const char* bindIp) {
    const char* ip = (bindIp && bindIp[0]) ? bindIp : "::";
    SOCKET sock = NetUtil::createUdpSocket(ip);
    if (sock == INVALID_SOCKET) return INVALID_SOCKET;

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
        reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_storage addr{};
    int addrLen = sizeof(sockaddr_in);
    if (NetUtil::isIPv6(ip)) {
        auto* a6 = reinterpret_cast<sockaddr_in6*>(&addr);
        a6->sin6_family = AF_INET6;
        a6->sin6_port   = htons(localPort);
        a6->sin6_addr   = in6addr_any;
        addrLen = sizeof(sockaddr_in6);
    } else {
        auto* a4 = reinterpret_cast<sockaddr_in*>(&addr);
        a4->sin_family = AF_INET;
        a4->sin_port   = htons(localPort);
        a4->sin_addr.s_addr = INADDR_ANY;
    }
    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), addrLen)
        == SOCKET_ERROR) {
        closesocket(sock);
        return INVALID_SOCKET;
    }
    if (!bindToIocp(sock)) {
        closesocket(sock);
        return INVALID_SOCKET;
    }
    s_openSockets.fetch_add(1, std::memory_order_relaxed);
    return sock;
}

bool TransportCore::postRecvFrom(SOCKET sock, OnRecvFromCallback onRecv) {
    if (sock == INVALID_SOCKET) return false;

    IoContext* ctx = acquireIoContext();
    ctx->opType = IoOpType::RecvFrom;
    ctx->socket = sock;
    ctx->onRecvFrom = std::move(onRecv);
    ctx->peerAddrLen = sizeof(ctx->peerAddr);

    DWORD flags = 0;
    int ret = WSARecvFrom(sock, &ctx->wsaBuf, 1, nullptr, &flags,
        reinterpret_cast<sockaddr*>(&ctx->peerAddr), &ctx->peerAddrLen,
        &ctx->overlapped, nullptr);
    if (ret == SOCKET_ERROR && WSAGetLastError() != ERROR_IO_PENDING) {
        releaseIoContext(ctx);
        return false;
    }
    return true;
}

bool TransportCore::postSendTo(SOCKET sock, const char* data, size_t len,
    const sockaddr_storage& peer, OnSendToCallback onSend) {
    if (sock == INVALID_SOCKET || !data || len == 0
        || len > kMaxSendBytes) {
        return false;
    }

    // 双栈 socket 发 IPv4 对端要转成 IPv4-mapped sockaddr_in6，
    // 否则 Windows 会直接 WSAEAFNOSUPPORT
    sockaddr_storage peerNorm{};
    int peerLen = 0;
    int sockFamily = NetUtil::getSocketFamily(sock);
    bool converted = false;
    if (sockFamily == AF_INET || sockFamily == AF_INET6) {
        converted = NetUtil::convertAddrForFamily(peer, sockFamily, peerNorm, peerLen);
    }
    if (!converted) {
        peerNorm = peer;
        peerLen = (peer.ss_family == AF_INET6)
            ? static_cast<int>(sizeof(sockaddr_in6))
            : static_cast<int>(sizeof(sockaddr_in));
    }

    IoContext* ctx = acquireIoContext();
    ctx->opType = IoOpType::SendTo;
    ctx->socket = sock;
    ctx->onSendTo = std::move(onSend);
    memcpy(ctx->buffer, data, len);
    ctx->wsaBuf.buf = reinterpret_cast<CHAR*>(ctx->buffer);
    ctx->wsaBuf.len = static_cast<ULONG>(len);
    ctx->peerAddr = peerNorm;
    ctx->peerAddrLen = peerLen;

    DWORD sent = 0;
    int ret = WSASendTo(sock, &ctx->wsaBuf, 1, &sent, 0,
        reinterpret_cast<sockaddr*>(&ctx->peerAddr), peerLen,
        &ctx->overlapped, nullptr);
    if (ret == SOCKET_ERROR && WSAGetLastError() != ERROR_IO_PENDING) {
        releaseIoContext(ctx);
        return false;
    }
    return true;
}

void TransportCore::closeSocket(
    SOCKET sock, OnCloseCallback onClose, int error) {
    if (sock == INVALID_SOCKET) return;
    // 先触发回调，再清理
    if (onClose) onClose(sock, error);
    removeCallbacks(sock);
    closesocket(sock);
    s_openSockets.fetch_sub(1, std::memory_order_relaxed);
}

bool TransportCore::bindToIocp(SOCKET sock) {
    auto h = CreateIoCompletionPort(
        reinterpret_cast<HANDLE>(sock), _iocp, 0, 0);
    if (h) configureSocket(sock);
    return h != nullptr;
}

void TransportCore::configureSocket(SOCKET s) {
    if (s == INVALID_SOCKET) return;

    int opt = 1;

    // TCP_NODELAY：关掉 Nagle。中继转发的都是小块游戏数据，
    // 让 Nagle 攒包等于给每个包平白加几十毫秒。
    // UDP / 监听 socket 上这一句会失败，忽略即可
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
        reinterpret_cast<const char*>(&opt), sizeof(opt));

    // 启用 TCP keepalive
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE,
        reinterpret_cast<const char*>(&opt), sizeof(opt));

    // 通过 WSAIoctl 配置 keepalive 计时参数 (tcp_keepalive 定义在 mstcpip.h)
    tcp_keepalive kav;
    kav.onoff = 1;
    kav.keepalivetime   = 30000;  // 空闲 30 秒后开始 keepalive 探测
    kav.keepaliveinterval = 10000; // 探测间隔 10 秒

    DWORD bytes = 0;
    WSAIoctl(s, SIO_KEEPALIVE_VALS, &kav, sizeof(kav),
        nullptr, 0, &bytes, nullptr, nullptr);
}

TransportCore::CB TransportCore::copyCallbacks(SOCKET sock) {
    std::lock_guard<std::mutex> lock(_cbMutex);
    auto it = _callbacks.find(sock);
    return (it != _callbacks.end()) ? it->second : CB{};
}

void TransportCore::setCallbacks(SOCKET sock, CB cbs) {
    std::lock_guard<std::mutex> lock(_cbMutex);
    _callbacks[sock] = std::move(cbs);
}

void TransportCore::removeCallbacks(SOCKET sock) {
    std::lock_guard<std::mutex> lock(_cbMutex);
    _callbacks.erase(sock);
}

std::string TransportCore::addrToString(const sockaddr_in& addr) {
    char buf[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf));
    return std::string(buf);
}

uint16_t TransportCore::addrToPort(const sockaddr_in& addr) {
    return ntohs(addr.sin_port);
}

std::string TransportCore::addrToString(const sockaddr_storage& a) {
    return NetUtil::addrToIP(a);
}

uint16_t TransportCore::addrToPort(const sockaddr_storage& a) {
    return NetUtil::addrToPort(a);
}

} // namespace yunyi
