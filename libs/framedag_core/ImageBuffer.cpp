// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ImageBuffer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace framedag_core {

namespace {

constexpr int kAlign = 64;

bool checkedMul(size_t a, size_t b, size_t& out)
{
    if (a != 0 && b > std::numeric_limits<size_t>::max() / a) return false;
    out = a * b;
    return true;
}

bool alignUp64(size_t n, size_t& out)
{
    if (n > std::numeric_limits<size_t>::max() - (kAlign - 1)) return false;
    out = (n + kAlign - 1) & ~static_cast<size_t>(kAlign - 1);
    return true;
}

} // namespace

int ImageBuffer::channelsForFormat(FrameDAGPixelFormat fmt) noexcept
{
    switch (fmt) {
        case FRAMEDAG_PIX_GRAY8: return 1;
        case FRAMEDAG_PIX_BGR8:
        case FRAMEDAG_PIX_RGB8:
        case FRAMEDAG_PIX_FLOAT32_CHW: return 3;
        case FRAMEDAG_PIX_NV12:
        case FRAMEDAG_PIX_I420: return 1;
    }
    return 3;
}

ImageBuffer ImageBuffer::allocateCpu(int width, int height, FrameDAGPixelFormat fmt)
{
    ImageBuffer out;
    if (width <= 0 || height <= 0) {
        return out;
    }
    const size_t w = static_cast<size_t>(width);
    const size_t h = static_cast<size_t>(height);
    if (w > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        h > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return out;
    }

    out.m_width = width;
    out.m_height = height;
    out.m_channels = channelsForFormat(fmt);
    out.m_format = fmt;
    out.m_memoryType = FRAMEDAG_MEM_HOST_CPU;

    bool ok = true;
    switch (fmt) {
        case FRAMEDAG_PIX_FLOAT32_CHW: {
            const size_t planeStride = static_cast<size_t>(width) * sizeof(float);
            ok = checkedMul(planeStride, h, out.m_sizeBytes) &&
                 checkedMul(out.m_sizeBytes, 3, out.m_sizeBytes);
            if (planeStride > static_cast<size_t>(std::numeric_limits<int>::max())) return out;
            out.m_stride = static_cast<int>(planeStride);
            break;
        }
        case FRAMEDAG_PIX_NV12:
        case FRAMEDAG_PIX_I420: {
            size_t aligned = 0;
            ok = alignUp64(w, aligned) &&
                 aligned <= static_cast<size_t>(std::numeric_limits<int>::max());
            if (!ok) return out;
            out.m_stride = static_cast<int>(aligned);
            const size_t evenH = (h + 1) / 2;
            size_t chromaRow = 0;
            ok = checkedMul(static_cast<size_t>(out.m_stride), evenH, chromaRow);
            size_t luma = 0;
            ok = ok && checkedMul(static_cast<size_t>(out.m_stride), h, luma);
            if (fmt == FRAMEDAG_PIX_NV12) {
                // Y plane + interleaved UV plane (same byte stride).
                out.m_sizeBytes = luma + chromaRow;
            } else {
                // Y plane + U plane + V plane.
                out.m_sizeBytes = luma + 2 * chromaRow;
            }
            break;
        }
        default: {
            size_t rowBytes = 0;
            ok = checkedMul(w, static_cast<size_t>(out.m_channels), rowBytes);
            size_t aligned = 0;
            ok = ok && alignUp64(rowBytes, aligned) &&
                 aligned <= static_cast<size_t>(std::numeric_limits<int>::max());
            if (!ok) return out;
            out.m_stride = static_cast<int>(aligned);
            ok = checkedMul(aligned, h, out.m_sizeBytes);
            break;
        }
    }
    if (!ok || out.m_sizeBytes == 0) {
        return ImageBuffer{};
    }

    size_t allocSize = 0;
    if (!alignUp64(out.m_sizeBytes, allocSize)) {
        return ImageBuffer{};
    }
    if (allocSize == 0) allocSize = kAlign;
    void* mem = std::aligned_alloc(kAlign, allocSize);
    if (!mem) {
        return ImageBuffer{};
    }
    std::memset(mem, 0, allocSize);
    out.m_data = static_cast<uint8_t*>(mem);
    out.m_owner = std::shared_ptr<void>(mem, [](void* p) { std::free(p); });
    return out;
}

