/**
 * @file RateLimiter.h
 * @brief 令牌桶限速器 —— 按字节数限制通道速率
 *
 * 中继服务器给每条玩家通道限速用。桶容量取 100 ms 的流量，
 * 允许小突发，但平均速率不超过设定值。
 */
#pragma once
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace yunyi {

/**
 * @class RateLimiter
 * @brief 令牌桶
 */
class RateLimiter {
public:
    /**
     * @param bytesPerSecond 每秒允许的字节数，0 = 不限速
     */
    explicit RateLimiter(uint64_t bytesPerSecond = 0)
        : _rate(bytesPerSecond)
        // 100 ms 突发，但容量至少放得下一块 16 KiB 转发块，
        // 否则 --max-rate 很低时队头永远凑不够令牌
        , _capacity((static_cast<double>(bytesPerSecond) / 10.0 > 16.0 * 1024.0)
                    ? static_cast<double>(bytesPerSecond) / 10.0
                    : 16.0 * 1024.0)
        , _tokens(_capacity)
        , _last(std::chrono::steady_clock::now())
    {}

    /**
     * @brief 尝试取走 n 个令牌
     * @return true 允许发送；false 令牌不足，调用方应该排队等下一轮
     */
    bool tryConsume(size_t n) {
        if (_rate == 0) return true;

        std::lock_guard<std::mutex> lock(_mtx);

        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - _last).count();
        _last = now;

        _tokens += elapsed * static_cast<double>(_rate);
        if (_tokens > _capacity) _tokens = _capacity;

        if (_tokens < static_cast<double>(n)) return false;

        _tokens -= static_cast<double>(n);
        return true;
    }

    /**
     * @brief 退还未真正发出的令牌（发送失败时用，避免白扣限速额度）
     */
    void refund(size_t n) {
        if (_rate == 0) return;
        std::lock_guard<std::mutex> lock(_mtx);
        _tokens += static_cast<double>(n);
        if (_tokens > _capacity) _tokens = _capacity;
    }

    /** 是否启用限速 */
    bool enabled() const { return _rate != 0; }

    /** 当前令牌数（诊断用） */
    double tokens() const {
        std::lock_guard<std::mutex> lock(_mtx);
        return _tokens;
    }

private:
    mutable std::mutex _mtx;
    uint64_t _rate = 0;
    double _capacity = 0;
    double _tokens = 0;
    std::chrono::steady_clock::time_point _last;
};

}
