#pragma once

#include <cstddef>
#include <string_view>

namespace nari::prelude_enums {

struct EnumSpec {
    std::string_view name;
    const std::string_view *variants = nullptr;
    size_t variant_count = 0;
};

// All top-level enums from src/stdlib/std/prelude.nari, generated at build
// time by tools/gen_prelude_enums.py so the compiler and LSP share one source.
const EnumSpec *all(size_t &count);

inline bool has_enum(std::string_view enum_name) {
    size_t count = 0;
    const EnumSpec *specs = all(count);
    for (size_t i = 0; i < count; ++i) {
        if (specs[i].name == enum_name) {
            return true;
        }
    }
    return false;
}

inline bool has_variant(std::string_view enum_name, std::string_view variant_name) {
    size_t count = 0;
    const EnumSpec *specs = all(count);
    for (size_t i = 0; i < count; ++i) {
        const EnumSpec &spec = specs[i];
        if (spec.name != enum_name) {
            continue;
        }
        for (size_t vi = 0; vi < spec.variant_count; ++vi) {
            if (spec.variants[vi] == variant_name) {
                return true;
            }
        }
        return false;
    }
    return false;
}

inline std::string_view enum_for_variant(std::string_view enum_name, std::string_view variant_name) {
    return has_variant(enum_name, variant_name) ? enum_name : std::string_view{};
}

// Returns the unique prelude enum owning an unscoped variant name, or an empty
// view if no enum owns it or multiple enums share the variant name.
inline std::string_view enum_for_unscoped_variant(std::string_view variant_name) {
    size_t count = 0;
    const EnumSpec *specs = all(count);
    std::string_view owner;
    for (size_t i = 0; i < count; ++i) {
        const EnumSpec &spec = specs[i];
        bool matched = false;
        for (size_t vi = 0; vi < spec.variant_count; ++vi) {
            if (spec.variants[vi] == variant_name) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            continue;
        }
        if (!owner.empty() && owner != spec.name) {
            return {};
        }
        owner = spec.name;
    }
    return owner;
}

} // namespace nari::prelude_enums
