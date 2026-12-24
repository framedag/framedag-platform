// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CORE_PLUGIN_LOADER_H_
#define FRAMEDAG_CORE_PLUGIN_LOADER_H_

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "framedag_operator_v1.h"

namespace framedag_core {

struct DlHandleDeleter {
    void operator()(void* handle) const noexcept;
};
using DlHandle = std::unique_ptr<void, DlHandleDeleter>;

struct LoadedOperator {
    // Non-owning: descriptor memory is owned by the loaded plugin library.
    const FrameDAGOperatorDescriptorV1* descriptor = nullptr;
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

    const FrameDAGOperatorDescriptorV1* findOperator(std::string_view typeId) const;
    std::vector<LoadedOperator> listOperators() const;

private:
    mutable std::mutex m_mutex;
    std::unordered_map<std::string, LoadedOperator> m_operators;
    std::vector<DlHandle> m_handles;
};

} // namespace framedag_core

#endif // FRAMEDAG_CORE_PLUGIN_LOADER_H_
