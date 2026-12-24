// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// C++ ABI-isolated proxy plugin that executes Python operators inside a dedicated
// child process via Unix Domain Socket (length-prefixed JSON control) and
// POSIX /dev/shm ring buffer (zero-copy image frames).

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "framedag_operator.h"
#include "framedag_operator_cpp.h"

extern char** environ;

namespace {

using json = nlohmann::json;
using SteadyClock = std::chrono::steady_clock;

constexpr size_t kMaxFrameSlotBytes = 1920 * 1080 * 3 + 4096; // per input, supports up to 1080p BGR8
constexpr size_t kDefaultMaxInputs = 4;
constexpr size_t kMaxInputsLimit = 16;
constexpr int kMinTimeoutMs = 50;
constexpr int kMaxTimeoutMs = 300000;
constexpr uint32_t kMaxRpcResponseBytes = 16u * 1024u * 1024u;

void copyErr(char* errBuf, size_t len, std::string_view msg)
{
    if (!errBuf || len == 0) return;
    const size_t n = std::min(len - 1, msg.size());
    std::memcpy(errBuf, msg.data(), n);
    errBuf[n] = '\0';
}

char* dupCString(std::string_view s)
{
    auto p = std::make_unique<char[]>(s.size() + 1);
    std::memcpy(p.get(), s.data(), s.size());
    p[s.size()] = '\0';
    return p.release();
}

std::string base64Encode(const uint8_t* data, size_t len)
{
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t a = data[i];
        const uint32_t b = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t c = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t v = (a << 16) | (b << 8) | c;
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(i + 1 < len ? kTable[(v >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < len ? kTable[v & 0x3F] : '=');
    }
    return out;
}

void releaseOutput(FrameDAGFrameContext* ctx)
{
    if (!ctx) return;
    delete[] ctx->out_annotations_json;
    ctx->out_annotations_json = nullptr;
    delete[] ctx->out_image_data;
    ctx->out_image_data = nullptr;
}

int clampTimeoutMs(int ms)
{
    return std::clamp(ms, kMinTimeoutMs, kMaxTimeoutMs);
}

int pollUntil(int fd, short events, SteadyClock::time_point deadline)
{
    for (;;) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   deadline - SteadyClock::now())
                                   .count();
        if (remaining <= 0) return 0;
        pollfd pfd{fd, events, 0};
        const int timeout = static_cast<int>(std::min<int64_t>(remaining, INT_MAX));
        const int pr = ::poll(&pfd, 1, timeout);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) return 0;
        if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
        if (events & POLLIN) {
            if (pfd.revents & POLLIN) return 1;
            if (pfd.revents & POLLHUP) return -1;
        } else {
            if (pfd.revents & POLLOUT) return 1;
            if (pfd.revents & POLLHUP) return -1;
        }
        return -1;
    }
}

bool writeAll(int fd, const uint8_t* data, size_t len, SteadyClock::time_point deadline)
{
    size_t sent = 0;
    while (sent < len) {
        const int ready = pollUntil(fd, POLLOUT, deadline);
        if (ready <= 0) return false;
        const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool readAll(int fd, uint8_t* data, size_t len, SteadyClock::time_point deadline)
{
    size_t recvd = 0;
    while (recvd < len) {
        const int ready = pollUntil(fd, POLLIN, deadline);
        if (ready <= 0) return false;
        const ssize_t n = ::recv(fd, data + recvd, len - recvd, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) return false;
        recvd += static_cast<size_t>(n);
    }
    return true;
}

bool readStringField(const json& j, const char* key, std::string& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_string()) return false;
    out = it->get<std::string>();
    return true;
}

bool readIntegerValue(const json& j, const char* key, int64_t& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_number_integer() && !it->is_number_unsigned()) return false;
    out = it->get<int64_t>();
    return true;
}

std::string safeString(const json& obj, const char* key, std::string_view fallback)
{
    if (!obj.is_object()) return std::string(fallback);
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return std::string(fallback);
    return it->get<std::string>();
}

bool responseOk(const json& resp)
{
    if (!resp.is_object()) return false;
    auto it = resp.find("ok");
    return it != resp.end() && it->is_boolean() && it->get<bool>();
}

std::string responseError(const json& resp, std::string_view fallback)
{
    if (resp.is_object()) {
        auto it = resp.find("error");
        if (it != resp.end() && it->is_string()) return it->get<std::string>();
    }
    return std::string(fallback);
}

bool validateImage(const FrameDAGImageView& img, std::string& err)
{
    if (!img.data) {
        err = "empty input image data";
        return false;
    }
    if (img.width <= 0 || img.height <= 0) {
        err = "invalid input image dimensions";
        return false;
    }
    if (img.channels != 1 && img.channels != 3) {
        err = "unsupported input image channels (expected 1 or 3)";
        return false;
    }
    const int64_t minStride = static_cast<int64_t>(img.width) * img.channels;
    if (img.stride < minStride) {
        err = "input image stride smaller than row width";
        return false;
    }
    switch (img.format) {
        case FRAMEDAG_PIX_BGR8:
            break;
        case FRAMEDAG_PIX_RGB8:
            if (img.channels != 3) {
                err = "RGB8 input image requires 3 channels";
                return false;
            }
            break;
        case FRAMEDAG_PIX_GRAY8:
            if (img.channels != 1) {
                err = "GRAY8 input image requires 1 channel";
                return false;
            }
            break;
        default:
            err = "unsupported input image pixel format";
            return false;
    }
    return true;
}

