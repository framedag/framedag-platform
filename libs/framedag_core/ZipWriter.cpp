// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ZipWriter.h"

#include <zlib.h>

namespace framedag_core {

namespace {

void writeLe16(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void writeLe32(std::vector<uint8_t>& out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

} // namespace

void ZipWriter::addFile(const std::string& path, const uint8_t* data, size_t size)
{
    Entry e;
    e.path = path;
    if (data && size > 0) {
        e.data.assign(data, data + size);
        e.crc32 = static_cast<uint32_t>(
            ::crc32(::crc32(0L, Z_NULL, 0), data, static_cast<uInt>(size)));
    } else {
        e.crc32 = 0;
    }
    m_entries.push_back(std::move(e));
}

void ZipWriter::addText(const std::string& path, std::string_view text)
{
    addFile(path, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

std::vector<uint8_t> ZipWriter::finalize() const
{
    std::vector<uint8_t> out;
    std::vector<uint32_t> offsets;
    offsets.reserve(m_entries.size());

    for (const auto& e : m_entries) {
        offsets.push_back(static_cast<uint32_t>(out.size()));
        const uint32_t sz = static_cast<uint32_t>(e.data.size());
        const uint16_t nameLen = static_cast<uint16_t>(e.path.size());

        // Local file header
        writeLe32(out, 0x04034B50);
        writeLe16(out, 20);      // version needed
        writeLe16(out, 0);       // flags
        writeLe16(out, 0);       // method STORE
        writeLe16(out, 0);       // mod time
        writeLe16(out, 0x5521);  // mod date
        writeLe32(out, e.crc32);
        writeLe32(out, sz);
        writeLe32(out, sz);
        writeLe16(out, nameLen);
        writeLe16(out, 0);       // extra len
        out.insert(out.end(), e.path.begin(), e.path.end());
        out.insert(out.end(), e.data.begin(), e.data.end());
    }

    const uint32_t cdStart = static_cast<uint32_t>(out.size());
    for (size_t i = 0; i < m_entries.size(); ++i) {
        const auto& e = m_entries[i];
        const uint32_t sz = static_cast<uint32_t>(e.data.size());
        const uint16_t nameLen = static_cast<uint16_t>(e.path.size());

        // Central directory header
        writeLe32(out, 0x02014B50);
        writeLe16(out, 20);
        writeLe16(out, 20);
        writeLe16(out, 0);
        writeLe16(out, 0);
        writeLe16(out, 0);
        writeLe16(out, 0x5521);
        writeLe32(out, e.crc32);
        writeLe32(out, sz);
        writeLe32(out, sz);
        writeLe16(out, nameLen);
        writeLe16(out, 0);
        writeLe16(out, 0);
        writeLe16(out, 0);
        writeLe16(out, 0);
        writeLe32(out, 0);
        writeLe32(out, offsets[i]);
        out.insert(out.end(), e.path.begin(), e.path.end());
    }

    const uint32_t cdSize = static_cast<uint32_t>(out.size()) - cdStart;
    // End of central directory
    writeLe32(out, 0x06054B50);
    writeLe16(out, 0);
    writeLe16(out, 0);
    writeLe16(out, static_cast<uint16_t>(m_entries.size()));
    writeLe16(out, static_cast<uint16_t>(m_entries.size()));
    writeLe32(out, cdSize);
    writeLe32(out, cdStart);
    writeLe16(out, 0);

    return out;
}

} // namespace framedag_core
