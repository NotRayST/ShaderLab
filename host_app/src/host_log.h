#pragma once

#include <windows.h>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

#include "str_utils.h"

namespace host_log {

enum class Level {
    Info,
    Warn,
    Error
};

inline std::filesystem::path get_log_dir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::filesystem::path(buf) / L"ShaderLab" / L"logs";
    }
    n = GetTempPathW(MAX_PATH, buf);
    if (n > 0 && n < MAX_PATH) {
        return std::filesystem::path(buf) / L"ShaderLab" / L"logs";
    }
    return {};
}

inline std::filesystem::path get_log_path() {
    auto dir = get_log_dir();
    if (dir.empty()) return {};
    return dir / L"shaderlab.log";
}

inline std::filesystem::path get_config_dir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        auto dir = std::filesystem::path(buf) / L"ShaderLab";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir;
    }
    n = GetTempPathW(MAX_PATH, buf);
    if (n > 0 && n < MAX_PATH) {
        auto dir = std::filesystem::path(buf) / L"ShaderLab";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir;
    }
    return {};
}

inline void write(Level level, const char *tag, const std::string &msg) {
    static std::mutex s_mtx;
    std::lock_guard<std::mutex> lock(s_mtx);

    const char *lvl_str = "INFO";
    if (level == Level::Warn) lvl_str = "WARN";
    else if (level == Level::Error) lvl_str = "ERROR";

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char header[128] = {};
    std::snprintf(header, sizeof(header),
                  "[%04d-%02d-%02d %02d:%02d:%02d.%03d] [%s] [%s] ",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                  lvl_str, tag ? tag : "Host");

    std::string line = std::string(header) + msg + "\n";
    OutputDebugStringA(line.c_str());

    auto path = get_log_path();
    if (path.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (std::filesystem::exists(path, ec)) {
        auto sz = std::filesystem::file_size(path, ec);
        if (!ec && sz > 5ULL * 1024ULL * 1024ULL) {
            auto old_path = path;
            old_path += L".old";
            MoveFileExW(path.c_str(), old_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    std::ofstream out(path, std::ios::app | std::ios::binary);
    if (out.is_open()) {
        out.write(line.data(), static_cast<std::streamsize>(line.size()));
    }
}

inline void info(const char *tag, const std::string &msg) { write(Level::Info, tag, msg); }
inline void warn(const char *tag, const std::string &msg) { write(Level::Warn, tag, msg); }
inline void error(const char *tag, const std::string &msg) { write(Level::Error, tag, msg); }

inline void info_w(const char *tag, const std::wstring &msg) { write(Level::Info, tag, str_utils::wide_to_utf8(msg)); }
inline void warn_w(const char *tag, const std::wstring &msg) { write(Level::Warn, tag, str_utils::wide_to_utf8(msg)); }
inline void error_w(const char *tag, const std::wstring &msg) { write(Level::Error, tag, str_utils::wide_to_utf8(msg)); }

} // namespace host_log