int acceptCloexec(int listenFd)
{
#ifdef SOCK_CLOEXEC
    const int fd4 = ::accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd4 >= 0 || errno != ENOSYS) return fd4;
#endif
    const int fd = ::accept(listenFd, nullptr, nullptr);
    if (fd >= 0) {
        const int flags = ::fcntl(fd, F_GETFD, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
            ::close(fd);
            return -1;
        }
    }
    return fd;
}

std::string createPrivateRuntimeDir()
{
    std::vector<std::string> templates;
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg && std::strlen(xdg) < 64) {
        templates.push_back(std::string(xdg) + "/framedag_py_XXXXXX");
    }
    templates.push_back("/tmp/framedag_py_XXXXXX");
    for (const auto& tmpl : templates) {
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) != nullptr) {
            return std::string(buf.data());
        }
    }
    return {};
}

std::atomic<uint64_t> g_instanceSeq{1};

struct PythonProxyState {
    std::string opName = "edge_defect_py";
    std::string sandboxDir = FRAMEDAG_SANDBOX_DIR;
    json opConfig = json::object();
    int timeoutMs = 1500;
    size_t maxInputs = kDefaultMaxInputs;
    size_t mappedSize = 0;

    std::mutex mutex;
    pid_t childPid = -1;
    int sockFd = -1;
    int shmFd = -1;
    uint8_t* shmPtr = nullptr;
    std::string shmName;
    std::string sockPath;
    std::string runtimeDir;
    uint64_t restartCount = 0;

    ~PythonProxyState()
    {
        try {
            stopChildLocked();
        } catch (...) {
        }
    }

    void stopChildLocked()
    {
        if (sockFd >= 0) {
            ::close(sockFd);
            sockFd = -1;
        }
        if (childPid > 0) {
            ::kill(childPid, SIGTERM);
            int status = 0;
            bool reaped = false;
            for (int i = 0; i < 10; ++i) {
                const pid_t r = ::waitpid(childPid, &status, WNOHANG);
                if (r == childPid || (r < 0 && errno == ECHILD)) {
                    reaped = true;
                    break;
                }
                if (r < 0 && errno == EINTR) continue;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (!reaped) {
                ::kill(childPid, SIGKILL);
                while (::waitpid(childPid, &status, 0) < 0 && errno == EINTR) {
                }
            }
            childPid = -1;
        }
        if (shmPtr && shmPtr != MAP_FAILED && mappedSize > 0) {
            ::munmap(shmPtr, mappedSize);
        }
        if (shmPtr) shmPtr = nullptr;
        mappedSize = 0;
        if (shmFd >= 0) {
            ::close(shmFd);
            shmFd = -1;
        }
        if (!shmName.empty()) {
            ::shm_unlink(shmName.c_str());
            shmName.clear();
        }
        if (!sockPath.empty()) {
            ::unlink(sockPath.c_str());
            sockPath.clear();
        }
        if (!runtimeDir.empty()) {
            ::rmdir(runtimeDir.c_str());
            runtimeDir.clear();
        }
    }

    bool ensureChildLocked(std::string& errorOut)
    {
        if (childPid > 0) {
            int status = 0;
            pid_t r = -1;
            do {
                r = ::waitpid(childPid, &status, WNOHANG);
            } while (r < 0 && errno == EINTR);
            if (r == 0 && sockFd >= 0) {
                return true;
            }
            if (r == childPid || (r < 0 && errno == ECHILD)) {
                childPid = -1;
            }
            // Child died (or its socket is gone) -> clean up without touching a reaped PID.
            stopChildLocked();
            ++restartCount;
        } else if (sockFd >= 0 || shmPtr || shmFd >= 0 || !shmName.empty() ||
                   !sockPath.empty() || !runtimeDir.empty()) {
            stopChildLocked();
        }

        runtimeDir = createPrivateRuntimeDir();
        if (runtimeDir.empty()) {
            errorOut = "failed to create private runtime directory";
            stopChildLocked();
            return false;
        }
        sockPath = runtimeDir + "/s.sock";
        sockaddr_un addr{};
        if (sockPath.size() >= sizeof(addr.sun_path)) {
            errorOut = "unix socket path too long";
            stopChildLocked();
            return false;
        }

        // Input slots [0..maxInputs) plus one writable output image slot.
        const size_t shmSize = kMaxFrameSlotBytes * (maxInputs + 1);
        shmFd = -1;
        for (int attempt = 0; attempt < 8 && shmFd < 0; ++attempt) {
            const uint64_t seq = g_instanceSeq.fetch_add(1);
            const std::string name = "/framedag_shm_" + std::to_string(::getpid()) + "_" +
                                     std::to_string(seq);
            const int fd = ::shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
            if (fd >= 0) {
                shmFd = fd;
                shmName = name;
                break;
            }
            if (errno != EEXIST) {
                errorOut = std::string("shm_open failed: ") + std::strerror(errno);
                break;
            }
        }
        if (shmFd < 0) {
            if (errorOut.empty()) errorOut = "shm_open failed";
            stopChildLocked();
            return false;
        }
        if (::ftruncate(shmFd, static_cast<off_t>(shmSize)) != 0) {
            errorOut = std::string("ftruncate failed: ") + std::strerror(errno);
            stopChildLocked();
            return false;
        }
        void* mapped =
            ::mmap(nullptr, shmSize, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0);
        if (mapped == MAP_FAILED) {
            errorOut = std::string("mmap failed: ") + std::strerror(errno);
            stopChildLocked();
            return false;
        }
        shmPtr = static_cast<uint8_t*>(mapped);
        mappedSize = shmSize;

        int listenFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listenFd < 0) {
            errorOut = std::string("socket(AF_UNIX) failed: ") + std::strerror(errno);
            stopChildLocked();
            return false;
        }
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, sockPath.c_str(), sockPath.size() + 1);
        if (::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(listenFd, 1) != 0) {
            const int saved = errno;
            ::close(listenFd);
            errorOut = std::string("bind/listen unix socket failed: ") + std::strerror(saved);
            stopChildLocked();
            return false;
        }

