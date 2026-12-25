// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "PluginLoader.h"

#include <dlfcn.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

namespace framedag_core {

namespace {

template <typename Fn>
Fn loadOptionalSymbol(void* handle, const char* name)
{
    ::dlerror();
    void* sym = ::dlsym(handle, name);
    const char* err = ::dlerror();
    if (!sym || err) return nullptr;
    Fn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(sym));
    std::memcpy(&fn, &sym, sizeof(fn));
    return fn;
}

} // namespace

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
    const FrameDAGNodeDescriptor* descs = registerFn(&count);
    if (!descs || count == 0) {
        errorOut = std::string("Plugin returned no operators: ") + soPath;
        return false;
    }

    std::vector<std::pair<std::string, LoadedOperator>> entries;
    entries.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const auto& d = descs[i];
        if (!d.type_id || !d.create || !d.process || !d.destroy) {
            continue;
        }
        entries.emplace_back(d.type_id, LoadedOperator{&d, soPath});
    }
    if (entries.empty()) {
        errorOut = std::string("Plugin registered no valid operators: ") + soPath;
        return false;
    }

    const auto capabilitiesFn = loadOptionalSymbol<FrameDAGPluginCapabilitiesFn>(
        handle.get(), "framedag_plugin_capabilities");
    const auto benchmarkFn = loadOptionalSymbol<FrameDAGBenchmarkModelFn>(
        handle.get(), "framedag_benchmark_model");

    std::string provider;
    if (capabilitiesFn) {
        const char* rawCaps = capabilitiesFn();
        if (rawCaps && *rawCaps) {
            auto caps = nlohmann::json::parse(rawCaps, nullptr, false);
            if (caps.is_object() && caps.contains("provider") && caps["provider"].is_string()) {
                provider = caps["provider"].get<std::string>();
            }
        }
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    PluginRecord record;
    record.handle = std::move(handle);
    record.path = soPath;
    record.provider = std::move(provider);
    record.capabilities = capabilitiesFn;
    record.benchmark = benchmarkFn;
    m_plugins.push_back(std::move(record));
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

int PluginLoader::loadPluginsFromDirs(const std::vector<std::string>& dirPaths,
                                      std::vector<std::string>& errorsOut)
{
    int loaded = 0;
    for (const auto& dir : dirPaths) {
        if (dir.empty()) continue;
        loaded += loadPluginsFromDir(dir, errorsOut);
    }
    return loaded;
}

const FrameDAGNodeDescriptor* PluginLoader::findOperator(std::string_view typeId) const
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

std::vector<std::string> PluginLoader::listCapabilitiesJson() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> out;
    for (const auto& plugin : m_plugins) {
        if (!plugin.capabilities) continue;
        const char* raw = plugin.capabilities();
        if (raw && *raw) out.emplace_back(raw);
    }
    return out;
}

bool PluginLoader::hasBenchmarkProvider() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& plugin : m_plugins) {
        if (plugin.benchmark) return true;
    }
    return false;
}

bool PluginLoader::callBenchmark(const std::string& requestJson,
                                 std::string& responseJson,
                                 std::string& errorOut) const
{
    auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return s;
    };
    std::string requestedRuntime;
    const auto requestDoc = nlohmann::json::parse(requestJson, nullptr, false);
    if (requestDoc.is_object() && requestDoc.contains("runtime") &&
        requestDoc["runtime"].is_string()) {
        requestedRuntime = lower(requestDoc["runtime"].get<std::string>());
    }

    struct Candidate {
        FrameDAGBenchmarkModelFn fn = nullptr;
        std::string provider;
        std::string path;
    };
    std::vector<Candidate> candidates;
    std::vector<std::string> providers;
    bool runtimeProviderSeen = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& plugin : m_plugins) {
            const std::string p = lower(plugin.provider);
            if (!p.empty() &&
                std::find(providers.begin(), providers.end(), p) == providers.end()) {
                providers.push_back(p);
            }
            if (!requestedRuntime.empty()) {
                if (p != requestedRuntime) continue;
                runtimeProviderSeen = true;
            }
            if (plugin.benchmark) {
                candidates.push_back(Candidate{plugin.benchmark, p, plugin.path});
            }
        }
    }

    if (candidates.empty()) {
        if (!requestedRuntime.empty()) {
            if (runtimeProviderSeen) {
                errorOut = "model runtime '" + requestedRuntime +
                           "' plugin does not implement framedag_benchmark_model";
            } else {
                std::string available;
                for (const auto& p : providers) {
                    if (!available.empty()) available += ", ";
                    available += p;
                }
                errorOut = "no benchmark plugin registered for runtime '" + requestedRuntime +
                           "' (plugin providers: " +
                           (available.empty() ? std::string("none") : available) + ")";
            }
        } else {
            errorOut = "no loaded plugin provides framedag_benchmark_model";
        }
        return false;
    }

    std::string lastError;
    for (const auto& candidate : candidates) {
        std::vector<char> response(64 * 1024, '\0');
        std::vector<char> err(1024, '\0');
        const int rc = candidate.fn(requestJson.c_str(), response.data(), response.size(),
                                    err.data(), err.size());
        if (rc == 0) {
            if (response[0] == '\0') {
                lastError = "benchmark plugin returned empty response";
                continue;
            }
            responseJson.assign(response.data());
            return true;
        }
        const std::string detail = err[0] ? std::string(err.data()) : "benchmark failed";
        lastError = candidate.provider.empty()
                        ? detail
                        : (candidate.provider + ": " + detail);
    }
    errorOut = lastError.empty() ? "benchmark failed" : lastError;
    return false;
}

} // namespace framedag_core
