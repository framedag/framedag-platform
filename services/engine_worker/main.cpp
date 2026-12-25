// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "WorkerService.h"

namespace {

volatile std::sig_atomic_t g_stop = 0;
volatile std::sig_atomic_t g_signalWriteFd = -1;

extern "C" void onSignal(int) {
    g_stop = 1;
    const int fd = static_cast<int>(g_signalWriteFd);
    if (fd >= 0) {
        const char marker = 1;
        const ssize_t ignored = ::write(fd, &marker, sizeof(marker));
        (void)ignored;
    }
}

bool parsePort(std::string_view text, uint16_t& portOut) {
    unsigned int value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || value > 65535u) {
        return false;
    }
    portOut = static_cast<uint16_t>(value);
    return true;
}

// Self-pipe signal waiter: the signal handler only sets sig_atomic_t and writes
// one byte; the main thread blocks in poll() instead of polling with sleeps.
class SignalPipe {
public:
    SignalPipe() = default;
    SignalPipe(const SignalPipe&) = delete;
    SignalPipe& operator=(const SignalPipe&) = delete;

    bool install(std::string& errorOut) {
        if (::pipe(m_fds) != 0) {
            errorOut = std::string("pipe failed: ") + std::strerror(errno);
            return false;
        }
        for (int fd : m_fds) {
            const int flags = ::fcntl(fd, F_GETFL, 0);
            if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            const int fdFlags = ::fcntl(fd, F_GETFD, 0);
            if (fdFlags >= 0) ::fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC);
        }
        g_signalWriteFd = static_cast<std::sig_atomic_t>(m_fds[1]);

        struct sigaction sa {};
        sa.sa_handler = &onSignal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        if (::sigaction(SIGINT, &sa, &m_oldInt) != 0) {
            errorOut = std::string("sigaction(SIGINT) failed: ") + std::strerror(errno);
            cleanup();
            return false;
        }
        m_intInstalled = true;
        if (::sigaction(SIGTERM, &sa, &m_oldTerm) != 0) {
            errorOut = std::string("sigaction(SIGTERM) failed: ") + std::strerror(errno);
            ::sigaction(SIGINT, &m_oldInt, nullptr);
            m_intInstalled = false;
            cleanup();
            return false;
        }
        m_termInstalled = true;
        return true;
    }

    void wait() {
        while (!g_stop) {
            pollfd pfd{m_fds[0], POLLIN, 0};
            const int rc = ::poll(&pfd, 1, -1);
            if (rc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (rc > 0 && (pfd.revents & POLLIN)) {
                char scratch[64];
                while (::read(m_fds[0], scratch, sizeof(scratch)) > 0) {
                }
                break;
            }
        }
    }

    ~SignalPipe() {
        if (m_intInstalled) ::sigaction(SIGINT, &m_oldInt, nullptr);
        if (m_termInstalled) ::sigaction(SIGTERM, &m_oldTerm, nullptr);
        cleanup();
    }

private:
    void cleanup() {
        if (g_signalWriteFd == static_cast<std::sig_atomic_t>(m_fds[1])) {
            g_signalWriteFd = -1;
        }
        for (int& fd : m_fds) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    }

    int m_fds[2]{-1, -1};
    struct sigaction m_oldInt {};
    struct sigaction m_oldTerm {};
    bool m_intInstalled = false;
    bool m_termInstalled = false;
};

} // namespace

int main(int argc, char** argv) {
    try {
        framedag_engine::WorkerConfig cfg;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--worker-id" && i + 1 < argc) {
                cfg.workerId = argv[++i];
            } else if (arg == "--ip" && i + 1 < argc) {
                cfg.grpcIp = argv[++i];
            } else if (arg == "--port" && i + 1 < argc) {
                const std::string_view value = argv[++i];
                uint16_t port = 0;
                if (!parsePort(value, port)) {
                    std::cerr << "Invalid --port value: " << value << "\n";
                    return 2;
                }
                cfg.grpcPort = port;
            } else if (arg == "--control" && i + 1 < argc) {
                cfg.controlPlaneAddress = argv[++i];
            } else if (arg == "--plugin-dir" && i + 1 < argc) {
                cfg.pluginDirs.push_back(argv[++i]);
            } else if (arg == "--help") {
                std::cout << "Usage: " << argv[0]
                          << " [--worker-id id] [--ip 127.0.0.1] [--port 50080]"
                          << " [--control ip:port] [--plugin-dir dir]...\n";
                return 0;
            }
        }
        if (const char* envDirs = std::getenv("FRAMEDAG_PLUGIN_DIRS"); envDirs && *envDirs) {
            std::string_view text(envDirs);
            while (!text.empty()) {
                const size_t sep = text.find(':');
                const std::string_view part = text.substr(0, sep);
                if (!part.empty()) cfg.pluginDirs.emplace_back(part);
                if (sep == std::string_view::npos) break;
                text.remove_prefix(sep + 1);
            }
        }

        SignalPipe signalPipe;
        std::string signalErr;
        if (!signalPipe.install(signalErr)) {
            std::cerr << "Failed to install signal handlers: " << signalErr << "\n";
            return 1;
        }

        framedag_engine::WorkerService service(cfg);
        std::vector<std::string> pluginErrs;
        if (!service.init(pluginErrs)) {
            for (const auto& e : pluginErrs) {
                std::cerr << "[framedag_worker] plugin error: " << e << "\n";
            }
            return 1;
        }
        for (const auto& e : pluginErrs) {
            std::cerr << "[framedag_worker] plugin warning: " << e << "\n";
        }

        int boundPort = 0;
        grpc::ServerBuilder builder;
        builder.SetMaxReceiveMessageSize(64 * 1024 * 1024);
        builder.SetMaxSendMessageSize(64 * 1024 * 1024);
        builder.AddListeningPort(cfg.grpcIp + ":" + std::to_string(cfg.grpcPort),
                                 grpc::InsecureServerCredentials(), &boundPort);
        builder.RegisterService(&service);
        auto server = builder.BuildAndStart();
        if (!server) {
            std::cerr << "Failed to start framedag_worker gRPC server\n";
            service.shutdown();
            return 1;
        }

        service.startHeartbeatLoop(static_cast<uint16_t>(boundPort));

        std::cout << "framedag_worker (" << cfg.workerId << ") listening on "
                  << cfg.grpcIp << ":" << boundPort
                  << " operators=" << service.plugins()->listOperators().size() << std::endl;

        if (!g_stop) {
            signalPipe.wait();
        }

        service.shutdown();
        server->Shutdown();
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "framedag_worker startup failed: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "framedag_worker startup failed with unknown exception\n";
        return 1;
    }
}
