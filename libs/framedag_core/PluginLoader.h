// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <framedag_sdk/framedag_operator.h>

namespace framedag_core {

struct DlHandleDeleter {
    void operator()(void* handle) const noexcept;
};
using DlHandle = std::unique_ptr<void, DlHandleDeleter>;

struct LoadedOperator {
    // Non-owning: descriptor memory is owned by the loaded plugin library.
    const FrameDAGNodeDescriptor* descriptor = nullptr;
    std::string sourcePath;
};

class PluginLoader {
public:
    PluginLoader() = default;
    ~PluginLoader();

    PluginLoader(const PluginLoader&) = delete;
    PluginLoader& operator=(const PluginLoader&) = delete;
    PluginLoader(PluginLoader&&) noexcept = default;
    PluginLoader& operator=(PluginLoader&&) noexcept = default;

    [[nodiscard]] bool loadPluginFile(const std::string& soPath, std::string& errorOut);
    int loadPluginsFromDir(const std::string& dirPath, std::vector<std::string>& errorsOut);
    int loadPluginsFromDirs(const std::vector<std::string>& dirPaths,
                            std::vector<std::string>& errorsOut);

    const FrameDAGNodeDescriptor* findOperator(std::string_view typeId) const;
    std::vector<LoadedOperator> listOperators() const;

    // Optional plugin ABI extensions (framedag_plugin_capabilities /
    // framedag_benchmark_model). Capabilities are returned as raw JSON strings.
    std::vector<std::string> listCapabilitiesJson() const;
    bool hasBenchmarkProvider() const;
    bool callBenchmark(const std::string& requestJson,
                       std::string& responseJson,
                       std::string& errorOut) const;

private:
    struct PluginRecord {
        DlHandle handle;
        std::string path;
        std::string provider;
        FrameDAGPluginCapabilitiesFn capabilities = nullptr;
        FrameDAGBenchmarkModelFn benchmark = nullptr;
    };

    mutable std::mutex m_mutex;
    std::unordered_map<std::string, LoadedOperator> m_operators;
    std::vector<PluginRecord> m_plugins;
};

} // namespace framedag_core
