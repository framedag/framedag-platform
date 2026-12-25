// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <vector>

#include "CredentialVault.h"
#include "device/DeviceScannerHub.h"
#include "device/DhipScanner.h"
#include "device/MdnsAndLocalScanner.h"
#include "device/OnvifClient.h"
#include "device/SADPScanner.h"
#include "test_support.h"

namespace {

using namespace framedag_test;
using namespace std::chrono_literals;

std::vector<uint8_t> buildMockMdnsReply() {
    auto pushName = [](std::vector<uint8_t>& b, const std::string& n) {
        size_t s = 0;
        while (s < n.size()) {
            size_t d = n.find('.', s);
            size_t e = d == std::string::npos ? n.size() : d;
            b.push_back(static_cast<uint8_t>(e - s));
            b.insert(b.end(), n.begin() + static_cast<ptrdiff_t>(s),
                     n.begin() + static_cast<ptrdiff_t>(e));
            if (d == std::string::npos) break;
            s = d + 1;
        }
        b.push_back(0);
    };
    auto pushU16 = [](std::vector<uint8_t>& b, uint16_t v) {
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        b.push_back(static_cast<uint8_t>(v & 0xFF));
    };
    auto pushU32 = [](std::vector<uint8_t>& b, uint32_t v) {
        b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        b.push_back(static_cast<uint8_t>(v & 0xFF));
    };

    std::vector<uint8_t> pkt(12, 0);
    pkt[2] = 0x84; // QR=1, AA=1
    pkt[7] = 3;    // ANCOUNT = 3 (PTR + SRV + A)

    const std::string svc = "_rtsp._tcp.local";
    const std::string inst = "cam01._rtsp._tcp.local";
    const std::string host = "cam01.local";

    // PTR
    pushName(pkt, svc);
    pushU16(pkt, 12);
    pushU16(pkt, 1);
    pushU32(pkt, 120);
    std::vector<uint8_t> ptrRd;
    pushName(ptrRd, inst);
    pushU16(pkt, static_cast<uint16_t>(ptrRd.size()));
    pkt.insert(pkt.end(), ptrRd.begin(), ptrRd.end());

    // SRV
    pushName(pkt, inst);
    pushU16(pkt, 33);
    pushU16(pkt, 1);
    pushU32(pkt, 120);
    std::vector<uint8_t> srvRd;
    pushU16(srvRd, 0);
    pushU16(srvRd, 0);
    pushU16(srvRd, 8554);
    pushName(srvRd, host);
    pushU16(pkt, static_cast<uint16_t>(srvRd.size()));
    pkt.insert(pkt.end(), srvRd.begin(), srvRd.end());

    // A
    pushName(pkt, host);
    pushU16(pkt, 1);
    pushU16(pkt, 1);
    pushU32(pkt, 120);
    pushU16(pkt, 4);
    pkt.push_back(192);
    pkt.push_back(168);
    pkt.push_back(1);
    pkt.push_back(88);
    return pkt;
}

void flipChar(std::string& text, size_t pos) {
    text[pos] = (text[pos] == 'A') ? 'B' : 'A';
}

} // namespace

TEST(CredentialVaultTest, AesGcmEncryptDecryptPlaintextCompatAndTamperReject) {
    EnvGuard env({"FRAMEDAG_CREDENTIAL_KEY"});
    TempDir dir("framedag_vault_key");
    ASSERT_TRUE(dir.valid());
    const auto keyPath = dir / "vf_test_vault.key";

    framedag_auth::CredentialVault vault;
    std::string err;
    ASSERT_TRUE(vault.init(keyPath.string(), err)) << err;

    const std::string secret = R"({"username":"admin","password":"SuperSecret#2026"})";
    const auto cipherOpt = vault.encrypt(secret);
    ASSERT_TRUE(cipherOpt.has_value());
    const std::string cipher = *cipherOpt;
    EXPECT_TRUE(framedag_auth::CredentialVault::isEncrypted(cipher));
    EXPECT_EQ(cipher.find("SuperSecret"), std::string::npos);

    std::string decrypted;
    ASSERT_TRUE(vault.decrypt(cipher, decrypted));
    EXPECT_EQ(decrypted, secret);

    // Tamper check
    std::string tampered = cipher;
    const auto lastData = tampered.find_last_not_of('=');
    ASSERT_NE(lastData, std::string::npos);
    ASSERT_GT(lastData, std::string("enc:v1:").size() + 4);
    flipChar(tampered, lastData - 1);
    EXPECT_FALSE(vault.decrypt(tampered, decrypted));

    // Legacy plaintext backward compatibility
    const std::string legacy = R"({"username":"legacy"})";
    ASSERT_TRUE(vault.decrypt(legacy, decrypted));
    EXPECT_EQ(decrypted, legacy);
}

