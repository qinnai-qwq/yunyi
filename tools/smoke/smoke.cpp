/**
 * @file smoke.cpp
 * @brief 云驿端到端冒烟测试 —— 假 MC echo + 真中继 + 真房主 + 裸 TCP 玩家
 *
 * 流程:
 *   1. 本进程在 127.0.0.1 起一个假 Minecraft 服务（收到什么回什么）
 *   2. 拉起真 云驿.exe --relay
 *   3. 拉起真 云驿.exe --host --no-auto-connect
 *   4. 通过房主 HTTP API 建房（顺带连上中继）
 *   5. 拿 assignedPort，裸 TCP 当玩家连进去
 *   6. 依次发送不同长度的数据，逐字节比对回显
 *
 * 用法:
 *   smoke.exe --exe <云驿.exe 路径> [--workdir <输出目录>] [--full] [--timeout <ms>]
 *
 *   --full      额外测试 16 KiB / 64 KiB / 65537 B / 2 MiB
 *   --timeout   单个用例的收发超时，默认 15000 ms
 *
 * 退出码: 0 = 全部通过，1 = 有用例失败，2 = 参数/环境错误。
 */
#include "third_party/httplib/httplib.h"
#include "third_party/nlohmann_json/json.hpp"
#include "yunyi/eventloop/TransportCore.h"
#include "yunyi/p2p/P2PCoordinator.h"
#include "yunyi/p2p/P2PTunnel.h"

#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void section(const char* title) {
    std::printf("\n== %s ==\n", title);
}

bool expect(bool cond, const std::string& what) {
    std::printf("  %s %s\n", cond ? "[ ok ]" : "[FAIL]", what.c_str());
    if (!cond) ++g_failures;
    return cond;
}

// ============================================================
//  子进程
// ============================================================

struct ChildProcess {
    HANDLE proc = nullptr;

    bool start(const std::string& exe, const std::string& args,
               const fs::path& workDir, const fs::path& logFile,
               const char* name) {
        std::error_code ec;
        fs::create_directories(workDir, ec);

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE log = CreateFileA(logFile.string().c_str(), GENERIC_WRITE,
                                 FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (log == INVALID_HANDLE_VALUE) {
            std::printf("  [FAIL] cannot open log %s\n", logFile.string().c_str());
            return false;
        }

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = log;
        si.hStdError = log;
        si.hStdInput = INVALID_HANDLE_VALUE;

        std::string cmd = "\"" + exe + "\" " + args;
        std::string cwd = workDir.string();

        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, cwd.c_str(),
                                 &si, &pi);
        CloseHandle(log);
        if (!ok) {
            std::printf("  [FAIL] %s: CreateProcess failed (err=%lu)\n",
                        name, GetLastError());
            return false;
        }
        CloseHandle(pi.hThread);
        proc = pi.hProcess;
        return true;
    }

    void stop() {
        if (!proc) return;
        TerminateProcess(proc, 0);
        WaitForSingleObject(proc, 5000);
        CloseHandle(proc);
        proc = nullptr;
    }
};

// ============================================================
//  端口
// ============================================================

bool portFree(uint16_t port) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;

    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);

    int r = ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    ::closesocket(s);
    return r == 0;
}

/** 找一段连续的 n 个空闲端口 */
std::vector<uint16_t> findFreeRun(int n, uint16_t from) {
    std::vector<uint16_t> run;
    for (int p = from; p <= 65000; ++p) {
        if (portFree(static_cast<uint16_t>(p))) {
            run.push_back(static_cast<uint16_t>(p));
            if (static_cast<int>(run.size()) == n) return run;
        } else {
            run.clear();
        }
    }
    return {};
}

// ============================================================
//  HTTP
// ============================================================

