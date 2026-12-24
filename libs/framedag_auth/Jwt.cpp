// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include "Jwt.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/pem.h>

#include "Crypto.h"

namespace framedag_auth {

namespace {

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); }
};
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;

struct EvpPkeyCtxDeleter {
    void operator()(EVP_PKEY_CTX* p) const { EVP_PKEY_CTX_free(p); }
};
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;

struct EvpMdCtxDeleter {
    void operator()(EVP_MD_CTX* p) const { EVP_MD_CTX_free(p); }
};
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;

struct BioDeleter {
    void operator()(BIO* b) const { BIO_free_all(b); }
};
using BioPtr = std::unique_ptr<BIO, BioDeleter>;

struct BnDeleter {
    void operator()(BIGNUM* bn) const { BN_free(bn); }
};
using BnPtr = std::unique_ptr<BIGNUM, BnDeleter>;

struct ParamBldDeleter {
    void operator()(OSSL_PARAM_BLD* b) const { OSSL_PARAM_BLD_free(b); }
};
using ParamBldPtr = std::unique_ptr<OSSL_PARAM_BLD, ParamBldDeleter>;

struct ParamDeleter {
    void operator()(OSSL_PARAM* p) const { OSSL_PARAM_free(p); }
};
using ParamPtr = std::unique_ptr<OSSL_PARAM, ParamDeleter>;

struct EcdsaSigDeleter {
    void operator()(ECDSA_SIG* s) const { ECDSA_SIG_free(s); }
};
using EcdsaSigPtr = std::unique_ptr<ECDSA_SIG, EcdsaSigDeleter>;

std::string jsonString(const nlohmann::json& j, const char* key)
{
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return {};
    return j[key].get<std::string>();
}

bool jsonInteger(const nlohmann::json& j, const char* key, int64_t& out)
{
    if (!j.is_object() || !j.contains(key)) return false;
    const auto& v = j[key];
    if (!(v.is_number_integer() || v.is_number_unsigned())) return false;
    out = v.get<int64_t>();
    return true;
}

bool writePrivateFileAtomic(const std::filesystem::path& path, std::string_view content)
{
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) return false;
    }
    const std::string tmp = path.string() + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(tmp.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                          S_IRUSR | S_IWUSR);
    if (fd < 0) return false;
    bool ok = true;
    size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok) ok = (::fchmod(fd, S_IRUSR | S_IWUSR) == 0);
    if (::close(fd) != 0) ok = false;
    if (ok && ::rename(tmp.c_str(), path.c_str()) != 0) ok = false;
    if (!ok) ::unlink(tmp.c_str());
    return ok;
}

std::string bioToString(BIO* bio)
{
    BUF_MEM* mem = nullptr;
    BIO_get_mem_ptr(bio, &mem);
    if (!mem || !mem->data || mem->length == 0) {
        return "";
    }
    return std::string(mem->data, mem->length);
}

