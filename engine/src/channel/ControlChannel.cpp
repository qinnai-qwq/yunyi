/**
 * @file ControlChannel.cpp
 * @brief 控制连接状态机实现
 */
#include "yunyi/channel/ControlChannel.h"
#include "yunyi/channel/TlsChannel.h"
#include "yunyi/engine/Scheduler.h"
#include "yunyi/eventloop/TransportCore.h"
#include "yunyi/log/Logger.h"
#include "yunyi/net/NetUtil.h"

#include <chrono>

// Windows 头文件把 ERROR 定义成 0，会把 FrameType::ERROR 拆坏
#ifdef ERROR
#undef ERROR
#endif

namespace yunyi {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

/** 带超时的非阻塞 connect：成功返回 true（结束后恢复阻塞模式） */
bool connectWithTimeout(SOCKET sock, const sockaddr* addr, int addrLen, int timeoutMs) {
    u_long nonBlocking = 1;
    if (ioctlsocket(sock, FIONBIO, &nonBlocking) == SOCKET_ERROR) return false;

    if (::connect(sock, addr, addrLen) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) return false;

        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
        int sel = ::select(0, nullptr, &wfds, nullptr, &tv);
        if (sel <= 0) return false;  // 超时或 select 失败

        int soErr = 0;
        int optLen = sizeof(soErr);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR,
                reinterpret_cast<char*>(&soErr), &optLen) == SOCKET_ERROR) {
            return false;
        }
        if (soErr != 0) return false;
    }

    // 恢复阻塞模式
    nonBlocking = 0;
    ioctlsocket(sock, FIONBIO, &nonBlocking);
    return true;
}

}

ControlChannel::ControlChannel() = default;

ControlChannel::~ControlChannel() {
    if (_alive) _alive->store(false, std::memory_order_release);
    disconnect();
}

bool ControlChannel::connect(
    const std::string& relayHost, uint16_t relayPort,
    const std::string& psk, const std::string& pskIdentity,
    TransportCore* transport) {
    auto s = _state.load();
    if (s != ControlState::Disconnected && s != ControlState::Reconnecting) {
        CC_LOG("CC:connect rejected state=" + std::to_string(static_cast<int>(s)));
        return false;
    }

    _relayHost   = relayHost;
    _relayPort   = relayPort;
    _psk         = psk;
    _pskIdentity = pskIdentity;
    _transport   = transport;

    setState(ControlState::Connecting);

    // 建 TCP 连接
    SOCKET sock = NetUtil::createSocket(relayHost);
    if (sock == INVALID_SOCKET) {
        CC_LOG("CC:socket create failed");
        setState(ControlState::Disconnected);
        return false;
    }

    sockaddr_storage remote{};
    int remoteLen = NetUtil::fillAddr(relayHost.c_str(), relayPort, remote);
    if (remoteLen == 0 ||
        !connectWithTimeout(sock, reinterpret_cast<sockaddr*>(&remote), remoteLen,
                            static_cast<int>(kConnectTimeoutMs))) {
        CC_LOG("CC:TCP connect failed");
        ::closesocket(sock);
        setState(ControlState::Disconnected);
        return false;
    }

    if (!_transport->bindSocket(sock)) {
        CC_LOG("CC:bindToIocp failed");
        ::closesocket(sock);
        setState(ControlState::Disconnected);
        return false;
    }

    CC_LOG("CC:TCP connected, starting TLS");

    _channel = TlsChannel::create(sock, _transport, psk, pskIdentity,
                                  TlsChannelRole::Client);
    if (!_channel) {
        setState(ControlState::Disconnected);
        return false;
    }

    _channel->setReadyHandler([this]() { onChannelReady(); });
    _channel->setFrameHandler(
        [this](protocol::FrameType t, const uint8_t* d, uint32_t l) {
            onChannelFrame(t, d, l);
        });
    _channel->setCloseHandler([this](int err) { onChannelClosed(err); });
    _channel->start();

    // 握手超时：到点仍是 Connecting 就关通道，走 onChannelClosed 统一清理
    if (_state.load() == ControlState::Connecting && _scheduler) {
        auto alive = _alive;
        uint64_t tid = _scheduler->addTimer(kHandshakeTimeoutMs, [this, alive]() {
            if (!alive->load(std::memory_order_acquire)) return;
            _handshakeTimerId.store(0);
            if (_state.load() == ControlState::Connecting) {
                CC_LOG("CC:TLS handshake timeout");
                if (_channel) _channel->close();
            }
        }, false);
        _handshakeTimerId.store(tid);
    }

    return true;
}

