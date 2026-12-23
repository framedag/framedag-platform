#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "CredentialVault.h"
#include "device/DeviceScannerHub.h"
#include "device/DhipScanner.h"
#include "device/MdnsAndLocalScanner.h"
#include "device/OnvifClient.h"
#include "device/SADPScanner.h"

namespace {

int bindUdpEphemeral(uint16_t& outPort) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    EXPECT_GE(fd, 0);
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
    addr.sin_port = 0;
    EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    socklen_t len = sizeof(addr);
    EXPECT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len), 0);
    outPort = ntohs(addr.sin_port);
    return fd;
}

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
    pushU16(pkt, 12); pushU16(pkt, 1); pushU32(pkt, 120);
    std::vector<uint8_t> ptrRd; pushName(ptrRd, inst);
    pushU16(pkt, static_cast<uint16_t>(ptrRd.size()));
    pkt.insert(pkt.end(), ptrRd.begin(), ptrRd.end());

    // SRV
    pushName(pkt, inst);
    pushU16(pkt, 33); pushU16(pkt, 1); pushU32(pkt, 120);
    std::vector<uint8_t> srvRd;
    pushU16(srvRd, 0); pushU16(srvRd, 0); pushU16(srvRd, 8554); pushName(srvRd, host);
    pushU16(pkt, static_cast<uint16_t>(srvRd.size()));
    pkt.insert(pkt.end(), srvRd.begin(), srvRd.end());

    // A
    pushName(pkt, host);
    pushU16(pkt, 1); pushU16(pkt, 1); pushU32(pkt, 120);
    pushU16(pkt, 4);
    pkt.push_back(192); pkt.push_back(168); pkt.push_back(1); pkt.push_back(88);
    return pkt;
}

} // namespace

TEST(CredentialVaultTest, AesGcmEncryptDecryptPlaintextCompatAndTamperReject) {
    const auto keyPath = std::filesystem::temp_directory_path() / "vf_test_vault.key";
    std::filesystem::remove(keyPath);

    framedag_auth::CredentialVault vault;
    std::string err;
    ASSERT_TRUE(vault.init(keyPath.string(), err)) << err;

    const std::string secret = R"({"username":"admin","password":"SuperSecret#2026"})";
    const std::string cipher = vault.encrypt(secret);
    EXPECT_TRUE(framedag_auth::CredentialVault::isEncrypted(cipher));
    EXPECT_EQ(cipher.find("SuperSecret"), std::string::npos);

    std::string decrypted;
    ASSERT_TRUE(vault.decrypt(cipher, decrypted));
    EXPECT_EQ(decrypted, secret);

    // Tamper check
    std::string tampered = cipher;
    tampered[tampered.size() - 2] = (tampered[tampered.size() - 2] == 'A') ? 'B' : 'A';
    EXPECT_FALSE(vault.decrypt(tampered, decrypted));

    // Legacy plaintext backward compatibility
    const std::string legacy = R"({"username":"legacy"})";
    ASSERT_TRUE(vault.decrypt(legacy, decrypted));
    EXPECT_EQ(decrypted, legacy);

    std::filesystem::remove(keyPath);
}

