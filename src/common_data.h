#pragma once

#include <string_view>

constexpr static std::string_view top_level_pfx = "__top_level__@";

constexpr bool starts_with(std::string_view text, std::string_view prefix) noexcept {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

constexpr bool starts_with(const char *text, std::string_view prefix) noexcept {
    if (text == nullptr) {
        return false;
    }
    return starts_with(std::string_view(text), prefix);
}