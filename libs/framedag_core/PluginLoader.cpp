// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "PluginLoader.h"

#include <dlfcn.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <vector>

namespace framedag_core {

void DlHandleDeleter::operator()(void* handle) const noexcept
{
    if (handle) {
        ::dlclose(handle);
    }
}

PluginLoader::~PluginLoader() = default;

bool PluginLoader::loadPluginFile(const std::string& soPath, std::string& errorOut)
{
    DlHandle handle(::dlopen(soPath.c_str(), RTLD_NOW | RTLD_LOCAL));
    if (!handle) {
        const char* err = ::dlerror();
        errorOut = std::string("dlopen failed for ") + soPath + ": " + (err ? err : "unknown");
        return false;
    }

    ::dlerror();
    void* sym = ::dlsym(handle.get(), "framedag_register_operators");
    const char* symErr = ::dlerror();
    if (!sym || symErr) {
        errorOut = std::string("Missing framedag_register_operators in ") + soPath;
        return false;
    }

    FrameDAGRegisterOperatorsFn registerFn = nullptr;
    static_assert(sizeof(registerFn) == sizeof(sym));
    std::memcpy(&registerFn, &sym, sizeof(registerFn));
    size_t count = 0;
    const FrameDAGOperatorDescriptorV1* descs = registerFn(&count);
    if (!descs || count == 0) {
        errorOut = std::string("Plugin returned no operators: ") + soPath;
        return false;
    }

    std::vector<std::pair<std::string, LoadedOperator>> entries;
    entries.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const auto& d = descs[i];
        if (d.abi_version != FRAMEDAG_OPERATOR_ABI_VERSION || !d.type_id || !d.create ||
            !d.process || !d.destroy) {
            continue;
        }
        entries.emplace_back(d.type_id, LoadedOperator{&d, soPath});
    }
    if (entries.empty()) {
        errorOut = std::string("Plugin registered no valid operators: ") + soPath;
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    m_handles.push_back(std::move(handle));
    for (auto& [typeId, op] : entries) {
        m_operators[typeId] = std::move(op);
    }
    return true;
}

int PluginLoader::loadPluginsFromDir(const std::string& dirPath,
                                     std::vector<std::string>& errorsOut)
{
    std::error_code ec;
    if (!std::filesystem::exists(dirPath, ec) || ec ||
        !std::filesystem::is_directory(dirPath, ec) || ec) {
        errorsOut.push_back("Plugin directory does not exist: " + dirPath);
        return 0;
    }
    std::vector<std::filesystem::path> candidates;
    for (const auto& entry : std::filesystem::directory_iterator(dirPath, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const auto& p = entry.path();
        if (p.extension() != ".so") continue;
        if (p.filename().string().find("framedag_plugin") == std::string::npos) continue;
        candidates.push_back(p);
    }
    std::ranges::sort(candidates);
    int loaded = 0;
    for (const auto& path : candidates) {
        std::string err;
        if (loadPluginFile(path.string(), err)) {
            ++loaded;
        } else {
            errorsOut.push_back(std::move(err));
        }
    }
    return loaded;
}

const FrameDAGOperatorDescriptorV1* PluginLoader::findOperator(std::string_view typeId) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_operators.find(std::string(typeId));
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