bool httpReady(const std::string& host, uint16_t port, int timeoutMs) {
    auto deadline = std::chrono::steady_clock::now()
                  + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        httplib::Client cli(host, port);
        cli.set_connection_timeout(1, 0);
        cli.set_read_timeout(1, 0);
        auto res = cli.Get("/api/v1/ping");
        if (res && res->status == 200) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

// ============================================================
//  假 Minecraft 服务：收到什么回什么
// ============================================================

class McEchoServer {
public:
    ~McEchoServer() { stop(); }

    bool start(uint16_t port) {
        _listen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (_listen == INVALID_SOCKET) return false;

        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (::bind(_listen, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == SOCKET_ERROR) {
            stop();
            return false;
        }
        if (::listen(_listen, SOMAXCONN) == SOCKET_ERROR) {
            stop();
            return false;
        }

        _running.store(true);
        SOCKET listenSock = _listen;
        _thread = std::thread([this, listenSock] {
            while (_running.load()) {
                fd_set rf;
                FD_ZERO(&rf);
                FD_SET(listenSock, &rf);
                timeval tv{0, 200000};
                int n = ::select(0, &rf, nullptr, nullptr, &tv);
                if (n <= 0) continue;

                SOCKET c = ::accept(listenSock, nullptr, nullptr);
                if (c == INVALID_SOCKET) continue;

                // 每条 MC 连接一个回显线程，连接断开自然退出
                std::thread([c] {
                    std::vector<char> buf(65536);
                    for (;;) {
                        int r = ::recv(c, buf.data(), static_cast<int>(buf.size()), 0);
                        if (r <= 0) break;
                        int off = 0;
                        bool broken = false;
                        while (off < r) {
                            int s = ::send(c, buf.data() + off, r - off, 0);
                            if (s <= 0) { broken = true; break; }
                            off += s;
                        }
                        if (broken) break;
                    }
                    ::closesocket(c);
                }).detach();
            }
        });
        return true;
    }

    void stop() {
        _running.store(false);
        if (_listen != INVALID_SOCKET) {
            ::closesocket(_listen);
            _listen = INVALID_SOCKET;
        }
        if (_thread.joinable()) _thread.join();
    }

private:
    SOCKET _listen = INVALID_SOCKET;
    std::atomic<bool> _running{false};
    std::thread _thread;
};

// ============================================================
//  裸 TCP 收发
// ============================================================

bool sendAll(SOCKET s, const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = ::send(s, reinterpret_cast<const char*>(data + off),
                       static_cast<int>(std::min<size_t>(len - off, 1 << 20)), 0);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

size_t recvUntil(SOCKET s, uint8_t* buf, size_t want, int timeoutMs) {
    size_t got = 0;
    auto deadline = std::chrono::steady_clock::now()
                  + std::chrono::milliseconds(timeoutMs);
    while (got < want) {
        if (std::chrono::steady_clock::now() >= deadline) break;

        int n = ::recv(s, reinterpret_cast<char*>(buf + got),
                       static_cast<int>(std::min<size_t>(want - got, 65536)), 0);
        if (n > 0) {
            got += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) break;  // 对端关闭
        if (WSAGetLastError() == WSAETIMEDOUT) continue;  // 回到循环检查 deadline
        break;
    }
    return got;
}

/** 隧道建立要几百毫秒；用 1 字节探针等到回显通了再开始正式用例 */
bool waitEchoReady(SOCKET s, int timeoutMs) {
    auto deadline = std::chrono::steady_clock::now()
                  + std::chrono::milliseconds(timeoutMs);
    const uint8_t probe = 0xA5;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!sendAll(s, &probe, 1)) return false;
        uint8_t r = 0;
        if (recvUntil(s, &r, 1, 500) == 1 && r == probe) return true;
    }
    return false;
}

bool exchange(SOCKET s, size_t size, int timeoutMs, const char* tag = "",
              long long* elapsedMsOut = nullptr) {
    std::vector<uint8_t> out(size);
    std::vector<uint8_t> in(size, 0);
    for (size_t i = 0; i < size; ++i) {
        out[i] = static_cast<uint8_t>((i * 31 + 7) & 0xFF);
    }

    auto t0 = std::chrono::steady_clock::now();

    std::atomic<bool> sent{false};
    std::thread sender([&] { sent.store(sendAll(s, out.data(), size)); });

    size_t got = recvUntil(s, in.data(), size, timeoutMs);
    sender.join();

    long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (elapsedMsOut) *elapsedMsOut = ms;

    bool sentOk = sent.load();
    bool lenOk  = (got == size);
    bool dataOk = lenOk && std::memcmp(in.data(), out.data(), size) == 0;

    std::printf("  %-10s %-9zu B  sent=%-3s  recv=%-9zu  %6lld ms  %s\n",
                tag, size, sentOk ? "yes" : "no", got,
                static_cast<long long>(ms),
                (sentOk && dataOk) ? "OK" : "MISMATCH");
    return sentOk && dataOk;
}

// ============================================================
//  日志
// ============================================================

void printTail(const fs::path& file, int lines) {
    std::ifstream in(file);
    if (!in) return;

    std::vector<std::string> ls;
    std::string l;
    while (std::getline(in, l)) {
        ls.push_back(l);
        if (static_cast<int>(ls.size()) > lines) ls.erase(ls.begin());
    }
    if (ls.empty()) return;

    std::printf("---- %s (last %zu lines) ----\n", file.string().c_str(), ls.size());
    for (auto& s : ls) std::printf("%s\n", s.c_str());
}

fs::path newestLog(const fs::path& dir) {
    std::error_code ec;
    fs::path best;
    fs::file_time_type bestTime{};
    for (auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().extension() != ".log") continue;
        auto t = fs::last_write_time(e.path(), ec);
        if (best.empty() || t > bestTime) {
            best = e.path();
            bestTime = t;
        }
    }
    return best;
}

