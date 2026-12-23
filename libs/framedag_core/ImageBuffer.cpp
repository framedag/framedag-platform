// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ImageBuffer.h"

#include <cstdlib>
#include <cstring>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace framedag_core {

namespace {

int alignUp64(int n)
{
    return (n + 63) & ~63;
}

} // namespace

int ImageBuffer::channelsForFormat(FrameDAGPixelFormat fmt)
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
    out.m_width = width;
    out.m_height = height;
    out.m_channels = channelsForFormat(fmt);
    out.m_format = fmt;
    out.m_memoryType = FRAMEDAG_MEM_HOST_CPU;
    if (fmt == FRAMEDAG_PIX_FLOAT32_CHW) {
        out.m_stride = width * static_cast<int>(sizeof(float));
        out.m_sizeBytes = static_cast<size_t>(out.m_stride) * height * out.m_channels;
    } else if (fmt == FRAMEDAG_PIX_NV12 || fmt == FRAMEDAG_PIX_I420) {
        out.m_stride = alignUp64(width);
        out.m_sizeBytes = static_cast<size_t>(out.m_stride) * height * 3 / 2;
    } else {
        out.m_stride = alignUp64(width * out.m_channels);
        out.m_sizeBytes = static_cast<size_t>(out.m_stride) * height;
    }

    const size_t allocSize = (out.m_sizeBytes + 63) & ~static_cast<size_t>(63);
    void* mem = std::aligned_alloc(64, allocSize > 0 ? allocSize : 64);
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
    if (fmt == FRAMEDAG_PIX_BGR8 && mat.channels() == 1) {
        cv::cvtColor(mat, src, cv::COLOR_GRAY2BGR);
    } else if (fmt == FRAMEDAG_PIX_BGR8 && mat.channels() == 4) {
        cv::cvtColor(mat, src, cv::COLOR_BGRA2BGR);
    } else if (fmt == FRAMEDAG_PIX_GRAY8 && mat.channels() == 3) {
        cv::cvtColor(mat, src, cv::COLOR_BGR2GRAY);
    }
    ImageBuffer buf = allocateCpu(src.cols, src.rows, fmt);
    if (buf.empty()) {
        return buf;
    }
    const size_t rowBytes = static_cast<size_t>(src.cols) * static_cast<size_t>(buf.channels());
    for (int y = 0; y < src.rows; ++y) {
        std::memcpy(buf.m_data + static_cast<size_t>(y) * buf.m_stride,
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

std::optional<ImageBuffer> ImageBuffer::decodeEncoded(const uint8_t* data, size_t size)
{
    if (!data || size == 0) {
        return std::nullopt;
    }
    cv::Mat raw(1, static_cast<int>(size), CV_8UC1, const_cast<uint8_t*>(data));
    cv::Mat img = cv::imdecode(raw, cv::IMREAD_COLOR);
    if (img.empty()) {
        return std::nullopt;
    }
    return fromCvMatCopy(img, FRAMEDAG_PIX_BGR8);
}

cv::Mat ImageBuffer::toCvMatView() const
{
    if (empty()) {
        return cv::Mat();
    }
    const int cvType = (m_channels == 1) ? CV_8UC1 : CV_8UC3;
    return cv::Mat(m_height, m_width, cvType, m_data, static_cast<size_t>(m_stride));
}

cv::Mat ImageBuffer::toCvMatBgrClone() const
{
    if (empty()) {
        return cv::Mat();
    }
    cv::Mat view = toCvMatView();
    if (m_format == FRAMEDAG_PIX_GRAY8) {
        cv::Mat bgr;
        cv::cvtColor(view, bgr, cv::COLOR_GRAY2BGR);
        return bgr;
    }
    if (m_format == FRAMEDAG_PIX_RGB8) {
        cv::Mat bgr;
        cv::cvtColor(view, bgr, cv::COLOR_RGB2BGR);
        return bgr;
    }
    return view.clone();
}

std::vector<uint8_t> ImageBuffer::encodeJpeg(int quality) const
{
    std::vector<uint8_t> out;
    if (empty()) {
        return out;
    }
    cv::Mat bgr = toCvMatBgrClone();
    const std::vector<int> params = {cv::IMWRITE_JPEG_QUALITY, quality};
    cv::imencode(".jpg", bgr, out, params);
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
