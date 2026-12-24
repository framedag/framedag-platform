// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_AUTH_CRYPTO_H_
#define FRAMEDAG_AUTH_CRYPTO_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace framedag_auth {

std::string base64Encode(std::string_view input);
std::optional<std::string> base64Decode(std::string_view input);
std::string base64UrlEncode(std::string_view input);
std::string base64UrlEncode(const std::vector<uint8_t>& input);
std::optional<std::string> base64UrlDecode(std::string_view input);

std::vector<uint8_t> randomBytes(size_t count);
std::string randomHex(size_t byteCount);
std::string randomBase64Url(size_t byteCount);

std::string sha256Hex(std::string_view input);
// Legacy asset/signature helpers retained for protocol compatibility.
std::string md5Hex(std::string_view input);
std::string sha1Raw(std::string_view input);
std::string hmacSha256Raw(std::string_view key, std::string_view message);
bool constantTimeEquals(std::string_view a, std::string_view b);

// Password hashing via OpenSSL EVP_PBE_scrypt (N=16384, r=8, p=1, dkLen=32)
// Format: scrypt$16384$8$1$<salt_b64u>$<dk_b64u>
std::string hashPasswordScrypt(std::string_view password);
bool verifyPasswordScrypt(std::string_view password, std::string_view encodedHash);

// Prefixed scoped API Key format: framedag_sk_<id>.<secret>
struct GeneratedApiKey {
    std::string id;         // e.g. "a1b2c3d4e5f6"
    std::string prefix;     // e.g. "framedag_sk_a1b2c3d4e5f6"
    std::string secret;     // raw secret (shown once)
    std::string fullKey;    // "framedag_sk_<id>.<secret>" (shown once)
    std::string secretHash; // SHA-256 hex of secret (stored in SQLite)
};

struct ParsedApiKey {
    std::string id;
    std::string prefix;
    std::string secret;
};

GeneratedApiKey generateApiKey(std::string_view preferredId = "");
std::optional<ParsedApiKey> parseApiKey(std::string_view token);
bool isApiKeyFormat(std::string_view token);

} // namespace framedag_auth

#endif // FRAMEDAG_AUTH_CRYPTO_H_