TEST(DeviceDiscoveryTest, LoopbackMultiProtocolScanAndDedup) {
    uint16_t sadpPort = 0, onvifPort = 0, dhipPort = 0, mdnsPort = 0;
    auto sadpFd = bindUdpLoopback(sadpPort);
    auto onvifFd = bindUdpLoopback(onvifPort);
    auto dhipFd = bindUdpLoopback(dhipPort);
    auto mdnsFd = bindUdpLoopback(mdnsPort);
    ASSERT_TRUE(sadpFd.valid());
    ASSERT_TRUE(onvifFd.valid());
    ASSERT_TRUE(dhipFd.valid());
    ASSERT_TRUE(mdnsFd.valid());

    auto serve = [](int fd,
                    std::function<void(int, const sockaddr_in&, socklen_t,
                                       std::span<const uint8_t>)> fn) {
        return std::jthread(
            [fd, fn = std::move(fn)](std::stop_token stopToken) {
                std::array<uint8_t, 8192> buf{};
                while (!stopToken.stop_requested()) {
                    pollfd pfd{fd, POLLIN, 0};
                    if (::poll(&pfd, 1, 20) <= 0) continue;
                    sockaddr_in src{};
                    socklen_t sl = sizeof(src);
                    const ssize_t n =
                        ::recvfrom(fd, buf.data(), buf.size(), 0,
                                   reinterpret_cast<sockaddr*>(&src), &sl);
                    if (n > 0) {
                        fn(fd, src, sl, std::span<const uint8_t>(
                                                buf.data(), static_cast<size_t>(n)));
                    }
                }
            });
    };

    auto tSadp = serve(
        sadpFd.get(),
        [](int fd, const sockaddr_in& src, socklen_t, std::span<const uint8_t>) {
            const std::string r1 =
                "<ProbeMatch><DeviceDescription>DS-2CD3T47G2-LS</DeviceDescription>"
                "<DeviceSN>HIK-SN-001</DeviceSN><MAC>AA-BB-CC-DD-EE-01</MAC>"
                "<IPv4Address>192.168.1.50</IPv4Address><HttpPort>80</HttpPort>"
                "<RTSPPort>554</RTSPPort><CommandPort>8000</CommandPort>"
                "<SoftwareVersion>V5.7.15</SoftwareVersion><Activated>false</Activated>"
                "<DigitalChannelNum>4</DigitalChannelNum></ProbeMatch>";
            // Duplicate reply with same MAC to test dedup
            sendUdp(fd, r1, src);
            sendUdp(fd, r1, src);
        });

    auto tOnvif = serve(
        onvifFd.get(),
        [](int fd, const sockaddr_in& src, socklen_t, std::span<const uint8_t>) {
            const std::string r =
                "<e:Envelope><e:Body><d:ProbeMatches><d:ProbeMatch>"
                "<w:EndpointReference><w:Address>urn:uuid:1111-2222-3333</w:Address>"
                "</w:EndpointReference>"
                "<d:XAddrs>http://192.168.1.60:8080/onvif/device_service</d:XAddrs>"
                "<d:Scopes>onvif://www.onvif.org/hardware/IPC-4K "
                "onvif://www.onvif.org/name/GateCam</d:Scopes>"
                "</d:ProbeMatch></d:ProbeMatches></e:Body></e:Envelope>";
            sendUdp(fd, r, src);
        });

    auto tDhip = serve(
        dhipFd.get(),
        [](int fd, const sockaddr_in& src, socklen_t, std::span<const uint8_t>) {
            const std::string body =
                R"({"mac":"11:22:33:44:55:66","method":"client.notifyDevInfo","params":{"deviceInfo":{"DeviceType":"DH-IPC-HFW","SerialNo":"DH-SN-009","IPv4Address":{"IPAddress":"192.168.1.70"},"HttpPort":80,"RtspPort":554,"Init":1,"VideoInputChannels":1}}})";
            std::vector<uint8_t> pkt(32 + body.size(), 0);
            pkt[0] = 0x20;
            std::ranges::transform(body, pkt.begin() + 32, [](char c) {
                return static_cast<uint8_t>(c);
            });
            sendUdp(fd, std::span<const uint8_t>(pkt), src);
        });

    auto tMdns = serve(
        mdnsFd.get(),
        [](int fd, const sockaddr_in& src, socklen_t, std::span<const uint8_t>) {
            auto pkt = buildMockMdnsReply();
            sendUdp(fd, std::span<const uint8_t>(pkt), src);
        });

    framedag_device::DeviceScanOptions opts;
    opts.protocols = {"hik_sadp", "onvif", "dahua_dhip", "mdns"};
    opts.timeoutMs = 500;
    opts.targetIpOverride = "127.0.0.1";
    opts.sadpPortOverride = sadpPort;
    opts.onvifPortOverride = onvifPort;
    opts.dhipPortOverride = dhipPort;
    opts.mdnsPortOverride = mdnsPort;

    auto found = framedag_device::DeviceScannerHub::scan(opts);

    bool gotHik = false, gotOnvif = false, gotDahua = false, gotMdns = false;
    int hikCount = 0;
    for (const auto& d : found) {
        if (d.protocol == "hik_sadp") {
            ++hikCount;
            gotHik = true;
            EXPECT_EQ(d.serialNumber, "HIK-SN-001");
            EXPECT_FALSE(d.activated);
            EXPECT_EQ(d.channelCount, 4);
        } else if (d.protocol == "onvif") {
            gotOnvif = true;
            EXPECT_EQ(d.host, "192.168.1.60");
            EXPECT_EQ(d.port, 8080);
        } else if (d.protocol == "dahua_dhip") {
            gotDahua = true;
            EXPECT_EQ(d.host, "192.168.1.70");
            EXPECT_EQ(d.serialNumber, "DH-SN-009");
        } else if (d.protocol == "mdns") {
            gotMdns = true;
            EXPECT_EQ(d.host, "192.168.1.88");
            EXPECT_EQ(d.rtspPort, 8554);
        }
    }
    EXPECT_TRUE(gotHik);
    EXPECT_EQ(hikCount, 1); // deduplicated!
    EXPECT_TRUE(gotOnvif);
    EXPECT_TRUE(gotDahua);
    EXPECT_TRUE(gotMdns);

    // Also test CIDR expansion cap
    auto ips = framedag_device::MdnsAndLocalScanner::expandCidrOrRange("192.168.1.0/16", 254);
    EXPECT_EQ(ips.size(), 254u);

    tSadp.request_stop();
    tOnvif.request_stop();
    tDhip.request_stop();
    tMdns.request_stop();
}