std::string exportPrivatePem(EVP_PKEY* pkey)
{
    BioPtr bio(BIO_new(BIO_s_mem()));
    if (!bio || PEM_write_bio_PrivateKey(bio.get(), pkey, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        return "";
    }
    return bioToString(bio.get());
}

std::string exportPublicPem(EVP_PKEY* pkey)
{
    BioPtr bio(BIO_new(BIO_s_mem()));
    if (!bio || PEM_write_bio_PUBKEY(bio.get(), pkey) != 1) {
        return "";
    }
    return bioToString(bio.get());
}

std::string computeKidFromRaw(std::string_view rawPub)
{
    return "framedag-" + sha256Hex(rawPub).substr(0, 12);
}

int64_t currentEpochSec()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

EvpPkeyPtr pkeyFromEd25519Jwk(const nlohmann::json& jwk)
{
    if (jsonString(jwk, "kty") != "OKP" || jsonString(jwk, "crv") != "Ed25519") {
        return nullptr;
    }
    auto x = base64UrlDecode(jsonString(jwk, "x"));
    if (!x || x->size() != 32) {
        return nullptr;
    }
    return EvpPkeyPtr(EVP_PKEY_new_raw_public_key(
        EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char*>(x->data()), x->size()));
}

EvpPkeyPtr pkeyFromRsaJwk(const nlohmann::json& jwk)
{
    if (jsonString(jwk, "kty") != "RSA") {
        return nullptr;
    }
    auto nBytes = base64UrlDecode(jsonString(jwk, "n"));
    auto eBytes = base64UrlDecode(jsonString(jwk, "e"));
    if (!nBytes || !eBytes || nBytes->empty() || eBytes->empty()) {
        return nullptr;
    }
    BnPtr n(BN_bin2bn(reinterpret_cast<const unsigned char*>(nBytes->data()),
                      static_cast<int>(nBytes->size()), nullptr));
    BnPtr e(BN_bin2bn(reinterpret_cast<const unsigned char*>(eBytes->data()),
                      static_cast<int>(eBytes->size()), nullptr));
    if (!n || !e) {
        return nullptr;
    }
    ParamBldPtr bld(OSSL_PARAM_BLD_new());
    if (!bld ||
        OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_N, n.get()) != 1 ||
        OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_E, e.get()) != 1) {
        return nullptr;
    }
    ParamPtr params(OSSL_PARAM_BLD_to_param(bld.get()));
    if (!params) {
        return nullptr;
    }
    EvpPkeyCtxPtr ctx(EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr));
    if (!ctx || EVP_PKEY_fromdata_init(ctx.get()) <= 0) {
        return nullptr;
    }
    EVP_PKEY* raw = nullptr;
    if (EVP_PKEY_fromdata(ctx.get(), &raw, EVP_PKEY_PUBLIC_KEY, params.get()) <= 0) {
        return nullptr;
    }
    return EvpPkeyPtr(raw);
}

std::vector<uint8_t> padTo(const std::string& bytes, size_t width)
{
    std::vector<uint8_t> out(width, 0);
    if (bytes.size() >= width) {
        std::copy(bytes.end() - static_cast<std::ptrdiff_t>(width), bytes.end(), out.begin());
    } else {
        std::copy(bytes.begin(), bytes.end(), out.end() - static_cast<std::ptrdiff_t>(bytes.size()));
    }
    return out;
}

EvpPkeyPtr pkeyFromEcP256Jwk(const nlohmann::json& jwk)
{
    if (jsonString(jwk, "kty") != "EC" || jsonString(jwk, "crv") != "P-256") {
        return nullptr;
    }
    auto xBytes = base64UrlDecode(jsonString(jwk, "x"));
    auto yBytes = base64UrlDecode(jsonString(jwk, "y"));
    if (!xBytes || !yBytes || xBytes->empty() || yBytes->empty() ||
        xBytes->size() > 32 || yBytes->size() > 32) {
        return nullptr;
    }
    auto xPad = padTo(*xBytes, 32);
    auto yPad = padTo(*yBytes, 32);
    std::vector<uint8_t> pub(65);
    pub[0] = 0x04;
    std::copy(xPad.begin(), xPad.end(), pub.begin() + 1);
    std::copy(yPad.begin(), yPad.end(), pub.begin() + 33);

    ParamBldPtr bld(OSSL_PARAM_BLD_new());
    if (!bld ||
        OSSL_PARAM_BLD_push_utf8_string(bld.get(), OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) != 1 ||
        OSSL_PARAM_BLD_push_octet_string(bld.get(), OSSL_PKEY_PARAM_PUB_KEY, pub.data(), pub.size()) != 1) {
        return nullptr;
    }
    ParamPtr params(OSSL_PARAM_BLD_to_param(bld.get()));
    if (!params) {
        return nullptr;
    }
    EvpPkeyCtxPtr ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr));
    if (!ctx || EVP_PKEY_fromdata_init(ctx.get()) <= 0) {
        return nullptr;
    }
    EVP_PKEY* raw = nullptr;
    if (EVP_PKEY_fromdata(ctx.get(), &raw, EVP_PKEY_PUBLIC_KEY, params.get()) <= 0) {
        return nullptr;
    }
    return EvpPkeyPtr(raw);
}

