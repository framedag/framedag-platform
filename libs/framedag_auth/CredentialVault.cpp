// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "CredentialVault.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include "Crypto.h"

namespace framedag_auth {

namespace {

constexpr size_t kIvLen = 12;
constexpr size_t kTagLen = 16;
constexpr size_t kKeyLen = 32;
constexpr char kEnvPassphraseSalt[] = "framedag-credential-env-v1";

struct EvpCipherCtxDeleter {
    void operator()(EVP_CIPHER_CTX* ctx) const noexcept { EVP_CIPHER_CTX_free(ctx); }
};
using EvpCipherCtxPtr = std::unique_ptr<EVP_CIPHER_CTX, EvpCipherCtxDeleter>;

bool parseHexKey(std::string_view hex, std::array<uint8_t, kKeyLen>& out)
{
    if (hex.size() != kKeyLen * 2) return false;
    for (size_t i = 0; i < kKeyLen; ++i) {
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = nibble(hex[2 * i]);
        const int lo = nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string toHex(const uint8_t* data, size_t len)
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

std::string trimWs(std::string_view s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    return std::string(s);
}

bool deriveKeyFromPassphrase(std::string_view passphrase, std::array<uint8_t, kKeyLen>& out)
{
    // Deterministic memory-hard derivation for FRAMEDAG_CREDENTIAL_KEY passphrases.
    return EVP_PBE_scrypt(std::string(passphrase).c_str(),
                          passphrase.size(),
                          reinterpret_cast<const unsigned char*>(kEnvPassphraseSalt),
                          sizeof(kEnvPassphraseSalt) - 1,
                          16384,
                          8,
                          1,
                          64ULL * 1024ULL * 1024ULL,
                          out.data(),
                          out.size()) == 1;
}

bool writeAll(int fd, const char* data, size_t len)
{
    size_t written = 0;
    while (written < len) {
        const ssize_t n = ::write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        written += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

CredentialVault::~CredentialVault()
{
    cleanse();
}

void CredentialVault::cleanse()
{
    OPENSSL_cleanse(m_key.data(), m_key.size());
    m_key.fill(0);
    m_initialized = false;
}

bool CredentialVault::isEncrypted(std::string_view stored) noexcept
{
    return stored.starts_with(kPrefix);
}

bool CredentialVault::loadKeyFile(const std::string& keyFilePath, std::string& errorOut)
{
    std::ifstream ifs(keyFilePath, std::ios::binary);
    if (!ifs) {
        errorOut = "Failed to open credential key file: " + keyFilePath;
        return false;
    }
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    const std::string trimmed = trimWs(content);
    if (parseHexKey(trimmed, m_key)) {
        m_initialized = true;
        return true;
    }
    if (content.size() == kKeyLen) {
        std::memcpy(m_key.data(), content.data(), kKeyLen);
        m_initialized = true;
        return true;
    }
    errorOut = "Invalid credential key format in " + keyFilePath;
    return false;
}

bool CredentialVault::createKeyFile(const std::string& keyFilePath, std::string& errorOut)
{
    std::error_code ec;
    const std::filesystem::path p(keyFilePath);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
        if (ec) {
            errorOut = "Failed to create credential key directory: " + ec.message();
            return false;
        }
    }

    if (RAND_bytes(m_key.data(), static_cast<int>(kKeyLen)) != 1) {
        errorOut = "RAND_bytes failed generating credential master key";
        return false;
    }

    const int fd = ::open(keyFilePath.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                          S_IRUSR | S_IWUSR);
    if (fd < 0) {
        if (errno == EEXIST) {
            // Lost a creation race: load the existing key instead.
            return loadKeyFile(keyFilePath, errorOut);
        }
        errorOut = "Failed to create credential key file: " + keyFilePath;
        return false;
    }

    const std::string hex = toHex(m_key.data(), kKeyLen) + "\n";
    bool ok = writeAll(fd, hex.data(), hex.size());
    if (ok) ok = (::fchmod(fd, S_IRUSR | S_IWUSR) == 0);
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        ::unlink(keyFilePath.c_str());
        errorOut = "Failed to write credential key file: " + keyFilePath;
        return false;
    }
    m_initialized = true;
    return true;
}

bool CredentialVault::init(const std::string& keyFilePath, std::string& errorOut)
{
    errorOut.clear();
    cleanse();

    if (const char* envKey = std::getenv("FRAMEDAG_CREDENTIAL_KEY"); envKey && *envKey) {
        const std::string trimmed = trimWs(envKey);
        if (parseHexKey(trimmed, m_key)) {
            m_initialized = true;
            return true;
        }
        if (trimmed.size() == kKeyLen) {
            std::memcpy(m_key.data(), trimmed.data(), kKeyLen);
            m_initialized = true;
            return true;
        }
        if (!trimmed.empty() &&
            deriveKeyFromPassphrase(trimmed, m_key)) {
            m_initialized = true;
            return true;
        }
        errorOut = "Invalid FRAMEDAG_CREDENTIAL_KEY (expected 64 hex chars, 32 raw bytes, or passphrase)";
        return false;
    }

    if (keyFilePath.empty()) {
        errorOut = "Credential key path is empty";
        return false;
    }

    namespace fs = std::filesystem;
    const fs::path p(keyFilePath);
    std::error_code ec;
    if (fs::exists(p, ec)) {
        return loadKeyFile(keyFilePath, errorOut);
    }
    return createKeyFile(keyFilePath, errorOut);
}

std::optional<std::string> CredentialVault::encrypt(std::string_view plaintext) const
{
    if (plaintext.empty()) {
        return std::string{};
    }
    if (!m_initialized) {
        return std::nullopt;
    }
    if (plaintext.size() > static_cast<size_t>(std::numeric_limits<int>::max()) - 16) {
        return std::nullopt;
    }

    std::array<uint8_t, kIvLen> iv{};
    if (RAND_bytes(iv.data(), static_cast<int>(kIvLen)) != 1) {
        return std::nullopt;
    }

    std::vector<uint8_t> cipher(plaintext.size() + 16, 0);
    int outLen = 0;
    int finalLen = 0;
    std::array<uint8_t, kTagLen> tag{};

    EvpCipherCtxPtr ctx(EVP_CIPHER_CTX_new());
    if (!ctx) return std::nullopt;

    const bool ok =
        EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kIvLen), nullptr) == 1 &&
        EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, m_key.data(), iv.data()) == 1 &&
        EVP_EncryptUpdate(ctx.get(), cipher.data(), &outLen,
                          reinterpret_cast<const unsigned char*>(plaintext.data()),
                          static_cast<int>(plaintext.size())) == 1 &&
        EVP_EncryptFinal_ex(ctx.get(), cipher.data() + outLen, &finalLen) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, static_cast<int>(kTagLen), tag.data()) == 1;
    if (!ok) return std::nullopt;

