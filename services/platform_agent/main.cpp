// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include <ClusterWorkerClient.h>

#include "PlatformAgentService.h"
#include "WorkerService.h"

namespace {
std::atomic<bool> g_stop{false};
void onSignal(int) { g_stop.store(true, std::memory_order_release); }

bool parsePort(std::string_view text, uint16_t& out) {
    try {
        const unsigned long v = std::stoul(std::string(text));
        if (v == 0 || v > 65535) return false;
        out = static_cast<uint16_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}
} // namespace

int main(int argc, char** argv) {
    framedag_engine::WorkerConfig cfg;
    cfg.workerId = "platform-1";
    std::string clusterAddr;
    uint16_t metricsPort = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: framedag_platform_agent [--ip ip] [--port port] "
                         "[--worker-id id] [--cluster ip:port] [--control ip:port] "
                         "[--plugin-dir dir] [--cluster-purpose platform]\n";
            return 0;
        } else if ((arg == "--ip" || arg == "--host") && i + 1 < argc) {
            cfg.grpcIp = argv[++i];
        } else if ((arg == "--port" || arg == "--grpc-port") && i + 1 < argc) {
            uint16_t p = 0;
            if (!parsePort(argv[++i], p)) {
                std::cerr << "Invalid port\n";
                return 2;
            }
            cfg.grpcPort = p;
        } else if (arg == "--worker-id" && i + 1 < argc) {
            cfg.workerId = argv[++i];
        } else if (arg == "--cluster" && i + 1 < argc) {
            clusterAddr = argv[++i];
        } else if (arg == "--control" && i + 1 < argc) {
            cfg.controlPlaneAddress = argv[++i];
        } else if (arg == "--plugin-dir" && i + 1 < argc) {
            cfg.pluginDir = argv[++i];
        } else if (arg == "--metrics-port" && i + 1 < argc) {
            metricsPort = static_cast<uint16_t>(std::stoul(argv[++i]));
        } else if (arg == "--media-input-policy" && i + 1 < argc) {
            cfg.mediaInputPolicy = argv[++i];
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            return 2;
        }
    }
    (void)metricsPort;

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    framedag_engine::WorkerService worker(cfg);
    std::vector<std::string> pluginErrs;
    if (!worker.init(pluginErrs)) {
        for (const auto& e : pluginErrs) std::cerr << "[platform_agent] plugin error: " << e << "\n";
        return 1;
    }
    for (const auto& e : pluginErrs) std::cerr << "[platform_agent] plugin warning: " << e << "\n";

    framedag_engine::PlatformAgentService platformService(&worker, cfg.workerId);

    int boundPort = 0;
    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    builder.SetMaxSendMessageSize(64 * 1024 * 1024);
    builder.AddListeningPort(cfg.grpcIp + ":" + std::to_string(cfg.grpcPort),
                             grpc::InsecureServerCredentials(), &boundPort);
    builder.RegisterService(&worker);
    builder.RegisterService(&platformService);
    auto server = builder.BuildAndStart();
    if (!server) {
        std::cerr << "Failed to start framedag_platform_agent gRPC server\n";
        worker.shutdown();
        return 1;
    }
    worker.startHeartbeatLoop(static_cast<uint16_t>(boundPort));

    std::unique_ptr<framedag_cluster::ClusterWorkerClient> clusterClient;
    if (!clusterAddr.empty()) {
        framedag_cluster::ClusterWorkerClient::Config wc;
        wc.clusterManagerAddress = clusterAddr;
        wc.workerId = cfg.workerId;
        wc.purpose = "platform";
        wc.ip = cfg.grpcIp;
        wc.grpcPort = boundPort;
        wc.loadProvider = [&worker]() { return 0.1; };
        clusterClient = std::make_unique<framedag_cluster::ClusterWorkerClient>(std::move(wc));
        std::string cerr;
        if (!clusterClient->start(&cerr)) {
            std::cerr << "[platform_agent] cluster registration failed: " << cerr << "\n";
        }
    }

    std::cout << "framedag_platform_agent (" << cfg.workerId << ") listening on "
              << cfg.grpcIp << ":" << boundPort << std::endl;
    while (!g_stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    platformService.shutdown();
    if (clusterClient) clusterClient->stop();
    worker.shutdown();
    server->Shutdown();
    return 0;
}
