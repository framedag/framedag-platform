// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include "Crypto.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <limits>
#include <span>
#include <stdexcept>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

namespace framedag_auth {

namespace {

constexpr uint64_t kScryptN = 16384;
constexpr uint64_t kScryptR = 8;
constexpr uint64_t kScryptP = 1;
constexpr size_t kScryptSaltLen = 16;
constexpr size_t kScryptDkLen = 32;
constexpr char kApiKeyPrefix[] = "framedag_sk_";

std::string bytesToHex(const uint8_t* data, size_t len)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0F]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

std::vector<std::string> splitBy(std::string_view s, char delim)
{
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= s.size()) {
        size_t pos = s.find(delim, start);
        if (pos == std::string_view::npos) {
            parts.emplace_back(s.substr(start));
            break;
        }
        parts.emplace_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

} // namespace

std::string base64Encode(std::string_view input)
{
    if (input.empty()) {
        return "";
    }
    if (input.size() > static_cast<size_t>(std::numeric_limits<int>::max() / 4 * 3)) {
        return "";
    }
    const size_t outLen = 4 * ((input.size() + 2) / 3);
    std::string out(outLen, '\0');
    const int written = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(out.data()),
        reinterpret_cast<const unsigned char*>(input.data()),
        static_cast<int>(input.size()));
    if (written <= 0) {
        return "";
    }
    out.resize(static_cast<size_t>(written));
    return out;
}

std::optional<std::string> base64Decode(std::string_view input)
{
    std::string clean;
    clean.reserve(input.size());
    for (char c : input) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            clean.push_back(c);
        }
    }
    if (clean.empty() || clean.size() % 4 != 0 ||
        clean.size() > static_cast<size_t>(std::numeric_limits<int>::max() / 4 * 3)) {
        return std::nullopt;
    }
    size_t pad = 0;
    if (clean[clean.size() - 1] == '=') {
        ++pad;
    }
    if (clean.size() >= 2 && clean[clean.size() - 2] == '=') {
        ++pad;
    }
    std::string out((clean.size() / 4) * 3, '\0');
    const int decoded = EVP_DecodeBlock(
        reinterpret_cast<unsigned char*>(out.data()),
        reinterpret_cast<const unsigned char*>(clean.data()),
        static_cast<int>(clean.size()));
    if (decoded < 0 || static_cast<size_t>(decoded) < pad) {
        return std::nullopt;
    }
    out.resize(static_cast<size_t>(decoded) - pad);
    return out;
}

std::string base64UrlEncode(std::string_view input)
{
    std::string b64 = base64Encode(input);
    for (char& c : b64) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    while (!b64.empty() && b64.back() == '=') {
        b64.pop_back();
    }
    return b64;
}

std::string base64UrlEncode(const std::vector<uint8_t>& input)
{
    return base64UrlEncode(std::string_view(
        reinterpret_cast<const char*>(input.data()), input.size()));
}

std::optional<std::string> base64UrlDecode(std::string_view input)
{
    std::string b64;
    b64.reserve(input.size() + 4);
    for (char c : input) {
        if (c == '-') b64.push_back('+');
        else if (c == '_') b64.push_back('/');
        else if (!std::isspace(static_cast<unsigned char>(c))) b64.push_back(c);
    }
    if (b64.empty()) {
        return "";
    }
    const size_t rem = b64.size() % 4;
    if (rem == 1) {
        return std::nullopt;
    }
    if (rem == 2) b64 += "==";
    else if (rem == 3) b64 += "=";
    return base64Decode(b64);
}

std::vector<uint8_t> randomBytes(size_t count)
{
    if (count > static_cast<size_t>(std::numeric_limits<int>::max())) {
        throw std::invalid_argument("randomBytes size overflow");
    }
    std::vector<uint8_t> out(count);
    if (count > 0) {
        if (RAND_priv_bytes(out.data(), static_cast<int>(count)) != 1) {
            throw std::runtime_error("RAND_priv_bytes failed");
        }
    }
    return out;
}

std::string randomHex(size_t byteCount)
{
    auto bytes = randomBytes(byteCount);
    return bytesToHex(bytes.data(), bytes.size());
}

std::string randomBase64Url(size_t byteCount)
{
    auto bytes = randomBytes(byteCount);
    return base64UrlEncode(bytes);
}

namespace {

bool digestBytes(std::string_view input,
                 const EVP_MD* md,
                 std::span<unsigned char> out,
                 unsigned int& lenOut)
{
    lenOut = 0;
    if (!md) return false;
    return EVP_Digest(input.data(),
                      input.size(),
                      out.data(),
                      &lenOut,
                      md,
                      nullptr) == 1;
}

} // namespace

std::string sha256Hex(std::string_view input)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (!digestBytes(input, EVP_sha256(), digest, len)) {
        return "";
    }
    return bytesToHex(digest.data(), len);
}

