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
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "framedag_operator_v1.h"

namespace {

using json = nlohmann::json;

constexpr size_t kMaxFrameBytes = 1920 * 1080 * 3 + 4096; // supports up to 1080p BGR8

void copyErr(char* errBuf, size_t len, const std::string& msg)
{
    if (!errBuf || len == 0) return;
    const size_t n = std::min(len - 1, msg.size());
    std::memcpy(errBuf, msg.data(), n);
    errBuf[n] = '\0';
}

char* dupCString(const std::string& s)
{
    char* p = new char[s.size() + 1];
    std::memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    return p;
}

void releaseOutput(FrameDAGFrameContext* ctx)
{
    if (!ctx) return;
    delete[] ctx->out_annotations_json;
    ctx->out_annotations_json = nullptr;
}

bool writeAll(int fd, const uint8_t* data, size_t len, int timeoutMs)
{
    size_t sent = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (sent < len) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - std::chrono::steady_clock::now())
                             .count();
        if (rem <= 0) return false;
        pollfd pfd{fd, POLLOUT, 0};
        const int pr = ::poll(&pfd, 1, static_cast<int>(rem));
        if (pr <= 0) return false;
        const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool readAll(int fd, uint8_t* data, size_t len, int timeoutMs)
{
    size_t recvd = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (recvd < len) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - std::chrono::steady_clock::now())
                             .count();
        if (rem <= 0) return false;
        pollfd pfd{fd, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, static_cast<int>(rem));
        if (pr <= 0) return false;
        const ssize_t n = ::recv(fd, data + recvd, len - recvd, 0);
        if (n <= 0) return false;
        recvd += static_cast<size_t>(n);
    }
    return true;
}

std::atomic<uint64_t> g_instanceSeq{1};

struct PythonProxyState {
    std::string opName = "edge_defect_py";
    std::string sandboxDir = FRAMEDAG_SANDBOX_DIR;
    json opConfig = json::object();
    int timeoutMs = 1500;

    std::mutex mutex;
    pid_t childPid = -1;
    int sockFd = -1;
    int shmFd = -1;
    uint8_t* shmPtr = nullptr;
    std::string shmName;
    std::string sockPath;
    uint64_t restartCount = 0;

    ~PythonProxyState() { stopChildLocked(); }

    void stopChildLocked()
    {
        if (sockFd >= 0) {
            ::close(sockFd);
            sockFd = -1;
        }
        if (childPid > 0) {
            ::kill(childPid, SIGTERM);
            int status = 0;
            for (int i = 0; i < 10; ++i) {
                if (::waitpid(childPid, &status, WNOHANG) == childPid) {
                    childPid = -1;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (childPid > 0) {
                ::kill(childPid, SIGKILL);
                ::waitpid(childPid, &status, 0);
                childPid = -1;
            }
        }
        if (shmPtr && shmPtr != MAP_FAILED) {
            ::munmap(shmPtr, kMaxFrameBytes);
            shmPtr = nullptr;
        }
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
    }

    bool ensureChildLocked(std::string& errorOut)
    {
        if (childPid > 0 && sockFd >= 0) {
            int status = 0;
            if (::waitpid(childPid, &status, WNOHANG) == 0) {
                return true;
            }
            // Child died externally (e.g. SIGKILL/OOM) -> clean up and restart.
            stopChildLocked();
            ++restartCount;
        }

        const uint64_t seq = g_instanceSeq.fetch_add(1);
        const std::string tag = std::to_string(::getpid()) + "_" + std::to_string(seq);
        shmName = "/framedag_shm_" + tag;
        sockPath = "/tmp/framedag_py_" + tag + ".sock";

        shmFd = ::shm_open(shmName.c_str(), O_CREAT | O_RDWR, 0600);
        if (shmFd < 0 || ::ftruncate(shmFd, static_cast<off_t>(kMaxFrameBytes)) != 0) {
            errorOut = "shm_open/ftruncate failed";
            stopChildLocked();
            return false;
        }
        shmPtr = static_cast<uint8_t*>(
            ::mmap(nullptr, kMaxFrameBytes, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0));
        if (shmPtr == MAP_FAILED) {
            shmPtr = nullptr;
            errorOut = "mmap failed";
            stopChildLocked();
            return false;
        }

        ::unlink(sockPath.c_str());
        int listenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listenFd < 0) {
            errorOut = "socket(AF_UNIX) failed";
            stopChildLocked();
            return false;
        }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(listenFd, 1) != 0) {
            ::close(listenFd);
            errorOut = "bind/listen unix socket failed";
            stopChildLocked();
            return false;
        }

        pid_t pid = ::fork();
        if (pid < 0) {
            ::close(listenFd);
            errorOut = "fork failed";
            stopChildLocked();
            return false;
        }
        if (pid == 0) {
            ::close(listenFd);
            ::setenv("PYTHONPATH", sandboxDir.c_str(), 1);
            const std::string shmStr = shmName;
            const std::string sockStr = sockPath;
            const char* envPy = ::getenv("FRAMEDAG_PYTHON_BIN");
            const char* pyBin = nullptr;
            if (envPy && *envPy) {
                pyBin = envPy;
            } else if (::access("/opt/framedag-python/bin/python", X_OK) == 0) {
                pyBin = "/opt/framedag-python/bin/python";
            } else if (::access("/usr/bin/python3", X_OK) == 0) {
                pyBin = "/usr/bin/python3";
            } else {
                pyBin = "python3";
            }
            ::execlp(pyBin, pyBin, "-m", "framedag_sandbox.host",
                     "--socket", sockStr.c_str(),
                     "--shm", shmStr.c_str(),
                     "--shm-size", std::to_string(kMaxFrameBytes).c_str(),
                     nullptr);
            ::_exit(127);
        }

        childPid = pid;
        pollfd pfd{listenFd, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 5000);
        if (pr <= 0) {
            ::close(listenFd);
            errorOut = "Python sandbox worker timed out connecting";
            stopChildLocked();
            return false;
        }
        sockFd = ::accept(listenFd, nullptr, nullptr);
        ::close(listenFd);
        if (sockFd < 0) {
            errorOut = "accept failed for Python sandbox";
            stopChildLocked();
            return false;
        }

        // Send initial configure RPC
        json cfgReq = {
            {"cmd", "configure"},
            {"operator", opName},
            {"config", opConfig},
        };
        json cfgResp;
        if (!sendRpcLocked(cfgReq, cfgResp, errorOut) || !cfgResp.value("ok", false)) {
            if (errorOut.empty()) errorOut = cfgResp.value("error", "python configure failed");
            stopChildLocked();
            return false;
        }
        return true;
    }

