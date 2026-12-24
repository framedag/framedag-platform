// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_XML_MINI_H_
#define FRAMEDAG_DEVICE_XML_MINI_H_

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace framedag_device::xml_mini {

inline char lowerAsciiChar(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline bool isXmlWs(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (lowerAsciiChar(a[i]) != lowerAsciiChar(b[i])) return false;
    }
    return true;
}

inline std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(lowerAsciiChar(c));
    return out;
}

inline std::string_view trimWsView(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

inline std::string trimWs(std::string_view s) {
    return std::string(trimWsView(s));
}

inline std::string xmlUnescape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.compare(i, 4, "&lt;") == 0) {
                out.push_back('<');
                i += 3;
            } else if (s.compare(i, 4, "&gt;") == 0) {
                out.push_back('>');
                i += 3;
            } else if (s.compare(i, 5, "&amp;") == 0) {
                out.push_back('&');
                i += 4;
            } else if (s.compare(i, 6, "&quot;") == 0) {
                out.push_back('"');
                i += 5;
            } else if (s.compare(i, 6, "&apos;") == 0) {
                out.push_back('\'');
                i += 5;
            } else {
                out.push_back(s[i]);
            }
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

inline std::string xmlEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

namespace detail {

struct ParsedTag {
    bool valid = false;
    bool isClose = false;
    bool selfClosing = false;
    size_t nameBegin = 0;
    size_t nameEnd = 0;
    size_t tagEnd = 0;
};

inline ParsedTag parseTag(std::string_view xml, size_t lt) {
    ParsedTag tag;
    if (lt >= xml.size() || xml[lt] != '<') return tag;
    size_t i = lt + 1;
    if (i < xml.size() && xml[i] == '/') {
        tag.isClose = true;
        ++i;
    }
    tag.nameBegin = i;
    while (i < xml.size() && !isXmlWs(xml[i]) && xml[i] != '>' && xml[i] != '/') {
        ++i;
    }
    tag.nameEnd = i;
    if (tag.nameEnd == tag.nameBegin) return tag;

    char quote = 0;
    while (i < xml.size()) {
        const char c = xml[i];
        if (quote != 0) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            tag.tagEnd = i + 1;
            tag.valid = true;
            break;
        }
        ++i;
    }
    if (!tag.valid) return tag;

    if (!tag.isClose) {
        size_t j = tag.tagEnd - 1; // points at '>'
        while (j > tag.nameEnd && isXmlWs(xml[j - 1])) --j;
        if (j > tag.nameEnd && xml[j - 1] == '/') tag.selfClosing = true;
    }
    return tag;
}

inline bool tagNameMatches(std::string_view xml,
                           const ParsedTag& tag,
                           std::string_view localName) {
    const std::string_view full = xml.substr(tag.nameBegin, tag.nameEnd - tag.nameBegin);
    const size_t colon = full.rfind(':');
    const std::string_view local = (colon == std::string_view::npos) ? full : full.substr(colon + 1);
    return equalsIgnoreCase(local, localName);
}

inline void skipSpecialMarkup(std::string_view xml, size_t lt, size_t& nextPos) {
    if (lt + 1 >= xml.size()) {
        nextPos = xml.size();
        return;
    }
    const char c = xml[lt + 1];
    if (c == '?') {
        const size_t end = xml.find("?>", lt + 2);
        nextPos = (end == std::string_view::npos) ? xml.size() : end + 2;
        return;
    }
    if (xml.compare(lt, 4, "<!--") == 0) {
        const size_t end = xml.find("-->", lt + 4);
        nextPos = (end == std::string_view::npos) ? xml.size() : end + 3;
        return;
    }
    if (xml.compare(lt, 9, "<![CDATA[") == 0) {
        const size_t end = xml.find("]]>", lt + 9);
        nextPos = (end == std::string_view::npos) ? xml.size() : end + 3;
        return;
    }
    // DOCTYPE / other declaration: scan to '>' respecting quotes and internal subsets.
    size_t i = lt + 2;
    char quote = 0;
    int bracketDepth = 0;
    while (i < xml.size()) {
        const char ch = xml[i];
        if (quote != 0) {
            if (ch == quote) quote = 0;
        } else if (ch == '"' || ch == '\'') {
            quote = ch;
        } else if (ch == '[') {
            ++bracketDepth;
        } else if (ch == ']' && bracketDepth > 0) {
            --bracketDepth;
        } else if (ch == '>' && bracketDepth == 0) {
            nextPos = i + 1;
            return;
        }
        ++i;
    }
    nextPos = xml.size();
}