/** 统计某个进程的线程数（诊断句柄增长用） */
DWORD threadCount(HANDLE proc) {
    if (!proc) return 0;
    DWORD pid = GetProcessId(proc);
    DWORD count = 0;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid) ++count;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return count;
}

// ============================================================
//  P2P 回退通道（玩家侧）
// ============================================================

/** 只为了让 P2PTunnel 能构造出来的桩，回退路径用不到协调服务 */
struct StubCoordinator : yunyi::P2PCoordinator {
    bool registerPeer(const std::string&, const std::string&, uint16_t) override {
        return false;
    }
    bool pollPeer(const std::string&, std::string&, uint16_t&) override {
        return false;
    }
    bool registerRelay(const std::string&, const std::string&, uint16_t) override {
        return false;
    }
    bool pollRelay(const std::string&, std::string&, uint16_t&) override {
        return false;
    }
};

// ============================================================
//  测试主体
// ============================================================

struct Smoke {
    std::string exePath;
    fs::path    outRoot;
    bool        full = false;
    int         timeoutMs = 15000;
    int         cycles = 100;

    uint16_t ctrlPort  = 0;
    uint16_t relayHttp = 0;
    uint16_t hostHttp  = 0;
    uint16_t mcPort    = 0;
    std::vector<uint16_t> poolPorts;

    std::string psk = "yunyi-smoke-test-key-32-bytes!!!";

    McEchoServer  mc;
    ChildProcess  relay;
    ChildProcess  host;
    std::unique_ptr<httplib::Client> relayCli;

