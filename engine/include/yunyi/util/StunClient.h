/**
 * @file StunClient.h
 * @brief STUN 客户端 —— 获取本机公网 UDP 映射端点（NAT 打洞候选）
 *
 * 实现 RFC 8489 最小子集（Binding 请求/响应 + XOR-MAPPED-ADDRESS）：
 *   1. 向 STUN 服务器发 UDP Binding 请求
 *   2. 服务器回显"观察到的源地址"（XOR-MAPPED-ADDRESS）
 *   3. 解析出本机的公网映射 (ip:port)，作为 NAT 打洞候选端点
 *
 * 同步阻塞实现（带超时），用于打洞前的候选收集阶段。
 */
#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#endif
#include <cstdint>
#include <string>

namespace yunyi {

class StunClient {
public:
    /**
     * @brief 同步 STUN 查询，获取本机公网映射端点
     * @param serverHost STUN 服务器主机名或 IP（如 mc.qinnai.xyz）
     * @param serverPort STUN 服务器端口
     * @param[out] mappedIp   公网映射 IP
     * @param[out] mappedPort 公网映射端口
     * @param timeoutMs 超时（ms），默认 3000
     * @return true 成功获取映射
     * @note 阻塞调用。服务器需支持 STUN Binding 响应。
     */
    static bool query(const char* serverHost, uint16_t serverPort,
                      std::string& mappedIp, uint16_t& mappedPort,
                      uint32_t timeoutMs = 3000);

    /**
     * @brief 用已有 UDP socket 做 STUN 查询
     *
     * STUN 返回的映射端点必须是“真正用来打洞的那个 socket”的 NAT 映射；
     * 用临时 socket 查询得到的是临时端口的映射，对端打洞包根本到不了。
     * 所以打洞路径必须调用这个版本，复用 _udpSock。
     */
    static bool queryViaSocket(SOCKET sock, const char* serverHost,
                               uint16_t serverPort,
                               std::string& mappedIp, uint16_t& mappedPort,
                               uint32_t timeoutMs = 3000);
};

} // namespace yunyi
