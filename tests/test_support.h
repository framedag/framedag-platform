// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Shared C++20 test support: RAII temporary paths/env/fds/plugins, deadline
// polling, synthetic media/context builders, and a loopback HTTP test server.

#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <nlohmann/json.hpp>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <framedag_sdk/framedag_operator.h>

namespace framedag_test {

using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// RAII temporary paths and environment
// ---------------------------------------------------------------------------

inline std::string uniqueTestSuffix(std::string_view prefix) {
    static std::atomic<uint64_t> seq{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    std::ostringstream oss;
    oss << prefix << "_" << static_cast<long long>(::getpid()) << "_" << now << "_"
        << seq.fetch_add(1, std::memory_order_relaxed);
    return oss.str();
}

class TempDir {
public:
    explicit TempDir(std::string_view prefix = "framedag_test") {
        path_ = std::filesystem::temp_directory_path() / uniqueTestSuffix(prefix);
        std::error_code ec;
        std::filesystem::create_directories(path_, ec);
        valid_ = !ec && std::filesystem::is_directory(path_);
    }

    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    TempDir(TempDir&& other) noexcept
        : path_(std::move(other.path_)), valid_(other.valid_) {
        other.path_.clear();
        other.valid_ = false;
    }

    TempDir& operator=(TempDir&& other) noexcept {
        if (this != &other) {
            std::error_code ec;
            if (!path_.empty()) std::filesystem::remove_all(path_, ec);
            path_ = std::move(other.path_);
            valid_ = other.valid_;
            other.path_.clear();
            other.valid_ = false;
        }
        return *this;
    }

    const std::filesystem::path& path() const { return path_; }
    std::string string() const { return path_.string(); }
    bool valid() const { return valid_; }
    std::filesystem::path operator/(std::string_view child) const { return path_ / child; }

private:
    std::filesystem::path path_;
    bool valid_ = false;
};

class TempFile {
public:
    explicit TempFile(std::string_view prefix = "framedag_tmp",
                      std::string_view suffix = "") {
        path_ = std::filesystem::temp_directory_path() /
                (uniqueTestSuffix(prefix) + std::string(suffix));
        std::ofstream ofs(path_, std::ios::binary);
        valid_ = static_cast<bool>(ofs);
    }

    ~TempFile() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }

    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    bool write(std::string_view content, bool binary = true) const {
        std::ofstream ofs(path_, binary ? (std::ios::binary | std::ios::trunc)
                                        : std::ios::trunc);
        if (!ofs) return false;
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        return static_cast<bool>(ofs);
    }

    const std::filesystem::path& path() const { return path_; }
    std::string string() const { return path_.string(); }
    bool valid() const { return valid_; }

private:
    std::filesystem::path path_;
    bool valid_ = false;
};

inline std::optional<std::string> readFileBinary(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return std::nullopt;
    std::string data((std::istreambuf_iterator<char>(ifs)),
                     std::istreambuf_iterator<char>());
    if (!ifs.good() && !ifs.eof()) return std::nullopt;
    return data;
}

class EnvGuard {
public:
    EnvGuard() = default;
    EnvGuard(std::initializer_list<std::string> keys) {
        for (const auto& key : keys) {
            rememberAndUnset(key);
        }
    }
    explicit EnvGuard(const std::vector<std::string>& keys) {
        for (const auto& key : keys) {
            rememberAndUnset(key);
        }
    }

    ~EnvGuard() { restore(); }

    EnvGuard(const EnvGuard&) = delete;
    EnvGuard& operator=(const EnvGuard&) = delete;

    void set(const std::string& key, const std::string& value) {
        remember(key);
        ::setenv(key.c_str(), value.c_str(), 1);
    }

    void unset(const std::string& key) { rememberAndUnset(key); }

    void restore() {
        for (const auto& [key, old] : saved_) {
            if (old.has_value()) {
                ::setenv(key.c_str(), old->c_str(), 1);
            } else {
                ::unsetenv(key.c_str());
            }
        }
        saved_.clear();
    }

private:
    void remember(const std::string& key) {
        for (const auto& [known, _] : saved_) {
            if (known == key) return;
        }
        if (const char* v = std::getenv(key.c_str())) {
            saved_.emplace_back(key, std::string(v));
        } else {
            saved_.emplace_back(key, std::nullopt);
        }
    }

    void rememberAndUnset(const std::string& key) {
        remember(key);
        ::unsetenv(key.c_str());
    }