// Finds the next matching block and advances nextPos past it.
inline bool findNextBlock(std::string_view xml,
                          std::string_view localName,
                          size_t searchPos,
                          bool includeOuter,
                          std::string& out,
                          size_t& nextPos) {
    size_t pos = searchPos;
    while (pos < xml.size()) {
        const size_t lt = xml.find('<', pos);
        if (lt == std::string_view::npos) {
            nextPos = xml.size();
            return false;
        }
        if (lt + 1 >= xml.size()) {
            nextPos = xml.size();
            return false;
        }
        const char c = xml[lt + 1];
        if (c == '!' || c == '?') {
            size_t np = lt + 1;
            skipSpecialMarkup(xml, lt, np);
            pos = (np > lt) ? np : (lt + 1);
            continue;
        }
        if (c == '/') {
            const ParsedTag closeTag = parseTag(xml, lt);
            pos = closeTag.valid ? closeTag.tagEnd : (lt + 2);
            continue;
        }
        const ParsedTag tag = parseTag(xml, lt);
        if (!tag.valid) {
            pos = (lt + 1 < xml.size()) ? (lt + 2) : xml.size();
            continue;
        }
        if (!tagNameMatches(xml, tag, localName)) {
            pos = tag.tagEnd;
            continue;
        }
        if (tag.selfClosing) {
            if (includeOuter) {
                out.assign(xml.substr(lt, tag.tagEnd - lt));
                nextPos = tag.tagEnd;
                return true;
            }
            pos = tag.tagEnd;
            continue;
        }

        int depth = 1;
        size_t scan = tag.tagEnd;
        size_t closeStart = std::string_view::npos;
        size_t closeEnd = std::string_view::npos;
        while (scan < xml.size() && depth > 0) {
            const size_t nlt = xml.find('<', scan);
            if (nlt == std::string_view::npos) break;
            if (nlt + 1 >= xml.size()) break;
            const char nc = xml[nlt + 1];
            if (nc == '!' || nc == '?') {
                size_t np = nlt + 1;
                skipSpecialMarkup(xml, nlt, np);
                scan = (np > nlt) ? np : (nlt + 1);
                continue;
            }
            if (nc == '/') {
                const ParsedTag closeTag = parseTag(xml, nlt);
                if (!closeTag.valid) {
                    scan = nlt + 2;
                    continue;
                }
                if (tagNameMatches(xml, closeTag, localName)) {
                    --depth;
                    if (depth == 0) {
                        closeStart = nlt;
                        closeEnd = closeTag.tagEnd;
                        break;
                    }
                }
                scan = closeTag.tagEnd;
                continue;
            }
            const ParsedTag inner = parseTag(xml, nlt);
            if (!inner.valid) {
                scan = nlt + 2;
                continue;
            }
            if (!inner.selfClosing && tagNameMatches(xml, inner, localName)) {
                ++depth;
            }
            scan = inner.tagEnd;
        }
        if (closeStart != std::string_view::npos) {
            if (includeOuter) {
                out.assign(xml.substr(lt, closeEnd - lt));
            } else {
                out.assign(xml.substr(tag.tagEnd, closeStart - tag.tagEnd));
            }
            nextPos = closeEnd;
            return true;
        }
        // No matching close tag; skip this open tag and continue scanning.
        pos = tag.tagEnd;
    }
    nextPos = xml.size();
    return false;
}

} // namespace detail

// Namespace-agnostic local tag extractor: matches <Tag ...>...</Tag> and <ns:Tag ...>...</ns:Tag>
inline std::vector<std::string> findAllBlocks(std::string_view xml,
                                              std::string_view localName,
                                              bool includeOuter = false) {
    std::vector<std::string> results;
    results.reserve(4);
    size_t pos = 0;
    while (pos < xml.size()) {
        std::string block;
        size_t next = pos;
        if (!detail::findNextBlock(xml, localName, pos, includeOuter, block, next)) break;
        results.push_back(std::move(block));
        if (next <= pos) break;
        pos = next;
    }
    return results;
}

