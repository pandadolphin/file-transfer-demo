#include "ftd/filename.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace ftd {

bool is_valid_filename(std::string_view name) noexcept {
    if (name.empty() || name.size() > 255) return false;
    if (name.find("..") != std::string_view::npos) return false;
    return std::ranges::none_of(name, [](char c) {
        if (c == '/' || c == '\\') return true;
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7F) return true;
        return false;
    });
}

}  // namespace ftd