        const char* envPy = ::getenv("FRAMEDAG_PYTHON_BIN");
        std::string pyBin;
        if (envPy && *envPy) {
            pyBin = envPy;
        } else if (::access("/opt/framedag-python/bin/python", X_OK) == 0) {
            pyBin = "/opt/framedag-python/bin/python";
        } else if (::access("/usr/bin/python3", X_OK) == 0) {
            pyBin = "/usr/bin/python3";
        } else {
            pyBin = "python3";
        }

        std::vector<std::string> args = {
            pyBin,
            "-m",
            "framedag_sandbox.host",
            "--socket",
            sockPath,
            "--shm",
            shmName,
            "--shm-size",
            std::to_string(shmSize),
            "--shm-slot-size",
            std::to_string(kMaxFrameSlotBytes),
        };
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (auto& s : args) argv.push_back(s.data());
        argv.push_back(nullptr);

        std::vector<std::string> envStorage;
        bool replacedPythonPath = false;
        for (char** e = environ; e && *e; ++e) {
            const std::string_view entry(*e);
            if (entry.rfind("PYTHONPATH=", 0) == 0) {
                envStorage.push_back("PYTHONPATH=" + sandboxDir);
                replacedPythonPath = true;
            } else {
                envStorage.push_back(*e);
            }
        }
        if (!replacedPythonPath) {
            envStorage.push_back("PYTHONPATH=" + sandboxDir);
        }
        std::vector<char*> envp;
        envp.reserve(envStorage.size() + 1);
        for (auto& s : envStorage) envp.push_back(s.data());
        envp.push_back(nullptr);

        pid_t pid = -1;
        const int spawnRc =
            ::posix_spawnp(&pid, pyBin.c_str(), nullptr, nullptr, argv.data(), envp.data());
        if (spawnRc != 0) {
            ::close(listenFd);
            errorOut = std::string("posix_spawn failed: ") + std::strerror(spawnRc);
            stopChildLocked();
            return false;
        }
        childPid = pid;

        const auto deadline = SteadyClock::now() + std::chrono::seconds(5);
        const int ready = pollUntil(listenFd, POLLIN, deadline);
        if (ready <= 0) {
            ::close(listenFd);
            errorOut = "Python sandbox worker timed out connecting";
            stopChildLocked();
            return false;
        }
        const int accepted = acceptCloexec(listenFd);
        ::close(listenFd);
        if (accepted < 0) {
            errorOut = std::string("accept failed for Python sandbox: ") +
                       std::strerror(errno);
            stopChildLocked();
            return false;
        }
        sockFd = accepted;

        json cfgReq = {
            {"cmd", "configure"},
            {"operator", opName},
            {"config", opConfig},
        };
        json cfgResp;
        std::string rpcErr;
        if (!sendRpcLocked(cfgReq, cfgResp, rpcErr)) {
            errorOut = rpcErr;
            stopChildLocked();
            return false;
        }
        if (!responseOk(cfgResp)) {
            errorOut = responseError(cfgResp, "python configure failed");
            stopChildLocked();
            return false;
        }
        return true;
    }

    bool sendRpcLocked(const json& req, json& respOut, std::string& errorOut)
    {
        const std::string payload = req.dump();
        if (payload.size() > UINT32_MAX) {
            errorOut = "UDS request too large";
            return false;
        }
        const uint32_t netLen = htonl(static_cast<uint32_t>(payload.size()));
        const auto timeout = std::chrono::milliseconds(clampTimeoutMs(timeoutMs));
        const auto deadline = SteadyClock::now() + timeout;
        if (!writeAll(sockFd, reinterpret_cast<const uint8_t*>(&netLen), 4, deadline) ||
            !writeAll(sockFd, reinterpret_cast<const uint8_t*>(payload.data()),
                      payload.size(), deadline)) {
            errorOut = "UDS write failed or timed out";
            return false;
        }
        uint32_t respNetLen = 0;
        if (!readAll(sockFd, reinterpret_cast<uint8_t*>(&respNetLen), 4, deadline)) {
            errorOut = "UDS read header failed or timed out";
            return false;
        }
        const uint32_t respLen = ntohl(respNetLen);
        if (respLen == 0 || respLen > kMaxRpcResponseBytes) {
            errorOut = "Invalid UDS response size";
            return false;
        }
        std::string respBuf(respLen, '\0');
        if (!readAll(sockFd, reinterpret_cast<uint8_t*>(respBuf.data()), respLen, deadline)) {
            errorOut = "UDS read body failed or timed out";
            return false;
        }
        auto parsed = json::parse(respBuf, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            errorOut = "Malformed JSON from Python sandbox";
            return false;
        }
        respOut = std::move(parsed);
        return true;
    }
};

