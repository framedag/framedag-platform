// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_AUTH_CREDENTIAL_VAULT_H_
#define FRAMEDAG_AUTH_CREDENTIAL_VAULT_H_

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace framedag_auth {

// AES-256-GCM envelope encryption for device & stream credentials stored in SQLite.
// Format: "enc:v1:" + base64(12B IV || 16B tag || ciphertext)
// Backward compatible: decrypt() returns plaintext unchanged if not prefixed with "enc:v1:".
class CredentialVault {
public:
    static constexpr std::string_view kPrefix = "enc:v1:";

    CredentialVault() = default;
    ~CredentialVault();

    CredentialVault(const CredentialVault&) = delete;
    CredentialVault& operator=(const CredentialVault&) = delete;
    CredentialVault(CredentialVault&&) = delete;
    CredentialVault& operator=(CredentialVault&&) = delete;

    // Loads 32-byte master key from env FRAMEDAG_CREDENTIAL_KEY (64 hex chars or 32 raw bytes)
    // or reads/generates keyFilePath with 0600 permissions.
    bool init(const std::string& keyFilePath, std::string& errorOut);

    bool isInitialized() const noexcept { return m_initialized; }

    // Returns encrypted envelope, empty string for empty input, or std::nullopt on
    // cryptographic failure / uninitialized vault. Callers MUST handle nullopt and
    // never silently persist plaintext credentials.
    std::optional<std::string> encrypt(std::string_view plaintext) const;
    bool decrypt(std::string_view stored, std::string& plaintextOut) const;

    static bool isEncrypted(std::string_view stored) noexcept;

private:
    bool loadKeyFile(const std::string& keyFilePath, std::string& errorOut);
    bool createKeyFile(const std::string& keyFilePath, std::string& errorOut);
    void cleanse();

    bool m_initialized = false;
    std::array<uint8_t, 32> m_key{};
};

} // namespace framedag_auth

#endif // FRAMEDAG_AUTH_CREDENTIAL_VAULT_H_
