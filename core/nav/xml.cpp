// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/xml.h"

#include <cstdint>

namespace leyenda {

std::string_view XmlNode::local() const {
    const size_t c = name.find(':');
    return c == std::string::npos ? std::string_view(name) : std::string_view(name).substr(c + 1);
}

const std::string* XmlNode::attr(std::string_view localName) const {
    for (const auto& [k, v] : attrs) {
        const size_t c = k.find(':');
        if (c == std::string::npos ? k == localName : (k.compare(0, c, "xmlns") != 0 && k.substr(c + 1) == localName))
            return &v;
    }
    return nullptr;
}

const XmlNode* XmlNode::child(std::string_view localName) const {
    for (const XmlNode& k : kids)
        if (k.local() == localName) return &k;
    return nullptr;
}

namespace {

// One UTF-8 sequence at p (< end); its code point, or -1 when it is not valid. 'len' gets its length (1 when not).
int32_t utf8At(const unsigned char* p, const unsigned char* end, size_t& len) {
    len = 1;
    const unsigned c = p[0];
    if (c < 0x80) return int32_t(c);
    int n;
    uint32_t cp;
    if (c >= 0xC2 && c <= 0xDF) n = 1, cp = c & 0x1F;
    else if (c >= 0xE0 && c <= 0xEF) n = 2, cp = c & 0x0F;
    else if (c >= 0xF0 && c <= 0xF4) n = 3, cp = c & 0x07;
    else return -1;
    if (end - p <= n) return -1;
    for (int i = 1; i <= n; ++i) {
        if ((p[i] & 0xC0) != 0x80) return -1;
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF))
        return -1;
    len = size_t(n) + 1;
    return int32_t(cp);
}

bool xmlChar(int32_t c) {
    return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) ||
           (c >= 0x10000 && c <= 0x10FFFF);
}

void putUtf8(std::string& out, uint32_t c) {
    if (c < 0x80) out += char(c);
    else if (c < 0x800) out += char(0xC0 | (c >> 6)), out += char(0x80 | (c & 0x3F));
    else if (c < 0x10000)
        out += char(0xE0 | (c >> 12)), out += char(0x80 | ((c >> 6) & 0x3F)), out += char(0x80 | (c & 0x3F));
    else
        out += char(0xF0 | (c >> 18)), out += char(0x80 | ((c >> 12) & 0x3F)), out += char(0x80 | ((c >> 6) & 0x3F)),
            out += char(0x80 | (c & 0x3F));
}

class Parser {
public:
    Parser(std::string_view in, const XmlLimits& l) : s(in), lim(l) {}

    bool document(XmlNode& root, std::string& error) {
        if (s.size() >= 3 && s.substr(0, 3) == "\xEF\xBB\xBF") i = 3;
        bool seenRoot = false;
        while (true) {
            skipWs();
            if (i >= s.size()) break;
            if (starts("<?")) {
                if (!skipPast("?>")) return bad(error, "an unterminated processing instruction");
            } else if (starts("<!--")) {
                if (!comment()) return bad(error, "an unterminated comment");
            } else if (starts("<!")) {
                return bad(error, "a document type declaration");
            } else if (s[i] == '<' && !seenRoot) {
                if (!element(root, 0)) return bad(error, why.empty() ? "not well-formed" : why);
                seenRoot = true;
            } else {
                return bad(error, seenRoot ? "content after the root element" : "no root element");
            }
        }
        if (!seenRoot) return bad(error, "no root element");
        return true;
    }

private:
    std::string_view s;
    size_t i = 0;
    size_t nodes = 0;
    const XmlLimits& lim;
    std::string why;

