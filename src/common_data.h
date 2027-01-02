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

inline constexpr char digits_lut[201] = "0001020304050607080910111213141516171819"
                                        "2021222324252627282930313233343536373839"
                                        "4041424344454647484950515253545556575859"
                                        "6061626364656667686970717273747576777879"
                                        "8081828384858687888990919293949596979899";