TEST(DeviceDiscoveryTest, LoopbackMultiProtocolScanAndDedup) {
    uint16_t sadpPort = 0, onvifPort = 0, dhipPort = 0, mdnsPort = 0;
    int sadpFd = bindUdpEphemeral(sadpPort);
    int onvifFd = bindUdpEphemeral(onvifPort);
    int dhipFd = bindUdpEphemeral(dhipPort);
    int mdnsFd = bindUdpEphemeral(mdnsPort);

    std::atomic<bool> stop{false};

    auto serve = [&](int fd, std::function<void(int, const sockaddr_in&, socklen_t, const uint8_t*, ssize_t)> fn) {
        return std::thread([=, &stop]() {
            uint8_t buf[8192];
            while (!stop.load()) {
                pollfd pfd{fd, POLLIN, 0};
                if (::poll(&pfd, 1, 50) <= 0) continue;
                sockaddr_in src{};
                socklen_t sl = sizeof(src);
                ssize_t n = ::recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&src), &sl);
                if (n > 0) fn(fd, src, sl, buf, n);
            }
        });
    };

    auto tSadp = serve(sadpFd, [](int fd, const sockaddr_in& src, socklen_t sl, const uint8_t*, ssize_t) {
        const std::string r1 =
            "<ProbeMatch><DeviceDescription>DS-2CD3T47G2-LS</DeviceDescription>"
            "<DeviceSN>HIK-SN-001</DeviceSN><MAC>AA-BB-CC-DD-EE-01</MAC>"
            "<IPv4Address>192.168.1.50</IPv4Address><HttpPort>80</HttpPort>"
            "<RTSPPort>554</RTSPPort><CommandPort>8000</CommandPort>"
            "<SoftwareVersion>V5.7.15</SoftwareVersion><Activated>false</Activated>"
            "<DigitalChannelNum>4</DigitalChannelNum></ProbeMatch>";
        // Duplicate reply with same MAC to test dedup
        ::sendto(fd, r1.data(), r1.size(), 0, reinterpret_cast<const sockaddr*>(&src), sl);
        ::sendto(fd, r1.data(), r1.size(), 0, reinterpret_cast<const sockaddr*>(&src), sl);
    });

    auto tOnvif = serve(onvifFd, [](int fd, const sockaddr_in& src, socklen_t sl, const uint8_t*, ssize_t) {
        const std::string r =
            "<e:Envelope><e:Body><d:ProbeMatches><d:ProbeMatch>"
            "<w:EndpointReference><w:Address>urn:uuid:1111-2222-3333</w:Address></w:EndpointReference>"
            "<d:XAddrs>http://192.168.1.60:8080/onvif/device_service</d:XAddrs>"
            "<d:Scopes>onvif://www.onvif.org/hardware/IPC-4K onvif://www.onvif.org/name/GateCam</d:Scopes>"
            "</d:ProbeMatch></d:ProbeMatches></e:Body></e:Envelope>";
        ::sendto(fd, r.data(), r.size(), 0, reinterpret_cast<const sockaddr*>(&src), sl);
    });

    auto tDhip = serve(dhipFd, [](int fd, const sockaddr_in& src, socklen_t sl, const uint8_t*, ssize_t) {
        const std::string body =
            R"({"mac":"11:22:33:44:55:66","method":"client.notifyDevInfo","params":{"deviceInfo":{"DeviceType":"DH-IPC-HFW","SerialNo":"DH-SN-009","IPv4Address":{"IPAddress":"192.168.1.70"},"HttpPort":80,"RtspPort":554,"Init":1,"VideoInputChannels":1}}})";
        std::vector<uint8_t> pkt(32 + body.size(), 0);
        pkt[0] = 0x20;
        std::memcpy(pkt.data() + 32, body.data(), body.size());
        ::sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<const sockaddr*>(&src), sl);
    });

    auto tMdns = serve(mdnsFd, [](int fd, const sockaddr_in& src, socklen_t sl, const uint8_t*, ssize_t) {
        auto pkt = buildMockMdnsReply();
        ::sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<const sockaddr*>(&src), sl);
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

    stop.store(true);
    tSadp.join();
    tOnvif.join();
    tDhip.join();
    tMdns.join();
    ::close(sadpFd);
    ::close(onvifFd);
    ::close(dhipFd);
    ::close(mdnsFd);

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
}

