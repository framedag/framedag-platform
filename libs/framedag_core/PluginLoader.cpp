// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "PluginLoader.h"

#include <dlfcn.h>
#include <filesystem>

namespace framedag_core {

PluginLoader::~PluginLoader()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_handles.rbegin(); it != m_handles.rend(); ++it) {
        if (*it) {
            dlclose(*it);
        }
    }
    m_handles.clear();
    m_operators.clear();
}

bool PluginLoader::loadPluginFile(const std::string& soPath, std::string& errorOut)
{
    void* handle = dlopen(soPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char* err = dlerror();
        errorOut = std::string("dlopen failed for ") + soPath + ": " + (err ? err : "unknown");
        return false;
    }

    dlerror();
    auto* sym = dlsym(handle, "framedag_register_operators");
    const char* symErr = dlerror();
    if (!sym || symErr) {
        errorOut = std::string("Missing framedag_register_operators in ") + soPath;
        dlclose(handle);
        return false;
    }

    auto registerFn = reinterpret_cast<FrameDAGRegisterOperatorsFn>(sym);
    size_t count = 0;
    const FrameDAGOperatorDescriptorV1* descs = registerFn(&count);
    if (!descs || count == 0) {
        errorOut = std::string("Plugin returned no operators: ") + soPath;
        dlclose(handle);
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    for (size_t i = 0; i < count; ++i) {
        const auto& d = descs[i];
        if (d.abi_version != FRAMEDAG_OPERATOR_ABI_VERSION || !d.type_id || !d.create || !d.process ||
            !d.destroy) {
            continue;
        }
        m_operators[d.type_id] = LoadedOperator{&d, soPath};
    }
    m_handles.push_back(handle);
    return true;
}

int PluginLoader::loadPluginsFromDir(const std::string& dirPath,
                                     std::vector<std::string>& errorsOut)
{
    if (!std::filesystem::exists(dirPath) || !std::filesystem::is_directory(dirPath)) {
        errorsOut.push_back("Plugin directory does not exist: " + dirPath);
        return 0;
    }
    int loaded = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dirPath)) {
        if (!entry.is_regular_file()) continue;
        const auto name = entry.path().filename().string();
        if (entry.path().extension() != ".so") continue;
        if (name.find("framedag_plugin") == std::string::npos) continue;
        std::string err;
        if (loadPluginFile(entry.path().string(), err)) {
            ++loaded;
        } else {
            errorsOut.push_back(err);
        }
    }
    return loaded;
}

const FrameDAGOperatorDescriptorV1* PluginLoader::findOperator(const std::string& typeId) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_operators.find(typeId);
    return it == m_operators.end() ? nullptr : it->second.descriptor;
}

std::vector<LoadedOperator> PluginLoader::listOperators() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<LoadedOperator> out;
    out.reserve(m_operators.size());
    for (const auto& [_, op] : m_operators) {
        out.push_back(op);
    }
    return out;
}

} // namespace framedag_core
