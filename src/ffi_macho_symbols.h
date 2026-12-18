#pragma once
// Mach-O dynamic-symbol enumeration for FFI library auto-discovery.

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

namespace nari {
namespace ffi_macho {

inline uint32_t read_u32le(const uint8_t *data, size_t len, uint64_t offset) {
    uint32_t value = 0;
    if (offset + 4 <= len) {
        memcpy(&value, data + offset, sizeof(value));
    }
    return value;
}

inline uint32_t read_u32be(const uint8_t *data, size_t len, uint64_t offset) {
    uint32_t value = 0;
    if (offset + 4 <= len) {
        const uint8_t *p = data + offset;
        value = (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8) |
                static_cast<uint32_t>(p[3]);
    }
    return value;
}

inline bool parse_thin_symbols(const uint8_t *data, size_t len, uint64_t base, std::vector<std::string> &symbols) {
    constexpr uint32_t MH_MAGIC_64 = 0xfeedfacf;
    constexpr uint32_t LC_SYMTAB = 0x2;
    constexpr uint32_t N_UNDF = 0x0;
    constexpr uint32_t N_PEXT = 0x10;
    constexpr uint32_t N_EXT = 0x01;
    constexpr uint32_t N_STAB = 0xe0;
    constexpr uint32_t N_TYPE = 0x0e;

    if (base + 32 > len || read_u32le(data, len, base) != MH_MAGIC_64) {
        return false;
    }
    const uint32_t ncmds = read_u32le(data, len, base + 16);
    const uint32_t sizeofcmds = read_u32le(data, len, base + 20);
    if (ncmds > (1u << 20) || 32ull + sizeofcmds > len - base) {
        return false;
    }

    uint64_t symoff = 0;
    uint64_t nsyms = 0;
    uint64_t stroff = 0;
    uint64_t strsize = 0;
    bool found_symtab = false;

    uint64_t cursor = base + 32;
    const uint64_t commands_end = cursor + sizeofcmds;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (cursor + 8 > commands_end) {
            return false;
        }
        const uint32_t cmd = read_u32le(data, len, cursor);
        const uint32_t cmdsize = read_u32le(data, len, cursor + 4);
        if (cmdsize < 8 || cursor + cmdsize > commands_end) {
            return false;
        }
        if (cmd == LC_SYMTAB) {
            if (cmdsize < 24) {
                return false;
            }
            symoff = read_u32le(data, len, cursor + 8);
            nsyms = read_u32le(data, len, cursor + 12);
            stroff = read_u32le(data, len, cursor + 16);
            strsize = read_u32le(data, len, cursor + 20);
            found_symtab = true;
        }
        cursor += cmdsize;
    }
    if (!found_symtab) {
        return true; // valid image without a symbol table, just means there's no symbols
    }

    const uint64_t remaining = len - base;
    if (nsyms > (1u << 26) || symoff > remaining || nsyms * 16 > remaining - symoff || stroff > remaining || strsize > remaining - stroff) {
        return false;
    }
    const uint8_t *strtab = data + base + stroff;
    std::unordered_set<std::string> seen;
    for (uint64_t i = 0; i < nsyms; i++) {
        const uint8_t *entry = data + base + symoff + i * 16;
        const uint32_t n_strx = read_u32le(data, len, base + symoff + i * 16);
        const uint8_t n_type = entry[4];
        if (n_strx == 0 || n_strx >= strsize) {
            continue;
        }
        if ((n_type & N_STAB) != 0 || (n_type & N_EXT) == 0 || (n_type & N_PEXT) != 0) {
            continue; // debug stab, local, or private-external symbol
        }
        const uint32_t type = n_type & N_TYPE;
        if (type == N_UNDF) {
            continue; // undefined (imported) symbol, not defined here
        }
        const char *name = reinterpret_cast<const char *>(strtab + n_strx);
        const size_t remaining = static_cast<size_t>(strsize - n_strx);
        const char *nul = static_cast<const char *>(memchr(name, '\0', remaining));
        if (!nul || nul == name) {
            continue;
        }
        std::string symbol(name, static_cast<size_t>(nul - name));
        if (!symbol.empty() && symbol[0] == '_') {
            symbol.erase(symbol.begin());
        }
        if (!symbol.empty() && seen.insert(symbol).second) {
            symbols.push_back(std::move(symbol));
        }
    }
    return true;
}

inline bool parse_symbols(const uint8_t *data, size_t len, std::vector<std::string> &symbols) {
    symbols.clear();
    if (!data || len < 32) {
        return false;
    }
    constexpr uint32_t FAT_MAGIC = 0xcafebabe; // big-endian fat header
    if (read_u32be(data, len, 0) == FAT_MAGIC) {
        const uint32_t nfat_arch = read_u32be(data, len, 4);
        if (nfat_arch == 0 || nfat_arch > 256 || 8ull + static_cast<uint64_t>(nfat_arch) * 20 > len) {
            return false;
        }
        // prefer a slice matching the host architecture, else the first 64-bit slice, else the first slice overall.
        constexpr int32_t CPU_TYPE_X86_64 = 0x01000007;
        constexpr int32_t CPU_TYPE_ARM64 = 0x0100000c;
#if defined(__x86_64__)
        constexpr int32_t kHostCpu = CPU_TYPE_X86_64;
#elif defined(__aarch64__)
        constexpr int32_t kHostCpu = CPU_TYPE_ARM64;
#else
        constexpr int32_t kHostCpu = 0;
#endif
        uint64_t preferred = UINT64_MAX;
        uint64_t first_64bit = UINT64_MAX;
        uint64_t first_any = UINT64_MAX;
        for (uint32_t i = 0; i < nfat_arch; i++) {
            const uint64_t arch_off = 8ull + static_cast<uint64_t>(i) * 20;
            const auto cputype = static_cast<int32_t>(read_u32be(data, len, arch_off));
            const uint64_t offset = read_u32be(data, len, arch_off + 8);
            const uint64_t size = read_u32be(data, len, arch_off + 12);
            if (offset > len || size > len - offset) {
                continue;
            }
            if (first_any == UINT64_MAX) {
                first_any = offset;
            }
            const bool is_64bit = (static_cast<uint32_t>(cputype) & 0x01000000u) != 0;
            if (is_64bit && first_64bit == UINT64_MAX) {
                first_64bit = offset;
            }
            if (cputype == kHostCpu && preferred == UINT64_MAX) {
                preferred = offset;
            }
        }
        const uint64_t slice = preferred != UINT64_MAX ? preferred : (first_64bit != UINT64_MAX ? first_64bit : first_any);
        if (slice == UINT64_MAX) {
            return false;
        }
        return parse_thin_symbols(data, len, slice, symbols);
    }
    return parse_thin_symbols(data, len, 0, symbols);
}

} // namespace ffi_macho
} // namespace nari
