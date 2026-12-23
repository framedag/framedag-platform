// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CORE_IMAGE_BUFFER_H_
#define FRAMEDAG_CORE_IMAGE_BUFFER_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "framedag_operator_v1.h"

namespace framedag_core {

class ImageBuffer {
public:
    ImageBuffer() = default;

    static ImageBuffer allocateCpu(int width, int height, FrameDAGPixelFormat fmt = FRAMEDAG_PIX_BGR8);
    static ImageBuffer fromCvMatCopy(const cv::Mat& mat, FrameDAGPixelFormat fmt = FRAMEDAG_PIX_BGR8);
    static ImageBuffer wrapExternal(uint8_t* ptr,
                                    int width,
                                    int height,
                                    int channels,
                                    int stride,
                                    FrameDAGPixelFormat fmt,
                                    FrameDAGMemoryType memType,
                                    std::shared_ptr<void> owner);

    static std::optional<ImageBuffer> decodeEncoded(const uint8_t* data, size_t size);
    std::vector<uint8_t> encodeJpeg(int quality = 85) const;
    cv::Mat toCvMatView() const;
    cv::Mat toCvMatBgrClone() const;

    FrameDAGImageView view() const;

    bool empty() const { return m_data == nullptr || m_width <= 0 || m_height <= 0; }
    uint8_t* data() const { return m_data; }
    int width() const { return m_width; }
    int height() const { return m_height; }
    int channels() const { return m_channels; }
    int stride() const { return m_stride; }
    size_t sizeBytes() const { return m_sizeBytes; }
    FrameDAGPixelFormat format() const { return m_format; }
    FrameDAGMemoryType memoryType() const { return m_memoryType; }

    static int channelsForFormat(FrameDAGPixelFormat fmt);

private:
    uint8_t* m_data = nullptr;
    int m_width = 0;
    int m_height = 0;
    int m_channels = 0;
    int m_stride = 0;
    size_t m_sizeBytes = 0;
    FrameDAGPixelFormat m_format = FRAMEDAG_PIX_BGR8;
    FrameDAGMemoryType m_memoryType = FRAMEDAG_MEM_HOST_CPU;
    std::shared_ptr<void> m_owner;
};

} // namespace framedag_core

#endif // FRAMEDAG_CORE_IMAGE_BUFFER_H_