ImageBuffer ImageBuffer::fromCvMatCopy(const cv::Mat& mat, FrameDAGPixelFormat fmt)
{
    if (mat.empty()) {
        return ImageBuffer{};
    }
    cv::Mat src = mat;
    if (fmt == FRAMEDAG_PIX_BGR8) {
        if (mat.depth() != CV_8U) return ImageBuffer{};
        if (mat.channels() == 1) cv::cvtColor(mat, src, cv::COLOR_GRAY2BGR);
        else if (mat.channels() == 4) cv::cvtColor(mat, src, cv::COLOR_BGRA2BGR);
        else if (mat.channels() != 3) return ImageBuffer{};
    } else if (fmt == FRAMEDAG_PIX_RGB8) {
        if (mat.depth() != CV_8U) return ImageBuffer{};
        if (mat.channels() == 1) cv::cvtColor(mat, src, cv::COLOR_GRAY2RGB);
        else if (mat.channels() == 3) cv::cvtColor(mat, src, cv::COLOR_BGR2RGB);
        else if (mat.channels() == 4) cv::cvtColor(mat, src, cv::COLOR_BGRA2RGB);
        else return ImageBuffer{};
    } else if (fmt == FRAMEDAG_PIX_GRAY8) {
        if (mat.depth() != CV_8U) return ImageBuffer{};
        if (mat.channels() == 3) cv::cvtColor(mat, src, cv::COLOR_BGR2GRAY);
        else if (mat.channels() == 4) cv::cvtColor(mat, src, cv::COLOR_BGRA2GRAY);
        else if (mat.channels() != 1) return ImageBuffer{};
    } else {
        // Planar/float formats require explicit conversion by the caller.
        return ImageBuffer{};
    }

    ImageBuffer buf = allocateCpu(src.cols, src.rows, fmt);
    if (buf.empty() || src.channels() != buf.channels() || src.depth() != CV_8U) {
        return ImageBuffer{};
    }
    const size_t rowBytes = static_cast<size_t>(src.cols) * static_cast<size_t>(buf.channels());
    if (rowBytes > static_cast<size_t>(buf.stride())) {
        return ImageBuffer{};
    }
    for (int y = 0; y < src.rows; ++y) {
        std::memcpy(buf.m_data + static_cast<size_t>(y) * static_cast<size_t>(buf.stride()),
                    src.ptr<uint8_t>(y),
                    rowBytes);
    }
    return buf;
}

ImageBuffer ImageBuffer::wrapExternal(uint8_t* ptr,
                                      int width,
                                      int height,
                                      int channels,
                                      int stride,
                                      FrameDAGPixelFormat fmt,
                                      FrameDAGMemoryType memType,
                                      std::shared_ptr<void> owner)
{
    ImageBuffer out;
    if (!ptr || width <= 0 || height <= 0 || channels <= 0 || stride <= 0) {
        return out;
    }
    if (static_cast<size_t>(stride) <
        static_cast<size_t>(width) * static_cast<size_t>(channels)) {
        return out;
    }
    out.m_data = ptr;
    out.m_width = width;
    out.m_height = height;
    out.m_channels = channels;
    out.m_stride = stride;
    out.m_format = fmt;
    out.m_memoryType = memType;
    out.m_sizeBytes = static_cast<size_t>(stride) * static_cast<size_t>(height);
    out.m_owner = std::move(owner);
    return out;
}

