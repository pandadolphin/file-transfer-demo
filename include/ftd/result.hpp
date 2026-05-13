// result.hpp — Lightweight Result<T, E> for the ftd codebase.
//
// Models success/failure on hot paths (wire protocol parsing, I/O) without
// exceptions. Picks T or ErrorCode at every call site, costing one tag byte
// plus the wider of the two members.
//
// This is intentionally smaller than std::expected (C++23). When the project
// moves to C++23, this header should be replaced by an alias to std::expected.

#pragma once

#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace ftd {

// Error categories used across the wire protocol and I/O layer. Each value
// has a stable, peer-facing string via to_wire_string() so the server can
// serialise these into MSG_ERROR payloads.
enum class ErrorCode {
    Ok = 0,
    PeerClosed,       // recv saw clean EOF
    Timeout,          // SO_RCVTIMEO or poll timeout fired
    Io,               // POSIX read/write error (errno is logged separately)
    Malformed,        // wire-level parse failure
    TooLarge,         // message exceeds MAX_MSG_SIZE
    BadFilename,      // failed validate_filename()
    NotFound,         // file does not exist on server
    ServerBusy,       // 32-connection cap reached
    Unexpected,       // unknown message type or programming error
};

[[nodiscard]] std::string_view to_wire_string(ErrorCode ec) noexcept;

// Result<T, ErrorCode>. Use ftd::ok(value) and ftd::err(code) at call sites.
template <typename T>
class [[nodiscard]] Result {
public:
    using value_type = T;
    using error_type = ErrorCode;

    Result(T value) noexcept(std::is_nothrow_move_constructible_v<T>)
        : data_(std::in_place_index<0>, std::move(value)) {}

    Result(ErrorCode err) noexcept : data_(std::in_place_index<1>, err) {}

    [[nodiscard]] bool has_value() const noexcept { return data_.index() == 0; }
    explicit operator bool() const noexcept { return has_value(); }

    T& value() & { return std::get<0>(data_); }
    const T& value() const& { return std::get<0>(data_); }
    T&& value() && { return std::get<0>(std::move(data_)); }

    T& operator*() & noexcept { return std::get<0>(data_); }
    const T& operator*() const& noexcept { return std::get<0>(data_); }
    T* operator->() noexcept { return std::get_if<0>(&data_); }
    const T* operator->() const noexcept { return std::get_if<0>(&data_); }

    [[nodiscard]] ErrorCode error() const noexcept {
        return has_value() ? ErrorCode::Ok : std::get<1>(data_);
    }

private:
    std::variant<T, ErrorCode> data_;
};

// Specialisation for Result<void> — useful for "did the operation succeed".
template <>
class [[nodiscard]] Result<void> {
public:
    using error_type = ErrorCode;

    Result() noexcept : err_(ErrorCode::Ok) {}
    Result(ErrorCode err) noexcept : err_(err) {}

    [[nodiscard]] bool has_value() const noexcept { return err_ == ErrorCode::Ok; }
    explicit operator bool() const noexcept { return has_value(); }
    [[nodiscard]] ErrorCode error() const noexcept { return err_; }

private:
    ErrorCode err_;
};

// Helpers — keep call sites tidy: return ok(x); / return err(ErrorCode::Io);
template <typename T>
[[nodiscard]] inline Result<std::decay_t<T>> ok(T&& v) {
    return Result<std::decay_t<T>>(std::forward<T>(v));
}

[[nodiscard]] inline Result<void> ok() { return Result<void>{}; }

// Small wrapper that implicitly converts to any Result<T>. Lets `return err(...)`
// work at call sites without spelling the T.
namespace detail {
struct ErrWrapper {
    ErrorCode code;
    template <typename T>
    operator Result<T>() const noexcept {  // NOLINT(google-explicit-constructor)
        return Result<T>(code);
    }
};
}  // namespace detail

[[nodiscard]] inline detail::ErrWrapper err(ErrorCode ec) noexcept { return {ec}; }

}  // namespace ftd
