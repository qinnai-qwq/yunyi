/**
 * @file ReliableUdpChannel.cpp
 * @brief 可靠 UDP 通道实现
 */
#include "yunyi/udp/ReliableUdpChannel.h"
#include "yunyi/eventloop/TransportCore.h"
#include "yunyi/net/NetUtil.h"
#ifdef _WIN32
#include <windows.h>
#endif
#include <algorithm>
#include <cstring>

namespace yunyi {

namespace {

/** 比较两个端点是否同一 IP:Port（兼容 IPv4 与 IPv4-mapped IPv6） */
bool sameEndpoint(const sockaddr_storage& a, const sockaddr_storage& b) {
    sockaddr_in6 x{}, y{};
    auto norm = [](const sockaddr_storage& in, sockaddr_in6& out) -> bool {
        if (in.ss_family == AF_INET6) {
            out = reinterpret_cast<const sockaddr_in6&>(in);
            return true;
        }
        if (in.ss_family == AF_INET) {
            const auto& a4 = reinterpret_cast<const sockaddr_in&>(in);
            std::memset(&out, 0, sizeof(out));
            out.sin6_family = AF_INET6;
            out.sin6_port = a4.sin_port;
            out.sin6_addr.s6_addr[10] = 0xFF;
            out.sin6_addr.s6_addr[11] = 0xFF;
            std::memcpy(&out.sin6_addr.s6_addr[12], &a4.sin_addr, 4);
            return true;
        }
        return false;
    };
    if (!norm(a, x) || !norm(b, y)) return false;
    return x.sin6_port == y.sin6_port &&
           std::memcmp(x.sin6_addr.s6_addr, y.sin6_addr.s6_addr, 16) == 0;
}

/** 取打包后的序号（flags 1B + seq 4B 大端） */
uint32_t packetSeq(const std::string& pkt) {
    if (pkt.size() < 5) return 0;
    uint32_t be = 0;
    std::memcpy(&be, pkt.data() + 1, 4);
    return ntohl(be);
}

} // anonymous namespace

ReliableUdpChannel::ReliableUdpChannel() = default;

ReliableUdpChannel::~ReliableUdpChannel() {
    _closed.store(true, std::memory_order_release);
    joinRetransmitThread();
    if (_init && _sock != INVALID_SOCKET && _transport) {
        _transport->closeSocket(_sock, nullptr, 0);
    }
}

bool ReliableUdpChannel::init(TransportCore* transport, SOCKET udpSock,
                              const sockaddr_storage& peer) {
    if (!transport || udpSock == INVALID_SOCKET) return false;
    _transport = transport;
    _sock = udpSock;
    _peer = peer;
    _init = true;

    // 启动重传线程
    _retransmitThread = std::thread(&ReliableUdpChannel::retransmitLoop, this);

    // 投递 UDP 接收并持续循环。
    // 用 weak_from_this 持有本对象：IOCP 完成包可能在本对象析构后才回调，
    // 此时 lock() 失败即放弃，避免 use-after-free（本类必须以 shared_ptr 管理）。
    // 续投函数由成员 _rearm 强持有，回调只持 weak_ptr，避免闭包自引用泄漏。
    auto weakSelf = weak_from_this();
    auto arm = std::make_shared<std::function<void()>>();
    _rearm = arm;
    std::weak_ptr<std::function<void()>> weakArm = arm;
    *arm = [weakSelf, weakArm]() {
        auto self = weakSelf.lock();
        // 只看到最终关闭标志：closing 排空期间还要继续收 ACK/FIN/DATA
        if (!self || self->_closed.load(std::memory_order_acquire) || !self->_transport ||
            self->_sock == INVALID_SOCKET) return;
        SOCKET sock = self->_sock;
        self->_transport->postRecvFrom(sock,
            [weakSelf, weakArm](SOCKET, const char* d, size_t l,
                                const sockaddr_storage& src, int err) {
                auto self2 = weakSelf.lock();
                if (!self2 || self2->_closed.load(std::memory_order_acquire)) return;
                if (err == 0 && l > 0) {
                    self2->onUdpRecv(d, l, src);
                }
                // 错误/零长度也续投，否则一次 ICMP 错误就永久丢失接收
                if (auto a = weakArm.lock()) (*a)();
            });
    };
    (*arm)();
    return true;
}

void ReliableUdpChannel::send(const char* data, size_t len) {
    if (isClosed() || _closing.load(std::memory_order_acquire) || !data || len == 0) return;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _stream.append(data, len);
    }
    processSend();
}

