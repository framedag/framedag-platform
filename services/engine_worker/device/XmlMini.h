// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_XML_MINI_H_
#define FRAMEDAG_DEVICE_XML_MINI_H_

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace framedag_device::xml_mini {

inline std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

inline std::string trimWs(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

inline std::string xmlUnescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; }
            else if (s.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; }
            else if (s.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; }
            else if (s.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; }
            else if (s.compare(i, 6, "&apos;") == 0) { out.push_back('\''); i += 5; }
            else out.push_back(s[i]);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

// Namespace-agnostic local tag extractor: matches <Tag ...>...</Tag> and <ns:Tag ...>...</ns:Tag>
inline std::vector<std::string> findAllBlocks(const std::string& xml,
                                              const std::string& localName,
                                              bool includeOuter = false) {
    std::vector<std::string> results;
    const std::string target = toLowerAscii(localName);
    const std::string lower = toLowerAscii(xml);
    size_t pos = 0;

    while (pos < lower.size()) {
        const size_t lt = lower.find('<', pos);
        if (lt == std::string::npos) break;
        if (lt + 1 >= lower.size()) break;
        if (lower[lt + 1] == '/' || lower[lt + 1] == '?' || lower[lt + 1] == '!') {
            pos = lt + 2;
            continue;
        }
        const size_t nameStart = lt + 1;
        size_t nameEnd = nameStart;
        while (nameEnd < lower.size() &&
               !std::isspace(static_cast<unsigned char>(lower[nameEnd])) &&
               lower[nameEnd] != '>' && lower[nameEnd] != '/') {
            ++nameEnd;
        }
        const std::string fullTag = lower.substr(nameStart, nameEnd - nameStart);
        const size_t colon = fullTag.rfind(':');
        const std::string tagLocal = (colon == std::string::npos) ? fullTag : fullTag.substr(colon + 1);
        if (tagLocal != target) {
            pos = nameEnd;
            continue;
        }
        const size_t gt = lower.find('>', nameEnd);
        if (gt == std::string::npos) break;
        if (gt > nameStart && lower[gt - 1] == '/') {
            if (includeOuter) results.push_back(xml.substr(lt, gt - lt + 1));
            pos = gt + 1;
            continue;
        }
        // Find matching closing tag with depth counting
        int depth = 1;
        size_t scan = gt + 1;
        size_t closeStart = std::string::npos;
        size_t closeEnd = std::string::npos;
        while (scan < lower.size() && depth > 0) {
            const size_t nlt = lower.find('<', scan);
            if (nlt == std::string::npos) break;
            if (nlt + 1 >= lower.size()) break;
            const bool isClose = (lower[nlt + 1] == '/');
            if (lower[nlt + 1] == '?' || lower[nlt + 1] == '!') {
                scan = nlt + 2;
                continue;
            }
            const size_t sStart = nlt + (isClose ? 2 : 1);
            size_t sEnd = sStart;
            while (sEnd < lower.size() &&
                   !std::isspace(static_cast<unsigned char>(lower[sEnd])) &&
                   lower[sEnd] != '>' && lower[sEnd] != '/') {
                ++sEnd;
            }
            const std::string sFull = lower.substr(sStart, sEnd - sStart);
            const size_t sColon = sFull.rfind(':');
            const std::string sLocal = (sColon == std::string::npos) ? sFull : sFull.substr(sColon + 1);
            const size_t sGt = lower.find('>', sEnd);
            if (sGt == std::string::npos) break;
            if (sLocal == target) {
                if (isClose) {
                    --depth;
                    if (depth == 0) {
                        closeStart = nlt;
                        closeEnd = sGt + 1;
                        break;
                    }
                } else if (!(sGt > sStart && lower[sGt - 1] == '/')) {
                    ++depth;
                }
            }
            scan = sGt + 1;
        }
        if (closeStart != std::string::npos) {
            if (includeOuter) {
                results.push_back(xml.substr(lt, closeEnd - lt));
            } else {
                results.push_back(xml.substr(gt + 1, closeStart - (gt + 1)));
            }
            pos = closeEnd;
        } else {
            pos = gt + 1;
        }
    }
    return results;
}

inline std::string findFirstText(const std::string& xml, const std::string& localName) {
    auto blocks = findAllBlocks(xml, localName, false);
    if (blocks.empty()) return {};
    return trimWs(xmlUnescape(blocks[0]));
}

inline std::string findAttr(const std::string& openTagOrXml, const std::string& attrName) {
    const std::string lower = toLowerAscii(openTagOrXml);
    const std::string needle = toLowerAscii(attrName) + "=";
    size_t pos = lower.find(needle);
    if (pos == std::string::npos) return {};
    pos += needle.size();
    while (pos < openTagOrXml.size() && std::isspace(static_cast<unsigned char>(openTagOrXml[pos]))) ++pos;
    if (pos >= openTagOrXml.size()) return {};
    const char q = openTagOrXml[pos];
    if (q != '"' && q != '\'') return {};
    const size_t end = openTagOrXml.find(q, pos + 1);
    if (end == std::string::npos) return {};
    return xmlUnescape(openTagOrXml.substr(pos + 1, end - pos - 1));
}

} // namespace framedag_device::xml_mini

#endif // FRAMEDAG_DEVICE_XML_MINI_H_
