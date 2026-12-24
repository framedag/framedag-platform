// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Native C++20 GB/T 28181 RTP MPEG-PS receiver implementing IStreamIn -> StreamHub.

#ifndef FRAMEDAG_GB28181_STREAM_IN_H_
#define FRAMEDAG_GB28181_STREAM_IN_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "IStreamIn.h"

namespace framedag_engine {

class Gb28181StreamIn final : public IStreamIn {
public:
    explicit Gb28181StreamIn(StreamConfig cfg);
    ~Gb28181StreamIn() override;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return m_running.load(std::memory_order_acquire); }
    const StreamConfig& config() const { return m_cfg; }

    void setFrameCallback(FrameCallback cb) override;
    void setStateCallback(StateCallback cb) override;

    uint16_t boundPort() const { return m_boundPort.load(std::memory_order_acquire); }
    const std::string& bindIp() const { return m_bindIp; }
    uint32_t expectedSsrc() const { return m_expectedSsrc; }
    uint64_t rtpPacketsReceived() const { return m_rtpPackets.load(std::memory_order_relaxed); }
    uint64_t decodedFrames() const { return m_decodedFrames.load(std::memory_order_relaxed); }

    // Binds the listening UDP/TCP socket synchronously so Control Plane can send SIP INVITE
    // with the exact SDP port before RTP packets arrive.
    bool prepareSocket(std::string& errorOut);

    // Exposes RTP stripping helper for unit tests
    static bool stripRtpHeader(const uint8_t* data, size_t len, uint32_t expectedSsrc,
                               const uint8_t*& payloadOut, size_t& payloadLenOut);

private:
    class SocketFd {
    public:
        SocketFd() = default;
        explicit SocketFd(int fd);
        ~SocketFd();
        SocketFd(const SocketFd&) = delete;
        SocketFd& operator=(const SocketFd&) = delete;
        SocketFd(SocketFd&& other) noexcept;
        SocketFd& operator=(SocketFd&& other) noexcept;

        int get() const { return m_fd; }
        bool valid() const { return m_fd >= 0; }
        int release();
        void reset(int fd = -1);

    private:
        int m_fd = -1;
    };

    void emitState(const std::string& status,
                   double fps = 0.0,
                   int64_t bitrateKbps = 0,
                   int width = 0,
                   int height = 0,
                   const std::string& codec = "",
                   const std::string& err = "");

    void recvLoop(std::stop_token stopToken);
    void decodeLoop(std::stop_token stopToken);
    void pushPsChunk(const uint8_t* data, size_t len);
    int readPsBytes(uint8_t* dst, int maxBytes);
    size_t psBufferedBytesLocked() const { return m_psBuf.size() - m_psHead; }
    void compactPsBufferLocked();
    void closeSockets();

    StreamConfig m_cfg;
    std::string m_bindIp = "0.0.0.0";
    uint16_t m_preferredPort = 0;
    uint32_t m_expectedSsrc = 0;
    bool m_useTcp = false;

    SocketFd m_listenFd;
    SocketFd m_clientFd;
    std::atomic<uint16_t> m_boundPort{0};
    std::atomic<bool> m_socketPrepared{false};

    std::atomic<bool> m_running{false};
    std::atomic<uint64_t> m_rtpPackets{0};
    std::atomic<uint64_t> m_decodedFrames{0};

    std::jthread m_recvThread;
    std::jthread m_decodeThread;

    std::mutex m_psMutex;
    std::condition_variable m_psCv;
    std::vector<uint8_t> m_psBuf;
    size_t m_psHead = 0;
    static constexpr size_t kMaxPsBufBytes = 4 * 1024 * 1024;

    std::mutex m_cbMutex;
    FrameCallback m_onFrame;
    StateCallback m_onState;
};

} // namespace framedag_engine

#endif // FRAMEDAG_GB28181_STREAM_IN_H_
