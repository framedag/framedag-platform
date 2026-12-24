// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ZipWriter.h"

#include <algorithm>
#include <limits>

#include <zlib.h>

namespace framedag_core {

namespace {

constexpr uint32_t kLocalFileHeaderSig = 0x04034B50;
constexpr uint32_t kCentralDirectorySig = 0x02014B50;
constexpr uint32_t kEndOfCentralDirSig = 0x06054B50;
constexpr uint16_t kVersionNeeded = 20;
constexpr uint16_t kDosTime = 0;
constexpr uint16_t kDosDate = 0x5521;

void appendLe16(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void appendLe32(std::vector<uint8_t>& out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

bool fitsU16(size_t v) noexcept { return v <= std::numeric_limits<uint16_t>::max(); }
bool fitsU32(size_t v) noexcept { return v <= std::numeric_limits<uint32_t>::max(); }

} // namespace

void ZipWriter::addFile(std::string_view path, const uint8_t* data, size_t size)
{
    if (!m_valid) return;
    if (!fitsU16(path.size()) || !fitsU32(size) ||
        m_entries.size() >= std::numeric_limits<uint16_t>::max()) {
        m_valid = false;
        return;
    }
    Entry e;
    e.path = std::string(path);
    if (data && size > 0) {
        e.data.assign(data, data + size);
        const uInt chunkLimit = std::numeric_limits<uInt>::max();
        uLong crc = ::crc32(0L, Z_NULL, 0);
        size_t offset = 0;
        while (offset < size) {
            const size_t chunk = std::min<size_t>(size - offset, chunkLimit);
            crc = ::crc32(crc, data + offset, static_cast<uInt>(chunk));
            offset += chunk;
        }
        e.crc32 = static_cast<uint32_t>(crc);
    }
    m_entries.push_back(std::move(e));
}

void ZipWriter::addFile(std::string_view path, std::span<const uint8_t> data)
{
    addFile(path, data.data(), data.size());
}

void ZipWriter::addText(std::string_view path, std::string_view text)
{
    addFile(path, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

std::vector<uint8_t> ZipWriter::finalize() const
{
    if (!m_valid) return {};
    size_t reserveSize = 22;
    for (const auto& e : m_entries) {
        reserveSize += 30 + e.path.size() + e.data.size() + 46 + e.path.size();
    }
    if (!fitsU32(reserveSize)) return {};

    std::vector<uint8_t> out;
    out.reserve(reserveSize);
    std::vector<uint32_t> offsets;
    offsets.reserve(m_entries.size());

    for (const auto& e : m_entries) {
        if (!fitsU32(out.size())) return {};
        offsets.push_back(static_cast<uint32_t>(out.size()));
        const uint32_t sz = static_cast<uint32_t>(e.data.size());
        const uint16_t nameLen = static_cast<uint16_t>(e.path.size());

        appendLe32(out, kLocalFileHeaderSig);
        appendLe16(out, kVersionNeeded);
        appendLe16(out, 0);          // flags
        appendLe16(out, 0);          // method STORE
        appendLe16(out, kDosTime);
        appendLe16(out, kDosDate);
        appendLe32(out, e.crc32);
        appendLe32(out, sz);
        appendLe32(out, sz);
        appendLe16(out, nameLen);
        appendLe16(out, 0);          // extra len
        out.insert(out.end(), e.path.begin(), e.path.end());
        out.insert(out.end(), e.data.begin(), e.data.end());
    }

    if (!fitsU32(out.size())) return {};
    const uint32_t cdStart = static_cast<uint32_t>(out.size());
    for (size_t i = 0; i < m_entries.size(); ++i) {
        const auto& e = m_entries[i];
        const uint32_t sz = static_cast<uint32_t>(e.data.size());
        const uint16_t nameLen = static_cast<uint16_t>(e.path.size());

        appendLe32(out, kCentralDirectorySig);
        appendLe16(out, kVersionNeeded);
        appendLe16(out, kVersionNeeded);
        appendLe16(out, 0);
        appendLe16(out, 0);
        appendLe16(out, kDosTime);
        appendLe16(out, kDosDate);
        appendLe32(out, e.crc32);
        appendLe32(out, sz);
        appendLe32(out, sz);
        appendLe16(out, nameLen);
        appendLe16(out, 0);
        appendLe16(out, 0);
        appendLe16(out, 0);
        appendLe16(out, 0);
        appendLe32(out, 0);
        appendLe32(out, offsets[i]);
        out.insert(out.end(), e.path.begin(), e.path.end());
    }

    if (!fitsU32(out.size())) return {};
    const uint32_t cdSize = static_cast<uint32_t>(out.size()) - cdStart;
    const uint16_t count = static_cast<uint16_t>(m_entries.size());
    appendLe32(out, kEndOfCentralDirSig);
    appendLe16(out, 0);
    appendLe16(out, 0);
    appendLe16(out, count);
    appendLe16(out, count);
    appendLe32(out, cdSize);
    appendLe32(out, cdStart);
    appendLe16(out, 0);
    return out;
}

} // namespace framedag_core