void ControlChannel::onChannelReady() {
    CC_LOG("CC:Handshake complete");
    cancelHandshakeTimer();
    _lastAckMs.store(nowMs());
    _reconnectAttempts = 0;

    if (_state.load() == ControlState::Connecting) {
        setState(ControlState::Active);
    }

    // 重连成功：带原 roomId 重新注册，把房间认领回来
    if (_needReclaim.exchange(false) && _roomId != 0) {
        CC_LOG("CC:Reclaiming room " + std::to_string(_roomId));
        setState(ControlState::Registering);
        sendRegisterFrame(_roomId);
    }
}

void ControlChannel::onChannelClosed(int err) {
    CC_LOG("CC:session closed err=" + std::to_string(err));
    cancelHandshakeTimer();
    stopHeartbeat();

    if (_state.load() == ControlState::Closed ||
        _state.load() == ControlState::Disconnected) {
        return;  // 用户主动断开，不重连
    }

    // 注册到一半连接断了：立刻让等待方失败，别拖到 5 秒超时
    if (_state.load() == ControlState::Registering) {
        {
            std::lock_guard<std::mutex> lock(_registerCbMutex);
            if (_scheduler && _registerTimeoutId != 0) {
                _scheduler->cancelTimer(_registerTimeoutId);
                _registerTimeoutId = 0;
            }
        }
        fireRegisterCallback(false, 0, 0, "connection closed");
    }

    // 只有成功注册过房间（含重连中）才自动重连；
    // 首次连接失败/握手超时直接回 Disconnected，不再空转重试
    if (_roomId != 0) {
        _needReclaim.store(true);
        tryReconnect();
    } else {
        setState(ControlState::Disconnected);
    }
}

void ControlChannel::onChannelFrame(
    protocol::FrameType type, const uint8_t* data, uint32_t len) {
    if (type == protocol::FrameType::HEARTBEAT_ACK) {
        _lastAckMs.store(nowMs());
    }

    // 中继明确通知房间已关闭/删除
    if (type == protocol::FrameType::ROOM_CLOSED) {
        uint32_t closedId = 0;
        if (!protocol::FrameCodec::decodeRoomClosedPayload(data, len, closedId)) {
            CC_LOG("CC:ROOM_CLOSED 负载非法，忽略");
        } else if (closedId != 0 && closedId == _roomId) {
            CC_LOG("CC:房间已被中继关闭 #" + std::to_string(closedId));
            _roomId = 0;
            _needReclaim.store(false);
        }
    }

    // 中继拒绝了注册（比如空房名/重连回来时房间已经过期）：
    // 立刻取消超时定时器并把错误交给等待方，不要拖到 5 秒超时
    if (type == protocol::FrameType::ERROR &&
        _state.load() == ControlState::Registering) {
        protocol::ErrorPayload ep;
        if (!protocol::FrameCodec::decodeErrorPayload(data, len, ep)) {
            CC_LOG("CC:ERROR 负载非法，忽略");
        } else {
            std::string msg = protocol::errorCodeToString(ep.code);
            if (!ep.message.empty()) msg += ": " + ep.message;
            CC_LOG("CC:注册被中继拒绝: " + msg);
            {
                std::lock_guard<std::mutex> lock(_registerCbMutex);
                if (_scheduler && _registerTimeoutId != 0) {
                    _scheduler->cancelTimer(_registerTimeoutId);
                    _registerTimeoutId = 0;
                }
            }
            if (ep.code == protocol::ErrorCode::ROOM_NOT_FOUND) {
                _roomId = 0;
                _needReclaim.store(false);
            }
            setState(ControlState::Active);
            fireRegisterCallback(false, 0, 0, msg);
        }
    }

    bool pendingAck = false;
    protocol::RegisterAckPayload ack{};
    if (type == protocol::FrameType::REGISTER_ACK &&
        _state.load() == ControlState::Registering) {
        if (!protocol::FrameCodec::decodeRegisterAckPayload(data, len, ack)) {
            CC_LOG("CC:REGISTER_ACK 负载非法");
            {
                std::lock_guard<std::mutex> lock(_registerCbMutex);
                if (_scheduler && _registerTimeoutId != 0) {
                    _scheduler->cancelTimer(_registerTimeoutId);
                    _registerTimeoutId = 0;
                }
            }
            setState(ControlState::Active);
            fireRegisterCallback(false, 0, 0, "invalid REGISTER_ACK");
            return;  // 不把坏帧转发给上层
        }
        _roomId = ack.roomId;
        setState(ControlState::Active);
        _lastAckMs.store(nowMs());
        startHeartbeat();

        {
            std::lock_guard<std::mutex> lock(_registerCbMutex);
            if (_scheduler && _registerTimeoutId != 0) {
                _scheduler->cancelTimer(_registerTimeoutId);
                _registerTimeoutId = 0;
            }
        }
        pendingAck = true;
    }

    if (_onFrame) {
        _onFrame(type, data, len);
    }

    // 先让上层处理完 REGISTER_ACK（比如房主端把房间写进列表），
    // 再唤醒等待注册结果的调用方，避免 HTTP 返回 201 后立刻拉列表却查不到房间
    if (pendingAck) {
        fireRegisterCallback(true, ack.roomId, ack.assignedPort, "");
    }
}

