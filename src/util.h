#pragma once

#include <cctype>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>

// True when value matches one of the string literals in choices.
inline bool is_one_of(std::string_view value, std::initializer_list<std::string_view> choices) {
    for (std::string_view choice : choices) {
        if (value == choice) {
            return true;
        }
    }
    return false;
}

// Iterate newline-delimited lines with getline-compatible boundaries.
inline bool next_line(std::string_view text, size_t &pos, std::string_view &line) {
    if (pos >= text.size()) {
        return false;
    }
    const size_t newline = text.find('\n', pos);
    if (newline == std::string_view::npos) {
        line = text.substr(pos);
        pos = text.size();
        return true;
    }
    line = text.substr(pos, newline - pos);
    pos = newline + 1;
    return true;
}

// Return one zero-based line without its trailing newline.
inline bool line_at(std::string_view text, size_t line_index, std::string_view &out) {
    size_t pos = 0;
    size_t current = 0;
    std::string_view line;
    while (next_line(text, pos, line)) {
        if (current == line_index) {
            out = line;
            return true;
        }
        ++current;
    }
    return false;
}

// trim leading/trailing whitespace.
// single definition shared by the lexer and the module resolver, which each had their own identical copy.
inline std::string trim_ascii(std::string_view s) {
    size_t begin = 0;
    while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin]))) {
        ++begin;
    }
    size_t end = s.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return std::string(s.substr(begin, end - begin));
}

template <class T, class... Args>
typename std::enable_if<!std::is_array<T>::value, T *>::type construct_at(T *p, Args &&...args) {
    return ::new (p) T(std::forward<Args>(args)...);
}

template <class T>
void destroy_at(T *p) {
    p->~T();
}
