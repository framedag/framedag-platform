// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_CORE_PLUGIN_LOADER_H_
#define VISION_CORE_PLUGIN_LOADER_H_

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "vision_operator_v1.h"

namespace vision_core {

struct LoadedOperator {
    const VisionOperatorDescriptorV1* descriptor = nullptr;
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

    const VisionOperatorDescriptorV1* findOperator(const std::string& typeId) const;
    std::vector<LoadedOperator> listOperators() const;

private:
    mutable std::mutex m_mutex;
    std::vector<void*> m_handles;
    std::unordered_map<std::string, LoadedOperator> m_operators;
};

} // namespace vision_core

#endif // VISION_CORE_PLUGIN_LOADER_H_