void* pyCreate()
{
    try {
        return std::make_unique<PythonProxyState>().release();
    } catch (...) {
        return nullptr;
    }
}

void pyDestroy(void* p)
{
    try {
        delete static_cast<PythonProxyState*>(p);
    } catch (...) {
    }
}

int pyConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<PythonProxyState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid python.sandbox_op config JSON");
            return -1;
        }
        if (j.contains("params") && j["params"].is_object()) {
            for (const auto& [k, v] : j["params"].items()) {
                if (!j.contains(k)) j[k] = v;
            }
        }

        std::string opName = "edge_defect_py";
        std::string sandboxDir = FRAMEDAG_SANDBOX_DIR;
        if (!readStringField(j, "operator", opName) ||
            !readStringField(j, "sandbox_dir", sandboxDir)) {
            copyErr(err, errLen, "operator and sandbox_dir must be strings");
            return -1;
        }
        if (sandboxDir.empty()) sandboxDir = FRAMEDAG_SANDBOX_DIR;
        if (opName.empty()) {
            copyErr(err, errLen, "operator must not be empty");
            return -1;
        }

        int timeoutMs = 1500;
        if (j.contains("timeout_ms")) {
            int64_t raw = 0;
            if (!readIntegerValue(j, "timeout_ms", raw)) {
                copyErr(err, errLen, "timeout_ms must be an integer");
                return -1;
            }
            timeoutMs = clampTimeoutMs(
                static_cast<int>(std::clamp<int64_t>(raw, kMinTimeoutMs, kMaxTimeoutMs)));
        }

        bool hasMaxInputs = false;
        bool hasNumFrames = false;
        int64_t maxInputsRaw = static_cast<int64_t>(kDefaultMaxInputs);
        int64_t numFramesRaw = 0;
        if (j.contains("max_inputs")) {
            if (!readIntegerValue(j, "max_inputs", maxInputsRaw)) {
                copyErr(err, errLen, "max_inputs must be an integer");
                return -1;
            }
            hasMaxInputs = maxInputsRaw > 0;
        }
        if (j.contains("num_frames")) {
            if (!readIntegerValue(j, "num_frames", numFramesRaw)) {
                copyErr(err, errLen, "num_frames must be an integer");
                return -1;
            }
            hasNumFrames = numFramesRaw > 0;
        }
        if (hasMaxInputs && hasNumFrames && maxInputsRaw != numFramesRaw) {
            copyErr(err, errLen, "conflicting max_inputs and num_frames values");
            return -1;
        }
        const int64_t requested =
            hasMaxInputs ? maxInputsRaw : (hasNumFrames ? numFramesRaw : 4);
        const size_t newMaxInputs = static_cast<size_t>(
            std::clamp<int64_t>(requested, 1, static_cast<int64_t>(kMaxInputsLimit)));

        std::lock_guard<std::mutex> lock(st->mutex);
        const bool maxInputsChanged = newMaxInputs != st->maxInputs;
        const bool sandboxChanged = sandboxDir != st->sandboxDir;
        bool stopAfterCommit = false;

        if (st->childPid > 0 && st->sockFd >= 0) {
            const json req = {
                {"cmd", "configure"},
                {"operator", opName},
                {"config", j},
            };
            json resp;
            std::string rpcErr;
            if (!st->sendRpcLocked(req, resp, rpcErr)) {
                st->stopChildLocked();
                copyErr(err, errLen, rpcErr);
                return -1;
            }
            if (!responseOk(resp)) {
                copyErr(err, errLen, responseError(resp, "python configure failed"));
                return -1;
            }
            stopAfterCommit = maxInputsChanged || sandboxChanged;
        }

        st->opName = std::move(opName);
        st->timeoutMs = timeoutMs;
        st->sandboxDir = std::move(sandboxDir);
        st->opConfig = j;
        st->maxInputs = newMaxInputs;
        if (stopAfterCommit) st->stopChildLocked();
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("python.sandbox_op configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "python.sandbox_op configure failed: unknown error");
        return -1;
    }
}

int pyProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<PythonProxyState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        if (!ctx) {
            copyErr(err, errLen, "empty frame context");
            return -1;
        }

        std::lock_guard<std::mutex> lock(st->mutex);
        FrameDAGInputView implicitView{};
        const FrameDAGInputView* views = ctx->inputs;
        size_t viewCount = ctx->input_count;
        if (!views || viewCount == 0) {
            implicitView.name = "frame";
            implicitView.stream_id = ctx->stream_id;
            implicitView.frame_id = ctx->frame_id;
            implicitView.timestamp_ns = ctx->timestamp_ns;
            implicitView.image = ctx->image;
            implicitView.annotations_json = ctx->annotations_json;
            views = &implicitView;
            viewCount = 1;
        }
        if (viewCount > st->maxInputs) {
            copyErr(err, errLen,
                    "input_count exceeds configured max_inputs (set max_inputs): " +
                        std::to_string(viewCount) + " > " + std::to_string(st->maxInputs));
            return -1;
        }

        std::vector<size_t> frameBytes(viewCount, 0);
        for (size_t i = 0; i < viewCount; ++i) {
            const auto& img = views[i].image;
            std::string verr;
            if (!validateImage(img, verr)) {
                copyErr(err, errLen, "invalid input image at index " + std::to_string(i) +
                                         ": " + verr);
                return -1;
            }
            const size_t rowBytes =
                static_cast<size_t>(img.width) * static_cast<size_t>(img.channels);
            frameBytes[i] = rowBytes * static_cast<size_t>(img.height);
            if (frameBytes[i] > kMaxFrameSlotBytes) {
                copyErr(err, errLen,
                        "input " + std::to_string(i) +
                            " exceeds SHM slot size (1080p BGR8)");
                return -1;
            }
        }

        json ann = (ctx->annotations_json && *ctx->annotations_json)
                       ? json::parse(ctx->annotations_json, nullptr, false)
                       : json::object();
        if (ann.is_discarded() || !ann.is_object()) ann = json::object();

        const auto& primary = views[0];
        const auto& primaryImg = primary.image;
        json req = {
            {"cmd", "process"},
            {"operator", st->opName},
            {"frame_id", primary.frame_id != 0 ? primary.frame_id : ctx->frame_id},
            {"timestamp_ns",
             primary.timestamp_ns != 0 ? primary.timestamp_ns : ctx->timestamp_ns},
            {"stream_id", (primary.stream_id && *primary.stream_id)
                              ? primary.stream_id
                              : (ctx->stream_id ? ctx->stream_id : "")},
            {"width", primaryImg.width},
            {"height", primaryImg.height},
            {"channels", primaryImg.channels},
            {"data_size", frameBytes[0]},
            {"annotations", ann},
        };
        json inputsJson = json::array();
        for (size_t i = 0; i < viewCount; ++i) {
            const auto& iv = views[i];
            const auto& img = iv.image;
            json item = {
                {"name", (iv.name && *iv.name) ? iv.name : ("input" + std::to_string(i))},
                {"stream_id", (iv.stream_id && *iv.stream_id)
                                  ? iv.stream_id
                                  : (ctx->stream_id ? ctx->stream_id : "")},
                {"frame_id", iv.frame_id != 0 ? iv.frame_id : ctx->frame_id},
                {"timestamp_ns",
                 iv.timestamp_ns != 0 ? iv.timestamp_ns : ctx->timestamp_ns},
                {"width", img.width},
                {"height", img.height},
                {"channels", img.channels},
                {"offset", i * kMaxFrameSlotBytes},
                {"data_size", frameBytes[i]},
            };
            const char* ivAnn = iv.annotations_json;
            const bool sameAnn = !ivAnn || !ctx->annotations_json ||
                                 std::strcmp(ivAnn, ctx->annotations_json) == 0;
            if (!sameAnn) {
                auto parsed = json::parse(ivAnn, nullptr, false);
                item["annotations"] =
                    (parsed.is_discarded() || !parsed.is_object()) ? json::object()
                                                                    : std::move(parsed);
            }
            inputsJson.push_back(std::move(item));
        }
        req["inputs"] = std::move(inputsJson);
        if (ctx->audio && ctx->audio->data && ctx->audio->sample_count > 0) {
            const size_t bytes = ctx->audio->sample_count * sizeof(int16_t);
            if (bytes <= 262144) {
                json aj = {
                    {"sample_rate", ctx->audio->sample_rate},
                    {"channels", ctx->audio->channels},
                    {"samples_per_channel", ctx->audio->samples_per_channel},
                    {"timestamp_ns", ctx->audio->timestamp_ns},
                    {"discontinuity", ctx->audio->discontinuity != 0},
                    {"data_b64", base64Encode(
                        reinterpret_cast<const uint8_t*>(ctx->audio->data), bytes)},
                };
                req["audio"] = std::move(aj);
            }
        }
        const size_t outputOffset = st->maxInputs * kMaxFrameSlotBytes;
        req["output_offset"] = outputOffset;
        req["output_capacity"] = kMaxFrameSlotBytes;

        for (int attempt = 0; attempt < 2; ++attempt) {
            std::string startErr;
            if (!st->ensureChildLocked(startErr)) {
                copyErr(err, errLen, startErr);
                return -1;
            }

            for (size_t i = 0; i < viewCount; ++i) {
                const auto& img = views[i].image;
                const size_t rowBytes =
                    static_cast<size_t>(img.width) * static_cast<size_t>(img.channels);
                const size_t slotOffset = i * kMaxFrameSlotBytes;
                if (slotOffset + frameBytes[i] > st->mappedSize) {
                    copyErr(err, errLen, "SHM slot bounds exceeded");
                    return -1;
                }
                uint8_t* dst = st->shmPtr + slotOffset;
                const bool convertRgb = (img.format == FRAMEDAG_PIX_RGB8 && img.channels == 3);
                if (!convertRgb && static_cast<size_t>(img.stride) == rowBytes) {
                    std::memcpy(dst, img.data, frameBytes[i]);
                } else if (!convertRgb) {
                    for (int y = 0; y < img.height; ++y) {
                        std::memcpy(dst + static_cast<size_t>(y) * rowBytes,
                                    img.data + static_cast<size_t>(y) * img.stride,
                                    rowBytes);
                    }
                } else {
                    for (int y = 0; y < img.height; ++y) {
                        const uint8_t* srcRow =
                            img.data + static_cast<size_t>(y) * img.stride;
                        uint8_t* dstRow = dst + static_cast<size_t>(y) * rowBytes;
                        for (int x = 0; x < img.width; ++x) {
                            dstRow[x * 3 + 0] = srcRow[x * 3 + 2];
                            dstRow[x * 3 + 1] = srcRow[x * 3 + 1];
                            dstRow[x * 3 + 2] = srcRow[x * 3 + 0];
                        }
                    }
                }
            }

            json resp;
            std::string rpcErr;
            if (st->sendRpcLocked(req, resp, rpcErr)) {
                if (!responseOk(resp)) {
                    copyErr(err, errLen, responseError(resp, "python operator error"));
                    return -1;
                }
                json outAnn;
                if (resp.contains("annotations")) {
                    if (!resp["annotations"].is_object()) {
                        copyErr(err, errLen,
                                "Python sandbox returned non-object annotations");
                        st->stopChildLocked();
                        return -1;
                    }
                    outAnn = resp["annotations"];
                } else {
                    outAnn = ann;
                }
                if (!outAnn.is_object()) outAnn = json::object();
                outAnn["python_sandbox_pid"] = st->childPid;
                outAnn["python_sandbox_restarts"] = st->restartCount;
                if (!outAnn.contains("inference_runs") ||
                    !outAnn["inference_runs"].is_array()) {
                    outAnn["inference_runs"] = json::array();
                }
                const std::string device = safeString(st->opConfig, "device", "cpu");
                const std::string dtype = safeString(st->opConfig, "dtype", "auto");
                outAnn["inference_runs"].push_back(json{
                    {"operatorType", st->opName},
                    {"runtime", "python"},
                    {"backend", device.empty() ? "python_sandbox" : device},
                    {"precision", dtype},
                    {"task", "python_operator"},
                });
                ctx->out_annotations_json = dupCString(outAnn.dump());
                if (resp.contains("output_image") && resp["output_image"].is_object()) {
                    const auto& oi = resp["output_image"];
                    auto readIntField = [&](const char* key, int64_t& val) -> bool {
                        auto it = oi.find(key);
                        if (it == oi.end() || (!it->is_number_integer() &&
                                               !it->is_number_unsigned())) {
                            return false;
                        }
                        val = it->get<int64_t>();
                        return true;
                    };
                    int64_t off = -1, w = 0, h = 0, ch = 0, dataSize = 0;
                    const std::string fmt = safeString(oi, "format", "BGR8");
                    const bool okFields = readIntField("offset", off) &&
                                          readIntField("width", w) &&
                                          readIntField("height", h) &&
                                          readIntField("channels", ch) &&
                                          readIntField("data_size", dataSize);
                    FrameDAGPixelFormat outFmt = FRAMEDAG_PIX_BGR8;
                    if (fmt == "RGB8") outFmt = FRAMEDAG_PIX_RGB8;
                    else if (fmt == "GRAY8") outFmt = FRAMEDAG_PIX_GRAY8;
                    const int expectedCh = (outFmt == FRAMEDAG_PIX_GRAY8) ? 1 : 3;
                    const bool valid = okFields && off == static_cast<int64_t>(outputOffset) &&
                                       w > 0 && w <= 16384 && h > 0 && h <= 16384 &&
                                       ch == expectedCh && dataSize == w * h * ch &&
                                       dataSize > 0 &&
                                       static_cast<size_t>(off + dataSize) <= st->mappedSize;
                    if (!valid) {
                        copyErr(err, errLen,
                                "Python sandbox returned invalid output_image metadata");
                        return -1;
                    }
                    auto* outBuf = new uint8_t[static_cast<size_t>(dataSize)];
                    std::memcpy(outBuf, st->shmPtr + off, static_cast<size_t>(dataSize));
                    ctx->out_image_data = outBuf;
                    ctx->out_width = static_cast<int32_t>(w);
                    ctx->out_height = static_cast<int32_t>(h);
                    ctx->out_channels = static_cast<int32_t>(ch);
                    ctx->out_stride = static_cast<int32_t>(w * ch);
                    ctx->out_format = outFmt;
                }
                ctx->release_output = releaseOutput;
                return 0;
            }
            // Crash/timeout -> kill and retry once automatically
            st->stopChildLocked();
            ++st->restartCount;
            if (attempt == 1) {
                copyErr(err, errLen, rpcErr);
                return -1;
            }
        }
        return -1;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("python.sandbox_op failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "python.sandbox_op failed: unknown error");
        return -1;
    }
}

