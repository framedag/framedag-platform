// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CORE_PLUGIN_LOADER_H_
#define FRAMEDAG_CORE_PLUGIN_LOADER_H_

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "framedag_operator_v1.h"

namespace framedag_core {

struct LoadedOperator {
    const FrameDAGOperatorDescriptorV1* descriptor = nullptr;
    std::string sourcePath;
};

class PluginLoader {
public:
    PluginLoader() = default;
    ~PluginLoader();

    PluginLoader(const PluginLoader&) = delete;
    PluginLoader& operator=(const PluginLoader&) = delete;

    bool loadPluginFile(const std::string& soPath, std::string& errorOut);
    int loadPluginsFromDir(const std::string& dirPath, std::vector<std::string>& errorsOut);

    const FrameDAGOperatorDescriptorV1* findOperator(const std::string& typeId) const;
    std::vector<LoadedOperator> listOperators() const;

private:
    mutable std::mutex m_mutex;
    std::vector<void*> m_handles;
    std::unordered_map<std::string, LoadedOperator> m_operators;
};

} // namespace framedag_core

#endif // FRAMEDAG_CORE_PLUGIN_LOADER_H_
