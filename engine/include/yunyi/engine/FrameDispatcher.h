/**
 * @file FrameDispatcher.h
 * @brief 控制帧分发器 —— 按帧 type 注册处理器并分发
 *
 * 未注册的帧类型、或 handler 返回 false，都会直接通过当前控制连接回一条 ERROR 帧。
 */
#pragma once
#include "yunyi/protocol/FrameCodec.h"
#include <functional>
#include <mutex>
#include <unordered_map>

namespace yunyi {
class ControlLink;

namespace protocol {

/**
 * @brief 帧处理器回调
 * @param link 收到这条帧的控制连接（回复直接用它）
 * @param type 帧类型
 * @param data 负载数据指针
 * @param len 负载长度
 * @return true 处理成功，false 处理失败（自动回 ERROR 帧）
 */
using FrameHandler = std::function<bool(ControlLink&, FrameType, const uint8_t*, uint32_t)>;

/**
 * @class FrameDispatcher
 * @brief 控制帧分发器
 *
 * 线程安全：所有方法内部加锁。
 */
class FrameDispatcher {
public:
    FrameDispatcher() = default;

    /** 注册帧处理器（重复注册会覆盖） */
    void registerHandler(FrameType t, FrameHandler h);

    /**
     * @brief 分发帧
     * @return true 成功分发并处理
     */
    bool dispatch(ControlLink& link, FrameType t, const uint8_t* d, uint32_t len);

    /** 取消注册 */
    void unregisterHandler(FrameType t);

    /** 清除所有处理器 */
    void clear();

    FrameDispatcher(const FrameDispatcher&) = delete;
    FrameDispatcher& operator=(const FrameDispatcher&) = delete;

private:
    std::mutex _mutex;
    std::unordered_map<uint8_t, FrameHandler> _handlers;
};

}
}