TEST(CredentialVaultTest, EnvOverridesFileFormatsAndInvalidInputs) {
    struct EnvGuard {
        std::optional<std::string> old;
        EnvGuard() {
            if (const char* v = std::getenv("FRAMEDAG_CREDENTIAL_KEY")) old = std::string(v);
            unsetenv("FRAMEDAG_CREDENTIAL_KEY");
        }
        ~EnvGuard() {
            if (old) setenv("FRAMEDAG_CREDENTIAL_KEY", old->c_str(), 1);
            else unsetenv("FRAMEDAG_CREDENTIAL_KEY");
        }
    } envGuard;

    std::string err;
    framedag_auth::CredentialVault vault;

    // Uninitialized encrypt/decrypt behavior and invalid inputs.
    EXPECT_EQ(vault.encrypt("plain"), "plain");
    EXPECT_EQ(vault.encrypt(""), "");
    EXPECT_FALSE(vault.isInitialized());
    std::string out;
    EXPECT_FALSE(vault.decrypt("enc:v1:invalid", out));
    EXPECT_FALSE(vault.decrypt("enc:v1:AAAA", out));
    EXPECT_TRUE(vault.decrypt("", out));
    EXPECT_TRUE(out.empty());
    EXPECT_FALSE(vault.init("", err));
    EXPECT_NE(err.find("empty"), std::string::npos);

    // 64-char hex env key.
    setenv("FRAMEDAG_CREDENTIAL_KEY",
           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 1);
    ASSERT_TRUE(vault.init("/unused/path", err)) << err;
    const std::string encHex = vault.encrypt("hex-secret");
    EXPECT_TRUE(framedag_auth::CredentialVault::isEncrypted(encHex));
    ASSERT_TRUE(vault.decrypt(encHex, out));
    EXPECT_EQ(out, "hex-secret");

    // Raw 32-byte env key.
    const std::string rawKey("0123456789abcdef0123456789abcdef", 32);
    setenv("FRAMEDAG_CREDENTIAL_KEY", rawKey.c_str(), 1);
    framedag_auth::CredentialVault vaultRaw;
    ASSERT_TRUE(vaultRaw.init("/unused/path", err)) << err;
    std::string outRaw;
    const std::string encRaw = vaultRaw.encrypt("raw-secret");
    ASSERT_TRUE(vaultRaw.decrypt(encRaw, outRaw));
    EXPECT_EQ(outRaw, "raw-secret");

    // Passphrase env key is deterministically derived with whitespace trimming.
    setenv("FRAMEDAG_CREDENTIAL_KEY", "  pass phrase key  ", 1);
    framedag_auth::CredentialVault vaultPass1;
    framedag_auth::CredentialVault vaultPass2;
    ASSERT_TRUE(vaultPass1.init("/unused/path", err)) << err;
    ASSERT_TRUE(vaultPass2.init("/unused/path", err)) << err;
    const std::string encPass = vaultPass1.encrypt("pass-secret");
    ASSERT_TRUE(vaultPass2.decrypt(encPass, out));
    EXPECT_EQ(out, "pass-secret");

    // File-based key in hex-with-newline format, raw 32-byte format, and invalid format.
    unsetenv("FRAMEDAG_CREDENTIAL_KEY");
    const auto tmpDir = std::filesystem::temp_directory_path() /
                        ("framedag_vault_test_" +
                         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::create_directories(tmpDir);
    const auto hexFile = tmpDir / "hex.key";
    {
        std::ofstream ofs(hexFile);
        ofs << "  abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789 \n";
    }
    framedag_auth::CredentialVault vaultFileHex;
    ASSERT_TRUE(vaultFileHex.init(hexFile.string(), err)) << err;
    const std::string encFile = vaultFileHex.encrypt("file-hex");
    ASSERT_TRUE(vaultFileHex.decrypt(encFile, out));
    EXPECT_EQ(out, "file-hex");

    const auto rawFile = tmpDir / "raw.key";
    {
        std::ofstream ofs(rawFile, std::ios::binary);
        ofs.write(rawKey.data(), static_cast<std::streamsize>(rawKey.size()));
    }
    framedag_auth::CredentialVault vaultFileRaw;
    ASSERT_TRUE(vaultFileRaw.init(rawFile.string(), err)) << err;
    ASSERT_TRUE(vaultFileRaw.decrypt(vaultFileRaw.encrypt("file-raw"), out));
    EXPECT_EQ(out, "file-raw");

    const auto badFile = tmpDir / "bad.key";
    {
        std::ofstream ofs(badFile);
        ofs << "short-invalid-key";
    }
    framedag_auth::CredentialVault vaultBad;
    EXPECT_FALSE(vaultBad.init(badFile.string(), err));
    EXPECT_NE(err.find("Invalid credential key format"), std::string::npos);

    // Empty plaintext and tampered tag/ciphertext in initialized vault.
    EXPECT_EQ(vault.encrypt(""), "");
    std::string tampered = encHex;
    // Flip a meaningful base64 data character (avoid trailing padding bits).
    const size_t tamperPos = std::string("enc:v1:").size() + 4;
    tampered[tamperPos] = tampered[tamperPos] == 'A' ? 'B' : 'A';
    EXPECT_FALSE(vault.decrypt(tampered, out));

    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
}