bool ControlChannel::sendFrame(const std::vector<uint8_t>& frame) {
    if (!_channel) { CC_LOG("SF:no_channel"); return false; }
    if (!_channel->isReady()) { CC_LOG("SF:no_hs"); return false; }
    bool ok = _channel->sendFrame(frame);
    if (!ok) CC_LOG("SF:send_fail");
    return ok;
}

bool ControlChannel::sendRegisterFrame(uint32_t reclaimRoomId) {
    protocol::RegisterPayload payload;
    payload.roomName    = _lastRoomName;
    payload.localMcPort = _lastLocalMcPort;
    payload.roomId      = reclaimRoomId;
    return sendFrame(protocol::FrameCodec::encodeRegister(payload));
}

bool ControlChannel::registerRoom(
    const std::string& roomName, uint16_t localMcPort) {
    if (_state.load() != ControlState::Active) return false;

    _lastRoomName    = roomName;
    _lastLocalMcPort = localMcPort;

    setState(ControlState::Registering);
    if (!sendRegisterFrame(0)) {
        setState(ControlState::Active);
        return false;
    }
    return true;
}

bool ControlChannel::registerRoomAsync(
    const std::string& roomName, uint16_t localMcPort,
    RegisterAckCallback cb) {
    if (_state.load() != ControlState::Active) {
        if (cb) cb(false, 0, 0, "not connected");
        return false;
    }
    if (!cb) return registerRoom(roomName, localMcPort);

    {
        std::lock_guard<std::mutex> lock(_registerCbMutex);
        _pendingRegisterCb = std::move(cb);
    }

    if (_scheduler) {
        auto alive = _alive;
        uint64_t tid = _scheduler->addTimer(kRegisterTimeoutMs, [this, alive]() {
            if (!alive->load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lock(_registerCbMutex);
                _registerTimeoutId = 0;
            }
            if (_state.load() == ControlState::Registering) {
                setState(ControlState::Active);
            }
            fireRegisterCallback(false, 0, 0, "REGISTER_ACK timeout");
        }, false);
        std::lock_guard<std::mutex> lock(_registerCbMutex);
        _registerTimeoutId = tid;
    }

    bool sent = registerRoom(roomName, localMcPort);
    if (!sent) {
        std::lock_guard<std::mutex> lock(_registerCbMutex);
        if (_scheduler && _registerTimeoutId != 0) {
            _scheduler->cancelTimer(_registerTimeoutId);
            _registerTimeoutId = 0;
        }
        _pendingRegisterCb = nullptr;
    }
    return sent;
}