std::optional<std::vector<uint8_t>> rawEs256SigToDer(std::string_view rawSig)
{
    if (rawSig.size() != 64) {
        return std::nullopt;
    }
    BnPtr r(BN_bin2bn(reinterpret_cast<const unsigned char*>(rawSig.data()), 32, nullptr));
    BnPtr s(BN_bin2bn(reinterpret_cast<const unsigned char*>(rawSig.data() + 32), 32, nullptr));
    if (!r || !s) {
        return std::nullopt;
    }
    EcdsaSigPtr sig(ECDSA_SIG_new());
    if (!sig || ECDSA_SIG_set0(sig.get(), r.get(), s.get()) != 1) {
        return std::nullopt;
    }
    r.release();
    s.release();
    const int derLen = i2d_ECDSA_SIG(sig.get(), nullptr);
    if (derLen <= 0) {
        return std::nullopt;
    }
    std::vector<uint8_t> der(static_cast<size_t>(derLen));
    unsigned char* p = der.data();
    if (i2d_ECDSA_SIG(sig.get(), &p) != derLen) {
        return std::nullopt;
    }
    return der;
}

std::string bnParamToBase64Url(EVP_PKEY* pkey, const char* paramName)
{
    BIGNUM* bnRaw = nullptr;
    if (EVP_PKEY_get_bn_param(pkey, paramName, &bnRaw) != 1 || !bnRaw) {
        return "";
    }
    BnPtr bn(bnRaw);
    const int numBytes = BN_num_bytes(bn.get());
    std::vector<uint8_t> buf(static_cast<size_t>(numBytes > 0 ? numBytes : 1), 0);
    if (numBytes > 0) {
        BN_bn2bin(bn.get(), buf.data());
    }
    return base64UrlEncode(buf);
}

std::string bnParamToBase64UrlPadded(EVP_PKEY* pkey, const char* paramName, size_t width)
{
    BIGNUM* bnRaw = nullptr;
    if (EVP_PKEY_get_bn_param(pkey, paramName, &bnRaw) != 1 || !bnRaw) {
        return "";
    }
    BnPtr bn(bnRaw);
    std::vector<uint8_t> buf(width, 0);
    BN_bn2binpad(bn.get(), buf.data(), static_cast<int>(width));
    return base64UrlEncode(buf);
}

} // namespace

nlohmann::json Ed25519KeyPair::toPublicJwk() const
{
    return nlohmann::json{
        {"kty", "OKP"},
        {"crv", "Ed25519"},
        {"use", "sig"},
        {"alg", "EdDSA"},
        {"kid", kid},
        {"x", base64UrlEncode(publicRaw32)},
    };
}

Ed25519KeyPair Ed25519KeyPair::generate(const std::string& preferredKid)
{
    EvpPkeyCtxPtr ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr));
    EVP_PKEY* raw = nullptr;
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) <= 0 || EVP_PKEY_keygen(ctx.get(), &raw) <= 0) {
        throw std::runtime_error("Failed to generate Ed25519 key pair");
    }
    EvpPkeyPtr pkey(raw);
    size_t pubLen = 32;
    std::string rawPub(32, '\0');
    if (EVP_PKEY_get_raw_public_key(
            pkey.get(), reinterpret_cast<unsigned char*>(rawPub.data()), &pubLen) != 1 ||
        pubLen != 32) {
        throw std::runtime_error("Failed to extract Ed25519 raw public key");
    }

    Ed25519KeyPair kp;
    kp.publicRaw32 = rawPub;
    kp.privatePem = exportPrivatePem(pkey.get());
    kp.publicPem = exportPublicPem(pkey.get());
    kp.kid = preferredKid.empty() ? computeKidFromRaw(rawPub) : preferredKid;
    return kp;
}

