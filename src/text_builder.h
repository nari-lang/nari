#pragma once

#include <charconv>
#include <string>
#include <string_view>
#include <type_traits>

class TextBuilder {
  public:
    TextBuilder &append(const char *s) {
        data_.append(s);
        return *this;
    }
    TextBuilder &append(const std::string &s) {
        data_.append(s);
        return *this;
    }
    TextBuilder &append(std::string_view s) {
        data_.append(s.data(), s.size());
        return *this;
    }
    TextBuilder &append(char c) {
        data_.push_back(c);
        return *this;
    }
    template <typename T, typename std::enable_if<std::is_integral<T>::value && !std::is_same<T, char>::value, int>::type = 0>
    TextBuilder &append(T value) {
        char buf[64];
        const auto result = std::to_chars(buf, buf + sizeof(buf), value);
        data_.append(buf, result.ptr);
        return *this;
    }
    const std::string &str() const {
        return data_;
    }
    std::string take() {
        return std::move(data_);
    }
    void clear() {
        data_.clear();
    }

  private:
    std::string data_;
};
