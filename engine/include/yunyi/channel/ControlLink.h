/**
 * @file ControlLink.h
 * @brief 中继侧的一条控制连接
 *
 * 房主连到中继建立的那条常驻 TLS 控制连接。帧处理器拿到它就能直接回帧，
 * 不需要在业务层保存"当前正在处理的会话"这类全局字段。
 */
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace yunyi {

class TlsChannel;

/**
 * @class ControlLink
 * @brief 控制连接句柄
 */
class ControlLink {
public:
    /**
     * @param id 连接 ID（中继内部递增）
     * @param channel 底层 TLS 通道
     * @param peerAddress 对端 "IP:端口"
     */
    ControlLink(uint32_t id, std::shared_ptr<TlsChannel> channel,
                std::string peerAddress);

    uint32_t id() const { return _id; }
    const std::string& peerAddress() const { return _peer; }
    std::shared_ptr<TlsChannel> channel() const { return _channel; }

    /** 发送一个加密控制帧；通道未就绪返回 false */
    bool sendFrame(const std::vector<uint8_t>& frame);

    /** 它当前绑定的房间（0 = 还没注册） */
    uint32_t roomId() const { return _roomId.load(std::memory_order_relaxed); }

    /** 注册成功后把房间绑到这条连接上 */
    void bindRoom(uint32_t roomId) {
        _roomId.store(roomId, std::memory_order_relaxed);
    }

private:
    uint32_t _id = 0;
    std::shared_ptr<TlsChannel> _channel;
    std::string _peer;
    std::atomic<uint32_t> _roomId{0};
};

}