inline std::string findFirstText(std::string_view xml, std::string_view localName) {
    std::string block;
    size_t next = 0;
    if (!detail::findNextBlock(xml, localName, 0, false, block, next)) return {};
    // Collect text nodes only: strips comments, CDATA wrappers and nested markup.
    std::string text;
    text.reserve(block.size());
    size_t i = 0;
    while (i < block.size()) {
        if (block[i] == '<') {
            if (block.compare(i, 4, "<!--") == 0) {
                const size_t end = block.find("-->", i + 4);
                if (end == std::string::npos) break;
                i = end + 3;
                continue;
            }
            if (block.compare(i, 9, "<![CDATA[") == 0) {
                const size_t end = block.find("]]>", i + 9);
                const size_t contentEnd = (end == std::string::npos) ? block.size() : end;
                text.append(block.substr(i + 9, contentEnd - (i + 9)));
                if (end == std::string::npos) break;
                i = end + 3;
                continue;
            }
            char quote = 0;
            ++i;
            while (i < block.size()) {
                const char c = block[i++];
                if (quote != 0) {
                    if (c == quote) quote = 0;
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == '>') {
                    break;
                }
            }
            continue;
        }
        text.push_back(block[i++]);
    }
    return trimWs(xmlUnescape(text));
}

inline std::string findAttr(std::string_view openTagOrXml, std::string_view attrName) {
    size_t pos = 0;
    while (pos < openTagOrXml.size()) {
        const size_t lt = openTagOrXml.find('<', pos);
        if (lt == std::string_view::npos) return {};
        if (lt + 1 >= openTagOrXml.size()) return {};
        const char c = openTagOrXml[lt + 1];
        if (c == '!' || c == '?') {
            size_t np = lt + 1;
            detail::skipSpecialMarkup(openTagOrXml, lt, np);
            pos = (np > lt) ? np : (lt + 1);
            continue;
        }
        if (c == '/') {
            const auto closeTag = detail::parseTag(openTagOrXml, lt);
            if (!closeTag.valid) return {};
            pos = closeTag.tagEnd;
            continue;
        }
        const auto tag = detail::parseTag(openTagOrXml, lt);
        if (!tag.valid) return {};

        const size_t limit = tag.tagEnd > 0 ? tag.tagEnd - 1 : openTagOrXml.size();
        size_t i = tag.nameEnd;
        while (i < limit) {
            while (i < limit && isXmlWs(openTagOrXml[i])) ++i;
            if (i >= limit) break;
            if (openTagOrXml[i] == '/') {
                ++i;
                continue;
            }
            const size_t nameStart = i;
            while (i < limit && !isXmlWs(openTagOrXml[i]) && openTagOrXml[i] != '=' &&
                   openTagOrXml[i] != '/' && openTagOrXml[i] != '>') {
                ++i;
            }
            const size_t nameEnd = i;
            if (nameEnd == nameStart) {
                ++i;
                continue;
            }
            while (i < limit && isXmlWs(openTagOrXml[i])) ++i;
            if (i >= limit || openTagOrXml[i] != '=') {
                continue;
            }
            ++i;
            while (i < limit && isXmlWs(openTagOrXml[i])) ++i;
            if (i >= limit) return {};
            std::string value;
            if (openTagOrXml[i] == '"' || openTagOrXml[i] == '\'') {
                const char quote = openTagOrXml[i++];
                const size_t valueStart = i;
                while (i < limit && openTagOrXml[i] != quote) ++i;
                value.assign(openTagOrXml.substr(valueStart, i - valueStart));
                if (i < limit) ++i;
            } else {
                const size_t valueStart = i;
                while (i < limit && !isXmlWs(openTagOrXml[i]) && openTagOrXml[i] != '>' &&
                       openTagOrXml[i] != '/') {
                    ++i;
                }
                value.assign(openTagOrXml.substr(valueStart, i - valueStart));
            }
            if (equalsIgnoreCase(openTagOrXml.substr(nameStart, nameEnd - nameStart), attrName)) {
                return xmlUnescape(value);
            }
        }
        // Restrict attribute lookup to the first open tag in the input.
        return {};
    }
    return {};
}

} // namespace framedag_device::xml_mini

#endif // FRAMEDAG_DEVICE_XML_MINI_H_
