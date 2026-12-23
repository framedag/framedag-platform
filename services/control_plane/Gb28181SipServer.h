// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CONTROL_PLANE_GB28181_SIP_SERVER_H_
#define FRAMEDAG_CONTROL_PLANE_GB28181_SIP_SERVER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace framedag_cp {

struct Gb28181Config {
    std::string bindHost = "127.0.0.1";
    uint16_t port = 5060;
    std::string sipId = "34020000002000000001";
    std::string realm = "3402000000";
    std::string password = "framedag28181";
    int keepaliveTimeoutSec = 180;
};

struct Gb28181Channel {
    std::string deviceId; // 20-digit channel ID
    std::string name;
    std::string manufacturer;
    std::string model;
    std::string status = "online";
    bool ptzSupported = false;
    double longitude = 0.0;
    double latitude = 0.0;
};

struct Gb28181DeviceSession {
    std::string gbDeviceId;
    std::string remoteIp;
    uint16_t remotePort = 5060;
    std::string status = "online";
    int expiresSec = 3600;
    int64_t lastRegisterMs = 0;
    int64_t lastKeepaliveMs = 0;
    std::vector<Gb28181Channel> channels;
};

class Gb28181SipServer {
public:
    using RegisterCallback = std::function<void(const Gb28181DeviceSession&)>;
    using CatalogCallback = std::function<void(const std::string& gbDeviceId,
                                               const std::vector<Gb28181Channel>&)>;
    using OfflineCallback = std::function<void(const std::string& gbDeviceId)>;
    using AlarmCallback = std::function<void(const std::string& gbDeviceId, const nlohmann::json&)>;

    explicit Gb28181SipServer(Gb28181Config cfg);
    ~Gb28181SipServer();

    bool start(std::string& errorOut);
    void stop();

    uint16_t boundPort() const { return m_boundPort.load(); }
    const Gb28181Config& config() const { return m_cfg; }

    void setRegisterCallback(RegisterCallback cb) { m_onRegister = std::move(cb); }
    void setCatalogCallback(CatalogCallback cb) { m_onCatalog = std::move(cb); }
    void setOfflineCallback(OfflineCallback cb) { m_onOffline = std::move(cb); }
    void setAlarmCallback(AlarmCallback cb) { m_onAlarm = std::move(cb); }

    std::vector<Gb28181DeviceSession> listRegisteredDevices() const;

    bool queryCatalog(const std::string& gbDeviceId, std::string& errorOut);
    bool sendInvite(const std::string& gbDeviceId,
                    const std::string& channelId,
                    const std::string& receiveIp,
                    uint16_t receivePort,
                    uint32_t ssrc,
                    bool useTcp,
                    std::string& callIdOut,
                    std::string& errorOut);
    bool sendBye(const std::string& callId, std::string& errorOut);
    bool sendPtzControl(const std::string& gbDeviceId,
                        const std::string& channelId,
                        const std::string& action,
                        double speed,
                        int presetId,
                        std::string& errorOut);

    // Exposed helper for unit test
    static std::string buildPtzCmdHex(const std::string& action, double speed, int presetId);

private:
    struct MediaDialog {
        std::string callId;
        std::string gbDeviceId;
        std::string channelId;
        std::string remoteIp;
        uint16_t remotePort = 5060;
        std::string fromTag;
        std::string toTag;
        int cseq = 1;
        uint32_t ssrc = 0;
        bool established = false;
    };

    void recvLoop();
    void reaperLoop();
    void handleDatagram(const std::string& msg, const std::string& srcIp, uint16_t srcPort);
    void sendRaw(const std::string& msg, const std::string& dstIp, uint16_t dstPort);

    void handleRegister(const std::map<std::string, std::string>& hdrs,
                        const std::string& srcIp,
                        uint16_t srcPort);
    void handleMessage(const std::map<std::string, std::string>& hdrs,
                       const std::string& body,
                       const std::string& srcIp,
                       uint16_t srcPort);
    void handleResponse(int statusCode,
                        const std::map<std::string, std::string>& hdrs,
                        const std::string& body,
                        const std::string& srcIp,
                        uint16_t srcPort);

    Gb28181Config m_cfg;
    int m_sockFd = -1;
    std::atomic<uint16_t> m_boundPort{0};
    std::atomic<bool> m_running{false};
    std::atomic<int> m_snCounter{1};
    std::thread m_recvThread;
    std::thread m_reaperThread;

    mutable std::mutex m_mutex;
    std::map<std::string, Gb28181DeviceSession> m_sessions;
    std::map<std::string, std::string> m_pendingNonces; // callId/device -> nonce
    std::map<std::string, MediaDialog> m_dialogs;       // callId -> dialog

    RegisterCallback m_onRegister;
    CatalogCallback m_onCatalog;
    OfflineCallback m_onOffline;
    AlarmCallback m_onAlarm;
};

} // namespace framedag_cp

#endif // FRAMEDAG_CONTROL_PLANE_GB28181_SIP_SERVER_H_
