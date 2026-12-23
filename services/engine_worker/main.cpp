// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "WorkerService.h"

namespace {
std::atomic<bool> g_stop{false};
void onSignal(int) { g_stop.store(true); }
} // namespace

int main(int argc, char** argv)
{
    framedag_engine::WorkerConfig cfg;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--worker-id" && i + 1 < argc) cfg.workerId = argv[++i];
        else if (arg == "--ip" && i + 1 < argc) cfg.grpcIp = argv[++i];
        else if (arg == "--port" && i + 1 < argc) cfg.grpcPort = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--control" && i + 1 < argc) cfg.controlPlaneAddress = argv[++i];
        else if (arg == "--plugin-dir" && i + 1 < argc) cfg.pluginDir = argv[++i];
        else if (arg == "--help") {
            std::cout << "Usage: " << argv[0]
                      << " [--worker-id id] [--ip 127.0.0.1] [--port 50080]"
                      << " [--control ip:port] [--plugin-dir dir]\n";
            return 0;
        }
    }

    framedag_engine::WorkerService service(cfg);
    std::vector<std::string> pluginErrs;
    service.init(pluginErrs);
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
        return 1;
    }

    service.startHeartbeatLoop(static_cast<uint16_t>(boundPort));
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    std::cout << "framedag_worker (" << cfg.workerId << ") listening on "
              << cfg.grpcIp << ":" << boundPort
              << " operators=" << service.plugins()->listOperators().size() << std::endl;

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    service.shutdown();
    server->Shutdown();
    return 0;
}
