/**
 * @file ControlChannel.h
 * @brief 控制连接状态机 —— 房主端用
 *
 * 管理房主到中继的 TLS-PSK 控制连接（底层是 TlsChannel）。
 *
 * 状态迁移:
 *   DISCONNECTED -> CONNECTING -> ACTIVE -> REGISTERING -> ACTIVE
 *   ACTIVE --(连接意外断开)--> RECONNECTING -> ACTIVE（并重新认领原房间）
 *   任意状态 -> CLOSED（用户主动断开）
 */
#pragma once
#include "yunyi/protocol/FrameCodec.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
namespace yunyi {

class Scheduler;
class TlsChannel;
class TransportCore;

/**
 * @brief 控制连接状态枚举
 */
enum class ControlState {
    /** 未连接 */
    Disconnected,
    /** TCP 连接中 / TLS 握手中 */
    Connecting,
    /** 正在注册房间 */
    Registering,
    /** 活跃（正常通信） */
    Active,
    /** 重连中 */
    Reconnecting,
    /** 已关闭（用户主动断开） */
    Closed
};

/**
 * @brief 状态变更回调
 */
using StateChangeCallback = std::function<void(ControlState, ControlState)>;

/**
 * @brief 控制帧接收回调
 */
using ControlFrameCallback = std::function<void(protocol::FrameType, const uint8_t*, uint32_t)>;

/**
 * @brief 房间注册结果回调
 * @param ok 是否成功
 * @param roomId 房间 ID（成功时有效）
 * @param assignedPort 分配的端口（成功时有效）
 * @param errorMsg 错误消息（失败时有效）
 */
using RegisterAckCallback = std::function<void(bool ok, uint32_t roomId, uint16_t assignedPort, std::string errorMsg)>;

/**
 * @class ControlChannel
 * @brief 控制连接状态机
 */
class ControlChannel {
public:
    ControlChannel();
    ~ControlChannel();

    ControlChannel(const ControlChannel&) = delete;
    ControlChannel& operator=(const ControlChannel&) = delete;

    /**
     * @brief 连接到中继服务器（同步建 TCP，TLS 握手异步完成）
     * @return true 建连成功；TLS 握手结果通过状态回调和 onReady 体现
     */
    bool connect(const std::string& host, uint16_t port,
                 const std::string& psk, const std::string& id,
                 TransportCore* t);

    /** 注册房间（同步版，不等 ACK） */
    bool registerRoom(const std::string& name, uint16_t mcPort);

    /**
     * @brief 注册房间并等待 REGISTER_ACK
     * @param cb 结果回调（IOCP 线程或定时器线程中调用）
     * @return true REGISTER 帧发送成功
     *
     * 超时（5 秒）时回调 cb(false, 0, 0, "REGISTER_ACK timeout")。
     */
    bool registerRoomAsync(const std::string& name, uint16_t mcPort,
                           RegisterAckCallback cb);

    /** 注销房间 */
    bool deregister();

    /** 断开连接（不会触发自动重连） */
    void disconnect();

    /** 当前状态 */
    ControlState state() const { return _state.load(); }

    /** 最近一次注册成功的房间 ID（0 = 没注册） */
    uint32_t roomId() const { return _roomId; }

    /** 发送控制帧 */
    bool sendFrame(const std::vector<uint8_t>& f);

    void setOnStateChange(StateChangeCallback cb) { _onStateChange = std::move(cb); }
    void setLogCallback(std::function<void(const std::string&)> cb) { _logCb = std::move(cb); }
    void setOnFrame(ControlFrameCallback cb) { _onFrame = std::move(cb); }

    /** 设置调度器（心跳和重连定时器依赖它，不设置就没有心跳和自动重连） */
    void setScheduler(Scheduler* s) { _scheduler = s; }

private:
    void setState(ControlState s);
    void startHeartbeat();
    void stopHeartbeat();
    /** 取消 TLS 握手超时定时器 */
    void cancelHandshakeTimer();

    /** TLS 握手完成 */
    void onChannelReady();
    /** 通道关闭（err: 0 = 正常） */
    void onChannelClosed(int err);
    /** 收到一帧 */
    void onChannelFrame(protocol::FrameType t, const uint8_t* d, uint32_t len);

    /** 发 REGISTER 帧；reclaimRoomId != 0 表示重连后认领已有房间 */
    bool sendRegisterFrame(uint32_t reclaimRoomId);

    /** 取出并调用待处理的注册回调 */
    void fireRegisterCallback(bool ok, uint32_t roomId, uint16_t port,
                              const std::string& err);

    /** 排一次重连 */
    void tryReconnect();

    /** 当前状态 */
    std::atomic<ControlState> _state{ControlState::Disconnected};
    /** 底层 TLS 通道 */
    std::shared_ptr<TlsChannel> _channel;
    /** TransportCore */
    TransportCore* _transport = nullptr;

    /** 中继地址 / PSK */
    std::string _relayHost;
    uint16_t _relayPort = 0;
    std::string _psk;
    std::string _pskIdentity;

    /** 当前房间 */
    uint32_t _roomId = 0;
    /** 上次注册的房间名和 MC 端口（重连后重注册用） */
    std::string _lastRoomName;
    uint16_t _lastLocalMcPort = 0;
    /** 重连后需要认领原房间 */
    std::atomic<bool> _needReclaim{false};

    /** 重连次数 */
    uint32_t _reconnectAttempts = 0;
    /** 最近一次收到 HEARTBEAT_ACK 的时间（毫秒） */
    std::atomic<int64_t> _lastAckMs{0};

    /** 调度器与定时器 */
    Scheduler* _scheduler = nullptr;
    std::atomic<uint64_t> _heartbeatTimerId{0};
    std::atomic<uint64_t> _reconnectTimerId{0};
    std::atomic<uint64_t> _handshakeTimerId{0};
    /** 对象存活标记：定时器回调捕获它，析构后不再碰 this */
    std::shared_ptr<std::atomic<bool>> _alive = std::make_shared<std::atomic<bool>>(true);

    static constexpr uint32_t kMaxReconnectAttempts = 5;
    static constexpr uint32_t kReconnectDelayMs     = 3000;
    static constexpr uint32_t kHeartbeatIntervalMs  = 25000;
    static constexpr uint32_t kHeartbeatTimeoutMs   = 75000;
    static constexpr uint32_t kRegisterTimeoutMs    = 5000;
    /** TCP 非阻塞 connect 超时（ms） */
    static constexpr uint32_t kConnectTimeoutMs     = 3000;
    /** TLS 握手超时（ms） */
    static constexpr uint32_t kHandshakeTimeoutMs   = 4000;

    /** 回调 */
    StateChangeCallback _onStateChange;
    std::function<void(const std::string&)> _logCb;
    ControlFrameCallback _onFrame;

    /** 待处理的注册回调 */
    RegisterAckCallback _pendingRegisterCb;
    uint64_t _registerTimeoutId = 0;
    mutable std::mutex _registerCbMutex;
};

}
