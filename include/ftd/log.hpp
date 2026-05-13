// log.hpp — Minimal level-filtered logger writing to stderr.
//
// Verbosity is process-global. Use set_verbose(true) in main() under -v.
// Output format: "[HH:MM:SS] LEVEL  <message>"

#pragma once

#include <chrono>
#include <ctime>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

namespace ftd::log {

enum class Level { Debug, Info, Warn, Error };

void set_verbose(bool on) noexcept;
[[nodiscard]] bool verbose() noexcept;

namespace detail {
inline std::mutex& sink_mutex() noexcept {
    static std::mutex m;
    return m;
}

inline std::string_view level_tag(Level l) noexcept {
    switch (l) {
        case Level::Debug: return "DEBUG";
        case Level::Info:  return "INFO ";
        case Level::Warn:  return "WARN ";
        case Level::Error: return "ERROR";
    }
    return "?    ";
}

inline std::string timestamp() {
    const auto now = std::chrono::system_clock::now();
    const auto t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return fmt::format("{:02}:{:02}:{:02}", tm.tm_hour, tm.tm_min, tm.tm_sec);
}

inline void emit(Level l, std::string_view msg) {
    if (l == Level::Debug && !verbose()) return;
    std::lock_guard lk{sink_mutex()};
    std::cerr << fmt::format("[{}] {} {}\n", timestamp(), level_tag(l), msg);
}
}  // namespace detail

template <typename... Args>
void debug(fmt::format_string<Args...> fmt, Args&&... args) {
    if (!verbose()) return;
    detail::emit(Level::Debug, fmt::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void info(fmt::format_string<Args...> fmt, Args&&... args) {
    detail::emit(Level::Info, fmt::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void warn(fmt::format_string<Args...> fmt, Args&&... args) {
    detail::emit(Level::Warn, fmt::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void error(fmt::format_string<Args...> fmt, Args&&... args) {
    detail::emit(Level::Error, fmt::format(fmt, std::forward<Args>(args)...));
}

}  // namespace ftd::log
