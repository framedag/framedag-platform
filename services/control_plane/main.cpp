// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <thread>

#include <spdlog/spdlog.h>

#include "ControlPlaneConfig.h"
#include "ControlPlaneServer.h"

namespace {
std::atomic<bool> g_stop{false};
void onSignal(int) {
    g_stop.store(true);
}
} // namespace

int main(int argc, char* argv[]) {
    framedag_cp::ControlPlaneConfig cfg;
    std::string err;
    if (!cfg.applyArgs(argc, argv, err)) {
        std::cerr << "Argument error: " << err << "\n";
        return 1;
    }

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    framedag_cp::ControlPlaneServer server(std::move(cfg));
    if (!server.start(err)) {
        spdlog::error("Failed to start framedag_control_plane: {}", err);
        return 1;
    }

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    spdlog::info("Shutting down framedag_control_plane...");
    server.stop();
    return 0;
}
