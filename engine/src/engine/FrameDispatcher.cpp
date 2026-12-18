/**
 * @file FrameDispatcher.cpp
 * @brief 控制帧分发器实现
 */
#include "yunyi/engine/FrameDispatcher.h"
#include "yunyi/channel/ControlLink.h"

namespace yunyi {
namespace protocol {

void FrameDispatcher::registerHandler(FrameType type, FrameHandler handler) {
    std::lock_guard<std::mutex> lock(_mutex);
    _handlers[static_cast<uint8_t>(type)] = std::move(handler);
}

bool FrameDispatcher::dispatch(ControlLink& link, FrameType type,
                               const uint8_t* data, uint32_t len) {
    FrameHandler handler;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _handlers.find(static_cast<uint8_t>(type));
        if (it != _handlers.end()) handler = it->second;
    }

    // 锁外调用：handler 里可能回帧，回帧不能卡在分发器的锁上
    if (!handler) {
        link.sendFrame(FrameCodec::encodeError(
            ErrorCode::UNKNOWN_FRAME_TYPE,
            "no handler for frame type " + std::to_string(static_cast<int>(type))));
        return false;
    }

    // 调用处理器（不加锁，避免死锁）
    if (!handler(link, type, data, len)) {
        link.sendFrame(FrameCodec::encodeError(
            ErrorCode::INVALID_PAYLOAD, "handler rejected frame"));
        return false;
    }
    return true;
}

void FrameDispatcher::unregisterHandler(FrameType type) {
    std::lock_guard<std::mutex> lock(_mutex);
    _handlers.erase(static_cast<uint8_t>(type));
}

void FrameDispatcher::clear() {
    std::lock_guard<std::mutex> lock(_mutex);
    _handlers.clear();
}

} // namespace protocol
} // namespace yunyi
