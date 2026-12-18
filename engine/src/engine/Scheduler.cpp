/**
 * @file Scheduler.cpp
 * @brief 定时器调度器实现 —— tick 驱动、惰性删除
 */
#include "yunyi/engine/Scheduler.h"
#include <algorithm>

namespace yunyi {

uint64_t Scheduler::addTimer(uint64_t intervalMs, TimerCallback callback, bool repeating) {
    // 最小间隔 1ms，防止除零和过于频繁触发
    if (intervalMs == 0) intervalMs = 1;

    auto entry = std::make_shared<TimerEntry>();
    entry->intervalMs  = intervalMs;
    entry->repeating   = repeating;
    entry->callback    = std::move(callback);

    // _nextId / _elapsedMs 也必须和 tick() 用同一把锁，否则 HTTP 线程
    // 通过 ControlChannel 加定时器时可能读到半更新的 elapsed / 拿到重复 ID
    std::lock_guard<std::mutex> lock(_mutex);
    entry->id         = _nextId++;
    entry->nextFireMs = _elapsedMs + intervalMs;
    uint64_t id       = entry->id;
    _timers.push_back(std::move(entry));
    return id;
}

void Scheduler::cancelTimer(uint64_t id) {
    std::lock_guard<std::mutex> lock(_mutex);
    // 惰性删除：标记 cancelled + 清空待执行回调。
    // tick() 会把回调拷贝出来再调用，所以清空这里不会销毁正在执行的目标。
    for (auto& t : _timers) {
        if (t->id == id) {
            t->cancelled = true;
            t->callback = nullptr;
            return;
        }
    }
}

void Scheduler::tick(uint64_t deltaMs) {
    // 收集到期的定时器（加锁范围最小化）
    std::vector<std::shared_ptr<TimerEntry>> toFire;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _elapsedMs += deltaMs;
        for (auto& t : _timers) {
            if (!t->cancelled && _elapsedMs >= t->nextFireMs) {
                toFire.push_back(t);
            }
        }
    }

    // 触发回调（不加锁）。先拷贝回调再调用：回调里取消自己（心跳超时 →
    // close → stopHeartbeat → cancelTimer）时不会销毁正在执行的 std::function。
    for (auto& t : toFire) {
        TimerCallback cb;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (t->cancelled || !t->callback) continue;
            cb = t->callback;
            if (t->repeating) {
                t->nextFireMs = _elapsedMs + t->intervalMs;
            } else {
                t->cancelled = true;  // 一次性定时器触发后标记取消
            }
        }
        if (cb) cb();
    }

    // 清理已取消的定时器
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _timers.erase(
            std::remove_if(_timers.begin(), _timers.end(),
                [](const auto& t) { return t->cancelled; }),
            _timers.end());
    }
}

size_t Scheduler::activeCount() const {
    std::lock_guard<std::mutex> lock(_mutex);
    return _timers.size();
}

} // namespace yunyi