    static bool bad(std::string& error, std::string_view what) {
        error = std::string(what);
        return false;
    }
    bool fail(const char* what) {
        if (why.empty()) why = what;
        return false;
    }
    bool starts(std::string_view t) const { return s.substr(i, t.size()) == t; }
    void skipWs() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }
    bool skipPast(std::string_view t) {
        const size_t e = s.find(t, i);
        if (e == std::string_view::npos) return false;
        i = e + t.size();
        return true;
    }
    bool comment() {
        i += 4;
        const size_t e = s.find("--", i);
        if (e == std::string_view::npos || e + 2 >= s.size() || s[e + 2] != '>') return false;
        i = e + 3;
        return true;
    }
    static bool nameStart(unsigned char c) { return c == '_' || c == ':' || static_cast<unsigned>((c | 0x20) - 'a') < 26u || c >= 0x80; }
    static bool nameChar(unsigned char c) { return nameStart(c) || c == '-' || c == '.' || static_cast<unsigned>(c - '0') < 10u; }
    bool name(std::string& out) {
        const size_t b = i;
        if (i >= s.size() || !nameStart(static_cast<unsigned char>(s[i]))) return fail("a name expected");
        while (i < s.size() && nameChar(static_cast<unsigned char>(s[i]))) ++i;
        out.assign(s.substr(b, i - b));
        return true;
    }
    // Character data up to 'stop' (or '<' when 0), unescaped into out.
    bool chars(std::string& out, char stop) {
        while (i < s.size()) {
            const char c = s[i];
            if (stop ? c == stop : c == '<') return true;
            if (stop && c == '<') return fail("'<' in an attribute value");
            if (c == '&') {
                if (!reference(out)) return false;
                continue;
            }
            size_t len;
            const auto* p = reinterpret_cast<const unsigned char*>(s.data()) + i;
            const int32_t cp = utf8At(p, reinterpret_cast<const unsigned char*>(s.data()) + s.size(), len);
            if (cp < 0 || !xmlChar(cp)) return fail("a character XML does not allow");
            if (stop && (cp == '\t' || cp == '\n' || cp == '\r')) out += ' ';  // attribute value normalisation
            else out.append(s.substr(i, len));
            i += len;
        }
        return stop ? fail("an unterminated attribute value") : true;
    }
    bool reference(std::string& out) {
        const size_t e = s.find(';', i);
        if (e == std::string_view::npos || e - i > 12) return fail("a bad reference");
        const std::string_view r = s.substr(i + 1, e - i - 1);
        i = e + 1;
        if (r == "lt") out += '<';
        else if (r == "gt") out += '>';
        else if (r == "amp") out += '&';
        else if (r == "apos") out += '\'';
        else if (r == "quot") out += '"';
        else if (r.size() > 1 && r[0] == '#') {
            uint32_t v = 0;
            const bool hex = r[1] == 'x';
            const std::string_view digits = r.substr(hex ? 2 : 1);
            if (digits.empty()) return fail("a bad character reference");
            for (char c : digits) {
                unsigned d;
                if (c >= '0' && c <= '9') d = unsigned(c - '0');
                else if (hex && (c | 0x20) >= 'a' && (c | 0x20) <= 'f') d = unsigned((c | 0x20) - 'a' + 10);
                else return fail("a bad character reference");
                v = v * (hex ? 16 : 10) + d;
                if (v > 0x10FFFF) return fail("a bad character reference");
            }
            if (!xmlChar(int32_t(v))) return fail("a character reference XML does not allow");
            putUtf8(out, v);
        } else {
            return fail("an entity that is not predefined");
        }
        return true;
    }
    bool element(XmlNode& n, size_t depth) {
        if (depth >= lim.maxDepth) return fail("nested too deep");
        if (++nodes > lim.maxNodes) return fail("too many elements");
        ++i;  // '<'
        if (!name(n.name)) return false;
        while (true) {
            const size_t before = i;
            skipWs();
            if (i >= s.size()) return fail("an unterminated tag");
            if (starts("/>")) {
                i += 2;
                n.inner = s.substr(i, 0);
                return true;
            }
            if (s[i] == '>') {
                ++i;
                break;
            }
            if (i == before) return fail("space expected between attributes");
            std::string k, v;
            if (!name(k)) return false;
            skipWs();
            if (i >= s.size() || s[i] != '=') return fail("'=' expected");
            ++i;
            skipWs();
            if (i >= s.size() || (s[i] != '"' && s[i] != '\'')) return fail("a quoted value expected");
            const char q = s[i++];
            if (!chars(v, q)) return false;
            ++i;
            for (const auto& a : n.attrs)
                if (a.first == k) return fail("an attribute given twice");
            n.attrs.emplace_back(std::move(k), std::move(v));
        }
        const size_t start = i;
        while (true) {
            if (i >= s.size()) return fail("an unclosed element");
            if (s[i] != '<') {
                if (!chars(n.text, 0)) return false;
                continue;
            }
            if (starts("</")) {
                n.inner = s.substr(start, i - start);
                i += 2;
                std::string end;
                if (!name(end)) return false;
                if (end != n.name) return fail("a closing tag that does not match");
                skipWs();
                if (i >= s.size() || s[i] != '>') return fail("'>' expected");
                ++i;
                return true;
            }
            if (starts("<!--")) {
                if (!comment()) return fail("an unterminated comment");
            } else if (starts("<![CDATA[")) {
                const size_t e = s.find("]]>", i + 9);
                if (e == std::string_view::npos) return fail("an unterminated CDATA section");
                n.text.append(s.substr(i + 9, e - i - 9));
                i = e + 3;
            } else if (starts("<?")) {
                if (!skipPast("?>")) return fail("an unterminated processing instruction");
            } else if (starts("<!")) {
                return fail("a declaration inside an element");
            } else {
                n.kids.emplace_back();
                if (!element(n.kids.back(), depth + 1)) return false;
            }
        }
    }
};

}  // namespace

bool parseXml(std::string_view in, XmlNode& root, std::string& error, const XmlLimits& limits) {
    root = XmlNode();
    error.clear();
    Parser p(in, limits);
    return p.document(root, error);
}

void xmlEscape(std::string& out, std::string_view text, bool attr) {
    const auto* p = reinterpret_cast<const unsigned char*>(text.data());
    const auto* end = p + text.size();
    while (p < end) {
        size_t len;
        const int32_t c = utf8At(p, end, len);
        if (c < 0 || !xmlChar(c)) out += "\xEF\xBF\xBD";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '&') out += "&amp;";
        else if (attr && c == '"') out += "&quot;";
        else if (attr && (c == '\n' || c == '\r' || c == '\t')) out += c == '\n' ? "&#10;" : c == '\r' ? "&#13;" : "&#9;";
        else if (!attr && c == '\r') out += "&#13;";
        else out.append(reinterpret_cast<const char*>(p), len);
        p += len;
    }
}

}  // namespace leyenda