std::optional<Ed25519KeyPair> Ed25519KeyPair::fromPrivatePem(const std::string& pem,
                                                             const std::string& preferredKid)
{
    BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
    if (!bio) {
        return std::nullopt;
    }
    EvpPkeyPtr pkey(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
    if (!pkey || EVP_PKEY_get_base_id(pkey.get()) != EVP_PKEY_ED25519) {
        return std::nullopt;
    }
    size_t pubLen = 32;
    std::string rawPub(32, '\0');
    if (EVP_PKEY_get_raw_public_key(
            pkey.get(), reinterpret_cast<unsigned char*>(rawPub.data()), &pubLen) != 1 ||
        pubLen != 32) {
        return std::nullopt;
    }
    Ed25519KeyPair kp;
    kp.publicRaw32 = rawPub;
    kp.privatePem = pem;
    kp.publicPem = exportPublicPem(pkey.get());
    kp.kid = preferredKid.empty() ? computeKidFromRaw(rawPub) : preferredKid;
    return kp;
}

Ed25519KeyPair Ed25519KeyPair::loadOrGenerate(const std::string& path)
{
    if (!path.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) {
            if (ec) {
                throw std::runtime_error("Failed to inspect JWT key file: " + path);
            }
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs) {
                throw std::runtime_error("Failed to open JWT key file: " + path);
            }
            std::ostringstream oss;
            oss << ifs.rdbuf();
            auto loaded = fromPrivatePem(oss.str());
            if (!loaded) {
                throw std::runtime_error("Invalid JWT private key file: " + path);
            }
            return *loaded;
        }
    }
    auto kp = generate();
    if (!path.empty()) {
        if (!writePrivateFileAtomic(path, kp.privatePem)) {
            throw std::runtime_error("Failed to write JWT key file: " + path);
        }
    }
    return kp;
}

std::string signJwtEd25519(const nlohmann::json& payload, const Ed25519KeyPair& keyPair)
{
    nlohmann::json header = {
        {"alg", "EdDSA"},
        {"typ", "JWT"},
    };
    if (!keyPair.kid.empty()) {
        header["kid"] = keyPair.kid;
    }
    const std::string signingInput =
        base64UrlEncode(header.dump()) + "." + base64UrlEncode(payload.dump());

    if (keyPair.privatePem.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        throw std::runtime_error("Ed25519 private key PEM too large");
    }
    BioPtr bio(BIO_new_mem_buf(keyPair.privatePem.data(), static_cast<int>(keyPair.privatePem.size())));
    EvpPkeyPtr pkey(bio ? PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr) : nullptr);
    if (!pkey) {
        throw std::runtime_error("Invalid Ed25519 private key PEM");
    }

    EvpMdCtxPtr mdCtx(EVP_MD_CTX_new());
    size_t sigLen = 64;
    std::vector<uint8_t> sig(64);
    if (!mdCtx ||
        EVP_DigestSignInit(mdCtx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1 ||
        EVP_DigestSign(mdCtx.get(),
                       sig.data(),
                       &sigLen,
                       reinterpret_cast<const unsigned char*>(signingInput.data()),
                       signingInput.size()) != 1) {
        throw std::runtime_error("Ed25519 JWT signing failed");
    }
    sig.resize(sigLen);
    return signingInput + "." + base64UrlEncode(sig);
}

std::string signJwtHs256(const nlohmann::json& payload,
                         std::string_view secret,
                         const std::string& kid)
{
    nlohmann::json header = {
        {"alg", "HS256"},
        {"typ", "JWT"},
    };
    if (!kid.empty()) {
        header["kid"] = kid;
    }
    const std::string signingInput =
        base64UrlEncode(header.dump()) + "." + base64UrlEncode(payload.dump());
    const std::string sigRaw = hmacSha256Raw(secret, signingInput);
    return signingInput + "." + base64UrlEncode(sigRaw);
}

