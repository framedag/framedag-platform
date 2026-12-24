// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CORE_IMAGE_BUFFER_H_
#define FRAMEDAG_CORE_IMAGE_BUFFER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "framedag_operator_v1.h"

namespace framedag_core {

class ImageBuffer {
public:
    ImageBuffer() = default;

    [[nodiscard]] static ImageBuffer allocateCpu(
        int width, int height, FrameDAGPixelFormat fmt = FRAMEDAG_PIX_BGR8);
    [[nodiscard]] static ImageBuffer fromCvMatCopy(
        const cv::Mat& mat, FrameDAGPixelFormat fmt = FRAMEDAG_PIX_BGR8);
    [[nodiscard]] static ImageBuffer wrapExternal(uint8_t* ptr,
                                                  int width,
                                                  int height,
                                                  int channels,
                                                  int stride,
                                                  FrameDAGPixelFormat fmt,
                                                  FrameDAGMemoryType memType,
                                                  std::shared_ptr<void> owner);

    [[nodiscard]] static std::optional<ImageBuffer> decodeEncoded(
        std::span<const uint8_t> encoded);
    [[nodiscard]] static std::optional<ImageBuffer> decodeEncoded(
        const uint8_t* data, size_t size);
    [[nodiscard]] std::vector<uint8_t> encodeJpeg(int quality = 85) const;

    // Returns an OpenCV view for interleaved 8-bit formats (BGR8/RGB8/GRAY8).
    // Planar formats return an empty Mat; use toCvMatBgrClone() instead.
    [[nodiscard]] cv::Mat toCvMatView() const;
    [[nodiscard]] cv::Mat toCvMatBgrClone() const;

    [[nodiscard]] FrameDAGImageView view() const;

    [[nodiscard]] bool empty() const noexcept {
        return m_data == nullptr || m_width <= 0 || m_height <= 0;
    }
    [[nodiscard]] const uint8_t* data() const noexcept { return m_data; }
    [[nodiscard]] uint8_t* data() noexcept { return m_data; }
    [[nodiscard]] int width() const noexcept { return m_width; }
    [[nodiscard]] int height() const noexcept { return m_height; }
    [[nodiscard]] int channels() const noexcept { return m_channels; }
    [[nodiscard]] int stride() const noexcept { return m_stride; }
    [[nodiscard]] size_t sizeBytes() const noexcept { return m_sizeBytes; }
    [[nodiscard]] FrameDAGPixelFormat format() const noexcept { return m_format; }
    [[nodiscard]] FrameDAGMemoryType memoryType() const noexcept { return m_memoryType; }

    [[nodiscard]] static int channelsForFormat(FrameDAGPixelFormat fmt) noexcept;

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
