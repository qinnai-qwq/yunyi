/**
 * @file Tunnel.h
 * @brief 一条玩家隧道 —— 玩家连接 + 房主数据连接 + 配对状态
 *
 * 中继侧每条隧道负责把一个玩家（明文 TCP）和一个房主数据连接（TLS-PSK）
 * 配对起来，双向转发字节。配对前玩家可能已经发了数据（MC 握手包），
 * 这部分先暂存，配对完成后立刻补发。
 *
 * 生命周期由 TunnelManager 的 shared_ptr 持有；所有字段在发布之后不再改写，
 * 唯一例外是 host 在 markPaired() 之前设置（调用方必须遵守
 * "先设置字段，再 markPaired" 的顺序）。
 */
#pragma once
#include "yunyi/session/RateLimiter.h"
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace yunyi {

class Session;
class TlsChannel;

/**
 * @class Tunnel
 * @brief 单条玩家隧道
 */
class Tunnel {
public:
    /** 配对前暂存数据的上限。超了直接把隧道关掉，不让内存无限涨 */
    static constexpr size_t kMaxPendingBytes = 1024 * 1024;

    /**
     * @param playerConnId 玩家连接 ID
     * @param bytesPerSecond 这条通道的限速（0 = 不限）
     */
    explicit Tunnel(uint32_t playerConnId, uint64_t bytesPerSecond = 0);

    uint32_t playerConnId() const { return _playerConnId; }

    /** 是否已配对（只用于状态展示；数据路径请用 routePlayerData） */
    bool isPaired() const { return _paired.load(std::memory_order_acquire); }

    /**
     * @brief 完成配对：标记已配对并取出暂存数据（同一把锁内原子完成）
     *
     * 返回的每块数据由调用方加密后发给房主。和 routePlayerData 互斥，
     * 不会出现"数据压在缓冲里再也没人取"的窗口。
     */
    std::vector<std::vector<uint8_t>> markPaired();

    uint64_t bytesRelayed() const {
        return _bytesRelayed.load(std::memory_order_relaxed);
    }
    void addBytes(uint64_t n) {
        _bytesRelayed.fetch_add(n, std::memory_order_relaxed);
    }

    /** routePlayerData 的结果 */
    enum class DataRoute {
        Queued,   /**< 未配对，已暂存 */
        Send,     /**< 已配对，pendingOut 是要发的数据 */
        Overflow  /**< 暂存超过上限，调用方应关闭隧道 */
    };

    /**
     * @brief 玩家数据到达
     * @param data 数据指针
     * @param len 数据长度
     * @param pendingOut 已配对时输出该块数据
     */
    DataRoute routePlayerData(const char* data, size_t len,
                              std::vector<uint8_t>& pendingOut);

    /** 关闭双端连接（幂等） */
    void close();

    /** 发送函数（配对完成后由业务层设置） */
    using SendFn = std::function<bool(const char*, size_t)>;
    void setSenders(SendFn toHost, SendFn toPlayer);

    /** 绑定房主数据通道（加锁、只允许绑定一次；供 TunnelManager::pair 使用） */
    bool bindHost(std::shared_ptr<TlsChannel> h);

    /**
     * @brief 限速转发玩家 → 房主
     * @return false 表示排队超过上限，调用方应关闭隧道
     */
    bool forwardToHost(const char* data, size_t len);

    /**
     * @brief 限速转发房主 → 玩家
     * @return false 表示排队超过上限，调用方应关闭隧道
     */
    bool forwardToPlayer(const char* data, size_t len);

    /** 主循环每 10 ms 调一次：补充令牌并把排队的数据发出去 */
    void pump();

    /** 玩家端（明文 TCP） */
    std::shared_ptr<Session> player;
    /** 房主数据端（TLS 通道），markPaired() 之前设置 */
    std::shared_ptr<TlsChannel> host;

private:
    uint32_t _playerConnId = 0;
    std::atomic<bool> _paired{false};
    std::atomic<uint64_t> _bytesRelayed{0};

    std::mutex _pendingMutex;
    size_t _pendingBytes = 0;
    std::vector<std::vector<uint8_t>> _pending;

    /** 限速 + 排队 */
    RateLimiter _limiter;
    SendFn _toHost;
    SendFn _toPlayer;
    std::mutex _queueMutex;
    std::deque<std::vector<uint8_t>> _toHostQueue;
    std::deque<std::vector<uint8_t>> _toPlayerQueue;
    size_t _toHostBytes = 0;
    size_t _toPlayerBytes = 0;

    /** 积压超过高水位就给源端踩刹车，降到低水位再放开 */
    static constexpr size_t kHighWaterBytes = 512 * 1024;
    static constexpr size_t kLowWaterBytes  = 128 * 1024;
    /** 硬上限，超过说明反压也没兜住，只能断 */
    static constexpr size_t kMaxQueueBytes  = 4 * 1024 * 1024;

    /** 调用时需持有 _queueMutex */
    bool enqueueAndSend(std::deque<std::vector<uint8_t>>& queue,
                        size_t& queueBytes,
                        const SendFn& sender,
                        const char* data, size_t len);
};

}