std::optional<DecodedJwt> decodeJwtUnverified(std::string_view token)
{
    const size_t dot1 = token.find('.');
    if (dot1 == std::string_view::npos) {
        return std::nullopt;
    }
    const size_t dot2 = token.find('.', dot1 + 1);
    if (dot2 == std::string_view::npos || token.find('.', dot2 + 1) != std::string_view::npos) {
        return std::nullopt;
    }
    auto hdrStr = base64UrlDecode(token.substr(0, dot1));
    auto payStr = base64UrlDecode(token.substr(dot1 + 1, dot2 - dot1 - 1));
    auto sigRaw = base64UrlDecode(token.substr(dot2 + 1));
    if (!hdrStr || !payStr || !sigRaw) {
        return std::nullopt;
    }
    auto hdr = nlohmann::json::parse(*hdrStr, nullptr, false);
    auto pay = nlohmann::json::parse(*payStr, nullptr, false);
    if (hdr.is_discarded() || !hdr.is_object() || pay.is_discarded() || !pay.is_object()) {
        return std::nullopt;
    }
    return DecodedJwt{
        std::move(hdr),
        std::move(pay),
        std::string(token.substr(0, dot2)),
        std::move(*sigRaw),
    };
}

bool validateJwtClaims(const nlohmann::json& payload,
                       const JwtVerifyOptions& opts,
                       std::string& errorOut)
{
    const int64_t now = opts.nowEpochSec > 0 ? opts.nowEpochSec : currentEpochSec();
    const int64_t skew = opts.clockSkewSec >= 0 ? opts.clockSkewSec : 30;

    if (payload.contains("exp")) {
        int64_t exp = 0;
        if (!jsonInteger(payload, "exp", exp) ||
            exp > std::numeric_limits<int64_t>::max() - std::max<int64_t>(skew, 0)) {
            errorOut = "invalid exp claim";
            return false;
        }
        if (exp + skew < now) {
            errorOut = "token expired";
            return false;
        }
    } else if (opts.requireExp) {
        errorOut = "missing exp claim";
        return false;
    }

    if (payload.contains("nbf")) {
        int64_t nbf = 0;
        if (!jsonInteger(payload, "nbf", nbf) ||
            nbf < std::numeric_limits<int64_t>::min() + std::max<int64_t>(skew, 0)) {
            errorOut = "invalid nbf claim";
            return false;
        }
        if (nbf - skew > now) {
            errorOut = "token not yet valid";
            return false;
        }
    }

    if (!opts.expectedIssuer.empty()) {
        if (!payload.contains("iss") || !payload["iss"].is_string() ||
            payload["iss"].get<std::string>() != opts.expectedIssuer) {
            errorOut = "issuer mismatch";
            return false;
        }
    }

    if (!opts.expectedAudience.empty()) {
        bool audOk = false;
        if (payload.contains("aud")) {
            const auto& aud = payload["aud"];
            if (aud.is_string()) {
                audOk = (aud.get<std::string>() == opts.expectedAudience);
            } else if (aud.is_array()) {
                for (const auto& item : aud) {
                    if (item.is_string() && item.get<std::string>() == opts.expectedAudience) {
                        audOk = true;
                        break;
                    }
                }
            }
        }
        if (!audOk) {
            errorOut = "audience mismatch";
            return false;
        }
    }

    if (!opts.expectedType.empty()) {
        if (!payload.contains("type") || !payload["type"].is_string() ||
            payload["type"].get<std::string>() != opts.expectedType) {
            errorOut = "token type mismatch";
            return false;
        }
    }

    return true;
}