    std::vector<std::pair<std::string, std::optional<std::string>>> saved_;
};

// ---------------------------------------------------------------------------
// RAII file descriptors, plugin handles, output buffers, scope guards
// ---------------------------------------------------------------------------

class ScopedFd {
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) : fd_(fd) {}
    ~ScopedFd() { reset(); }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    ScopedFd(ScopedFd&& other) noexcept : fd_(other.release()) {}
    ScopedFd& operator=(ScopedFd&& other) noexcept {
        if (this != &other) reset(other.release());
        return *this;
    }

    int get() const { return fd_; }
    bool valid() const { return fd_ >= 0; }
    explicit operator bool() const { return valid(); }

    int release() {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }

    void reset(int fd = -1) {
        if (fd_ >= 0 && fd_ != fd) ::close(fd_);
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

inline void releaseTestOutput(FrameDAGFrameContext* ctx) {
    if (!ctx) return;
    delete[] ctx->out_annotations_json;
    ctx->out_annotations_json = nullptr;
    delete[] ctx->out_image_data;
    ctx->out_image_data = nullptr;
}

class PluginHandle {
public:
    PluginHandle() = default;
    PluginHandle(const FrameDAGNodeDescriptor* desc, void* handle)
        : desc_(desc), handle_(handle) {}

    static PluginHandle create(const FrameDAGNodeDescriptor* desc) {
        if (!desc || !desc->create) return {};
        return PluginHandle(desc, desc->create(desc));
    }

    ~PluginHandle() { reset(); }

    PluginHandle(const PluginHandle&) = delete;
    PluginHandle& operator=(const PluginHandle&) = delete;

    PluginHandle(PluginHandle&& other) noexcept
        : desc_(other.desc_), handle_(other.releaseRaw()), configured_(std::move(other.configured_)) {}

    PluginHandle& operator=(PluginHandle&& other) noexcept {
        if (this != &other) {
            reset();
            desc_ = other.desc_;
            handle_ = other.releaseRaw();
            configured_ = std::move(other.configured_);
        }
        return *this;
    }

    int configure(const char* json, char* err, size_t len) {
        if (!desc_ || !desc_->configure) return -1;
        const int rc = desc_->configure(handle_, json ? json : "{}", err, len);
        if (rc == 0) configured_ = json ? json : "{}";
        return rc;
    }

    // Calls the typed plugin ABI using values parsed from the last successful
    // configure JSON (for scalar ports) and the FrameDAGFrameContext (for Frame
    // inputs), then exposes the first Frame output through ctx.out_*.
    int process(FrameDAGFrameContext& ctx, char* err, size_t len) {
        if (!desc_ || !desc_->process || !handle_) return -1;
        auto cfg = nlohmann::json::parse(configured_.empty() ? "{}" : configured_, nullptr, false);
        if (cfg.is_discarded() || !cfg.is_object()) cfg = nlohmann::json::object();
        std::deque<std::string> strings;
        std::vector<std::vector<FrameDAGFrameInput>> frameLists(desc_->input_count);
        std::vector<FrameDAGValue> ins(desc_->input_count);
        for (size_t i = 0; i < desc_->input_count; ++i) {
            const auto& p = desc_->inputs[i];
            const std::string type = p.type ? p.type : "";
            auto& v = ins[i];
            if (type == "Frame") {
                v.type = FRAMEDAG_VALUE_FRAME;
                if (p.variadic && ctx.input_count > 0 && ctx.inputs) {
                    auto& list = frameLists[i];
                    for (size_t k = 0; k < ctx.input_count; ++k) {
                        const auto& iv = ctx.inputs[k];
                        FrameDAGFrameInput fi{};
                        fi.name = iv.name;
                        fi.stream_id = iv.stream_id;
                        fi.frame_id = iv.frame_id;
                        fi.timestamp_ns = iv.timestamp_ns;
                        fi.image = iv.image;
                        fi.annotations_json = iv.annotations_json;
                        list.push_back(fi);
                    }
                    v.frames = list.data();
                    v.frame_count = list.size();
                }
                v.image = ctx.image;
                v.annotations_json = ctx.annotations_json;
                v.frame_id = ctx.frame_id;
                v.timestamp_ns = ctx.timestamp_ns;
                v.stream_id = ctx.stream_id;
                continue;
            }
            const std::string name = p.name ? p.name : "";
            nlohmann::json val;
            if (cfg.contains(name)) val = cfg[name];
            else if (p.default_json && *p.default_json) {
                val = nlohmann::json::parse(p.default_json, nullptr, false);
            }
            if (type == "Float") {
                v.type = FRAMEDAG_VALUE_FLOAT;
                v.float_value = val.is_number() ? val.get<double>() : 0.0;
            } else if (type == "Int") {
                v.type = FRAMEDAG_VALUE_INT;
                v.int_value = val.is_number() ? val.get<int64_t>() : 0;
            } else if (type == "Bool") {
                v.type = FRAMEDAG_VALUE_BOOL;
                v.bool_value = val.is_boolean() && val.get<bool>() ? 1 : 0;
            } else if (type == "String" || type == "Enum") {
                v.type = FRAMEDAG_VALUE_STRING;
                strings.push_back(val.is_string() ? val.get<std::string>()
                                                   : (val.is_null() ? "" : val.dump()));
                v.string_value = strings.back().c_str();
            } else if (type == "Json") {
                v.type = FRAMEDAG_VALUE_JSON;
                strings.push_back(val.is_null() ? std::string("null") : val.dump());
                v.string_value = strings.back().c_str();
            } else {
                v.type = FRAMEDAG_VALUE_FRAME;
            }
        }
        std::vector<FrameDAGValue> outs(desc_->output_count);
        const int rc = desc_->process(handle_, ins.data(), ins.size(), outs.data(), outs.size(),
                                      err, len);
        if (rc != 0) {
            if (desc_->release_outputs) desc_->release_outputs(outs.data(), outs.size());
            return rc;
        }
        if (!outs.empty() && outs[0].type == FRAMEDAG_VALUE_FRAME) {
            if (outs[0].annotations_json) {
                const size_t n = std::strlen(outs[0].annotations_json);
                auto* buf = new char[n + 1];
                std::memcpy(buf, outs[0].annotations_json, n + 1);
                ctx.out_annotations_json = buf;
            }
            if (outs[0].image.data) {
                const auto& im = outs[0].image;
                const size_t rowBytes = static_cast<size_t>(im.width) * im.channels;
                auto* buf = new uint8_t[rowBytes * static_cast<size_t>(im.height)];
                for (int y = 0; y < im.height; ++y) {
                    std::memcpy(buf + static_cast<size_t>(y) * rowBytes,
                                im.data + static_cast<size_t>(y) * im.stride, rowBytes);
                }
                ctx.out_image_data = buf;
                ctx.out_width = im.width;
                ctx.out_height = im.height;
                ctx.out_channels = im.channels;
                ctx.out_stride = static_cast<int32_t>(rowBytes);
                ctx.out_format = im.format;
            }
            ctx.release_output = releaseTestOutput;
        }
        if (desc_->release_outputs) desc_->release_outputs(outs.data(), outs.size());
        return 0;
    }

    void* get() const { return handle_; }
    explicit operator bool() const { return handle_ != nullptr; }

    void reset() {
        if (handle_ && desc_ && desc_->destroy) {
            desc_->destroy(handle_);
        }
        handle_ = nullptr;
        desc_ = nullptr;
        configured_.clear();
    }

private:
    void* releaseRaw() {
        void* h = handle_;
        handle_ = nullptr;
        desc_ = nullptr;
        configured_.clear();
        return h;
    }

    const FrameDAGNodeDescriptor* desc_ = nullptr;
    void* handle_ = nullptr;
    std::string configured_;
};

class ApiOutputGuard {
public:
    explicit ApiOutputGuard(FrameDAGFrameContext& ctx) : ctx_(&ctx) {}
    ~ApiOutputGuard() { release(); }

    ApiOutputGuard(const ApiOutputGuard&) = delete;
    ApiOutputGuard& operator=(const ApiOutputGuard&) = delete;

    void release() {
        if (!ctx_) return;
        if (ctx_->release_output) {
            ctx_->release_output(ctx_);
            ctx_->release_output = nullptr;
            ctx_->out_annotations_json = nullptr;
            ctx_->out_image_data = nullptr;
        }
        ctx_ = nullptr;
    }

    void dismiss() { ctx_ = nullptr; }

private:
    FrameDAGFrameContext* ctx_ = nullptr;
};

class ScopeExit {
public:
    explicit ScopeExit(std::function<void()> fn) : fn_(std::move(fn)) {}
    ~ScopeExit() {
        if (fn_) {
            try {
                fn_();
            } catch (...) {
            }
        }
    }

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

    void dismiss() { fn_ = nullptr; }

private:
    std::function<void()> fn_;
};

// ---------------------------------------------------------------------------
// Deadline / condition-variable helpers
// ---------------------------------------------------------------------------

template <typename Predicate>
bool pollUntil(std::chrono::steady_clock::time_point deadline,
               Predicate&& pred,
               std::chrono::milliseconds interval = 10ms) {
    while (true) {
        if (pred()) return true;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::max(1ms, std::min(interval, remaining)));
    }
}

template <typename Predicate>
bool pollFor(std::chrono::milliseconds timeout,
             Predicate&& pred,
             std::chrono::milliseconds interval = 10ms) {
    return pollUntil(std::chrono::steady_clock::now() + timeout,
                     std::forward<Predicate>(pred), interval);
}

template <typename Predicate>
bool waitForCv(std::condition_variable& cv,
               std::unique_lock<std::mutex>& lock,
               std::chrono::milliseconds timeout,
               Predicate&& pred) {
    return cv.wait_for(lock, timeout, std::forward<Predicate>(pred));
}

// ---------------------------------------------------------------------------
// Synthetic media / FrameDAG ABI builders
// ---------------------------------------------------------------------------

inline cv::Mat makeSyntheticBgrMat(int width = 640, int height = 360) {
    cv::Mat img(height, width, CV_8UC3, cv::Scalar(30, 30, 30));
    const int rx = width * 180 / 640;
    const int ry = height * 110 / 360;
    const int rw = width * 120 / 640;
    const int rh = height * 90 / 360;
    cv::rectangle(img, cv::Rect(rx, ry, rw, rh), cv::Scalar(240, 240, 240), -1);
    return img;
}

inline std::vector<uint8_t> makeSyntheticJpeg(int width = 640, int height = 360) {
    const cv::Mat img = makeSyntheticBgrMat(width, height);
    std::vector<uint8_t> buf;
    cv::imencode(".jpg", img, buf);
    return buf;
}

inline void fillSyntheticScene(std::vector<uint8_t>& pixels,
                               int w,
                               int h,
                               int shift) {
    pixels.assign(static_cast<size_t>(w) * h * 3, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 3;
            pixels[i + 0] = static_cast<uint8_t>(40 + (x * 80) / w);
            pixels[i + 1] = static_cast<uint8_t>(60 + (y * 60) / h);
            pixels[i + 2] = static_cast<uint8_t>(90);
        }
    }
    auto rect = [&](int x1, int y1, int x2, int y2, uint8_t b, uint8_t g, uint8_t r) {
        x1 = std::max(0, x1);
        y1 = std::max(0, y1);
        x2 = std::min(w, x2);
        y2 = std::min(h, y2);
        for (int y = y1; y < y2; ++y) {
            for (int x = x1; x < x2; ++x) {
                const size_t i = (static_cast<size_t>(y) * w + x) * 3;
                pixels[i + 0] = b;
                pixels[i + 1] = g;
                pixels[i + 2] = r;
            }
        }
    };
    rect(180 + shift, 110, 460 + shift, 330, 30, 200, 240);
    rect(60, 50, 150, 150, 80, 220, 70);
}