    bool run() {
        if (!pickPorts()) return false;

        section("fake Minecraft server");
        if (!expect(mc.start(mcPort),
                    "echo server on 127.0.0.1:" + std::to_string(mcPort))) {
            return false;
        }

        section("relay");
        std::string relayArgs =
            "--relay --public-ip 127.0.0.1 --psk " + psk
            + " --control-port " + std::to_string(ctrlPort)
            + " --port-start " + std::to_string(poolPorts.front())
            + " --port-end " + std::to_string(poolPorts.back())
            + " --http-port " + std::to_string(relayHttp)
            + " --log-level 4";
        if (!expect(relay.start(exePath, relayArgs, outRoot / "relay",
                                outRoot / "relay" / "stdout.log", "relay"),
                    "relay process started")) {
            return false;
        }
        if (!expect(httpReady("127.0.0.1", relayHttp, 15000),
                    "relay HTTP API responding")) {
            return false;
        }

        section("host + room");
        std::string hostArgs =
            "--host --no-auto-connect --public-ip 127.0.0.1 --psk " + psk
            + " --control-port " + std::to_string(ctrlPort)
            + " --local-mc-port " + std::to_string(mcPort)
            + " --http-port " + std::to_string(hostHttp)
            + " --log-level 4";
        if (!expect(host.start(exePath, hostArgs, outRoot / "host",
                               outRoot / "host" / "stdout.log", "host"),
                    "host process started")) {
            return false;
        }
        if (!expect(httpReady("127.0.0.1", hostHttp, 15000),
                    "host HTTP API responding")) {
            return false;
        }

        uint16_t assignedPort = 0;
        if (!createRoom(assignedPort)) return false;
        if (!expect(assignedPort != 0,
                    "room assigned port = " + std::to_string(assignedPort))) {
            return false;
        }

        section("player connection");
        SOCKET player = connectPlayer(assignedPort);
        if (!expect(player != INVALID_SOCKET, "player socket created")) {
            return false;
        }

        if (!expect(waitEchoReady(player, 15000),
                    "tunnel established (1-byte echo)")) {
            ::closesocket(player);
            return false;
        }

        section("payload integrity");
        std::vector<size_t> sizes = {1, 17, 4096};
        if (full) {
            sizes.insert(sizes.end(),
                         {size_t(16384), size_t(65536), size_t(65537),
                          size_t(2) * 1024 * 1024});
        }
        long long bigMs = 0;
        for (size_t n : sizes) {
            long long ms = 0;
            if (!exchange(player, n, timeoutMs, "", &ms)) ++g_failures;
            if (n == 2u * 1024 * 1024) bigMs = ms;
        }

        // 中继默认每条通道限速 15 Mbps：2 MiB 请求 + 2 MiB 回显共 4 MiB，
        // 至少要 4 MiB / (15 Mbps) ≈ 2.2 秒。明显更快说明限速没生效
        if (full) {
            expect(bigMs >= 1500,
                   "2 MiB 往返被限速在 15 Mbps（耗时 " + std::to_string(bigMs) + " ms）");
        }

        // 关掉第一个玩家：中继应该检测到对端关闭并把隧道摘掉
        ::closesocket(player);
        if (!expect(waitTunnelsGone(10000),
                    "tunnel removed after player disconnect")) {
            // 清理失败也别把后面的用例全带崩，直接收尾
            return false;
        }

        section("two concurrent players");
        SOCKET p1 = connectPlayer(assignedPort);
        SOCKET p2 = connectPlayer(assignedPort);
        bool bothUp = expect(p1 != INVALID_SOCKET && p2 != INVALID_SOCKET,
                             "two player sockets connected");
        if (bothUp) {
            bool r1 = waitEchoReady(p1, 15000);
            bool r2 = waitEchoReady(p2, 15000);
            expect(r1 && r2, "both tunnels established");

            if (r1 && r2) {
                const size_t big = 2u * 1024 * 1024;
                bool ok1 = true, ok2 = true;
                std::thread t1([&] { ok1 = exchange(p1, big, timeoutMs, "player-1"); });
                std::thread t2([&] { ok2 = exchange(p2, big, timeoutMs, "player-2"); });
                t1.join();
                t2.join();
                if (!ok1) ++g_failures;
                if (!ok2) ++g_failures;
            }
        }
        if (p1 != INVALID_SOCKET) ::closesocket(p1);
        if (p2 != INVALID_SOCKET) ::closesocket(p2);

        // --full 模式下再跑一轮反复接入/断开，盯中继的句柄数是否稳定
        if (full) {
            if (cycles > 0) runCycles(assignedPort, cycles);
            runP2PRelayPipe(mcPort);
        }

        return g_failures == 0;
    }

    /** 读中继 /stats 里的 openSockets，-1 表示拿不到 */
    int relayOpenSockets() {
        if (!relayCli) {
            relayCli = std::make_unique<httplib::Client>("127.0.0.1", relayHttp);
            relayCli->set_connection_timeout(1, 0);
            relayCli->set_read_timeout(1, 0);
            relayCli->set_keep_alive(true);
        }
        auto res = relayCli->Get("/api/v1/stats");
        if (!res || res->status != 200) return -1;
        try {
            return json::parse(res->body).value("openSockets", -1);
        } catch (...) {
            return -1;
        }
    }

