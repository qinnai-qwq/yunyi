/**
 * @file Tunnel.cpp
 * @brief 玩家隧道实现
 */
#include "yunyi/session/Tunnel.h"
#include "yunyi/channel/TlsChannel.h"
#include "yunyi/log/Logger.h"
#include "yunyi/session/Session.h"

namespace yunyi {

Tunnel::Tunnel(uint32_t playerConnId, uint64_t bytesPerSecond)
    : _playerConnId(playerConnId)
    , _limiter(bytesPerSecond)
{
    if (bytesPerSecond != 0) {
        CC_LOG("Tunnel id=" + std::to_string(playerConnId)
            + " 限速 " + std::to_string(bytesPerSecond) + " B/s");
    }
}

Tunnel::DataRoute Tunnel::routePlayerData(const char* data, size_t len,
                                          std::vector<uint8_t>& pendingOut) {
    if (!data || len == 0) return DataRoute::Queued;

    std::lock_guard<std::mutex> lock(_pendingMutex);

    if (!_paired.load(std::memory_order_acquire)) {
        if (_pendingBytes + len > kMaxPendingBytes) {
            return DataRoute::Overflow;
        }
        _pending.emplace_back(data, data + len);
        _pendingBytes += len;
        return DataRoute::Queued;
    }

    pendingOut.assign(data, data + len);
    return DataRoute::Send;
}

std::vector<std::vector<uint8_t>> Tunnel::markPaired() {
    std::lock_guard<std::mutex> lock(_pendingMutex);
    _paired.store(true, std::memory_order_release);

    std::vector<std::vector<uint8_t>> out;
    out.swap(_pending);
    _pendingBytes = 0;
    return out;
}

void Tunnel::setSenders(SendFn toHost, SendFn toPlayer) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    _toHost = std::move(toHost);
    _toPlayer = std::move(toPlayer);
}

bool Tunnel::bindHost(std::shared_ptr<TlsChannel> h) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    if (host) return false;
    host = std::move(h);
    return true;
}

bool Tunnel::enqueueAndSend(std::deque<std::vector<uint8_t>>& queue,
                            size_t& queueBytes,
                            const SendFn& sender,
                            const char* data, size_t len) {
    // 队里还有积压时一律排队，保证顺序不被打乱
    if (sender && queue.empty() && _limiter.tryConsume(len)) {
        if (sender(data, len)) return true;
        // 发送失败不丢数据：退还令牌后落到队列里，下一轮 pump 重试
        _limiter.refund(len);
    }

    if (_toHostBytes + _toPlayerBytes + len > kMaxQueueBytes) {
        return false;
    }
    queue.emplace_back(data, data + len);
    queueBytes += len;
    return true;
}

bool Tunnel::forwardToHost(const char* data, size_t len) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    bool ok = enqueueAndSend(_toHostQueue, _toHostBytes, _toHost, data, len);
    // 积压太多 -> 暂停读玩家端，让 TCP 自己反压
    if (ok && _toHostBytes > kHighWaterBytes && player) {
        player->pauseRead();
    }
    return ok;
}

bool Tunnel::forwardToPlayer(const char* data, size_t len) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    bool ok = enqueueAndSend(_toPlayerQueue, _toPlayerBytes, _toPlayer, data, len);
    if (ok && _toPlayerBytes > kHighWaterBytes && host) {
        host->pauseRead();
    }
    return ok;
}

void Tunnel::pump() {
    std::lock_guard<std::mutex> lock(_queueMutex);

    while (!_toHostQueue.empty()) {
        auto& chunk = _toHostQueue.front();
        if (!_limiter.tryConsume(chunk.size())) break;
        // 发送失败（对端写队列满了 / 连接断了）就保留这块，下一轮再试，
        // 绝不能丢——丢了字节流就断了，MC 那边直接卡住
        if (!_toHost || !_toHost(reinterpret_cast<const char*>(chunk.data()), chunk.size())) {
            _limiter.refund(chunk.size());
            break;
        }
        _toHostBytes -= chunk.size();
        _toHostQueue.pop_front();
    }
    if (_toHostBytes < kLowWaterBytes && player) {
        player->resumeRead();
    }

    while (!_toPlayerQueue.empty()) {
        auto& chunk = _toPlayerQueue.front();
        if (!_limiter.tryConsume(chunk.size())) break;
        if (!_toPlayer || !_toPlayer(reinterpret_cast<const char*>(chunk.data()), chunk.size())) {
            // 玩家写队列满了，这块留着下一轮再发
            _limiter.refund(chunk.size());
            break;
        }
        _toPlayerBytes -= chunk.size();
        _toPlayerQueue.pop_front();
    }
    if (_toPlayerBytes < kLowWaterBytes && host) {
        host->resumeRead();
    }
}

void Tunnel::close() {
    // 先在同一把锁内拷出引用再 close：close() 会触发 onClose 回调，
    // 回调里可能引用隧道自身；和转发/pump 并发时也不改动 player/host 字段
    std::shared_ptr<Session> p;
    std::shared_ptr<TlsChannel> h;
    {
        std::lock_guard<std::mutex> lock(_queueMutex);
        p = player;
        h = host;
    }
    if (p) p->close();
    if (h) h->close();
}

} // namespace yunyi
