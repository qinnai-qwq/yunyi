/**
 * @file TlsChannel.h
 * @brief TLS 通道 —— 一条 TCP 连接上的 TLS-PSK 握手、加解密与可选的控制帧解析
 *
 * 控制连接和数据隧道都走这里，取代原先散在四处的「握手 / 解密 / 解帧」循环：
 *   - ControlChannel（房主 → 中继的控制连接）
 *   - RelayServer::onControlAccepted（中继接受控制连接）
 *   - RelayServer::onTunnelAccepted（中继接受数据隧道）
 *   - HostAgent OPEN_STREAM（房主建数据隧道）
 *
 * 用法:
 *   1. auto ch = TlsChannel::create(sock, transport, psk, identity, role)
 *   2. ch->setFrameHandler(...) 或 ch->setBytesHandler(...)
 *   3. ch->setReadyHandler(...) / ch->setCloseHandler(...)
 *   4. ch->start()
 *   5. ch->send(data, len) / ch->sendFrame(frame)
 *
 * @note 所有回调都在 IOCP 工作线程里执行。
 *       回调里不要持有 TlsChannel 的 shared_ptr（会和 Session 的引用环成死锁），
 *       需要时用 weak_from_this()。
 */
#pragma once
#include "yunyi/protocol/FrameCodec.h"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#endif
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace yunyi {

class Session;
class TransportCore;
class TlsPskContext;

/** TLS 通道角色 */
enum class TlsChannelRole {
    Client,   /**< 主动连接方（先发 ClientHello） */
    Server    /**< 被动接受方 */
};

/**
 * @class TlsChannel
 * @brief TLS-PSK 通道
 */
class TlsChannel : public std::enable_shared_from_this<TlsChannel> {
public:
    /** 握手完成 */
    using ReadyHandler = std::function<void()>;
    /** 解密后的原始字节流（数据隧道用） */
    using BytesHandler = std::function<void(const char* data, size_t len)>;
    /** 解出的完整控制帧（控制连接用） */
    using FrameHandler = std::function<void(protocol::FrameType, const uint8_t*, uint32_t)>;
    /** 通道关闭（err: 0 = 正常关闭） */
    using CloseHandler = std::function<void(int err)>;

    /**
     * @brief 创建通道
     * @param sock 已连接的 TCP socket（所有权转移给通道）
     * @param transport 所属传输层
     * @param psk 预共享密钥
     * @param identity PSK 身份标识
     * @param role 客户端 / 服务端
     * @return 成功返回通道，TLS 初始化失败返回 nullptr（socket 已被接管关闭）
     */
    static std::shared_ptr<TlsChannel> create(SOCKET sock, TransportCore* transport,
                                              const std::string& psk,
                                              const std::string& identity,
                                              TlsChannelRole role);

    ~TlsChannel();

    TlsChannel(const TlsChannel&) = delete;
    TlsChannel& operator=(const TlsChannel&) = delete;

    void setReadyHandler(ReadyHandler h) { _onReady = std::move(h); }
    void setBytesHandler(BytesHandler h) { _onBytes = std::move(h); }
    void setFrameHandler(FrameHandler h) { _onFrame = std::move(h); }
    void setCloseHandler(CloseHandler h) { _onClose = std::move(h); }

    /**
     * @brief 开始收发（客户端会先发出 ClientHello）
     * @return true 成功投递
     */
    bool start();

    /**
     * @brief 加密后发送
     * @note 内部串行化：多线程并发调用时 TLS 记录不会交错
     * @return false 表示未就绪 / 加密失败 / 发送失败
     */
    bool send(const char* data, size_t len);

    /** 发送一个控制帧（等同 send，只是语义更清楚） */
    bool sendFrame(const std::vector<uint8_t>& frame) {
        return send(reinterpret_cast<const char*>(frame.data()), frame.size());
    }

    /** 握手是否完成 */
    bool isReady() const { return _ready.load(std::memory_order_acquire); }

    /** 底层写队列积压字节数（用于给上游做反压） */
    size_t queuedBytes() const;

    /** 暂停 / 恢复读取（TCP 反压，透传给底层 Session） */
    void pauseRead();
    void resumeRead();

    /** 主动关闭（幂等） */
    void close();

    /** 底层 socket（已关闭时返回 INVALID_SOCKET） */
    SOCKET socket() const;

    /** 对端地址字符串（IP:端口） */
    std::string peerAddress() const;

private:
    TlsChannel(std::shared_ptr<Session> session, std::unique_ptr<TlsPskContext> tls);

    /** 收到原始字节（握手阶段或密文） */
    void handleRaw(const char* data, size_t len);

    /** 握手推进 */
    void handshakeStep(const char* data, size_t len);

    /** 喂入已解密的明文 */
    void feedPlaintext(const char* data, size_t len);

    /** 解控制帧（帧模式下使用） */
    void parseFrames();

    /** 握手完成回调 */
    void markReady();

    /** 出错收尾（只执行一次） */
    void fail(int err);

    std::shared_ptr<Session> _session;
    std::unique_ptr<TlsPskContext> _tls;
    std::mutex _sendMutex;

    std::atomic<bool> _ready{false};
    std::atomic<bool> _closed{false};

    /** 控制帧粘包缓冲（仅设置了 FrameHandler 时使用） */
    std::vector<uint8_t> _frameBuf;

    ReadyHandler _onReady;
    BytesHandler _onBytes;
    FrameHandler _onFrame;
    CloseHandler _onClose;
};

}
