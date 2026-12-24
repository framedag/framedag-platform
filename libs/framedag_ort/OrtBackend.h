// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_ORT_BACKEND_H_
#define FRAMEDAG_ORT_BACKEND_H_

#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <onnxruntime_cxx_api.h>

namespace framedag_ort {

[[nodiscard]] bool normalizeBackend(const std::string& backend,
                                    std::string& canonicalOut,
                                    std::string& providerNameOut,
                                    std::string& errorOut);

[[nodiscard]] std::string canonicalBackendFromConfig(const nlohmann::json& nodeConfig);

[[nodiscard]] std::vector<std::string> availableProviders();

[[nodiscard]] bool configureSessionOptions(Ort::SessionOptions& opts,
                             const nlohmann::json& nodeConfig,
                             std::string& resolvedBackendOut,
                             std::string& warningOut,
                             std::string& errorOut);

} // namespace framedag_ort

#endif // FRAMEDAG_ORT_BACKEND_H_
