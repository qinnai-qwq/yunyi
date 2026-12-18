/**
 * @file Session.cpp
 * @brief TCP 会话实现 —— 异步收发 + shared_ptr 生命周期
 */
#include "yunyi/session/Session.h"
#include "yunyi/log/Logger.h"

#include <algorithm>

namespace yunyi {

namespace {

/**
 * @brief 单个分片的长度
 *
 * 取 16 KiB 有两个原因：
 *   1. 传输层单次 WSASend 的硬上限是 64 KiB（IoContext::buffer）
 *   2. TLS 1.3 单条记录上限就是 16 KiB，加密后的密文只比明文多几十字节，
 *      按 16 KiB 切刚好不会撞上 64 KiB 上限
 */
constexpr size_t kSendChunkBytes = 16 * 1024;

} // anonymous namespace

Session::Session(SOCKET sock, TransportCore* transport)
    : _sock(sock)
    , _transport(transport)
{
}

Session::~Session() {
    // 走到析构说明没有在途 I/O 了（在途操作会持有 shared_ptr），
    // 直接把 socket 还回去，不触发任何回调
    if (_sock != INVALID_SOCKET) {
        _connected.store(false);
        ::closesocket(_sock);
        _sock = INVALID_SOCKET;
    }
}

void Session::start() {
    doRead();
}

void Session::doRead() {
    if (!_transport || _sock == INVALID_SOCKET || !_connected.load()) return;
    if (_readPaused.load(std::memory_order_acquire)) return;

    // 同一时刻只允许一次 recv 在途：onRecvDone 回调期间如果另一线程
    // resumeRead() 也来投递，会出现两个并发 WSARecv
    bool expected = false;
    if (!_readInFlight.compare_exchange_strong(expected, true)) return;

    auto self = shared_from_this();
    SOCKET sock = _sock;
    if (!_transport->postRecv(sock,
            [self](SOCKET s, const char* d, size_t l, int err) {
                self->onRecvDone(s, d, l, err);
            })) {
        _readInFlight.store(false, std::memory_order_release);
        onRecvDone(sock, nullptr, 0, WSAECONNABORTED);
    }
}

void Session::onRecvDone(SOCKET sock, const char* data, size_t len, int err) {
    _readInFlight.store(false, std::memory_order_release);
    if (!_connected.load()) return;

    if (err != 0 || len == 0) {
        notifyClosed(err);
        return;
    }

    if (_onData) {
        _onData(sock, data, len);
    }

    // _onData 里可能已经 close() 了
    doRead();
}

bool Session::send(const char* data, size_t len) {
    if (!_transport || _sock == INVALID_SOCKET || !_connected.load()) {
        return false;
    }
    if (len == 0) return true;
    if (!data) return false;

    bool posted = true;
    {
        std::lock_guard<std::mutex> lock(_writeMutex);

        if (_queuedBytes + len > kMaxQueuedBytes) {
            CC_LOG("Session::send 队列超限: queued=" + std::to_string(_queuedBytes)
                + " 本次=" + std::to_string(len));
            return false;
        }

        size_t off = 0;
        while (off < len) {
            size_t n = (std::min)(kSendChunkBytes, len - off);
            _writeQueue.emplace_back(data + off, data + off + n);
            off += n;
        }
        _queuedBytes += len;

        // 空闲时立刻发，忙时只入队（保证同一时刻只有一个在途）
        if (!_writeInFlight) {
            posted = flushWritesLocked();
        }
    }

    if (!posted) {
        notifyClosed(0);
        return false;
    }
    return true;
}

bool Session::flushWritesLocked() {
    if (!_connected.load() || !_transport || _sock == INVALID_SOCKET) {
        _writeInFlight = false;
        return false;
    }
    if (_writeQueue.empty()) {
        _writeInFlight = false;
        return true;
    }

    std::vector<uint8_t> chunk = std::move(_writeQueue.front());
    _writeQueue.pop_front();
    _queuedBytes -= chunk.size();

    _writeInFlight = true;

    auto self = shared_from_this();
    SOCKET sock = _sock;
    if (!_transport->postSend(sock,
            reinterpret_cast<const char*>(chunk.data()), chunk.size(),
            [self](SOCKET s, int err) { self->onSendDone(s, err); })) {
        _writeInFlight = false;
        return false;
    }
    return true;
}

void Session::onSendDone(SOCKET, int err) {
    bool postFailed = false;
    {
        std::lock_guard<std::mutex> lock(_writeMutex);
        _writeInFlight = false;
        if (err == 0) {
            postFailed = !flushWritesLocked();
        }
    }

    if (err != 0) {
        notifyClosed(err);
    } else if (postFailed) {
        notifyClosed(0);
    }
}

void Session::pauseRead() {
    _readPaused.store(true, std::memory_order_release);
}

void Session::resumeRead() {
    if (!_readPaused.exchange(false, std::memory_order_acq_rel)) return;
    doRead();
}

size_t Session::queuedBytes() const {
    std::lock_guard<std::mutex> lock(_writeMutex);
    return _queuedBytes;
}

bool Session::sendChunked(TransportCore* transport, SOCKET sock,
                          const char* data, size_t len,
                          OnSendCallback onSend) {
    if (!transport || sock == INVALID_SOCKET) return false;
    if (len == 0) return true;
    if (!data) return false;

    size_t off = 0;
    while (off < len) {
        // 括号包住 min：windows.h 有 min 宏
        size_t n = (std::min)(kSendChunkBytes, len - off);
        if (!transport->postSend(sock, data + off, n, onSend)) {
            CC_LOG("Session::sendChunked 失败: offset=" + std::to_string(off)
                + " len=" + std::to_string(len));
            return false;
        }
        off += n;
    }
    return true;
}

void Session::close() {
    notifyClosed(0);
}

void Session::notifyClosed(int err) {
    // 只通知一次
    if (!_connected.exchange(false)) return;

    SOCKET sock = _sock;
    _sock = INVALID_SOCKET;

    if (_transport && sock != INVALID_SOCKET) {
        _transport->closeSocket(sock, nullptr);
    }

    if (_onClose) {
        // 拷贝一份：回调里可能把最后一个 shared_ptr 也放掉
        SessionCloseCallback cb = _onClose;
        _onClose = nullptr;
        cb(sock, err);
    }
}

std::string Session::peerAddr() const {
    if (_sock == INVALID_SOCKET) return "";
    sockaddr_storage addr{};
    int len = sizeof(addr);
    if (getpeername(_sock, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
        return TransportCore::addrToString(addr);
    }
    return "";
}

uint16_t Session::peerPort() const {
    if (_sock == INVALID_SOCKET) return 0;
    sockaddr_storage addr{};
    int len = sizeof(addr);
    if (getpeername(_sock, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
        return TransportCore::addrToPort(addr);
    }
    return 0;
}

} // namespace yunyi