void ReliableUdpChannel::processSend() {
    // 守卫只看最终关闭标志：closing 排空期间还要继续切包发送剩余数据
    if (_closed.load(std::memory_order_acquire) || !_transport) return;
    std::string dgram;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        // 先把 stream 切成 datagram 入队
        while (!_stream.empty()) {
            size_t take = _stream.size() > kMaxPayload ? kMaxPayload : _stream.size();
            uint32_t seq = _nextSeq++;
            std::string pkt = pack(FLAG_DATA, seq, _stream.data(), take);
            _stream.erase(0, take);
            _sendQueue.push_back(pkt);
            PendingPacket pp;
            pp.data = pkt;
            pp.sendTickMs = GetTickCount64();
            _unacked[seq] = std::move(pp);
        }
        // 串行：无在途且队列非空 → 取一个发送
        if (_sending || _sendQueue.empty()) return;
        _sending = true;
        dgram = _sendQueue.front();
    }
    std::weak_ptr<ReliableUdpChannel> weak = weak_from_this();
    bool posted = _transport->postSendTo(_sock, dgram.data(), dgram.size(), _peer,
        [weak](SOCKET, int) {
            if (auto self = weak.lock()) self->onSendDone();
        });
    if (!posted) {
        // 同步投递失败：不留在“在途”状态等一个永远不会来的回调；
        // 数据仍在 _unacked 里，等重传定时器重试
        std::lock_guard<std::mutex> lock(_mutex);
        _sending = false;
    }
}

void ReliableUdpChannel::onSendDone() {
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (!_sendQueue.empty()) _sendQueue.pop_front();
        _sending = false;
    }
    processSend();
}

void ReliableUdpChannel::handleAck(uint32_t seq) {
    std::lock_guard<std::mutex> lock(_mutex);
    auto it = _unacked.find(seq);
    if (it != _unacked.end()) {
        // 只采样没重传过的包（Karn），避免把重传等待时间混进 RTT
        if (it->second.retries == 0) {
            uint64_t now = GetTickCount64();
            int64_t rtt = now > it->second.sendTickMs
                ? static_cast<int64_t>(now - it->second.sendTickMs) : 0;
            if (!_rttSampled) {
                _srttMs = rtt;
                _rttvarMs = rtt / 2;
                _rttSampled = true;
            } else {
                int64_t diff = _srttMs - rtt;
                if (diff < 0) diff = -diff;
                _rttvarMs = (3 * _rttvarMs + diff) / 4;
                _srttMs = (7 * _srttMs + rtt) / 8;
            }
        }
        _unacked.erase(it);
    }
    // 清掉队列里这个序号的重传副本；队首可能正在途，留着等发送完成回调 pop
    auto begin = _sendQueue.begin();
    if (_sending && begin != _sendQueue.end()) ++begin;
    _sendQueue.erase(
        std::remove_if(begin, _sendQueue.end(),
            [seq](const std::string& pkt) { return packetSeq(pkt) == seq; }),
        _sendQueue.end());
}