bool verifyDecodedJwtWithJwk(const DecodedJwt& decoded,
                             const nlohmann::json& jwk,
                             const JwtVerifyOptions& opts,
                             nlohmann::json& payloadOut,
                             std::string& errorOut)
{
    const std::string alg = jsonString(decoded.header, "alg");
    const std::string jwkAlg = jsonString(jwk, "alg");
    if (!jwkAlg.empty() && jwkAlg != alg) {
        errorOut = "algorithm mismatch with JWK";
        return false;
    }

    bool sigOk = false;
    if (alg == "EdDSA") {
        auto pkey = pkeyFromEd25519Jwk(jwk);
        if (!pkey) {
            errorOut = "invalid Ed25519 JWK";
            return false;
        }
        EvpMdCtxPtr mdCtx(EVP_MD_CTX_new());
        if (mdCtx &&
            EVP_DigestVerifyInit(mdCtx.get(), nullptr, nullptr, nullptr, pkey.get()) == 1 &&
            EVP_DigestVerify(mdCtx.get(),
                             reinterpret_cast<const unsigned char*>(decoded.signatureRaw.data()),
                             decoded.signatureRaw.size(),
                             reinterpret_cast<const unsigned char*>(decoded.signingInput.data()),
                             decoded.signingInput.size()) == 1) {
            sigOk = true;
        }
    } else if (alg == "RS256") {
        auto pkey = pkeyFromRsaJwk(jwk);
        if (!pkey) {
            errorOut = "invalid RSA JWK";
            return false;
        }
        EvpMdCtxPtr mdCtx(EVP_MD_CTX_new());
        if (mdCtx &&
            EVP_DigestVerifyInit(mdCtx.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) == 1 &&
            EVP_DigestVerifyUpdate(mdCtx.get(),
                                   decoded.signingInput.data(),
                                   decoded.signingInput.size()) == 1 &&
            EVP_DigestVerifyFinal(mdCtx.get(),
                                  reinterpret_cast<const unsigned char*>(decoded.signatureRaw.data()),
                                  decoded.signatureRaw.size()) == 1) {
            sigOk = true;
        }
    } else if (alg == "ES256") {
        auto pkey = pkeyFromEcP256Jwk(jwk);
        auto der = rawEs256SigToDer(decoded.signatureRaw);
        if (!pkey || !der) {
            errorOut = "invalid ES256 JWK or signature";
            return false;
        }
        EvpMdCtxPtr mdCtx(EVP_MD_CTX_new());
        if (mdCtx &&
            EVP_DigestVerifyInit(mdCtx.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) == 1 &&
            EVP_DigestVerifyUpdate(mdCtx.get(),
                                   decoded.signingInput.data(),
                                   decoded.signingInput.size()) == 1 &&
            EVP_DigestVerifyFinal(mdCtx.get(), der->data(), der->size()) == 1) {
            sigOk = true;
        }
    } else {
        errorOut = "unsupported JWT algorithm: " + alg;
        return false;
    }

    if (!sigOk) {
        errorOut = "invalid JWT signature";
        return false;
    }
    if (!validateJwtClaims(decoded.payload, opts, errorOut)) {
        return false;
    }
    payloadOut = decoded.payload;
    return true;
}

bool verifyJwtWithJwk(std::string_view token,
                      const nlohmann::json& jwk,
                      const JwtVerifyOptions& opts,
                      nlohmann::json& payloadOut,
                      std::string& errorOut)
{
    auto decoded = decodeJwtUnverified(token);
    if (!decoded) {
        errorOut = "malformed JWT";
        return false;
    }
    return verifyDecodedJwtWithJwk(*decoded, jwk, opts, payloadOut, errorOut);
}

bool verifyJwtWithJwks(std::string_view token,
                       const nlohmann::json& jwks,
                       const JwtVerifyOptions& opts,
                       nlohmann::json& payloadOut,
                       std::string& errorOut)
{
    auto decoded = decodeJwtUnverified(token);
    if (!decoded) {
        errorOut = "malformed JWT";
        return false;
    }
    if (!jwks.is_object() || !jwks.contains("keys") || !jwks["keys"].is_array()) {
        errorOut = "invalid JWKS document";
        return false;
    }
    const std::string kid = jsonString(decoded->header, "kid");
    const std::string alg = jsonString(decoded->header, "alg");

    bool matchedKid = false;
    std::string lastErr = "no matching JWK found";
    for (const auto& jwk : jwks["keys"]) {
        if (!jwk.is_object()) continue;
        if (!kid.empty()) {
            if (jsonString(jwk, "kid") != kid) continue;
            matchedKid = true;
        }
        const std::string kty = jsonString(jwk, "kty");
        if ((alg == "EdDSA" && kty != "OKP") ||
            (alg == "RS256" && kty != "RSA") ||
            (alg == "ES256" && kty != "EC")) {
            continue;
        }
        if (verifyDecodedJwtWithJwk(*decoded, jwk, opts, payloadOut, lastErr)) {
            return true;
        }
        if (matchedKid) {
            errorOut = lastErr;
            return false;
        }
    }
    errorOut = lastErr;
    return false;
}

