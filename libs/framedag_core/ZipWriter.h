// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CORE_ZIP_WRITER_H_
#define FRAMEDAG_CORE_ZIP_WRITER_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace framedag_core {

// Minimal dependency-free standard ZIP (STORE method) builder using zlib crc32.
// Used for exporting YOLO / COCO hard-example dataset bundles.
class ZipWriter {
public:
    void addFile(const std::string& path, const uint8_t* data, size_t size);
    void addText(const std::string& path, std::string_view text);
    std::vector<uint8_t> finalize() const;

private:
    struct Entry {
        std::string path;
        std::vector<uint8_t> data;
        uint32_t crc32 = 0;
    };
    std::vector<Entry> m_entries;
};

} // namespace framedag_core

#endif // FRAMEDAG_CORE_ZIP_WRITER_H_
