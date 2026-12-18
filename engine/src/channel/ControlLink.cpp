/**
 * @file ControlLink.cpp
 * @brief 控制连接句柄实现
 */
#include "yunyi/channel/ControlLink.h"
#include "yunyi/channel/TlsChannel.h"

namespace yunyi {

ControlLink::ControlLink(uint32_t id, std::shared_ptr<TlsChannel> channel,
                         std::string peerAddress)
    : _id(id)
    , _channel(std::move(channel))
    , _peer(std::move(peerAddress))
{}

bool ControlLink::sendFrame(const std::vector<uint8_t>& frame) {
    if (!_channel || !_channel->isReady()) return false;
    return _channel->sendFrame(frame);
}

} // namespace yunyi