bool ReliableUdpChannel::handleData(uint32_t seq, const char* data, size_t len) {
    std::vector<std::string> toDeliver;
    bool ackWorthy = true;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (seq < _expectSeq) {
            // 已交付过的重复包，忽略（但仍回 ACK）
            return true;
        }
        if (seq - _expectSeq >= kMaxRecvWindow) {
            return false;  // 超前太多，丢弃且不回 ACK，等发送方重传
        }
        if (_recvBuf.size() >= kMaxRecvWindow && _recvBuf.find(seq) == _recvBuf.end()) {
            return false;  // 乱序缓冲到上限，丢弃新包
        }
        bool wasDuplicate = _recvBuf.find(seq) != _recvBuf.end();
        if (!wasDuplicate) _recvBuf[seq] = std::string(data, len);
        // 拼连续数据
        std::string batch;
        auto it = _recvBuf.find(_expectSeq);
        while (it != _recvBuf.end()) {
            batch.append(it->second);
            _recvBuf.erase(it);
            ++_expectSeq;
            it = _recvBuf.find(_expectSeq);
        }
        if (!batch.empty()) toDeliver.push_back(std::move(batch));
    }
    // 锁外交付，避免回调重入 send 死锁
    for (auto& b : toDeliver) {
        if (_onData) _onData(b.data(), b.size());
    }
    return ackWorthy;
}

void ReliableUdpChannel::onUdpRecv(const char* data, size_t len,
                                   const sockaddr_storage& peer) {
    // closing 排空期间还要收 ACK/FIN/DATA，只看最终关闭标志
    if (_closed.load(std::memory_order_acquire) || !data || len < 5) return;
    // 只接受对端端点的包，避免被第三者注入 ACK/FIN/数据
    if (!sameEndpoint(peer, _peer)) return;

    uint8_t flags = 0;
    uint32_t seq = 0;
    const char* payload = nullptr;
    size_t payloadLen = 0;
    unpack(data, len, flags, seq, payload, payloadLen);

    if (flags & FLAG_ACK) {
        handleAck(seq);
        return;
    }
    if (flags & FLAG_FIN) {
        doClose(0);
        return;
    }
    if (flags & FLAG_DATA) {
        bool needAck = handleData(seq, payload, payloadLen);
        // 立即回 ACK（旁路发送，不占串行数据队列；回调随上下文走不会覆盖数据发送）
        if (needAck && _transport) {
            std::string ack = pack(FLAG_ACK, seq, nullptr, 0);
            _transport->postSendTo(_sock, ack.data(), ack.size(), _peer, nullptr);
        }
    }
}

uint32_t ReliableUdpChannel::rtoFor(int retries) const {
    uint64_t base = kInitialRtoMs;
    if (_rttSampled) {
        int64_t rto = _srttMs + 4 * _rttvarMs;
        if (rto < static_cast<int64_t>(kMinRtoMs)) rto = kMinRtoMs;
        if (rto > static_cast<int64_t>(kMaxRtoMs)) rto = kMaxRtoMs;
        base = static_cast<uint64_t>(rto);
    }
    if (retries <= 0) return static_cast<uint32_t>(base);
    // 重传过的包按 retries 指数退避，封顶 kMaxRtoMs（64 位防溢出）
    uint64_t rto = retries >= 32 ? static_cast<uint64_t>(kMaxRtoMs) : (base << retries);
    if (rto > kMaxRtoMs) rto = kMaxRtoMs;
    return static_cast<uint32_t>(rto);
}

void ReliableUdpChannel::sendFin() {
    uint32_t finSeq;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        finSeq = _nextSeq;
    }
    std::string fin = pack(FLAG_FIN, finSeq, nullptr, 0);
    if (_transport && _sock != INVALID_SOCKET) {
        _transport->postSendTo(_sock, fin.data(), fin.size(), _peer, nullptr);
    }
}