inline FrameDAGImageView makeImageView(void* data,
                                       int width,
                                       int height,
                                       int channels,
                                       int stride,
                                       FrameDAGPixelFormat format = FRAMEDAG_PIX_BGR8,
                                       FrameDAGMemoryType memoryType = FRAMEDAG_MEM_HOST_CPU) {
    FrameDAGImageView view{};
    view.data = static_cast<uint8_t*>(data);
    view.width = width;
    view.height = height;
    view.channels = channels;
    view.stride = stride;
    view.format = format;
    view.memory_type = memoryType;
    return view;
}

inline FrameDAGImageView makeImageView(const cv::Mat& mat) {
    return makeImageView(mat.data, mat.cols, mat.rows, mat.channels(),
                         static_cast<int>(mat.step));
}

inline FrameDAGFrameContext makeFrameContext(const FrameDAGImageView& image,
                                             uint64_t frameId,
                                             int64_t timestampNs,
                                             const char* streamId,
                                             const char* annotationsJson) {
    FrameDAGFrameContext ctx{};
    ctx.frame_id = frameId;
    ctx.timestamp_ns = timestampNs;
    ctx.stream_id = streamId;
    ctx.image = image;
    ctx.annotations_json = annotationsJson;
    return ctx;
}

inline FrameDAGInputView makeInputView(const char* name,
                                       const char* streamId,
                                       uint64_t frameId,
                                       int64_t timestampNs,
                                       const FrameDAGImageView& image,
                                       const char* annotationsJson = nullptr) {
    FrameDAGInputView view{};
    view.name = name;
    view.stream_id = streamId;
    view.frame_id = frameId;
    view.timestamp_ns = timestampNs;
    view.image = image;
    view.annotations_json = annotationsJson;
    return view;
}

