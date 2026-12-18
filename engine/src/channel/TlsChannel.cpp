/**
 * @file TlsChannel.cpp
 * @brief TLS 通道实现
 */
#include "yunyi/channel/TlsChannel.h"
#include "yunyi/eventloop/TransportCore.h"
#include "yunyi/log/Logger.h"
#include "yunyi/session/Session.h"
#include "yunyi/tls/TlsPskContext.h"

namespace yunyi {

std::shared_ptr<TlsChannel> TlsChannel::create(
    SOCKET sock, TransportCore* transport,
    const std::string& psk, const std::string& identity,
    TlsChannelRole role) {
    if (sock == INVALID_SOCKET || !transport) return nullptr;

    auto tls = std::make_unique<TlsPskContext>();
    if (!tls->init(psk, identity,
            role == TlsChannelRole::Client ? TlsRole::Client : TlsRole::Server)) {
        CC_LOG("TlsChannel: TLS init failed");
        ::closesocket(sock);
        return nullptr;
    }

    auto session = std::shared_ptr<Session>(new Session(sock, transport));
    return std::shared_ptr<TlsChannel>(
        new TlsChannel(std::move(session), std::move(tls)));
}

TlsChannel::TlsChannel(std::shared_ptr<Session> session,
                       std::unique_ptr<TlsPskContext> tls)
    : _session(std::move(session))
    , _tls(std::move(tls))
{}

TlsChannel::~TlsChannel() {
    // 析构时如果还没关闭，必须把底层 Session 关掉：Session 的在途 recv
    // 会持有自身 shared_ptr，不关 socket 会形成保活泄漏
    if (_session && !_closed.exchange(true)) {
        _session->close();
    }
}

bool TlsChannel::start() {
    if (!_session) return false;

    std::weak_ptr<TlsChannel> weak = weak_from_this();

    _session->setOnData([weak](SOCKET, const char* data, size_t len) {
        if (auto self = weak.lock()) {
            self->handleRaw(data, len);
        }
    });

    _session->setOnClose([weak](SOCKET, int err) {
        if (auto self = weak.lock()) {
            if (self->_closed.exchange(true)) return;
            if (self->_onClose) self->_onClose(err);
        }
    });

    _session->start();

    // 客户端先发 ClientHello
    if (_tls->isHandshakeDone()) {
        markReady();
    } else {
        // 服务端等对端先说话；客户端这里会产出 ClientHello
        handshakeStep(nullptr, 0);
    }

    return true;
}

void TlsChannel::handleRaw(const char* data, size_t len) {
    if (!isReady()) {
        handshakeStep(data, len);
        return;
    }

    std::vector<uint8_t> plaintext;
    if (!_tls->decrypt(reinterpret_cast<const uint8_t*>(data), len, plaintext)) {
        CC_LOG("TlsChannel: decrypt failed, len=" + std::to_string(len));
        fail(-1);
        return;
    }
    if (!plaintext.empty()) {
        feedPlaintext(reinterpret_cast<const char*>(plaintext.data()),
                      plaintext.size());
    }
}

void TlsChannel::handshakeStep(const char* data, size_t len) {
    std::vector<uint8_t> out;
    auto result = _tls->doHandshake(
        reinterpret_cast<const uint8_t*>(data), len, out);

    CC_LOG("TlsChannel: handshake in=" + std::to_string(len)
        + " out=" + std::to_string(out.size())
        + " result=" + std::to_string(static_cast<int>(result)));

    if (!out.empty() && _session) {
        _session->send(reinterpret_cast<const char*>(out.data()), out.size());
    }

    switch (result) {
    case TlsPskContext::HandshakeResult::Done: {
        markReady();
        // TLS 1.3 握手完成时 read BIO 里可能已经粘着应用数据，先排空解出来
        std::vector<uint8_t> pt;
        std::vector<uint8_t> tail;
        if (!_tls->drainPlaintext(pt, tail)) {
            CC_LOG("TlsChannel: drainPlaintext failed");
            fail(-1);
            return;
        }
        if (!tail.empty() && _session) {
            _session->send(reinterpret_cast<const char*>(tail.data()), tail.size());
        }
        if (!pt.empty()) {
            feedPlaintext(reinterpret_cast<const char*>(pt.data()), pt.size());
        }
        break;
    }
    case TlsPskContext::HandshakeResult::Failed:
        CC_LOG("TlsChannel: handshake failed");
        fail(-1);
        break;
    case TlsPskContext::HandshakeResult::NeedMoreData:
        break;
    }
}

void TlsChannel::markReady() {
    if (_ready.exchange(true)) return;
    if (_onReady) _onReady();
}

void TlsChannel::feedPlaintext(const char* data, size_t len) {
    if (_onBytes) {
        _onBytes(data, len);
        return;
    }
    if (_onFrame) {
        _frameBuf.insert(_frameBuf.end(), data, data + len);
        parseFrames();
    }
}

void TlsChannel::parseFrames() {
    while (_frameBuf.size() >= protocol::kHeaderSize) {
        // 处理器里可能把通道关了（比如 DEREGISTER），后面的帧不再处理
        if (_closed.load()) return;

        if (_frameBuf[0] != protocol::kMagic) {
            CC_LOG("TlsChannel: 非法帧头 magic=" + std::to_string(_frameBuf[0]));
            fail(-1);
            return;
        }

        protocol::FrameType type;
        uint8_t version = 0;
        uint32_t payloadLen = 0;
        if (!protocol::FrameCodec::decodeHeader(
                _frameBuf.data(), type, version, payloadLen)) {
            CC_LOG("TlsChannel: 帧头非法（负载长度超限）");
            fail(-1);
            return;
        }

        if (version != protocol::kVersion) {
            CC_LOG("TlsChannel: 协议版本不匹配 " + std::to_string(version));
            fail(-1);
            return;
        }

        size_t frameSize = protocol::kHeaderSize + payloadLen;
        if (_frameBuf.size() < frameSize) return;  // 等更多数据

        if (_onFrame) {
            _onFrame(type, _frameBuf.data() + protocol::kHeaderSize, payloadLen);
        }

        _frameBuf.erase(_frameBuf.begin(), _frameBuf.begin() + frameSize);
    }
}

bool TlsChannel::send(const char* data, size_t len) {
    if (!_session || !isReady() || !data || len == 0) return false;

    std::lock_guard<std::mutex> lock(_sendMutex);

    std::vector<uint8_t> encrypted;
    if (!_tls->encrypt(reinterpret_cast<const uint8_t*>(data), len, encrypted)) {
        CC_LOG("TlsChannel: encrypt failed, len=" + std::to_string(len));
        return false;
    }
    if (encrypted.empty()) return true;

    return _session->send(
        reinterpret_cast<const char*>(encrypted.data()), encrypted.size());
}

size_t TlsChannel::queuedBytes() const {
    return _session ? _session->queuedBytes() : 0;
}

void TlsChannel::pauseRead() {
    if (_session) _session->pauseRead();
}

void TlsChannel::resumeRead() {
    if (_session) _session->resumeRead();
}

void TlsChannel::close() {
    if (_closed.exchange(true)) return;
    if (_session) _session->close();
    if (_onClose) _onClose(0);
}

void TlsChannel::fail(int err) {
    if (_closed.exchange(true)) return;
    if (_session) _session->close();
    if (_onClose) _onClose(err);
}

SOCKET TlsChannel::socket() const {
    return _session ? _session->socket() : INVALID_SOCKET;
}

std::string TlsChannel::peerAddress() const {
    return _session ? _session->peerAddr() : std::string();
}

} // namespace yunyi
