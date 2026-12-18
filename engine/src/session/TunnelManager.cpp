/**
 * @file TunnelManager.cpp
 * @brief 数据隧道生命周期管理实现
 */
#include "yunyi/session/TunnelManager.h"
#include "yunyi/channel/TlsChannel.h"
#include "yunyi/session/Tunnel.h"

#include <vector>

namespace yunyi {

std::shared_ptr<Tunnel> TunnelManager::createPending(
    uint32_t playerConnId, std::shared_ptr<Session> playerSession) {
    auto tunnel = std::make_shared<Tunnel>(playerConnId, _rateLimit);
    tunnel->player = std::move(playerSession);

    std::lock_guard<std::mutex> lock(_mutex);
    auto [it, inserted] = _tunnels.emplace(playerConnId, tunnel);
    return inserted ? tunnel : nullptr;
}

std::shared_ptr<Tunnel> TunnelManager::pair(
    uint32_t playerConnId, std::shared_ptr<TlsChannel> hostChannel) {
    std::lock_guard<std::mutex> lock(_mutex);

    auto it = _tunnels.find(playerConnId);
    if (it == _tunnels.end()) return nullptr;
    if (it->second->isPaired()) return nullptr;
    // 宿主通道已绑定但调用方还没 markPaired 的窗口里，拒绝第二个配对请求
    if (!it->second->bindHost(std::move(hostChannel))) return nullptr;
    return it->second;
}

std::shared_ptr<Tunnel> TunnelManager::find(uint32_t playerConnId) const {
    std::lock_guard<std::mutex> lock(_mutex);
    auto it = _tunnels.find(playerConnId);
    return (it == _tunnels.end()) ? nullptr : it->second;
}

std::shared_ptr<Tunnel> TunnelManager::remove(uint32_t playerConnId) {
    std::lock_guard<std::mutex> lock(_mutex);
    auto it = _tunnels.find(playerConnId);
    if (it == _tunnels.end()) return nullptr;
    std::shared_ptr<Tunnel> tunnel = it->second;
    if (tunnel) _retiredBytes += tunnel->bytesRelayed();
    _tunnels.erase(it);
    return tunnel;
}

void TunnelManager::shutdown() {
    std::vector<std::shared_ptr<Tunnel>> all;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        all.reserve(_tunnels.size());
        for (auto& kv : _tunnels) {
            if (kv.second) _retiredBytes += kv.second->bytesRelayed();
            all.push_back(std::move(kv.second));
        }
        _tunnels.clear();
    }
    // 锁外关闭：close() 会触发回调，回调里可能回头调 find/remove
    for (auto& t : all) {
        if (t) t->close();
    }
}

size_t TunnelManager::activeCount() const {
    std::lock_guard<std::mutex> lock(_mutex);
    return _tunnels.size();
}

void TunnelManager::pumpAll() {
    std::vector<std::shared_ptr<Tunnel>> all;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        all.reserve(_tunnels.size());
        for (auto& kv : _tunnels) all.push_back(kv.second);
    }
    for (auto& t : all) {
        if (t) t->pump();
    }
}

uint64_t TunnelManager::totalBytesRelayed() const {
    std::lock_guard<std::mutex> lock(_mutex);
    uint64_t total = _retiredBytes;
    for (const auto& kv : _tunnels) {
        if (kv.second) total += kv.second->bytesRelayed();
    }
    return total;
}

} // namespace yunyi
