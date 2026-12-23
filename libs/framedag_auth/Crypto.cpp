// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include "Crypto.h"

#include <cctype>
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
    if (clean.empty() || clean.size() % 4 != 0) {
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
    std::vector<uint8_t> out(count);
    if (count > 0) {
        if (RAND_bytes(out.data(), static_cast<int>(count)) != 1) {
            throw std::runtime_error("RAND_bytes failed");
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

std::string sha256Hex(std::string_view input)
{
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest);
    return bytesToHex(digest, SHA256_DIGEST_LENGTH);
}

std::string md5Hex(std::string_view input)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_Digest(input.data(), input.size(), digest, &len, EVP_md5(), nullptr) != 1) {
        return "";
    }
    return bytesToHex(digest, len);
}

std::string sha1Raw(std::string_view input)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_Digest(input.data(), input.size(), digest, &len, EVP_sha1(), nullptr) != 1) {
        return "";
    }
    return std::string(reinterpret_cast<const char*>(digest), len);
}

std::string hmacSha256Raw(std::string_view key, std::string_view message)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    HMAC(EVP_sha256(),
         key.data(),
         static_cast<int>(key.size()),
         reinterpret_cast<const unsigned char*>(message.data()),
         message.size(),
         digest,
         &len);
    return std::string(reinterpret_cast<const char*>(digest), len);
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
    uint64_t n = 0, r = 0, p = 0;
    try {
        n = std::stoull(parts[1]);
        r = std::stoull(parts[2]);
        p = std::stoull(parts[3]);
    } catch (...) {
        return false;
    }
    if (n < 2 || r == 0 || p == 0) {
        return false;
    }
    auto salt = base64UrlDecode(parts[4]);
    auto expected = base64UrlDecode(parts[5]);
    if (!salt || !expected || salt->empty() || expected->empty()) {
        return false;
    }
    std::vector<uint8_t> dk(expected->size());
    const uint64_t maxMem = 128ULL * 1024ULL * 1024ULL;
    if (EVP_PBE_scrypt(password.data(),
                       password.size(),
                       reinterpret_cast<const unsigned char*>(salt->data()),
                       salt->size(),
                       n,
                       r,
                       p,
                       maxMem,
                       dk.data(),
                       dk.size()) != 1) {
        return false;
    }
    const std::string actual(reinterpret_cast<const char*>(dk.data()), dk.size());
    return constantTimeEquals(actual, *expected);
}

GeneratedApiKey generateApiKey(const std::string& preferredId)
{
    GeneratedApiKey out;
    out.id = preferredId.empty() ? randomHex(6) : preferredId;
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