    const size_t cipherLen = static_cast<size_t>(outLen + finalLen);
    std::string blob;
    blob.reserve(kIvLen + kTagLen + cipherLen);
    blob.append(reinterpret_cast<const char*>(iv.data()), kIvLen);
    blob.append(reinterpret_cast<const char*>(tag.data()), kTagLen);
    blob.append(reinterpret_cast<const char*>(cipher.data()), cipherLen);
    return std::string(kPrefix) + base64Encode(blob);
}

bool CredentialVault::decrypt(std::string_view stored, std::string& plaintextOut) const
{
    if (stored.empty()) {
        plaintextOut.clear();
        return true;
    }
    if (!isEncrypted(stored)) {
        // Backward compatibility with legacy plaintext auth_json
        plaintextOut.assign(stored);
        return true;
    }
    if (!m_initialized) {
        return false;
    }
    const std::string b64(stored.substr(kPrefix.size()));
    auto raw = base64Decode(b64);
    if (!raw || raw->size() < kIvLen + kTagLen) {
        return false;
    }
    const auto* iv = reinterpret_cast<const uint8_t*>(raw->data());
    const auto* tag = iv + kIvLen;
    const auto* ct = tag + kTagLen;
    const size_t ctLen = raw->size() - kIvLen - kTagLen;
    if (ctLen > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }

    std::string out(ctLen, '\0');
    int len = 0;
    int finalLen = 0;

    EvpCipherCtxPtr ctx(EVP_CIPHER_CTX_new());
    if (!ctx) return false;

    bool ok = EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kIvLen), nullptr) == 1 &&
              EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, m_key.data(), iv) == 1;
    if (ok && ctLen > 0) {
        ok = EVP_DecryptUpdate(ctx.get(), reinterpret_cast<unsigned char*>(out.data()), &len,
                               ct, static_cast<int>(ctLen)) == 1;
    }
    if (ok) {
        std::array<uint8_t, kTagLen> tagCopy{};
        std::memcpy(tagCopy.data(), tag, kTagLen);
        ok = EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG,
                                 static_cast<int>(kTagLen), tagCopy.data()) == 1;
    }
    if (ok) {
        ok = EVP_DecryptFinal_ex(ctx.get(), reinterpret_cast<unsigned char*>(out.data()) + len,
                                 &finalLen) == 1;
    }

    if (!ok) {
        OPENSSL_cleanse(out.data(), out.size());
        return false;
    }
    out.resize(static_cast<size_t>(len + finalLen));
    plaintextOut = std::move(out);
    return true;
}

} // namespace framedag_auth