void ReliableUdpChannel::retransmitLoop() {
    while (!_closed.load(std::memory_order_acquire)) {
        Sleep(kTickMs);
        if (_closed.load(std::memory_order_acquire)) break;

        bool needSend = false;
        bool timedOut = false;
        bool drained  = false;  // closing + 全部确认：发 FIN 正常收尾
        bool expired  = false;  // closing 排空超时：尽力发 FIN 后按失败收尾
        {
            std::lock_guard<std::mutex> lock(_mutex);
            uint64_t now = GetTickCount64();
            auto it = _unacked.begin();
            while (it != _unacked.end()) {
                auto& pkt = it->second;
                if (now - pkt.sendTickMs >= rtoFor(pkt.retries)) {
                    if (pkt.retries >= kMaxRetries) {
                        // 对端长时间无确认，判死：只标记，锁外再收尾（避免持锁回调重入 + 自 join）
                        timedOut = true;
                        break;
                    }
                    pkt.sendTickMs = now;
                    pkt.retries++;
                    _sendQueue.push_back(pkt.data);
                    needSend = true;
                }
                ++it;
            }
            if (!timedOut && _closing.load(std::memory_order_acquire)) {
                if (_unacked.empty() && _stream.empty()) {
                    drained = true;
                } else if (now >= _closeDeadlineMs) {
                    expired = true;
                }
            }
        }
        if (timedOut) {
            sendFin();
            finishFromRetransmitThread(-1);
            return;  // 函数返回，线程自然结束，无需 join 自己
        }
        // closing 期间继续把 _stream 剩余数据切包发送
        if (needSend || _closing.load(std::memory_order_acquire)) processSend();
        if (expired) {
            sendFin();
            finishFromRetransmitThread(-1);
            return;
        }
        if (drained) {
            sendFin();
            finishFromRetransmitThread(0);
            return;
        }
    }
}

void ReliableUdpChannel::joinRetransmitThread() {
    std::lock_guard<std::mutex> lock(_joinMutex);
    if (_retransmitThread.joinable()) _retransmitThread.join();
}

void ReliableUdpChannel::close() {
    {
        std::lock_guard<std::mutex> lock(_mutex);
        // 幂等：已开始关闭 / 已关闭直接返回
        if (_closing.load(std::memory_order_acquire) ||
            _closed.load(std::memory_order_acquire)) return;
        // 先写截止时间再置 _closing：保证重传线程看到 _closing==true 时截止时间已写好
        _closeDeadlineMs = GetTickCount64() + kCloseDrainMs;
        _closing.store(true, std::memory_order_release);
    }
    joinRetransmitThread();
    // 重传线程从未启动/已退出时兜底：补发 FIN 并完成关闭
    if (!_closed.load(std::memory_order_acquire)) {
        sendFin();
        finishFromRetransmitThread(0);
    }
}

void ReliableUdpChannel::doClose(int err) {
    // 立即关闭语义（收到对端 FIN / 回调里触发）：取消排空、不等未确认数据
    _closed.store(true, std::memory_order_release);
    _closing.store(false, std::memory_order_release);
    joinRetransmitThread();
    if (!_closeNotified.exchange(true) && _onClose) _onClose(err);
}

void ReliableUdpChannel::finishFromRetransmitThread(int err) {
    _closed.store(true, std::memory_order_release);
    if (!_closeNotified.exchange(true) && _onClose) _onClose(err);
    // 不 join _retransmitThread —— 本方法就运行在该线程上，返回后线程自然结束
}

std::string ReliableUdpChannel::pack(uint8_t flags, uint32_t seq,
                                     const char* payload, size_t len) {
    std::string out;
    out.reserve(5 + len);
    out.push_back(static_cast<char>(flags));
    uint32_t be = htonl(seq);
    out.append(reinterpret_cast<const char*>(&be), 4);
    if (payload && len > 0) out.append(payload, len);
    return out;
}

void ReliableUdpChannel::unpack(const char* data, size_t len,
                                uint8_t& flags, uint32_t& seq,
                                const char*& payload, size_t& payloadLen) {
    flags = static_cast<uint8_t>(data[0]);
    uint32_t be = 0;
    std::memcpy(&be, data + 1, 4);
    seq = ntohl(be);
    payload = data + 5;
    payloadLen = len - 5;
}

} // namespace yunyi
