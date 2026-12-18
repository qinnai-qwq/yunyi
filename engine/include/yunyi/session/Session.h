/**
 * @file Session.h
 * @brief 网络会话 —— 对应一条 TCP 连接
 *
 * 不关心业务，只知道收发数据，通过回调把数据/事件通知上层。
 *
 * 生命周期（std::shared_ptr 管理）:
 *   1. auto s = std::shared_ptr<Session>(new Session(sock, transport))
 *   2. 设置回调 setOnData / setOnClose
 *   3. s->start() 开始异步接收
 *   4. 连接断开或调用 close() 时，_onClose 回调恰好触发一次
 *
 * @note 在途的 recv/send 会把 Session 的 shared_ptr 一起持有，
 *       所以哪怕外部引用全部释放，最后一次 I/O 完成前对象也不会析构。
 *       反过来，析构时不可能还有在途 I/O。
 */
#pragma once
#include "yunyi/eventloop/TransportCore.h"
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
namespace yunyi {

/**
 * @brief 数据接收回调
 * @param sock 数据来源 socket
 * @param data 数据指针（仅在回调期间有效）
 * @param len 数据长度（字节）
 */
using SessionDataCallback = std::function<void(SOCKET, const char*, size_t)>;

/**
 * @brief 连接关闭回调
 * @param sock 已关闭的 socket
 * @param err 关闭原因，0 = 双方正常关闭
 *
 * 保证只调用一次。回调返回后 Session 可能已被销毁。
 */
using SessionCloseCallback = std::function<void(SOCKET, int)>;

/**
 * @class Session
 * @brief TCP 会话
 *
 * 封装单条 TCP 连接的异步收发。通过 TransportCore 投递 IOCP 请求，
 * 数据到达时回调 _onData，连接断开时回调 _onClose。
 */
class Session : public std::enable_shared_from_this<Session> {
public:
    /**
     * @brief 构造会话
     * @param sock 已连接的 TCP socket
     * @param transport TransportCore 实例指针
     * @pre sock 必须是有效的已连接 socket
     * @pre transport 必须在 Session 生命周期内保持有效
     * @note 必须用 std::shared_ptr 持有（start()/send() 依赖 shared_from_this）
     */
    Session(SOCKET sock, TransportCore* transport);

    /**
     * @brief 析构时兜底关闭 socket（此时不可能有在途 I/O）
     */
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    /**
     * @brief 开始异步接收数据
     *
     * 投递第一个 WSARecv 请求，后续在接收完成回调里循环投递。
     * 必须在设置回调后调用。
     */
    void start();

    /**
     * @brief 异步发送数据
     *
     * 数据先按 16 KiB 切片进写队列，同一时刻只有一个 WSASend 在途，
     * 保证先后顺序；队列空闲时立即发出，不人为加延迟。
     * 队列超过 1 MiB 说明对端读不动了，直接返回 false（调用方应断开）。
     *
     * @param data 数据指针（内部立即拷贝，不要求调用方保活）
     * @param len 数据长度
     * @return true 已入队；false 连接已断 / 队列超限 / 投递失败
     */
    bool send(const char* data, size_t len);

    /** 当前排队等待发送的字节数（诊断用） */
    size_t queuedBytes() const;

    /**
     * @brief 暂停读取（TCP 反压）
     *
     * 当前这次 recv 完成后不再投递下一次，上层的 TCP 发送窗口自然收窄。
     * 用于限速队列积压时给源端踩刹车。幂等。
     */
    void pauseRead();

    /** 恢复读取（幂等） */
    void resumeRead();

    /**
     * @brief 按传输层上限切片发送（不需要 Session 对象时用，比如发给本地 MC）
     * @param transport TransportCore 实例
     * @param sock 目标 socket
     * @param data 数据指针
     * @param len 数据长度
     * @param onSend 每个分片的发送完成回调（可为空）
     * @return true 全部分片投递成功
     */
    static bool sendChunked(TransportCore* transport, SOCKET sock,
                            const char* data, size_t len,
                            OnSendCallback onSend = {});

    /**
     * @brief 主动关闭连接（幂等）
     *
     * 会立刻触发一次 _onClose 回调。在途 I/O 的完成回调随后到达时
     * 只会静默返回，不会重复通知。
     */
    void close();

    /** 设置数据接收回调 */
    void setOnData(SessionDataCallback cb) { _onData = std::move(cb); }
    /** 设置连接关闭回调（保证只触发一次） */
    void setOnClose(SessionCloseCallback cb) { _onClose = std::move(cb); }

    /** 获取关联的 socket（关闭后返回 INVALID_SOCKET） */
    SOCKET socket() const { return _sock; }
    /** 是否处于连接状态 */
    bool isConnected() const { return _connected.load(); }
    /** 获取关联的 TransportCore */
    TransportCore* transport() const { return _transport; }

    /** 获取对端 IP 地址 */
    std::string peerAddr() const;
    /** 获取对端端口 */
    uint16_t peerPort() const;

protected:
    /** 关联的 socket */
    SOCKET _sock = INVALID_SOCKET;
    /** 关联的 TransportCore */
    TransportCore* _transport = nullptr;
    /** 连接状态 */
    std::atomic<bool> _connected{true};
    /** 是否暂停读取 */
    std::atomic<bool> _readPaused{false};
    /** 是否已有一次 WSARecv 在途（防止 pauseRead/resumeRead 并发重复投递） */
    std::atomic<bool> _readInFlight{false};
    /** 数据回调 */
    SessionDataCallback _onData;
    /** 关闭回调 */
    SessionCloseCallback _onClose;

    /** 写队列：一次只允许一个 WSASend 在途 */
    mutable std::mutex _writeMutex;
    std::deque<std::vector<uint8_t>> _writeQueue;
    size_t _queuedBytes = 0;
    bool _writeInFlight = false;
    /** 排队上限，超了说明对端读不动了 */
    static constexpr size_t kMaxQueuedBytes = 1024 * 1024;

    /** 投递下一次接收 */
    void doRead();

    /** 发送完成：解锁后继续投递下一块 */
    void onSendDone(SOCKET sock, int err);

    /** 投递下一块（调用时必须持有 _writeMutex） */
    bool flushWritesLocked();

    /** 接收完成（err != 0 或 len == 0 视为连接结束） */
    void onRecvDone(SOCKET sock, const char* data, size_t len, int err);

    /** 收尾：关闭 socket 并触发一次 _onClose */
    void notifyClosed(int err);
};

}