TEST(CredentialVaultTest, EnvOverridesFileFormatsAndInvalidInputs) {
    EnvGuard env({"FRAMEDAG_CREDENTIAL_KEY"});

    std::string err;
    framedag_auth::CredentialVault vault;

    // Uninitialized encrypt/decrypt behavior and invalid inputs.
    EXPECT_FALSE(vault.encrypt("plain").has_value());
    const auto emptyUninit = vault.encrypt("");
    ASSERT_TRUE(emptyUninit.has_value());
    EXPECT_TRUE(emptyUninit->empty());
    EXPECT_FALSE(vault.isInitialized());
    std::string out;
    EXPECT_FALSE(vault.decrypt("enc:v1:invalid", out));
    EXPECT_FALSE(vault.decrypt("enc:v1:AAAA", out));
    EXPECT_TRUE(vault.decrypt("", out));
    EXPECT_TRUE(out.empty());
    EXPECT_FALSE(vault.init("", err));
    EXPECT_NE(err.find("empty"), std::string::npos);

    // 64-char hex env key.
    env.set("FRAMEDAG_CREDENTIAL_KEY",
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    ASSERT_TRUE(vault.init("/unused/path", err)) << err;
    const auto encHexOpt = vault.encrypt("hex-secret");
    ASSERT_TRUE(encHexOpt.has_value());
    const std::string encHex = *encHexOpt;
    EXPECT_TRUE(framedag_auth::CredentialVault::isEncrypted(encHex));
    ASSERT_TRUE(vault.decrypt(encHex, out));
    EXPECT_EQ(out, "hex-secret");

    // Raw 32-byte env key.
    const std::string rawKey("0123456789abcdef0123456789abcdef", 32);
    env.set("FRAMEDAG_CREDENTIAL_KEY", rawKey);
    framedag_auth::CredentialVault vaultRaw;
    ASSERT_TRUE(vaultRaw.init("/unused/path", err)) << err;
    std::string outRaw;
    const auto encRawOpt = vaultRaw.encrypt("raw-secret");
    ASSERT_TRUE(encRawOpt.has_value());
    ASSERT_TRUE(vaultRaw.decrypt(*encRawOpt, outRaw));
    EXPECT_EQ(outRaw, "raw-secret");

    // Passphrase env key is deterministically derived with whitespace trimming.
    env.set("FRAMEDAG_CREDENTIAL_KEY", "  pass phrase key  ");
    framedag_auth::CredentialVault vaultPass1;
    framedag_auth::CredentialVault vaultPass2;
    ASSERT_TRUE(vaultPass1.init("/unused/path", err)) << err;
    ASSERT_TRUE(vaultPass2.init("/unused/path", err)) << err;
    const auto encPassOpt = vaultPass1.encrypt("pass-secret");
    ASSERT_TRUE(encPassOpt.has_value());
    ASSERT_TRUE(vaultPass2.decrypt(*encPassOpt, out));
    EXPECT_EQ(out, "pass-secret");

    // File-based key in hex-with-newline format, raw 32-byte format, and invalid format.
    env.unset("FRAMEDAG_CREDENTIAL_KEY");
    TempDir dir("framedag_vault_test");
    ASSERT_TRUE(dir.valid());
    const auto hexFile = dir / "hex.key";
    {
        std::ofstream ofs(hexFile);
        ofs << "  abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789 \n";
    }
    framedag_auth::CredentialVault vaultFileHex;
    ASSERT_TRUE(vaultFileHex.init(hexFile.string(), err)) << err;
    const auto encFileOpt = vaultFileHex.encrypt("file-hex");
    ASSERT_TRUE(encFileOpt.has_value());
    ASSERT_TRUE(vaultFileHex.decrypt(*encFileOpt, out));
    EXPECT_EQ(out, "file-hex");

    const auto rawFile = dir / "raw.key";
    {
        std::ofstream ofs(rawFile, std::ios::binary);
        ofs.write(rawKey.data(), static_cast<std::streamsize>(rawKey.size()));
    }
    framedag_auth::CredentialVault vaultFileRaw;
    ASSERT_TRUE(vaultFileRaw.init(rawFile.string(), err)) << err;
    const auto encFileRawOpt = vaultFileRaw.encrypt("file-raw");
    ASSERT_TRUE(encFileRawOpt.has_value());
    ASSERT_TRUE(vaultFileRaw.decrypt(*encFileRawOpt, out));
    EXPECT_EQ(out, "file-raw");

    const auto badFile = dir / "bad.key";
    {
        std::ofstream ofs(badFile);
        ofs << "short-invalid-key";
    }
    framedag_auth::CredentialVault vaultBad;
    EXPECT_FALSE(vaultBad.init(badFile.string(), err));
    EXPECT_NE(err.find("Invalid credential key format"), std::string::npos);

    // Empty plaintext and tampered tag/ciphertext in initialized vault.
    const auto emptyInit = vault.encrypt("");
    ASSERT_TRUE(emptyInit.has_value());
    EXPECT_TRUE(emptyInit->empty());
    std::string tampered = encHex;
    // Flip a meaningful base64 data character (avoid trailing padding bits).
    const size_t tamperPos = std::string("enc:v1:").size() + 4;
    flipChar(tampered, tamperPos);
    EXPECT_FALSE(vault.decrypt(tampered, out));
}
