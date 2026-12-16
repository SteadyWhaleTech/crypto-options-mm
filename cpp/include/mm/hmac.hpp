// 用途：封装基于 OpenSSL 的 HMAC-SHA256 请求签名工具。
// 提供原始摘要、十六进制和 Base64 编码，供交易所认证与签名请求使用。

#pragma once

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace mm {

inline std::string hmac_sha256(std::string_view key, std::string_view msg) {
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    const char empty_k = '\0';
    const void* key_ptr = key.empty() ? static_cast<const void*>(&empty_k) : static_cast<const void*>(key.data());
    const unsigned char* msg_ptr = msg.empty() ? reinterpret_cast<const unsigned char*>(&empty_k)
                                               : reinterpret_cast<const unsigned char*>(msg.data());
    if (!HMAC(EVP_sha256(), key_ptr, static_cast<int>(key.size()),
              msg_ptr, msg.size(), out, &len)) {
        return {};
    }
    return std::string(reinterpret_cast<char*>(out), len);
}

inline std::string to_hex(std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(bytes.size() * 2, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto c = static_cast<unsigned char>(bytes[i]);
        out[i * 2] = kHex[c >> 4];
        out[i * 2 + 1] = kHex[c & 0xf];
    }
    return out;
}

inline std::string to_b64(std::string_view bytes) {
    static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    uint32_t buf = 0;
    int bits = 0;
    for (unsigned char c : bytes) {
        buf = (buf << 8) | c;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out.push_back(kB64[(buf >> bits) & 0x3f]);
        }
    }
    if (bits > 0) {
        out.push_back(kB64[(buf << (6 - bits)) & 0x3f]);
    }
    while (out.size() % 4) out.push_back('=');
    return out;
}

inline std::string hmac_sha256_hex(std::string_view key, std::string_view msg) {
    return to_hex(hmac_sha256(key, msg));
}

inline std::string hmac_sha256_b64(std::string_view key, std::string_view msg) {
    return to_b64(hmac_sha256(key, msg));
}

}  // namespace mm