FRAMEDAG_TYPED_WRAPPER(py, pyCreate, pyConfigure, pyProcess, pyDestroy)

static constexpr const char* kPyDeviceEnum = R"({"enum":["auto","cpu","cuda","gpu"]})";
static const FrameDAGNodePort kPyIn[] = {
    FRAMEDAG_PORT_FRAME_VARIADIC_IN("frame", "Frames (multi-input)"),
    FRAMEDAG_PORT_PARAM("sandbox_dir", "String", "Sandbox Directory (optional)", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("operator", "Enum", "Python Operator Name", "\"edge_defect_py\"",
        R"({"enum":["edge_defect_py","color_anomaly_py","sam_segment_py","vggt_reconstruct_py","fourdgs_reconstruct_py","multi_input_probe_py","audio_probe_py"]})",
        R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("timeout_ms", "Int", "Timeout Circuit Breaker (ms)", "1500", R"({"minimum":50,"maximum":300000})", "{}"),
    FRAMEDAG_PORT_PARAM("threshold", "Float", "Detection Threshold", "45.0", R"({"minimum":1,"maximum":255})", "{}"),
    FRAMEDAG_PORT_PARAM("min_region", "Int", "Min Response Pixels", "120", R"({"minimum":1,"maximum":50000})", "{}"),
    FRAMEDAG_PORT_PARAM("model_dir", "String", "Model Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("encoder_path", "String", "Encoder ONNX", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("decoder_path", "String", "Decoder ONNX", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("box", "Json", "Prompt Box [x1,y1,x2,y2]", "[]", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("points", "Json", "Prompt Points [[x,y,label],...]", "[]", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("prompts_from_detections", "Bool", "Generate SAM prompts from detection boxes", "false", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("mask_output_dir", "String", "Segmentation Mask Output Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("model_path", "String", "VGGT Weights Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("code_dir", "String", "VGGT Source Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("num_frames", "Int", "VGGT Multi-frame Window", "0", R"({"minimum":0,"maximum":16})", "{}"),
    FRAMEDAG_PORT_PARAM("output_dir", "String", "3D Result Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("device", "Enum", "Inference Device", "\"auto\"", kPyDeviceEnum, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("max_inputs", "Int", "Max Multi-inputs (0=auto)", "0", R"({"minimum":0,"maximum":16})", "{}"),
    FRAMEDAG_PORT_PARAM("operator_dir", "String", "Custom Operator Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("label", "String", "Result Label", "\"object\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("dtype", "String", "Model Precision/dtype", "\"auto\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("preprocess_mode", "String", "Preprocess Mode", "\"pad\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("max_points", "Int", "Max Points", "12000", R"({"minimum":1})", "{}"),
    FRAMEDAG_PORT_PARAM("max_prompts", "Int", "Max Prompts", "0", R"({"minimum":0})", "{}"),
    FRAMEDAG_PORT_PARAM("add_detection", "Bool", "Output Detection Boxes", "false", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("auto_center_box", "Bool", "Auto Center Box", "true", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("providers", "Json", "ONNX Providers", "[]", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("keep_preprocess_images", "Bool", "Keep Preprocessed Image", "false", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("export_glb", "Bool", "Export GLB", "true", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("state_key", "String", "State Key", "\"default\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("params", "Json", "Operator Parameters", "{}", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("mode", "Enum", "4DGS Input Mode", "\"auto\"",
        R"({"enum":["auto","single_view","multi_view"]})", R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("video_path", "String", "Single-view Video File", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("video_paths", "Json", "Multi-view Video Files", "[]", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("view_names", "Json", "Multi-view Names", "[]", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("cameras_path", "String", "4DGS Cameras / Dataset Metadata JSON", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("pose_mode", "Enum", "Camera Pose Mode", "\"auto\"",
        R"({"enum":["auto","vggt"]})", R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("focal_px", "Float", "Focal Length (px)", "0", R"({"minimum":0})", "{}"),
    FRAMEDAG_PORT_PARAM("focal_ref_width", "Float", "Focal Reference Width", "0", R"({"minimum":0})", "{}"),
    FRAMEDAG_PORT_PARAM("temporal_frames", "Int", "4DGS Temporal Frames / Window", "0", R"({"minimum":0,"maximum":64})", "{}"),
    FRAMEDAG_PORT_PARAM("train_size", "Int", "4DGS Train Resolution", "128", R"({"minimum":32,"maximum":1024})", "{}"),
    FRAMEDAG_PORT_PARAM("iterations", "Int", "4DGS Optimization Iterations", "240", R"({"minimum":1,"maximum":5000})", "{}"),
    FRAMEDAG_PORT_PARAM("num_gaussians", "Int", "4DGS Gaussians", "4000", R"({"minimum":32,"maximum":200000})", "{}"),
    FRAMEDAG_PORT_PARAM("init_mode", "Enum", "4DGS Init Mode", "\"auto\"",
        R"({"enum":["auto","visual_hull","volume","ply"]})", R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("init_ply", "String", "Init PLY Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("scene_bounds", "Json", "Scene Bounds [[min],[max]]", "[]", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("floor_fraction", "Float", "Single-view Floor Init Fraction", "0", R"({"minimum":0,"maximum":0.95})", "{}"),
    FRAMEDAG_PORT_PARAM("background", "Json", "Background (auto/white/black/[r,g,b])", "\"auto\"", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("preview_size", "Int", "4DGS Preview Size", "256", R"({"minimum":64,"maximum":1024})", "{}"),
    FRAMEDAG_PORT_PARAM("preview_fps", "Int", "4DGS Preview FPS", "16", R"({"minimum":1,"maximum":60})", "{}"),
    FRAMEDAG_PORT_PARAM("preview_seconds", "Float", "4DGS Preview Seconds", "4", R"({"minimum":0.1,"maximum":60})", "{}"),
    FRAMEDAG_PORT_PARAM("preview_time_cycles", "Float", "4DGS Preview Time Cycles", "1", R"({"minimum":0.1,"maximum":16})", "{}"),
    FRAMEDAG_PORT_PARAM("generate_preview", "Bool", "Generate 4DGS Preview Video", "true", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("generate_orbit_preview", "Bool", "Generate 4DGS Orbit Preview", "false", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("export_keyframes", "Int", "4DGS Keyframes", "16", R"({"minimum":2,"maximum":128})", "{}"),
    FRAMEDAG_PORT_PARAM("output_prefix", "String", "Output File Prefix", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("deform_regularization", "Float", "4DGS Deformation Regularization", "0.0001", R"({"minimum":0,"maximum":1})", "{}"),
    FRAMEDAG_PORT_PARAM("foreground_threshold", "Float", "Foreground Threshold", "0.08", R"({"minimum":0,"maximum":1})", "{}"),
    FRAMEDAG_PORT_PARAM("hull_grid", "Int", "Visual Hull Grid", "64", R"({"minimum":8,"maximum":160})", "{}"),
    FRAMEDAG_PORT_PARAM("hull_coarse_grid", "Int", "Visual Hull Coarse Grid", "40", R"({"minimum":8,"maximum":120})", "{}"),
    FRAMEDAG_PORT_PARAM("learning_rates", "Json", "4DGS Learning Rates", "{}", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("times", "Json", "Time Samples", "[]", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("seed", "Int", "Random Seed", "0", R"({"minimum":0})", "{}"),
};
static const FrameDAGNodePort kPyCustomIn[] = {
    FRAMEDAG_PORT_FRAME_VARIADIC_IN("frame", "Frames (multi-input)"),
    FRAMEDAG_PORT_PARAM("operator", "String", "Python Custom Operator Name", "\"custom_example_py\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("operator_dir", "String", "Custom Operator Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("timeout_ms", "Int", "Timeout Circuit Breaker (ms)", "1500", R"({"minimum":50,"maximum":300000})", "{}"),
    FRAMEDAG_PORT_PARAM("sandbox_dir", "String", "Sandbox Directory (optional)", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("params", "Json", "Operator Parameters", "{}", "{}", R"({"widget":"textarea"})"),
};
static const FrameDAGNodePort kPyOut[] = {FRAMEDAG_PORT_FRAME_OUT("frame", "Frame")};

static const FrameDAGNodeDescriptor kOperators[] = {
    {
        "python.sandbox_op", "Python Sandbox Operator (SHM)", "ai_infer", "python",
        "Standalone Python operator sandbox (UDS control + POSIX /dev/shm zero-copy, supports SAM/VGGT and custom image operators)", "none",
        kPyIn, std::size(kPyIn), kPyOut, std::size(kPyOut),
        pyTypedCreate, pyTypedConfigure, pyTypedConfigure, pyTypedProcess,
        pyTypedDestroy, pyTypedRelease,
    },
    {
        "python.custom_op", "Custom Python Operator Node", "image.custom", "python",
        "Dynamically load user Python operators from operator_dir; output BGR8/RGB8/GRAY8 images via with_image", "none",
        kPyCustomIn, std::size(kPyCustomIn), kPyOut, std::size(kPyOut),
        pyTypedCreate, pyTypedConfigure, pyTypedConfigure, pyTypedProcess,
        pyTypedDestroy, pyTypedRelease,
    },
};

} // namespace

extern "C" FRAMEDAG_PLUGIN_EXPORT const FrameDAGNodeDescriptor* framedag_register_operators(
    size_t* out_count)
{
    if (out_count) {
        *out_count = std::size(kOperators);
    }
    return kOperators;
}