void ControlChannel::fireRegisterCallback(
    bool ok, uint32_t roomId, uint16_t port, const std::string& err) {
    RegisterAckCallback cb;
    {
        std::lock_guard<std::mutex> lock(_registerCbMutex);
        cb = std::move(_pendingRegisterCb);
        _pendingRegisterCb = nullptr;
    }
    if (cb) cb(ok, roomId, port, err);
}

bool ControlChannel::deregister() {
    return sendFrame(protocol::FrameCodec::encodeDeregister());
}

void ControlChannel::disconnect() {
    setState(ControlState::Closed);
    cancelHandshakeTimer();
    stopHeartbeat();

    if (_scheduler && _reconnectTimerId.load() != 0) {
        _scheduler->cancelTimer(_reconnectTimerId.exchange(0));
    }

    // 注册超时定时器也必须取消，否则通道销毁后 5 秒定时器回调会碰裸 this
    RegisterAckCallback pending;
    {
        std::lock_guard<std::mutex> lock(_registerCbMutex);
        if (_scheduler && _registerTimeoutId != 0) {
            _scheduler->cancelTimer(_registerTimeoutId);
            _registerTimeoutId = 0;
        }
        pending = std::move(_pendingRegisterCb);
        _pendingRegisterCb = nullptr;
    }

    if (_channel) {
        _channel->close();
        _channel.reset();
    }

    _reconnectAttempts = 0;
    _needReclaim.store(false);
    setState(ControlState::Disconnected);
    if (pending) pending(false, 0, 0, "disconnected");
}

void ControlChannel::setState(ControlState newState) {
    auto old = _state.exchange(newState);
    if (old != newState && _onStateChange) {
        _onStateChange(old, newState);
    }
}

void ControlChannel::startHeartbeat() {
    if (!_scheduler || _heartbeatTimerId.load() != 0) return;

    auto alive = _alive;
    _heartbeatTimerId.store(_scheduler->addTimer(
        kHeartbeatIntervalMs, [this, alive]() {
            if (!alive->load(std::memory_order_acquire)) return;
            if (_state.load() != ControlState::Active) return;

            int64_t since = nowMs() - _lastAckMs.load();
            if (since > static_cast<int64_t>(kHeartbeatTimeoutMs)) {
                CC_LOG("CC:心跳超时 " + std::to_string(since) + "ms，主动断开");
                // 关掉通道 → onChannelClosed → 自动重连
                if (_channel) _channel->close();
                return;
            }

            bool ok = sendFrame(protocol::FrameCodec::encodeHeartbeat());
            CC_LOG(ok ? "HB:ok" : "HB:FAIL");
        }, true));

    CC_LOG("[ControlChannel] Heartbeat started (" +
           std::to_string(kHeartbeatIntervalMs) + "ms)");
}

void ControlChannel::stopHeartbeat() {
    if (_scheduler && _heartbeatTimerId.load() != 0) {
        _scheduler->cancelTimer(_heartbeatTimerId.exchange(0));
    }
}

void ControlChannel::cancelHandshakeTimer() {
    if (_scheduler) {
        uint64_t tid = _handshakeTimerId.exchange(0);
        if (tid != 0) _scheduler->cancelTimer(tid);
    }
}

void ControlChannel::tryReconnect() {
    if (++_reconnectAttempts > kMaxReconnectAttempts) {
        CC_LOG("[ControlChannel] Max reconnect attempts reached");
        setState(ControlState::Disconnected);
        return;
    }

    CC_LOG(std::string("[ControlChannel] Reconnect attempt ")
           + std::to_string(_reconnectAttempts) + "/"
           + std::to_string(kMaxReconnectAttempts) + " in "
           + std::to_string(kReconnectDelayMs) + "ms");

    setState(ControlState::Reconnecting);

    if (!_scheduler) {
        setState(ControlState::Disconnected);
        return;
    }

    auto alive = _alive;
    _reconnectTimerId.store(_scheduler->addTimer(kReconnectDelayMs, [this, alive]() {
        if (!alive->load(std::memory_order_acquire)) return;
        _reconnectTimerId.store(0);
        if (_state.load() == ControlState::Closed) return;

        if (!connect(_relayHost, _relayPort, _psk, _pskIdentity, _transport)) {
            tryReconnect();
        }
        // 连上之后 onChannelReady 会带原 roomId 重新注册
    }, false));
}

} // namespace yunyi
