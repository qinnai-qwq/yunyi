/**
 * @file Logger.h
 * @brief 全局日志工具 —— 写入 .log 文件（线程安全，带时间戳）
 *
 * GUI（WebView2）无控制台，后台进程状态无法从 stdout 看到。
 * 统一用 CC_LOG 写入日志文件，便于定位问题。
 *
 * 用法（无需初始化，首次 CC_LOG 自动落到当前目录 yunyi.log）：
 *   CC_LOG("RelayServer: room created id=" + std::to_string(id));
 *
 * 需要指定路径时可显式调用：
 *   yunyi::Logger::instance().init(L"E:/yunyi/yunyi.log");
 */
#pragma once

#include <string>
#include <mutex>
#include <fstream>
#include <ctime>

namespace yunyi {

/**
 * 全局日志单例。
 * - 线程安全：log() 内部加锁
 * - 追加写文件，不覆盖历史
 * - 文件打不开时静默降级（不影响业务）
 */
class Logger {
public:
    static Logger& instance() {
        static Logger inst;
        return inst;
    }

    /** 覆盖默认日志文件路径（宽字符版本，Windows 用） */
    void init(const wchar_t* filePath) {
        std::lock_guard<std::mutex> lock(_mtx);
        if (_ofs.is_open()) _ofs.close();
        _ofs.open(filePath, std::ios::out | std::ios::app);
    }

    /** 覆盖默认日志文件路径（窄字符版本） */
    void init(const char* filePath) {
        std::lock_guard<std::mutex> lock(_mtx);
        if (_ofs.is_open()) _ofs.close();
        _ofs.open(filePath, std::ios::out | std::ios::app);
    }

    /** 设置日志级别: 0=off, 1=error, 2=warn, 3=info, 4=debug, 5=trace */
    void setLevel(int level) {
        std::lock_guard<std::mutex> lock(_mtx);
        _level = level < 0 ? 0 : (level > 5 ? 5 : level);
    }

    /**
     * 写入一条日志：`[YYYY-MM-DD HH:MM:SS] msg`
     * @param level 消息级别（1=error 2=warn 3=info 4=debug 5=trace），大于当前级别不写
     */
    void log(const std::string& msg, int level = 3) {
        std::lock_guard<std::mutex> lock(_mtx);
        if (_level <= 0 || level > _level) return;
        // 未显式 init 时自动落到当前目录的 yunyi.log
        if (!_ofs.is_open()) {
            _ofs.open(L"yunyi.log", std::ios::out | std::ios::app);
        }
        if (!_ofs.is_open()) return;

        char ts[32];
        std::time_t t = std::time(nullptr);
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
        _ofs << '[' << ts << "] " << msg << '\n';
        _ofs.flush();
    }

private:
    Logger() = default;
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    std::mutex _mtx;
    std::ofstream _ofs;
    int _level = 3;
};

} // namespace yunyi

/** 全局日志宏：写入 yunyi.log（默认 info 级别） */
#define CC_LOG(msg) ::yunyi::Logger::instance().log(msg, 3)
/** 错误级日志（--log-level 0 之外都会写） */
#define CC_LOG_ERR(msg) ::yunyi::Logger::instance().log(msg, 1)
/** 警告级日志（--log-level >= 2 才写） */
#define CC_LOG_WARN(msg) ::yunyi::Logger::instance().log(msg, 2)
/** 调试级日志（--log-level >= 4 才写） */
#define CC_LOG_DEBUG(msg) ::yunyi::Logger::instance().log(msg, 4)
