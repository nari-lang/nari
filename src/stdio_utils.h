#pragma once

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#ifndef NARI_ESP_IDF
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#endif

namespace nari {

// Read one line without its newline.
inline bool read_line(FILE *stream, std::string &line) {
    line.clear();
    int ch;
    while ((ch = std::fgetc(stream)) != EOF) {
        if (ch == '\n') {
            return true;
        }
        line.push_back(static_cast<char>(ch));
    }
    return !line.empty();
}

inline bool read_source_line(const std::string &path, int line_number, std::string &line) {
    line.clear();
    if (path.empty() || path.front() == '<' || line_number <= 0) {
        return false;
    }
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "r"), &std::fclose);
    if (!file) {
        return false;
    }
    for (int i = 0; i < line_number; ++i) {
        if (!read_line(file.get(), line)) {
            return false;
        }
    }
    return true;
}

inline bool output_is_tty(FILE *output) {
#ifdef NARI_ESP_IDF
    (void)output;
    return false;
#elif defined(_WIN32)
    return _isatty(_fileno(output)) != 0;
#else
    return isatty(fileno(output)) != 0;
#endif
}

// Prints the source line with a caret under the error column
inline void print_source_context(const std::string &path, int line_number, int column, FILE *output = stderr) {
#ifndef NARI_ESP_IDF
    std::string line;
    if (!read_source_line(path, line_number, line)) {
        return;
    }
    const int byte_col = column > 0 ? column - 1 : 0;

    // Expand tabs so the caret lines up with the printed text.
    std::string shown;
    int display_col = -1;
    for (size_t i = 0; i < line.size(); i++) {
        if (static_cast<int>(i) == byte_col) {
            display_col = static_cast<int>(shown.size());
        }
        if (line[i] == '\t') {
            shown.append(static_cast<size_t>(4 - (shown.size() % 4)), ' ');
        } else {
            shown.push_back(line[i]);
        }
    }
    if (display_col < 0) {
        display_col = static_cast<int>(shown.size());
    }

    int underline = 1;
    auto is_word = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
    if (byte_col < static_cast<int>(line.size()) && is_word(line[byte_col])) {
        int e = byte_col;
        while (e < static_cast<int>(line.size()) && is_word(line[e])) {
            e++;
        }
        underline = e - byte_col;
    }

    const bool color = output_is_tty(output) && std::getenv("NO_COLOR") == nullptr;
    const std::string num = std::to_string(line_number);
    const std::string pad(num.size(), ' ');
    if (color) {
        std::fprintf(output, " %s | \033[2m%s\033[0m\n", num.c_str(), shown.c_str());
        std::fprintf(output, " %s | %s\033[31m%s\033[0m\n", pad.c_str(), std::string(display_col, ' ').c_str(), std::string(underline, '^').c_str());
    } else {
        std::fprintf(output, " %s | %s\n", num.c_str(), shown.c_str());
        std::fprintf(output, " %s | %s%s\n", pad.c_str(), std::string(display_col, ' ').c_str(), std::string(underline, '^').c_str());
    }
#else
    std::fputs("  (source context not available on this platform!)\n", output);
#endif
}

} // namespace nari