    /** 反复接入/断开，验证隧道和会话没有泄漏（看中继进程的句柄数） */
    void runCycles(uint16_t port, int cycles) {
        section("join/leave cycles");

        auto oneCycle = [this, port]() -> bool {
            SOCKET s = connectPlayer(port);
            if (s == INVALID_SOCKET) return false;
            bool ok = waitEchoReady(s, 5000);
            ::closesocket(s);
            if (!waitTunnelsGone(5000)) ok = false;
            return ok;
        };

        // 先热身 20 轮：线程池、连接缓存会在这段时间里涨到稳定值
        for (int i = 0; i < 20; ++i) oneCycle();

        DWORD before = 0, after = 0;
        GetProcessHandleCount(relay.proc, &before);
        // 房主会维持几条预热隧道，基线要在热身之后再取
        int socketsBefore = relayOpenSockets();

        int failed = 0;
        for (int i = 1; i <= cycles; ++i) {
            if (!oneCycle()) ++failed;
            if (i % 20 == 0) {
                DWORD rnow = 0, hnow = 0;
                GetProcessHandleCount(relay.proc, &rnow);
                GetProcessHandleCount(host.proc, &hnow);
                std::printf("  ... %d cycles, relay=%lu host=%lu handles "
                            "(sockets=%d, threads=%lu/%lu)\n",
                            i, rnow, hnow, relayOpenSockets(),
                            threadCount(relay.proc), threadCount(host.proc));
            }
        }

        GetProcessHandleCount(relay.proc, &after);
        std::printf("  relay handles: %lu -> %lu after %d cycles\n",
                    before, after, cycles);

        expect(failed == 0, "all join/leave cycles succeeded");
        // 句柄总数包含文件/线程/内核连接对象，本身有 ±10 上下的抖动；
        // 真正的每连接泄漏是每轮至少 +1（100 轮 +100 起），这个上限拦得住
        expect(after <= before + 40, "relay handle count stayed flat");
        expect(relayOpenSockets() <= socketsBefore + 1,
               "relay socket count stayed flat (" + std::to_string(socketsBefore)
               + " -> " + std::to_string(relayOpenSockets()) + ")");
    }

    /**
     * 玩家侧回退：本地监听端口 → 中继。
     * 这里把假 MC 服务直接当成"中继房间端口"来验管道本身能不能通。
     */
    void runP2PRelayPipe(uint16_t relayPort) {
        section("P2P fallback relay pipe (player side)");

        auto freePorts = findFreeRun(1, 45000);
        if (!expect(freePorts.size() == 1, "found a free local listen port")) return;
        uint16_t localPort = freePorts[0];

        // 回退路径不碰 TransportCore 的 I/O，构造一个不 init 的即可
        yunyi::TransportCore transport;
        StubCoordinator coord;
        yunyi::P2PTunnel tunnel;

        if (!expect(tunnel.init(&transport, &coord, "unused", 3478),
                    "P2PTunnel init")) {
            return;
        }
        if (!expect(tunnel.startRelayClient("127.0.0.1", relayPort, localPort),
                    "startRelayClient")) {
            return;
        }

        SOCKET s = connectPlayer(localPort);
        if (!expect(s != INVALID_SOCKET,
                    "connect to fallback local port " + std::to_string(localPort))) {
            tunnel.stop();
            return;
        }

        if (!exchange(s, 4096, 5000, "fallback-pipe")) ++g_failures;
        ::closesocket(s);
        tunnel.stop();
        expect(tunnel.state() == yunyi::P2PTunnel::State::Idle,
               "fallback pipe stopped cleanly");
    }

