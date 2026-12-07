// Cryptographic hash builtins that use mbedtls

#include "common.h"
#include "nari_fs.h"

#ifdef DISABLE_HTTP

Value ScriptRuntime::builtin_hash_sha1(Value *, size_t, const nari::CallExpr *call) {
    return runtime_fatal("Hash.sha1 is disabled in this build (DISABLE_HTTP)", call);
}

Value ScriptRuntime::builtin_hash_sha256(Value *, size_t, const nari::CallExpr *call) {
    return runtime_fatal("Hash.sha256 is disabled in this build (DISABLE_HTTP)", call);
}

Value ScriptRuntime::builtin_hash_sha256_file(Value *, size_t, const nari::CallExpr *call) {
    return runtime_fatal("Hash.sha256_file is disabled in this build (DISABLE_HTTP)", call);
}

#else

#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace {

constexpr size_t SHA1_DIGEST_SIZE = 20;
constexpr size_t SHA256_DIGEST_SIZE = 32;

std::string digest_to_hex(const unsigned char *digest, size_t size) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(size * 2);
    for (size_t i = 0; i < size; ++i) {
        unsigned char b = digest[i];
        out[i * 2] = kHex[(b >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[b & 0x0F];
    }
    return out;
}

std::string sha256_to_hex(const unsigned char (&digest)[SHA256_DIGEST_SIZE]) {
    return digest_to_hex(digest, SHA256_DIGEST_SIZE);
}

} // namespace

Value ScriptRuntime::builtin_hash_sha1(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc != 1 || !argvals[0].is_string()) {
        return runtime_fatal("Hash.sha1 expects a single string argument", call);
    }

    const std::string &input = argvals[0].get_string();

    mbedtls_sha1_context ctx;
    mbedtls_sha1_init(&ctx);

    if (mbedtls_sha1_starts(&ctx) != 0) {
        mbedtls_sha1_free(&ctx);
        return runtime_fatal("Hash.sha1: mbedtls_sha1_starts failed", call);
    }

    if (!input.empty()) {
        if (mbedtls_sha1_update(&ctx, reinterpret_cast<const unsigned char *>(input.data()), input.size()) != 0) {
            mbedtls_sha1_free(&ctx);
            return runtime_fatal("Hash.sha1: mbedtls_sha1_update failed", call);
        }
    }

    unsigned char digest[SHA1_DIGEST_SIZE];
    if (mbedtls_sha1_finish(&ctx, digest) != 0) {
        mbedtls_sha1_free(&ctx);
        return runtime_fatal("Hash.sha1: mbedtls_sha1_finish failed", call);
    }

    mbedtls_sha1_free(&ctx);
    return Value::make_string(digest_to_hex(digest, SHA1_DIGEST_SIZE));
}

Value ScriptRuntime::builtin_hash_sha256(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc != 1 || !argvals[0].is_string()) {
        return runtime_fatal("Hash.sha256 expects a single string argument", call);
    }

    const std::string &input = argvals[0].get_string();

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);

    // Second arg = 0 selects SHA-256 (1 would select the legacy SHA-224).
    if (mbedtls_sha256_starts(&ctx, 0) != 0) {
        mbedtls_sha256_free(&ctx);
        return runtime_fatal("Hash.sha256: mbedtls_sha256_starts failed", call);
    }

    if (!input.empty()) {
        if (mbedtls_sha256_update(&ctx, reinterpret_cast<const unsigned char *>(input.data()), input.size()) != 0) {
            mbedtls_sha256_free(&ctx);
            return runtime_fatal("Hash.sha256: mbedtls_sha256_update failed", call);
        }
    }

    unsigned char digest[SHA256_DIGEST_SIZE];
    if (mbedtls_sha256_finish(&ctx, digest) != 0) {
        mbedtls_sha256_free(&ctx);
        return runtime_fatal("Hash.sha256: mbedtls_sha256_finish failed", call);
    }

    mbedtls_sha256_free(&ctx);
    return Value::make_string(sha256_to_hex(digest));
}

Value ScriptRuntime::builtin_hash_sha256_file(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc != 1 || !argvals[0].is_string()) {
        return runtime_fatal("Hash.sha256_file expects a single path string argument", call);
    }

    const std::string &path = argvals[0].get_string();
    std::error_code path_error;
    if (!nari::fs::validate_path(path, path_error)) {
        return runtime_fatal("Hash.sha256_file: invalid path: " + path_error.message(), call);
    }

    // binary mode is used to avoid text-mode translation on Windows
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (fp == nullptr) {
        return runtime_fatal("Hash.sha256_file: cannot open '" + path + "': " + std::strerror(errno), call);
    }

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);

    if (mbedtls_sha256_starts(&ctx, 0) != 0) {
        mbedtls_sha256_free(&ctx);
        std::fclose(fp);
        return runtime_fatal("Hash.sha256_file: mbedtls_sha256_starts failed", call);
    }

    std::array<unsigned char, 64 * 1024> buf;
    while (true) {
        size_t n = std::fread(buf.data(), 1, buf.size(), fp);
        if (n > 0) {
            if (mbedtls_sha256_update(&ctx, buf.data(), n) != 0) {
                mbedtls_sha256_free(&ctx);
                std::fclose(fp);
                return runtime_fatal("Hash.sha256_file: mbedtls_sha256_update failed", call);
            }
        }
        if (n < buf.size()) {
            if (std::ferror(fp)) {
                int saved = errno;
                mbedtls_sha256_free(&ctx);
                std::fclose(fp);
                return runtime_fatal("Hash.sha256_file: read error on '" + path + "': " + std::strerror(saved), call);
            }
            break; // EOF
        }
    }

    std::fclose(fp);

    unsigned char digest[SHA256_DIGEST_SIZE];
    if (mbedtls_sha256_finish(&ctx, digest) != 0) {
        mbedtls_sha256_free(&ctx);
        return runtime_fatal("Hash.sha256_file: mbedtls_sha256_finish failed", call);
    }

    mbedtls_sha256_free(&ctx);
    return Value::make_string(sha256_to_hex(digest));
}

#endif // DISABLE_HTTP