bool verifyJwtHs256(std::string_view token,
                    std::string_view secret,
                    const JwtVerifyOptions& opts,
                    nlohmann::json& payloadOut,
                    std::string& errorOut)
{
    auto decoded = decodeJwtUnverified(token);
    if (!decoded) {
        errorOut = "malformed JWT";
        return false;
    }
    if (jsonString(decoded->header, "alg") != "HS256") {
        errorOut = "unexpected JWT algorithm";
        return false;
    }
    const std::string expectedSig = hmacSha256Raw(secret, decoded->signingInput);
    if (!constantTimeEquals(expectedSig, decoded->signatureRaw)) {
        errorOut = "invalid JWT signature";
        return false;
    }
    if (!validateJwtClaims(decoded->payload, opts, errorOut)) {
        return false;
    }
    payloadOut = std::move(decoded->payload);
    return true;
}

std::optional<nlohmann::json> publicJwkFromPem(const std::string& pem,
                                               const std::string& kid,
                                               const std::string& alg)
{
    if (pem.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
    if (!bio) {
        return std::nullopt;
    }
    EvpPkeyPtr pkey(PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr));
    if (!pkey) {
        return std::nullopt;
    }
    const int id = EVP_PKEY_get_base_id(pkey.get());
    if (id == EVP_PKEY_ED25519) {
        size_t len = 32;
        std::string raw(32, '\0');
        if (EVP_PKEY_get_raw_public_key(
                pkey.get(), reinterpret_cast<unsigned char*>(raw.data()), &len) != 1) {
            return std::nullopt;
        }
        nlohmann::json jwk = {
            {"kty", "OKP"},
            {"crv", "Ed25519"},
            {"use", "sig"},
            {"alg", alg.empty() ? "EdDSA" : alg},
            {"x", base64UrlEncode(raw)},
        };
        if (!kid.empty()) jwk["kid"] = kid;
        return jwk;
    }
    if (id == EVP_PKEY_RSA) {
        const std::string n = bnParamToBase64Url(pkey.get(), OSSL_PKEY_PARAM_RSA_N);
        const std::string e = bnParamToBase64Url(pkey.get(), OSSL_PKEY_PARAM_RSA_E);
        if (n.empty() || e.empty()) return std::nullopt;
        nlohmann::json jwk = {
            {"kty", "RSA"},
            {"use", "sig"},
            {"alg", alg.empty() ? "RS256" : alg},
            {"n", n},
            {"e", e},
        };
        if (!kid.empty()) jwk["kid"] = kid;
        return jwk;
    }
    if (id == EVP_PKEY_EC) {
        const std::string x = bnParamToBase64UrlPadded(pkey.get(), OSSL_PKEY_PARAM_EC_PUB_X, 32);
        const std::string y = bnParamToBase64UrlPadded(pkey.get(), OSSL_PKEY_PARAM_EC_PUB_Y, 32);
        if (x.empty() || y.empty()) return std::nullopt;
        nlohmann::json jwk = {
            {"kty", "EC"},
            {"crv", "P-256"},
            {"use", "sig"},
            {"alg", alg.empty() ? "ES256" : alg},
            {"x", x},
            {"y", y},
        };
        if (!kid.empty()) jwk["kid"] = kid;
        return jwk;
    }
    return std::nullopt;
}

} // namespace framedag_auth