std::optional<ImageBuffer> ImageBuffer::decodeEncoded(std::span<const uint8_t> encoded)
{
    if (encoded.empty() || encoded.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    std::vector<uint8_t> copy(encoded.begin(), encoded.end());
    cv::Mat raw(1, static_cast<int>(copy.size()), CV_8UC1, copy.data());
    cv::Mat img = cv::imdecode(raw, cv::IMREAD_COLOR);
    if (img.empty()) {
        return std::nullopt;
    }
    return fromCvMatCopy(img, FRAMEDAG_PIX_BGR8);
}

std::optional<ImageBuffer> ImageBuffer::decodeEncoded(const uint8_t* data, size_t size)
{
    if (!data || size == 0) return std::nullopt;
    return decodeEncoded(std::span<const uint8_t>(data, size));
}

cv::Mat ImageBuffer::toCvMatView() const
{
    if (empty()) {
        return cv::Mat();
    }
    switch (m_format) {
        case FRAMEDAG_PIX_GRAY8:
            return cv::Mat(m_height, m_width, CV_8UC1, m_data, static_cast<size_t>(m_stride));
        case FRAMEDAG_PIX_BGR8:
        case FRAMEDAG_PIX_RGB8:
            return cv::Mat(m_height, m_width, CV_8UC3, m_data, static_cast<size_t>(m_stride));
        case FRAMEDAG_PIX_FLOAT32_CHW:
        case FRAMEDAG_PIX_NV12:
        case FRAMEDAG_PIX_I420:
            // Planar/float layouts are not interleaved CV_8UC3; reject rather
            // than returning a corrupt Mat. Use toCvMatBgrClone().
            return cv::Mat();
    }
    return cv::Mat();
}

cv::Mat ImageBuffer::toCvMatBgrClone() const
{
    if (empty()) {
        return cv::Mat();
    }
    if (m_format == FRAMEDAG_PIX_BGR8) {
        return toCvMatView().clone();
    }
    if (m_format == FRAMEDAG_PIX_RGB8) {
        cv::Mat bgr;
        cv::cvtColor(toCvMatView(), bgr, cv::COLOR_RGB2BGR);
        return bgr;
    }
    if (m_format == FRAMEDAG_PIX_GRAY8) {
        cv::Mat bgr;
        cv::cvtColor(toCvMatView(), bgr, cv::COLOR_GRAY2BGR);
        return bgr;
    }
    if (m_format == FRAMEDAG_PIX_FLOAT32_CHW) {
        const size_t planeBytes = static_cast<size_t>(m_stride) * static_cast<size_t>(m_height);
        if (planeBytes == 0 || m_sizeBytes < planeBytes * 3) return cv::Mat();
        cv::Mat bgr(m_height, m_width, CV_8UC3);
        for (int y = 0; y < m_height; ++y) {
            const auto* rowR = reinterpret_cast<const float*>(
                m_data + 0 * planeBytes + static_cast<size_t>(y) * static_cast<size_t>(m_stride));
            const auto* rowG = reinterpret_cast<const float*>(
                m_data + 1 * planeBytes + static_cast<size_t>(y) * static_cast<size_t>(m_stride));
            const auto* rowB = reinterpret_cast<const float*>(
                m_data + 2 * planeBytes + static_cast<size_t>(y) * static_cast<size_t>(m_stride));
            auto* outRow = bgr.ptr<cv::Vec3b>(y);
            for (int x = 0; x < m_width; ++x) {
                auto to8 = [](float v) {
                    return static_cast<uint8_t>(
                        std::clamp(std::lround(v * 255.0f), 0L, 255L));
                };
                outRow[x] = cv::Vec3b(to8(rowB[x]), to8(rowG[x]), to8(rowR[x]));
            }
        }
        return bgr;
    }
    if (m_format == FRAMEDAG_PIX_NV12 || m_format == FRAMEDAG_PIX_I420) {
        const size_t stride = static_cast<size_t>(m_stride);
        const int h = m_height;
        const int w = m_width;
        const size_t evenH = static_cast<size_t>((h + 1) / 2);
        const size_t lumaBytes = stride * static_cast<size_t>(h);
        const size_t chromaBytes = stride * evenH;
        if (m_sizeBytes < lumaBytes + chromaBytes) return cv::Mat();
        std::vector<uint8_t> contiguous(static_cast<size_t>(w) * static_cast<size_t>(h) * 3 / 2);
        if (m_format == FRAMEDAG_PIX_NV12) {
            if (m_sizeBytes < lumaBytes + chromaBytes) return cv::Mat();
            for (int y = 0; y < h; ++y) {
                std::memcpy(contiguous.data() + static_cast<size_t>(y) * static_cast<size_t>(w),
                            m_data + static_cast<size_t>(y) * stride,
                            static_cast<size_t>(w));
            }
            uint8_t* uvDst = contiguous.data() + static_cast<size_t>(w) * static_cast<size_t>(h);
            const uint8_t* uvSrc = m_data + lumaBytes;
            for (size_t y = 0; y < evenH; ++y) {
                std::memcpy(uvDst + y * static_cast<size_t>(w),
                            uvSrc + y * stride,
                            static_cast<size_t>(w));
            }
            cv::Mat yuvMat(h * 3 / 2, w, CV_8UC1, contiguous.data());
            cv::Mat bgr;
            cv::cvtColor(yuvMat, bgr, cv::COLOR_YUV2BGR_NV12);
            return bgr;
        }
        const size_t planeSize = chromaBytes;
        if (m_sizeBytes < lumaBytes + 2 * chromaBytes) return cv::Mat();
        for (int y = 0; y < h; ++y) {
            std::memcpy(contiguous.data() + static_cast<size_t>(y) * static_cast<size_t>(w),
                        m_data + static_cast<size_t>(y) * stride,
                        static_cast<size_t>(w));
        }
        uint8_t* uDst = contiguous.data() + static_cast<size_t>(w) * static_cast<size_t>(h);
        uint8_t* vDst = uDst + static_cast<size_t>(w) * evenH;
        const uint8_t* uSrc = m_data + lumaBytes;
        const uint8_t* vSrc = uSrc + planeSize;
        const size_t halfW = static_cast<size_t>(w / 2);
        for (size_t y = 0; y < evenH; ++y) {
            std::memcpy(uDst + y * halfW, uSrc + y * stride, halfW);
            std::memcpy(vDst + y * halfW, vSrc + y * stride, halfW);
        }
        cv::Mat yuvMat(h * 3 / 2, w, CV_8UC1, contiguous.data());
        cv::Mat bgr;
        cv::cvtColor(yuvMat, bgr, cv::COLOR_YUV2BGR_I420);
        return bgr;
    }
    return cv::Mat();
}

std::vector<uint8_t> ImageBuffer::encodeJpeg(int quality) const
{
    std::vector<uint8_t> out;
    if (empty()) {
        return out;
    }
    cv::Mat bgr = toCvMatBgrClone();
    if (bgr.empty()) {
        return out;
    }
    const int clamped = std::clamp(quality, 0, 100);
    const std::vector<int> params = {cv::IMWRITE_JPEG_QUALITY, clamped};
    if (!cv::imencode(".jpg", bgr, out, params)) {
        return {};
    }
    return out;
}

FrameDAGImageView ImageBuffer::view() const
{
    FrameDAGImageView v{};
    v.data = m_data;
    v.width = m_width;
    v.height = m_height;
    v.channels = m_channels;
    v.stride = m_stride;
    v.format = m_format;
    v.memory_type = m_memoryType;
    v.shm_name = nullptr;
    v.shm_offset = 0;
    v.data_size = m_sizeBytes;
    return v;
}

} // namespace framedag_core
