/**
 * @file TunnelManager.h
 * @brief 数据隧道生命周期管理 —— 跟踪活跃隧道、配对、清理
 *
 * 生命周期:
 *   1. createPending() 创建待配对隧道（已有玩家连接）
 *   2. pair() 绑定房主数据连接
 *   3. remove() 摘除隧道，调用方在锁外 close()
 *
 * 所有公有方法内部加锁；返回的 shared_ptr 拿到后可以安全在锁外使用。
 */
#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
namespace yunyi {

class Session;
class TlsChannel;
class Tunnel;

/**
 * @class TunnelManager
 * @brief 隧道管理器
 */
class TunnelManager {
public:
    TunnelManager() = default;

    /** 设置每条新通道的限速（字节/秒，0 = 不限） */
    void setRateLimit(uint64_t bytesPerSecond) { _rateLimit = bytesPerSecond; }

    /**
     * @brief 创建待配对隧道（只含玩家端）
     * @param id 玩家连接 ID
     * @param player 玩家端 Session
     * @return 新建隧道；同 ID 已存在时返回 nullptr
     */
    std::shared_ptr<Tunnel> createPending(uint32_t id, std::shared_ptr<Session> player);

    /**
     * @brief 绑定房主数据连接
     * @param id 玩家连接 ID
     * @param host 房主数据端的 TLS 通道
     * @return 配对后的隧道；未找到或已配对返回 nullptr
     *
     * 调用方必须在成功后立即 markPaired()，把配对前暂存的数据取出来补发。
     */
    std::shared_ptr<Tunnel> pair(uint32_t id, std::shared_ptr<TlsChannel> host);

    /** @brief 查找隧道，未找到返回空指针 */
    std::shared_ptr<Tunnel> find(uint32_t id) const;

    /**
     * @brief 从表中摘除隧道
     * @return 被摘除的隧道（调用方负责 close()），未找到返回 nullptr
     */
    std::shared_ptr<Tunnel> remove(uint32_t id);

    /** @brief 摘除并关闭所有隧道 */
    void shutdown();

    /** @brief 活跃隧道数量 */
    size_t activeCount() const;

    /** @brief 所有隧道的累计转发字节数 */
    uint64_t totalBytesRelayed() const;

    /** @brief 把限速排队的积压数据发出去（主循环每 10 ms 调一次） */
    void pumpAll();

private:
    mutable std::mutex _mutex;
    std::unordered_map<uint32_t, std::shared_ptr<Tunnel>> _tunnels;
    uint64_t _rateLimit = 0;
    /** 已摘除隧道的累计字节（totalBytesRelayed 用，避免关闭房间后归零） */
    uint64_t _retiredBytes = 0;
};

}
