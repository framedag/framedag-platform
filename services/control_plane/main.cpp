// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <stop_token>
#include <string>
#include <thread>
#include <unistd.h>

#include <spdlog/spdlog.h>

#include "ControlPlaneConfig.h"
#include "ControlPlaneServer.h"

namespace {

int g_signalWriteFd = -1;

void onSignal(int) {
    // Async-signal-safe: only write one byte to the self-pipe.
    if (g_signalWriteFd >= 0) {
        const char byte = 1;
        const ssize_t ignored = ::write(g_signalWriteFd, &byte, 1);
        (void)ignored;
    }
}

struct SignalPipe {
    int readFd = -1;
    int writeFd = -1;

    ~SignalPipe() {
        g_signalWriteFd = -1;
        if (readFd >= 0) ::close(readFd);
        if (writeFd >= 0) ::close(writeFd);
    }

    bool init(std::string& errorOut) {
        int fds[2] = {-1, -1};
        if (::pipe(fds) != 0) {
            errorOut = std::string("pipe() failed: ") + std::strerror(errno);
            return false;
        }
        readFd = fds[0];
        writeFd = fds[1];
        ::fcntl(readFd, F_SETFD, FD_CLOEXEC);
        ::fcntl(writeFd, F_SETFD, FD_CLOEXEC);
        const int flags = ::fcntl(writeFd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(writeFd, F_SETFL, flags | O_NONBLOCK);
        g_signalWriteFd = writeFd;
        return true;
    }
};

bool installSignalHandlers(std::string& errorOut) {
    struct sigaction sa {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (::sigaction(SIGINT, &sa, nullptr) != 0 || ::sigaction(SIGTERM, &sa, nullptr) != 0) {
        errorOut = std::string("sigaction failed: ") + std::strerror(errno);
        return false;
    }
    struct sigaction ign {};
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    ign.sa_flags = 0;
    ::sigaction(SIGPIPE, &ign, nullptr);
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        framedag_cp::ControlPlaneConfig cfg;
        std::string err;
        if (!cfg.applyArgs(argc, argv, err)) {
            spdlog::error("Argument error: {}", err);
            return 1;
        }

        SignalPipe signalPipe;
        if (!signalPipe.init(err) || !installSignalHandlers(err)) {
            spdlog::error("Failed to initialize signal handling: {}", err);
            return 1;
        }

        framedag_cp::ControlPlaneServer server(std::move(cfg));
        if (!server.start(err)) {
            spdlog::error("Failed to start framedag_control_plane: {}", err);
            return 1;
        }

        std::mutex stopMutex;
        std::condition_variable stopCv;
        bool stopped = false;
        std::jthread signalThread([&](std::stop_token stopToken) {
            while (!stopToken.stop_requested()) {
                pollfd pfd{signalPipe.readFd, POLLIN, 0};
                const int pr = ::poll(&pfd, 1, 100);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (pr == 0) continue;
                if (pfd.revents & POLLIN) {
                    char drain[64];
                    const ssize_t n = ::read(signalPipe.readFd, drain, sizeof(drain));
                    (void)n;
                    {
                        std::lock_guard<std::mutex> lock(stopMutex);
                        stopped = true;
                    }
                    stopCv.notify_all();
                    break;
                }
            }
        });

        {
            std::unique_lock<std::mutex> lock(stopMutex);
            stopCv.wait(lock, [&] { return stopped; });
        }

        spdlog::info("Shutting down framedag_control_plane...");
        signalThread.request_stop();
        if (signalThread.joinable()) signalThread.join();
        server.stop();
        return 0;
    } catch (const std::exception& e) {
        spdlog::error("Fatal error in framedag_control_plane: {}", e.what());
        return 1;
    } catch (...) {
        spdlog::error("Fatal unknown error in framedag_control_plane");
        return 1;
    }
}
