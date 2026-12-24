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

constexpr size_t kMaxFrameSlotBytes = 1920 * 1080 * 3 + 4096; // per input, supports up to 1080p BGR8
constexpr size_t kDefaultMaxInputs = 4;
constexpr size_t kMaxInputsLimit = 16;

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
    size_t maxInputs = kDefaultMaxInputs;
    size_t mappedSize = 0;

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
            ::munmap(shmPtr, mappedSize > 0 ? mappedSize
                                            : (kMaxFrameSlotBytes * maxInputs));
            shmPtr = nullptr;
        }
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

        const size_t shmSize = kMaxFrameSlotBytes * maxInputs;
        shmFd = ::shm_open(shmName.c_str(), O_CREAT | O_RDWR, 0600);
        if (shmFd < 0 || ::ftruncate(shmFd, static_cast<off_t>(shmSize)) != 0) {
            errorOut = "shm_open/ftruncate failed";
            stopChildLocked();
            return false;
        }
        shmPtr = static_cast<uint8_t*>(
            ::mmap(nullptr, shmSize, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0));
        if (shmPtr == MAP_FAILED) {
            shmPtr = nullptr;
            errorOut = "mmap failed";
            stopChildLocked();
            return false;
        }
        mappedSize = shmSize;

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
                     "--shm-size", std::to_string(shmSize).c_str(),
                     "--shm-slot-size", std::to_string(kMaxFrameSlotBytes).c_str(),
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
        int requestedInputs = static_cast<int>(kDefaultMaxInputs);
        if (j.contains("max_inputs") && j["max_inputs"].is_number_integer()) {
            requestedInputs = j["max_inputs"].get<int>();
        } else if (j.contains("num_frames") && j["num_frames"].is_number_integer()) {
            requestedInputs = j["num_frames"].get<int>();
        }
        const size_t newMaxInputs = static_cast<size_t>(
            std::clamp(requestedInputs, 1, static_cast<int>(kMaxInputsLimit)));
        if (newMaxInputs != st->maxInputs) {
            if (st->childPid > 0 || st->sockFd >= 0 || st->shmPtr || st->mappedSize > 0) {
                st->stopChildLocked();
            }
            st->maxInputs = newMaxInputs;
        }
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
    if (!ctx) {
        copyErr(err, errLen, "empty frame context");
        return -1;
    }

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
                ("input_count exceeds configured max_inputs (set max_inputs): " +
                 std::to_string(viewCount) + " > " + std::to_string(st->maxInputs))
                    .c_str());
        return -1;
    }

    std::vector<size_t> frameBytes(viewCount, 0);
    for (size_t i = 0; i < viewCount; ++i) {
        const auto& img = views[i].image;
        if (!img.data || img.width <= 0 || img.height <= 0 || img.channels <= 0) {
            copyErr(err, errLen, ("empty input image at index " + std::to_string(i)).c_str());
            return -1;
        }
        const size_t rowBytes =
            static_cast<size_t>(img.width) * static_cast<size_t>(img.channels);
        frameBytes[i] = rowBytes * static_cast<size_t>(img.height);
        if (frameBytes[i] > kMaxFrameSlotBytes) {
            copyErr(err, errLen,
                    ("input " + std::to_string(i) + " exceeds SHM slot size (1080p BGR8)").c_str());
            return -1;
        }
    }

    json ann = (ctx->annotations_json && *ctx->annotations_json)
                   ? json::parse(ctx->annotations_json, nullptr, false)
                   : json::object();
    if (ann.is_discarded()) ann = json::object();

    const auto& primary = views[0];
    const auto& primaryImg = primary.image;
    json req = {
        {"cmd", "process"},
        {"operator", st->opName},
        {"frame_id", primary.frame_id != 0 ? primary.frame_id : ctx->frame_id},
        {"timestamp_ns", primary.timestamp_ns != 0 ? primary.timestamp_ns : ctx->timestamp_ns},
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
            {"timestamp_ns", iv.timestamp_ns != 0 ? iv.timestamp_ns : ctx->timestamp_ns},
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
            item["annotations"] = parsed.is_discarded() ? json::object() : parsed;
        }
        inputsJson.push_back(std::move(item));
    }
    req["inputs"] = std::move(inputsJson);

    std::lock_guard<std::mutex> lock(st->mutex);
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string startErr;
        if (!st->ensureChildLocked(startErr)) {
            copyErr(err, errLen, startErr);
            return -1;
        }

        // Copy each input's tightly-packed rows into its own POSIX SHM slot.
        for (size_t i = 0; i < viewCount; ++i) {
            const auto& img = views[i].image;
            const size_t rowBytes =
                static_cast<size_t>(img.width) * static_cast<size_t>(img.channels);
            uint8_t* dst = st->shmPtr + i * kMaxFrameSlotBytes;
            for (int y = 0; y < img.height; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * rowBytes,
                            img.data + static_cast<size_t>(y) * img.stride,
                            rowBytes);
            }
        }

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
      "enum": ["edge_defect_py", "color_anomaly_py", "sam_segment_py", "vggt_reconstruct_py", "multi_input_probe_py"],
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
    "device": { "type": "string", "title": "推理设备", "enum": ["auto", "cpu", "cuda", "gpu"], "default": "auto" },
    "max_inputs": { "type": "integer", "title": "最大多输入数量 (SHM slots)", "default": 4, "minimum": 1, "maximum": 16 }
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