// ---------------------------------------------------------------------------
// Loopback socket helpers
// ---------------------------------------------------------------------------

inline sockaddr_in makeLoopbackSockaddr(uint16_t port = 0) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return addr;
}

inline ScopedFd bindUdpLoopback(uint16_t& outPort, std::string* errorOut = nullptr) {
    outPort = 0;
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        if (errorOut) *errorOut = "socket(AF_INET, SOCK_DGRAM) failed";
        return {};
    }
    ScopedFd guard(fd);
    const int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr = makeLoopbackSockaddr(0);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (errorOut) *errorOut = "bind(127.0.0.1:0) failed";
        return {};
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        if (errorOut) *errorOut = "getsockname failed";
        return {};
    }
    outPort = ntohs(addr.sin_port);
    return guard;
}

inline std::span<const uint8_t> asByteSpan(std::string_view text) {
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

inline bool sendUdp(int fd,
                    std::span<const uint8_t> payload,
                    const sockaddr_in& dst,
                    socklen_t dstLen = sizeof(sockaddr_in)) {
    const ssize_t n = ::sendto(fd, payload.data(), payload.size(), MSG_NOSIGNAL,
                               reinterpret_cast<const sockaddr*>(&dst), dstLen);
    return n >= 0 && static_cast<size_t>(n) == payload.size();
}

inline bool sendUdp(int fd, std::string_view payload, const sockaddr_in& dst) {
    return sendUdp(fd, asByteSpan(payload), dst);
}

inline bool sendUdp(int fd, const std::string& payload, const sockaddr_in& dst) {
    return sendUdp(fd, asByteSpan(payload), dst);
}

// ---------------------------------------------------------------------------
// Shared loopback HTTP/1.1 test server (POSIX sockets + std::jthread)
// ---------------------------------------------------------------------------

struct HttpRequestView {
    std::string method;
    std::string target;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;

    std::string header(std::string_view name) const {
        std::string needle(name);
        std::transform(needle.begin(), needle.end(), needle.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const auto& [k, v] : headers) {
            if (k == needle) return v;
        }
        return {};
    }
};

struct HttpResponseSpec {
    int status = 200;
    std::string contentType = "application/json";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

inline HttpResponseSpec makeJsonResponse(int status, std::string body) {
    HttpResponseSpec r;
    r.status = status;
    r.contentType = "application/json";
    r.body = std::move(body);
    return r;
}

inline HttpResponseSpec makeTextResponse(int status, std::string body) {
    HttpResponseSpec r;
    r.status = status;
    r.contentType = "text/plain";
    r.body = std::move(body);
    return r;
}

class LoopbackHttpServer {
public:
    using Handler = std::function<HttpResponseSpec(const HttpRequestView&)>;

    explicit LoopbackHttpServer(Handler handler) : handler_(std::move(handler)) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return;
        ScopedFd guard(fd);
        const int reuse = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr = makeLoopbackSockaddr(0);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return;
        socklen_t len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return;
        if (::listen(fd, 16) != 0) return;
        port_ = ntohs(addr.sin_port);
        listen_.reset(guard.release());
        thread_ = std::jthread([this](std::stop_token st) { run(st); });
    }

    ~LoopbackHttpServer() { stop(); }

    LoopbackHttpServer(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

    void stop() {
        if (thread_.joinable()) {
            thread_.request_stop();
            thread_.join();
        }
    }

    uint16_t port() const { return port_; }
    bool valid() const { return port_ != 0 && listen_.valid(); }
    std::string baseUrl() const { return "http://127.0.0.1:" + std::to_string(port_); }

private:
    static const char* reasonPhrase(int status) {
        switch (status) {
            case 200: return "OK";
            case 201: return "Created";
            case 204: return "No Content";
            case 400: return "Bad Request";
            case 401: return "Unauthorized";
            case 403: return "Forbidden";
            case 404: return "Not Found";
            case 405: return "Method Not Allowed";
            case 409: return "Conflict";
            case 500: return "Internal Server Error";
            case 501: return "Not Implemented";
            case 503: return "Service Unavailable";
            default: return "OK";
        }
    }

    static bool sendAll(int fd, std::string_view data) {
        size_t offset = 0;
        while (offset < data.size()) {
            const ssize_t n = ::send(fd, data.data() + offset, data.size() - offset,
                                     MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            offset += static_cast<size_t>(n);
        }
        return true;
    }

    static bool readRequest(int fd, HttpRequestView& out) {
        constexpr auto kTimeout = 3000ms;
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        std::string raw;
        raw.reserve(1024);
        std::array<char, 4096> chunk{};
        size_t headerEnd = std::string::npos;

        auto fillMore = [&]() -> bool {
            while (true) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) return false;
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
                pollfd pfd{fd, POLLIN, 0};
                const int pr = ::poll(&pfd, 1, static_cast<int>(std::max(1ms, remaining).count()));
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    return false;
                }
                if (pr == 0) return false;
                const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    return false;
                }
                if (n == 0) return false;
                raw.append(chunk.data(), static_cast<size_t>(n));
                return raw.size() <= 4 * 1024 * 1024;
            }
        };

        while ((headerEnd = raw.find("\r\n\r\n")) == std::string::npos) {
            if (!fillMore()) return false;
        }
        const std::string head = raw.substr(0, headerEnd);
        std::istringstream iss(head);
        std::string requestLine;
        if (!std::getline(iss, requestLine)) return false;
        if (!requestLine.empty() && requestLine.back() == '\r') requestLine.pop_back();
        std::istringstream rl(requestLine);
        std::string version;
        if (!(rl >> out.method >> out.target >> version)) return false;

        size_t contentLength = 0;
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string name = line.substr(0, colon);
            std::transform(name.begin(), name.end(), name.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            std::string value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                value.erase(value.begin());
            }
            if (name == "content-length") {
                try {
                    contentLength = static_cast<size_t>(std::stoull(value));
                } catch (...) {
                    return false;
                }
                if (contentLength > 16 * 1024 * 1024) return false;
            }
            out.headers.emplace_back(std::move(name), std::move(value));
        }

        const size_t bodyStart = headerEnd + 4;
        while (raw.size() < bodyStart + contentLength) {
            if (!fillMore()) return false;
        }
        out.body.assign(raw.data() + bodyStart, contentLength);
        return true;
    }

    void handleConnection(int fd) {
        const timeval tv{2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        HttpRequestView req;
        if (!readRequest(fd, req)) return;
        HttpResponseSpec resp;
        try {
            resp = handler_ ? handler_(req) : makeJsonResponse(404, R"({"error":"no_handler"})");
        } catch (...) {
            resp = makeJsonResponse(500, R"({"error":"handler_exception"})");
        }
        std::ostringstream head;
        head << "HTTP/1.1 " << resp.status << " " << reasonPhrase(resp.status) << "\r\n";
        if (!resp.contentType.empty()) {
            head << "Content-Type: " << resp.contentType << "\r\n";
        }
        head << "Content-Length: " << resp.body.size() << "\r\n";
        head << "Connection: close\r\n";
        for (const auto& [name, value] : resp.headers) {
            head << name << ": " << value << "\r\n";
        }
        head << "\r\n";
        std::string wire = head.str();
        wire += resp.body;
        sendAll(fd, wire);
    }

    void run(std::stop_token st) {
        while (!st.stop_requested()) {
            pollfd pfd{listen_.get(), POLLIN, 0};
            const int pr = ::poll(&pfd, 1, 20);
            if (pr <= 0) continue;
            sockaddr_in peer{};
            socklen_t peerLen = sizeof(peer);
            const int conn = ::accept(listen_.get(),
                                      reinterpret_cast<sockaddr*>(&peer), &peerLen);
            if (conn < 0) {
                if (errno == EINTR) continue;
                if (st.stop_requested()) break;
                continue;
            }
            ScopedFd guard(conn);
            handleConnection(conn);
        }
    }

    Handler handler_;
    ScopedFd listen_;
    uint16_t port_ = 0;
    std::jthread thread_;
};

} // namespace framedag_test