std::string md5Hex(std::string_view input)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (!digestBytes(input, EVP_md5(), digest, len)) {
        return "";
    }
    return bytesToHex(digest.data(), len);
}

std::string sha1Raw(std::string_view input)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (!digestBytes(input, EVP_sha1(), digest, len)) {
        return "";
    }
    return std::string(reinterpret_cast<const char*>(digest.data()), len);
}

std::string hmacSha256Raw(std::string_view key, std::string_view message)
{
    if (key.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return "";
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (!HMAC(EVP_sha256(),
              key.data(),
              static_cast<int>(key.size()),
              reinterpret_cast<const unsigned char*>(message.data()),
              message.size(),
              digest.data(),
              &len)) {
        return "";
    }
    return std::string(reinterpret_cast<const char*>(digest.data()), len);
}

bool constantTimeEquals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string hashPasswordScrypt(std::string_view password)
{
    auto salt = randomBytes(kScryptSaltLen);
    std::vector<uint8_t> dk(kScryptDkLen);
    const uint64_t maxMem = 64ULL * 1024ULL * 1024ULL;
    if (EVP_PBE_scrypt(password.data(),
                       password.size(),
                       salt.data(),
                       salt.size(),
                       kScryptN,
                       kScryptR,
                       kScryptP,
                       maxMem,
                       dk.data(),
                       dk.size()) != 1) {
        throw std::runtime_error("EVP_PBE_scrypt failed");
    }
    return "scrypt$" + std::to_string(kScryptN) + "$" + std::to_string(kScryptR) + "$" +
           std::to_string(kScryptP) + "$" + base64UrlEncode(salt) + "$" + base64UrlEncode(dk);
}

bool verifyPasswordScrypt(std::string_view password, std::string_view encodedHash)
{
    auto parts = splitBy(encodedHash, '$');
    if (parts.size() != 6 || parts[0] != "scrypt") {
        return false;
    }
    auto parseU64 = [](const std::string& s, uint64_t& out) {
        const char* begin = s.data();
        const char* end = begin + s.size();
        auto [ptr, ec] = std::from_chars(begin, end, out);
        return ec == std::errc{} && ptr == end;
    };
    uint64_t n = 0, r = 0, p = 0;
    if (!parseU64(parts[1], n) || !parseU64(parts[2], r) || !parseU64(parts[3], p)) {
        return false;
    }
    // Bound scrypt parameters against CPU/memory DoS in attacker-controlled hashes.
    constexpr uint64_t kMaxScryptMem = 128ULL * 1024ULL * 1024ULL;
    if (n < 2 || (n & (n - 1)) != 0 || n > (1ULL << 20) || r == 0 || r > 32 ||
        p == 0 || p > 16) {
        return false;
    }
    if (n > kMaxScryptMem / (128ULL * r)) {
        return false;
    }
    auto salt = base64UrlDecode(parts[4]);
    auto expected = base64UrlDecode(parts[5]);
    if (!salt || !expected || salt->empty() || expected->empty() ||
        expected->size() > 128) {
        return false;
    }
    std::vector<uint8_t> dk(expected->size());
    if (EVP_PBE_scrypt(password.data(),
                       password.size(),
                       reinterpret_cast<const unsigned char*>(salt->data()),
                       salt->size(),
                       n,
                       r,
                       p,
                       kMaxScryptMem,
                       dk.data(),
                       dk.size()) != 1) {
        return false;
    }
    const std::string actual(reinterpret_cast<const char*>(dk.data()), dk.size());
    return constantTimeEquals(actual, *expected);
}

GeneratedApiKey generateApiKey(std::string_view preferredId)
{
    GeneratedApiKey out;
    out.id = preferredId.empty() ? randomHex(6) : std::string(preferredId);
    out.prefix = std::string(kApiKeyPrefix) + out.id;
    out.secret = randomBase64Url(32);
    out.fullKey = out.prefix + "." + out.secret;
    out.secretHash = sha256Hex(out.secret);
    return out;
}

bool isApiKeyFormat(std::string_view token)
{
    return token.rfind(kApiKeyPrefix, 0) == 0 && token.find('.') != std::string_view::npos;
}

std::optional<ParsedApiKey> parseApiKey(std::string_view token)
{
    if (token.rfind(kApiKeyPrefix, 0) != 0) {
        return std::nullopt;
    }
    const size_t dot = token.find('.');
    if (dot == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view prefix = token.substr(0, dot);
    const std::string_view secret = token.substr(dot + 1);
    const size_t prefixLen = sizeof(kApiKeyPrefix) - 1;
    if (prefix.size() <= prefixLen || secret.size() < 16) {
        return std::nullopt;
    }
    ParsedApiKey parsed;
    parsed.id = std::string(prefix.substr(prefixLen));
    parsed.prefix = std::string(prefix);
    parsed.secret = std::string(secret);
    return parsed;
}

} // namespace framedag_auth
