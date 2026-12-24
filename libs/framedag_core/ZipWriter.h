// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CORE_ZIP_WRITER_H_
#define FRAMEDAG_CORE_ZIP_WRITER_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace framedag_core {

// Minimal dependency-free standard ZIP (STORE method) builder using zlib crc32.
// Used for exporting YOLO / COCO hard-example dataset bundles.
class ZipWriter {
public:
    void addFile(std::string_view path, const uint8_t* data, size_t size);
    void addFile(std::string_view path, std::span<const uint8_t> data);
    void addText(std::string_view path, std::string_view text);
    // Returns an empty vector if entry count/path/file/archive size limits are exceeded.
    [[nodiscard]] std::vector<uint8_t> finalize() const;
    [[nodiscard]] bool valid() const noexcept { return m_valid; }

private:
    struct Entry {
        std::string path;
        std::vector<uint8_t> data;
        uint32_t crc32 = 0;
    };
    std::vector<Entry> m_entries;
    bool m_valid = true;
};

} // namespace framedag_core

#endif // FRAMEDAG_CORE_ZIP_WRITER_H_
