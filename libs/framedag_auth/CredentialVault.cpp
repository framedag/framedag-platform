// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "CredentialVault.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <vector>

#include <openssl/evp.h>
#include <openssl/rand.h>

#include "Crypto.h"

namespace framedag_auth {

namespace {

constexpr size_t kIvLen = 12;
constexpr size_t kTagLen = 16;
constexpr size_t kKeyLen = 32;

bool parseHexKey(const std::string& hex, std::array<uint8_t, kKeyLen>& out) {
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

std::string toHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0F]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

std::string trimWs(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

} // namespace

bool CredentialVault::isEncrypted(const std::string& stored) {
    return stored.rfind(kPrefix, 0) == 0;
}

bool CredentialVault::init(const std::string& keyFilePath, std::string& errorOut) {
    if (const char* envKey = std::getenv("FRAMEDAG_CREDENTIAL_KEY"); envKey && *envKey) {
        std::string trimmed = trimWs(envKey);
        if (parseHexKey(trimmed, m_key)) {
            m_initialized = true;
            return true;
        }
        if (trimmed.size() == kKeyLen) {
            std::memcpy(m_key.data(), trimmed.data(), kKeyLen);
            m_initialized = true;
            return true;
        }
        // Derive deterministic 32-byte key if passphrase was provided
        const std::string derived = sha256Hex(trimmed);
        parseHexKey(derived, m_key);
        m_initialized = true;
        return true;
    }

    if (keyFilePath.empty()) {
        errorOut = "Credential key path is empty";
        return false;
    }

    namespace fs = std::filesystem;
    const fs::path p(keyFilePath);
    if (fs::exists(p)) {
        std::ifstream ifs(p, std::ios::binary);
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

    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }

    if (RAND_bytes(m_key.data(), static_cast<int>(kKeyLen)) != 1) {
        errorOut = "RAND_bytes failed generating credential master key";
        return false;
    }

    const std::string hex = toHex(m_key.data(), kKeyLen) + "\n";
    {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            errorOut = "Failed to write credential key file: " + keyFilePath;
            return false;
        }
        ofs.write(hex.data(), static_cast<std::streamsize>(hex.size()));
    }
    ::chmod(keyFilePath.c_str(), 0600);
    m_initialized = true;
    return true;
}

std::string CredentialVault::encrypt(const std::string& plaintext) const {
    if (!m_initialized || plaintext.empty()) {
        return plaintext;
    }
    std::array<uint8_t, kIvLen> iv{};
    if (RAND_bytes(iv.data(), static_cast<int>(kIvLen)) != 1) {
        return plaintext;
    }

    std::vector<uint8_t> cipher(plaintext.size() + 16, 0);
    int outLen = 0;
    int finalLen = 0;
    std::array<uint8_t, kTagLen> tag{};

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return plaintext;

    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kIvLen), nullptr) == 1 &&
              EVP_EncryptInit_ex(ctx, nullptr, nullptr, m_key.data(), iv.data()) == 1 &&
              EVP_EncryptUpdate(ctx, cipher.data(), &outLen,
                                reinterpret_cast<const unsigned char*>(plaintext.data()),
                                static_cast<int>(plaintext.size())) == 1 &&
              EVP_EncryptFinal_ex(ctx, cipher.data() + outLen, &finalLen) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, static_cast<int>(kTagLen), tag.data()) == 1;
    EVP_CIPHER_CTX_free(ctx);

    if (!ok) return plaintext;

    const size_t cipherLen = static_cast<size_t>(outLen + finalLen);
    std::string blob;
    blob.reserve(kIvLen + kTagLen + cipherLen);
    blob.append(reinterpret_cast<const char*>(iv.data()), kIvLen);
    blob.append(reinterpret_cast<const char*>(tag.data()), kTagLen);
    blob.append(reinterpret_cast<const char*>(cipher.data()), cipherLen);
    return std::string(kPrefix) + base64Encode(blob);
}

bool CredentialVault::decrypt(const std::string& stored, std::string& plaintextOut) const {
    if (stored.empty()) {
        plaintextOut.clear();
        return true;
    }
    if (!isEncrypted(stored)) {
        // Backward compatibility with legacy plaintext auth_json
        plaintextOut = stored;
        return true;
    }
    if (!m_initialized) {
        return false;
    }
    const std::string b64 = stored.substr(std::strlen(kPrefix));
    auto raw = base64Decode(b64);
    if (!raw || raw->size() < kIvLen + kTagLen) {
        return false;
    }
    const auto* iv = reinterpret_cast<const uint8_t*>(raw->data());
    const auto* tag = iv + kIvLen;
    const auto* ct = tag + kTagLen;
    const size_t ctLen = raw->size() - kIvLen - kTagLen;

    std::string out(ctLen, '\0');
    int len = 0;
    int finalLen = 0;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;

    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kIvLen), nullptr) == 1 &&
              EVP_DecryptInit_ex(ctx, nullptr, nullptr, m_key.data(), iv) == 1;
    if (ok && ctLen > 0) {
        ok = EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &len,
                               ct, static_cast<int>(ctLen)) == 1;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, static_cast<int>(kTagLen),
                                 const_cast<uint8_t*>(tag)) == 1;
    }
    if (ok) {
        ok = EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.data()) + len,
                                 &finalLen) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);

    if (!ok) {
        return false;
    }
    out.resize(static_cast<size_t>(len + finalLen));
    plaintextOut = std::move(out);
    return true;
}

} // namespace framedag_auth
