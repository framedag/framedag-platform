// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_AUTH_CREDENTIAL_VAULT_H_
#define FRAMEDAG_AUTH_CREDENTIAL_VAULT_H_

#include <array>
#include <cstdint>
#include <string>

namespace framedag_auth {

// AES-256-GCM envelope encryption for device & stream credentials stored in SQLite.
// Format: "enc:v1:" + base64(12B IV || 16B tag || ciphertext)
// Backward compatible: decrypt() returns plaintext unchanged if not prefixed with "enc:v1:".
class CredentialVault {
public:
    static constexpr const char* kPrefix = "enc:v1:";

    CredentialVault() = default;

    // Loads 32-byte master key from env FRAMEDAG_CREDENTIAL_KEY (64 hex chars or 32 raw bytes)
    // or reads/generates keyFilePath with 0600 permissions.
    bool init(const std::string& keyFilePath, std::string& errorOut);

    bool isInitialized() const { return m_initialized; }

    std::string encrypt(const std::string& plaintext) const;
    bool decrypt(const std::string& stored, std::string& plaintextOut) const;

    static bool isEncrypted(const std::string& stored);

private:
    bool m_initialized = false;
    std::array<uint8_t, 32> m_key{};
};

} // namespace framedag_auth

#endif // FRAMEDAG_AUTH_CREDENTIAL_VAULT_H_
