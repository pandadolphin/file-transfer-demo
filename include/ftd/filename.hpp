// filename.hpp — Validate that a peer-supplied filename is safe to serve.
//
// Wire-frozen: the integration test_06 (path traversal) sends "../../etc/passwd"
// and expects a server-side rejection. Rules:
//   - non-empty, <= 255 bytes
//   - no ".." segment
//   - no '/' or '\\'
//   - no control characters (< 0x20 or == 0x7F)

#pragma once

#include <string_view>

namespace ftd {

[[nodiscard]] bool is_valid_filename(std::string_view name) noexcept;

}  // namespace ftd