    /** 连上房间端口并设好收发超时 */
    SOCKET connectPlayer(uint16_t port) {
        SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return INVALID_SOCKET;

        DWORD rcvTimeout = 250;
        DWORD sndTimeout = 5000;
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<const char*>(&rcvTimeout), sizeof(rcvTimeout));
        ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO,
                     reinterpret_cast<const char*>(&sndTimeout), sizeof(sndTimeout));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

        if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::closesocket(s);
            return INVALID_SOCKET;
        }
        return s;
    }

    /** 轮询中继统计，等 activeTunnels 归零 */
    bool waitTunnelsGone(int timeoutMs) {
        // 复用同一条 HTTP 连接：每轮新建连接会把中继的句柄数也算进去
        if (!relayCli) {
            relayCli = std::make_unique<httplib::Client>("127.0.0.1", relayHttp);
            relayCli->set_connection_timeout(1, 0);
            relayCli->set_read_timeout(1, 0);
            relayCli->set_keep_alive(true);
        }

        auto deadline = std::chrono::steady_clock::now()
                      + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            auto res = relayCli->Get("/api/v1/stats");
            if (res && res->status == 200) {
                try {
                    auto j = json::parse(res->body);
                    if (j.value("activeTunnels", 1u) == 0) return true;
                } catch (...) {
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    }

    bool createRoom(uint16_t& assignedPort) {
        httplib::Client cli("127.0.0.1", hostHttp);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(30, 0);
        cli.set_write_timeout(10, 0);

        json body = {
            {"roomName",    "smoke"},
            {"localMcPort", mcPort},
            {"relayIp",     "127.0.0.1"},
            {"controlPort", ctrlPort},
        };

        auto res = cli.Post("/api/v1/rooms", body.dump(), "application/json");
        if (!expect(res && res->status == 201,
                    "room created (HTTP 201)")) {
            if (res) {
                std::printf("  body: %s\n", res->body.c_str());
            }
            return false;
        }

        try {
            assignedPort = static_cast<uint16_t>(
                json::parse(res->body).value("assignedPort", 0));
        } catch (...) {
            assignedPort = 0;
        }
        return true;
    }

    bool pickPorts() {
        poolPorts = findFreeRun(8, 41000);
        if (!expect(poolPorts.size() == 8,
                    "found 8 consecutive free ports for the room pool")) {
            return false;
        }
        auto extra = findFreeRun(4, static_cast<uint16_t>(poolPorts.back() + 1));
        if (!expect(extra.size() == 4,
                    "found free ports for control / HTTP / MC")) {
            return false;
        }
        ctrlPort  = extra[0];
        relayHttp = extra[1];
        hostHttp  = extra[2];
        mcPort    = extra[3];
        std::printf("  control=%u  pool=%u-%u  relayHttp=%u  hostHttp=%u  mc=%u\n",
                    ctrlPort, poolPorts.front(), poolPorts.back(),
                    relayHttp, hostHttp, mcPort);
        return true;
    }

    void dumpLogs() const {
        std::printf("\n---- diagnostics ----\n");
        printTail(outRoot / "relay" / "yunyi.log", 40);
        printTail(newestLog(outRoot / "relay" / "logs"), 40);
        printTail(outRoot / "host" / "yunyi.log", 40);
        printTail(newestLog(outRoot / "host" / "logs"), 40);
    }
};

} // namespace

int main(int argc, char** argv) {
    Smoke smoke;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--exe" && i + 1 < argc) {
            smoke.exePath = argv[++i];
        } else if (a == "--workdir" && i + 1 < argc) {
            smoke.outRoot = fs::absolute(argv[++i]);
        } else if (a == "--full") {
            smoke.full = true;
        } else if (a == "--timeout" && i + 1 < argc) {
            smoke.timeoutMs = std::stoi(argv[++i]);
        } else if (a == "--cycles" && i + 1 < argc) {
            smoke.cycles = std::stoi(argv[++i]);
        } else {
            std::printf("usage: smoke.exe --exe <yunyi.exe> "
                        "[--workdir <dir>] [--full] [--timeout <ms>]\n");
            return 2;
        }
    }

    if (smoke.exePath.empty() || !fs::exists(smoke.exePath)) {
        std::printf("smoke: --exe is required and must point to an existing file\n");
        return 2;
    }
    if (smoke.outRoot.empty()) smoke.outRoot = fs::absolute("out");

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::printf("smoke: WSAStartup failed\n");
        return 2;
    }

    bool ok = smoke.run();

    smoke.host.stop();
    smoke.relay.stop();
    smoke.mc.stop();

    if (!ok) smoke.dumpLogs();

    std::printf("\n%s (%d failure%s)\n",
                ok ? "SMOKE PASSED" : "SMOKE FAILED",
                g_failures, g_failures == 1 ? "" : "s");

    WSACleanup();
    return ok ? 0 : 1;
}