    bool sendRpcLocked(const json& req, json& respOut, std::string& errorOut)
    {
        const std::string payload = req.dump();
        const uint32_t netLen = htonl(static_cast<uint32_t>(payload.size()));
        if (!writeAll(sockFd, reinterpret_cast<const uint8_t*>(&netLen), 4, timeoutMs) ||
            !writeAll(sockFd, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), timeoutMs)) {
            errorOut = "UDS write failed or timed out";
            return false;
        }
        uint32_t respNetLen = 0;
        if (!readAll(sockFd, reinterpret_cast<uint8_t*>(&respNetLen), 4, timeoutMs)) {
            errorOut = "UDS read header failed or timed out";
            return false;
        }
        const uint32_t respLen = ntohl(respNetLen);
        if (respLen == 0 || respLen > 16 * 1024 * 1024) {
            errorOut = "Invalid UDS response size";
            return false;
        }
        std::string respBuf(respLen, '\0');
        if (!readAll(sockFd, reinterpret_cast<uint8_t*>(respBuf.data()), respLen, timeoutMs)) {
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

void* pyCreate() { return new PythonProxyState(); }
void pyDestroy(void* p) { delete static_cast<PythonProxyState*>(p); }

int pyConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    auto* st = static_cast<PythonProxyState*>(p);
    std::lock_guard<std::mutex> lock(st->mutex);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->opName = j.value("operator", st->opName);
        st->timeoutMs = j.value("timeout_ms", st->timeoutMs);
        st->sandboxDir = j.value("sandbox_dir", st->sandboxDir);
        st->opConfig = j;
    }
    if (st->childPid > 0 && st->sockFd >= 0) {
        json resp;
        std::string rpcErr;
        if (!st->sendRpcLocked(json{{"cmd", "configure"}, {"operator", st->opName}, {"config", st->opConfig}},
                               resp, rpcErr)) {
            st->stopChildLocked();
            copyErr(err, errLen, rpcErr);
            return -1;
        }
    }
    return 0;
}

int pyProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    auto* st = static_cast<PythonProxyState*>(p);
    if (!ctx || !ctx->image.data) {
        copyErr(err, errLen, "empty input image");
        return -1;
    }
    const size_t rowBytes = static_cast<size_t>(ctx->image.width) * static_cast<size_t>(ctx->image.channels);
    const size_t frameBytes = rowBytes * static_cast<size_t>(ctx->image.height);
    if (frameBytes > kMaxFrameBytes) {
        copyErr(err, errLen, "frame exceeds SHM slot size (1080p BGR8)");
        return -1;
    }

    std::lock_guard<std::mutex> lock(st->mutex);
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string startErr;
        if (!st->ensureChildLocked(startErr)) {
            copyErr(err, errLen, startErr);
            return -1;
        }

        // Copy tightly-packed rows into POSIX shared memory slot
        for (int y = 0; y < ctx->image.height; ++y) {
            std::memcpy(st->shmPtr + static_cast<size_t>(y) * rowBytes,
                        ctx->image.data + static_cast<size_t>(y) * ctx->image.stride,
                        rowBytes);
        }

        json ann = (ctx->annotations_json && *ctx->annotations_json)
                       ? json::parse(ctx->annotations_json, nullptr, false)
                       : json::object();
        if (ann.is_discarded()) ann = json::object();

        json req = {
            {"cmd", "process"},
            {"operator", st->opName},
            {"frame_id", ctx->frame_id},
            {"width", ctx->image.width},
            {"height", ctx->image.height},
            {"channels", ctx->image.channels},
            {"data_size", frameBytes},
            {"annotations", ann},
        };
        json resp;
        std::string rpcErr;
        if (st->sendRpcLocked(req, resp, rpcErr)) {
            if (!resp.value("ok", false)) {
                copyErr(err, errLen, resp.value("error", "python operator error"));
                return -1;
            }
            json outAnn = resp.contains("annotations") ? resp["annotations"] : ann;
            outAnn["python_sandbox_pid"] = st->childPid;
            outAnn["python_sandbox_restarts"] = st->restartCount;
            if (!outAnn.contains("inference_runs") || !outAnn["inference_runs"].is_array()) {
                outAnn["inference_runs"] = json::array();
            }
            const std::string device = st->opConfig.value("device", "cpu");
            outAnn["inference_runs"].push_back(json{
                {"operatorType", st->opName},
                {"runtime", "python"},
                {"backend", device.empty() ? "python_sandbox" : device},
                {"precision", st->opConfig.value("dtype", "auto")},
                {"task", "python_operator"},
            });
            ctx->out_annotations_json = dupCString(outAnn.dump());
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
}

static const FrameDAGOperatorPort kFrameIn[] = {{"frame", "frame"}};
static const FrameDAGOperatorPort kFrameOut[] = {{"frame", "frame"}};

static const char* kPySchema = R"JSON({
  "type": "object",
  "properties": {
    "operator": {
      "type": "string",
      "title": "Python 算子名",
      "enum": ["edge_defect_py", "color_anomaly_py", "sam_segment_py", "vggt_reconstruct_py"],
      "default": "edge_defect_py"
    },
    "timeout_ms": { "type": "integer", "title": "超时熔断(ms)", "default": 1500, "minimum": 50, "maximum": 300000 },
    "threshold": { "type": "number", "title": "检测阈值", "default": 45.0, "minimum": 1, "maximum": 255 },
    "min_region": { "type": "integer", "title": "最小响应像素数", "default": 120, "minimum": 1, "maximum": 50000 },
    "model_dir": { "type": "string", "title": "模型目录", "default": "" },
    "encoder_path": { "type": "string", "title": "编码器 ONNX", "default": "" },
    "decoder_path": { "type": "string", "title": "解码器 ONNX", "default": "" },
    "box": { "type": "array", "title": "提示框 [x1,y1,x2,y2]", "items": { "type": "number" } },
    "points": { "type": "array", "title": "提示点 [[x,y,label],...]", "items": { "type": "array" } },
    "prompts_from_detections": { "type": "boolean", "title": "从检测框生成 SAM 提示", "default": false },
    "mask_output_dir": { "type": "string", "title": "分割掩码输出目录", "default": "" },
    "model_path": { "type": "string", "title": "VGGT 权重路径", "default": "" },
    "code_dir": { "type": "string", "title": "VGGT 源码目录", "default": "" },
    "num_frames": { "type": "integer", "title": "VGGT 多帧窗口", "default": 2, "minimum": 1, "maximum": 16 },
    "output_dir": { "type": "string", "title": "3D 结果输出目录", "default": "" },
    "device": { "type": "string", "title": "推理设备", "enum": ["auto", "cpu", "cuda", "gpu"], "default": "auto" }
  }
})JSON";

static const FrameDAGOperatorDescriptorV1 kOperators[] = {
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "python.sandbox_op",
        "Python 沙箱算子 (SHM)",
        "ai_infer",
        "python",
        "独立进程 Python 算子沙箱（UDS 控制 + POSIX /dev/shm 零拷贝，支持 SAM/VGGT 等基础模型算子与崩溃自恢复）",
        kPySchema,
        kFrameIn, 1,
        kFrameOut, 1,
        pyCreate, pyConfigure, pyConfigure, pyProcess, pyDestroy,
    },
};

} // namespace

extern "C" FRAMEDAG_PLUGIN_EXPORT const FrameDAGOperatorDescriptorV1* framedag_register_operators(
    size_t* out_count)
{
    if (out_count) {
        *out_count = sizeof(kOperators) / sizeof(kOperators[0]);
    }
    return kOperators;
}
