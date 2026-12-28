// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Read-only tools for AI agents over one document (lp_tools_json, lp_tool_call), on the public API.
#include <leyendapdf/leyendapdf.h>
#include <zlib.h>
#include "internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace leyenda::capi {
lp_status fail(lp_status s, const char* msg);  // sets lp_error_message
}
using leyenda::capi::fail;

struct lp_tool_result {
    std::string text;
    std::string png;
    bool error = false;
};

namespace {

// ------------------------------------------------------------------------------------------------- JSON

struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj } t = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> a;
    std::vector<std::string> keys;  // object members: keys[i] names vals[i]
    std::vector<Json> vals;

    const Json* get(std::string_view key) const {
        if (t != Obj) return nullptr;
        for (size_t i = 0; i < keys.size(); ++i)
            if (keys[i] == key) return &vals[i];
        return nullptr;
    }
};

void putUtf8(std::string& out, uint32_t c) {
    if (c < 0x80) {
        out += char(c);
    } else if (c < 0x800) {
        out += char(0xC0 | c >> 6), out += char(0x80 | (c & 63));
    } else if (c < 0x10000) {
        out += char(0xE0 | c >> 12), out += char(0x80 | (c >> 6 & 63)), out += char(0x80 | (c & 63));
    } else {
        out += char(0xF0 | c >> 18), out += char(0x80 | (c >> 12 & 63)), out += char(0x80 | (c >> 6 & 63));
        out += char(0x80 | (c & 63));
    }
}

class Parser {
public:
    Parser(const char* p, size_t n) : p_(p), e_(p + n) {}

    bool parse(Json& out) {
        if (!value(out, 0)) return false;
        ws();
        return p_ == e_;
    }

private:
    const char* p_;
    const char* e_;

    void ws() {
        while (p_ < e_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) ++p_;
    }
    bool hex4(uint32_t& v) {
        if (e_ - p_ < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= uint32_t(c - '0');
            else if (c >= 'a' && c <= 'f') v |= uint32_t(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= uint32_t(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool string(std::string& out) {
        if (p_ >= e_ || *p_ != '"') return false;
        ++p_;
        while (p_ < e_) {
            const char c = *p_++;
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (p_ >= e_) return false;
            switch (*p_++) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t u;
                    if (!hex4(u)) return false;
                    if (u >= 0xD800 && u < 0xDC00 && e_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
                        uint32_t lo;
                        p_ += 2;
                        if (!hex4(lo)) return false;
                        u = lo >= 0xDC00 && lo < 0xE000 ? 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00) : 0xFFFD;
                    } else if (u >= 0xD800 && u < 0xE000) {
                        u = 0xFFFD;
                    }
                    putUtf8(out, u);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool literal(const char* word) {
        const size_t n = std::strlen(word);
        if (size_t(e_ - p_) < n || std::memcmp(p_, word, n) != 0) return false;
        p_ += n;
        return true;
    }
    bool value(Json& v, int depth) {
        ws();
        if (p_ >= e_ || depth > 64) return false;
        const char c = *p_;
        if (c == '{' || c == '[') {
            const bool obj = c == '{';
            v.t = obj ? Json::Obj : Json::Arr;
            ++p_;
            ws();
            if (p_ < e_ && *p_ == (obj ? '}' : ']')) {
                ++p_;
                return true;
            }
            for (;;) {
                Json item;
                if (obj) {
                    std::string key;
                    ws();
                    if (!string(key)) return false;
                    ws();
                    if (p_ >= e_ || *p_ != ':') return false;
                    ++p_;
                    if (!value(item, depth + 1)) return false;
                    v.keys.push_back(std::move(key));
                    v.vals.push_back(std::move(item));
                } else {
                    if (!value(item, depth + 1)) return false;
                    v.a.push_back(std::move(item));
                }
                ws();
                if (p_ < e_ && *p_ == ',') {
                    ++p_;
                    continue;
                }
                if (p_ < e_ && *p_ == (obj ? '}' : ']')) {
                    ++p_;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            v.t = Json::Str;
            return string(v.s);
        }
        if (literal("true")) return v.t = Json::Bool, v.b = true, true;
        if (literal("false")) return v.t = Json::Bool, v.b = false, true;
        if (literal("null")) return v.t = Json::Null, true;
        if (c == '-' || (c >= '0' && c <= '9')) {
            char tmp[64];
            size_t n = 0;
            while (p_ + n < e_ && n < sizeof tmp - 1 && std::strchr("+-0123456789.eE", p_[n])) ++n;
            std::memcpy(tmp, p_, n);
            tmp[n] = 0;
            char* end;
            v.n = std::strtod(tmp, &end);
            if (end != tmp + n || !std::isfinite(v.n)) return false;
            v.t = Json::Num;
            p_ += n;
            return true;
        }
        return false;
    }
};

void jstr(std::string& out, std::string_view s) {
    out += '"';
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char u[8];
                    std::snprintf(u, sizeof u, "\\u%04x", c);
                    out += u;
                } else {
                    out += ch;
                }
        }
    }
    out += '"';
}

void printf_(std::string& out, const char* fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    const int k = std::vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (k > 0) out.append(tmp, size_t(k) < sizeof tmp ? size_t(k) : sizeof tmp - 1);
}

// ------------------------------------------------------------------------------------------- arguments

struct Call {
    lp_document* doc;
    const Json& args;
    lp_cancel* cancel;
    lp_tool_result& out;

    // A problem for the model to correct: always returns false.
    bool problem(const char* fmt, ...) {
        char tmp[512];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(tmp, sizeof tmp, fmt, ap);
        va_end(ap);
        out.text = tmp;
        out.error = true;
        return false;
    }
    // A required string, non-empty and with no NUL character.
    bool text(const char* key, const char*& v) {
        const Json* j = args.get(key);
        if (!j || j->t == Json::Null) return problem("Missing argument \"%s\".", key);
        if (j->t != Json::Str) return problem("\"%s\" must be a string.", key);
        if (j->s.empty()) return problem("\"%s\" must not be empty.", key);
        if (j->s.find('\0') != std::string::npos) return problem("\"%s\" must not contain NUL characters.", key);
        v = j->s.c_str();
        return true;
    }
    // One of 'names' (index into them), def when absent.
    bool choice(const char* key, std::initializer_list<const char*> names, int def, int& v) {
        const Json* j = args.get(key);
        if (!j || j->t == Json::Null) {
            v = def;
            return true;
        }
        int i = 0;
        for (const char* n : names) {
            if (j->t == Json::Str && j->s == n) {
                v = i;
                return true;
            }
            ++i;
        }
        std::string list;
        i = 0;
        for (const char* n : names) {
            if (i) list += ++i == int(names.size()) ? " or " : ", ";
            else ++i;
            list += n;
        }
        return problem("\"%s\" must be %s.", key, list.c_str());
    }
    bool flag(const char* key, bool def) const {
        const Json* v = args.get(key);
        return v && v->t == Json::Bool ? v->b : def;
    }
    // A whole number in [lo, hi]; def when absent.
    bool integer(const char* key, long def, long lo, long hi, long& v) {
        const Json* j = args.get(key);
        if (!j || j->t == Json::Null) {
            v = def;
            return true;
        }
        if (j->t != Json::Num || !(j->n >= double(lo) && j->n <= double(hi)) || j->n != std::floor(j->n))
            return problem("\"%s\" must be a whole number from %ld to %ld.", key, lo, hi);
        v = long(j->n);
        return true;
    }
    int pages() const {
        lp_document_info info;
        lp_document_info_init(&info);
        return lp_document_get_info(doc, &info) == LP_OK ? info.page_count : 0;
    }
    bool page(const char* key, long def, long& v) {
        const int n = pages();
        if (n <= 0) return problem("The document has no pages.");
        const Json* j = args.get(key);
        if (j && j->t != Json::Null &&
            (j->t != Json::Num || !(j->n >= 1 && j->n <= double(n)) || j->n != std::floor(j->n)))
            return problem("\"%s\" must be a page number from 1 to %d.", key, n);
        v = j && j->t == Json::Num ? long(j->n) : def;
        return true;
    }
    // A page that must be given.
    bool page(const char* key, long& v) {
        const Json* j = args.get(key);
        if (!j || j->t == Json::Null) return problem("Missing argument \"%s\".", key);
        return page(key, 1, v);
    }
    // first..last in order.
    bool ordered(const char* firstKey, long first, const char* lastKey, long last) {
        if (last < first) return problem("\"%s\" (%ld) must not be before \"%s\" (%ld).", lastKey, last, firstKey, first);
        return true;
    }
};

std::string label(lp_document* d, int index) {
    char buf[128];
    if (lp_document_page_label(d, index, buf, sizeof buf) == 0) return {};
    char num[16];
    std::snprintf(num, sizeof num, "%d", index + 1);
    return std::strcmp(buf, num) ? std::string(buf) : std::string();
}

template <typename F>
std::string sized(F&& f) {
    const size_t n = f(nullptr, size_t(0));
    std::string s(n, '\0');
    if (n) f(s.data(), n + 1);
    return s;
}

struct Page {
    lp_page* page = nullptr;
    lp_text* text = nullptr;
    ~Page() {
        lp_text_close(text);
        lp_page_close(page);
    }
};

// Loads page 'number' (from 1), with its text when wanted. LP_OK, or the failure (a problem for the model
// when the page cannot be read).
lp_status load(Call& c, long number, bool text, Page& pg) {
    lp_load_options lo;
    lp_load_options_init(&lo);
    lo.cancel = c.cancel;
    lo.text = text ? 1 : 0;
    lp_status st = lp_page_load(c.doc, int(number) - 1, &lo, &pg.page);
    if (st == LP_OK && text) st = lp_page_text(pg.page, &pg.text);
    if (st == LP_ERR_CANCELLED || st == LP_ERR_MEMORY) return st;
    if (st != LP_OK) c.problem("Page %ld cannot be read: %s", number, lp_error_message());
    return st;
}

// ----------------------------------------------------------------------------------------------- PNG

void put32(std::string& b, uint32_t v) {
    b += char(v >> 24), b += char(v >> 16), b += char(v >> 8), b += char(v);
}
void chunk(std::string& b, const char* type, const unsigned char* data, size_t n) {
    put32(b, uint32_t(n));
    const size_t at = b.size();
    b.append(type, 4);
    b.append(reinterpret_cast<const char*>(data), n);
    put32(b, uint32_t(crc32(0, reinterpret_cast<const Bytef*>(b.data() + at), uInt(n + 4))));
}

// RGB PNG of RGBA pixels; each row with the filter (none, sub, up) that gives the smallest sum.
bool png(std::string& out, const unsigned char* rgba, int w, int h) {
    const size_t row = size_t(w) * 3 + 1, raw = row * size_t(h);
    std::vector<unsigned char> r(raw), cur(row), prev(row, 0), best(row), trial(row);
    for (int y = 0; y < h; ++y) {
        const unsigned char* s = rgba + size_t(y) * size_t(w) * 4;
        for (int x = 0; x < w; ++x, s += 4) cur[size_t(x) * 3] = s[0], cur[size_t(x) * 3 + 1] = s[1], cur[size_t(x) * 3 + 2] = s[2];
        unsigned long bestSum = ~0ul;
        for (int f = 0; f < 3; ++f) {
            unsigned long sum = 0;
            trial[0] = static_cast<unsigned char>(f);
            for (size_t i = 0; i + 1 < row; ++i) {
                const unsigned char a = i >= 3 ? cur[i - 3] : 0, v = cur[i];
                const auto d = static_cast<unsigned char>(f == 0 ? v : f == 1 ? v - a : v - prev[i]);
                trial[i + 1] = d;
                sum += d < 128 ? d : 256u - d;
            }
            if (sum < bestSum) bestSum = sum, best.swap(trial);
        }
        std::memcpy(r.data() + row * size_t(y), best.data(), row);
        prev.swap(cur);
    }
    uLongf zn = compressBound(uLong(raw));
    std::vector<unsigned char> z(zn);
    if (compress2(z.data(), &zn, r.data(), uLong(raw), 6) != Z_OK) return false;
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    out.assign(reinterpret_cast<const char*>(sig), 8);
    unsigned char ihdr[13] = {};
    for (int i = 0; i < 4; ++i)
        ihdr[i] = static_cast<unsigned char>(uint32_t(w) >> (24 - 8 * i)),
        ihdr[4 + i] = static_cast<unsigned char>(uint32_t(h) >> (24 - 8 * i));
    ihdr[8] = 8, ihdr[9] = 2;
    chunk(out, "IHDR", ihdr, 13);
    chunk(out, "IDAT", z.data(), zn);
    chunk(out, "IEND", nullptr, 0);
    return true;
}

// ---------------------------------------------------------------------------------------------- tools

lp_status documentInfo(Call& c) {
    lp_document_info info;
    lp_document_info_init(&info);
    lp_document_get_info(c.doc, &info);
    std::string& t = c.out.text;
    printf_(t, "{\"pages\":%d,\"pdf_version\":%.1f,\"encrypted\":%s", info.page_count, info.pdf_version,
            info.encrypted ? "true" : "false");
    static const char* keys[] = {"Title", "Author", "Subject", "Keywords", "Creator", "Producer", "CreationDate", "ModDate"};
    for (const char* key : keys) {
        const std::string v = sized([&](char* b, size_t n) { return lp_document_metadata(c.doc, key, b, n); });
        if (v.empty()) continue;
        t += ",\"";
        t += char(std::tolower(static_cast<unsigned char>(key[0])));
        t += key + 1;
        t += "\":";
        jstr(t, v);
    }
    lp_outline* toc = nullptr;
    if (lp_document_outline(c.doc, &toc) == LP_OK) printf_(t, ",\"outline_items\":%d", lp_outline_count(toc));
    lp_outline_close(toc);
    lp_structure* st = nullptr;
    if (lp_document_structure(c.doc, &st) == LP_OK)
        printf_(t, ",\"tagged\":%s", lp_structure_count(st) > 0 ? "true" : "false");
    lp_structure_close(st);
    lp_attachments* at = nullptr;
    if (lp_document_attachments(c.doc, &at) == LP_OK && lp_attachments_count(at) > 0) {
        t += ",\"attachments\":[";
        for (int i = 0; i < lp_attachments_count(at); ++i) {
            lp_attachment a;
            lp_attachment_init(&a);
            if (lp_attachments_get(at, i, &a) != LP_OK) continue;
            if (t.back() != '[') t += ',';
            jstr(t, a.name ? a.name : "");
        }
        t += "]";
    }
    lp_attachments_close(at);
    lp_page_box box;
    lp_page_box_init(&box);
    if (info.page_count > 0 && lp_document_page_box(c.doc, 0, &box) == LP_OK)
        printf_(t, ",\"first_page\":{\"width\":%.1f,\"height\":%.1f,\"rotate\":%d}", box.x1 - box.x0, box.y1 - box.y0,
                box.rotate);
    char fp[65];
    if (lp_document_fingerprint(c.doc, fp) == LP_OK) printf_(t, ",\"fingerprint\":\"%s\"", fp);
    lp_repair rep[32];
    const int nrep = std::min(lp_document_repairs(c.doc, rep, 32), 32);
    if (nrep > 0) {
        static const char* const kRepairNames[] = {
            "xref_rebuilt",   "xref_damaged",   "xref_offset",     "truncated",     "trailer_missing",
            "object_missing", "object_damaged", "stream_length",   "object_stream", "page_tree",
            "stream_data",    "encryption",     "duplicate_object"};
        t += ",\"repairs\":{";
        for (int i = 0; i < nrep; ++i) {
            const size_t k = size_t(rep[i].code) - 1;
            if (k >= sizeof kRepairNames / sizeof kRepairNames[0]) continue;
            if (t.back() != '{') t += ',';
            printf_(t, "\"%s\":%u", kRepairNames[k], unsigned(rep[i].count));
        }
        t += "}";
    }
    t += "}";
    return LP_OK;
}

lp_status outline(Call& c) {
    long max = 0;
    if (!c.integer("max_items", 1000, 1, 100000, max)) return LP_OK;
    lp_outline* toc = nullptr;
    if (lp_document_outline(c.doc, &toc) != LP_OK) return c.problem("%s", lp_error_message()), LP_OK;
    const int n = lp_outline_count(toc);
    std::string& t = c.out.text;
    t = "[";
    for (int i = 0; i < n && i < max; ++i) {
        lp_outline_item it;
        lp_action act;
        lp_outline_item_init(&it);
        lp_action_init(&act);
        lp_outline_get(toc, i, &it);
        lp_outline_action(toc, i, &act);
        if (i) t += ",";
        printf_(t, "{\"level\":%d,\"title\":", it.depth + 1);
        jstr(t, it.title ? it.title : "");
        if (act.page >= 0) printf_(t, ",\"page\":%d", act.page + 1);
        else if (act.kind == LP_ACTION_URI && act.uri) t += ",\"uri\":", jstr(t, act.uri);
        t += "}";
    }
    t += "]";
    if (n > max) printf_(t, "\n(%ld of %d items; raise max_items for more)", max, n);
    lp_outline_close(toc);
    return LP_OK;
}

lp_status pageText(Call& c) {
    long first = 0, last = 0, max = 0;
    int format = 0;
    if (!c.page("page", first) || !c.page("last_page", first, last) || !c.ordered("page", first, "last_page", last))
        return LP_OK;
    if (!c.integer("max_chars", 40000, 100, 1000000, max) || !c.choice("format", {"markdown", "text"}, 0, format))
        return LP_OK;
    if (last - first >= 50) last = first + 49;
    const bool plain = format == 1;
    const uint32_t flags = c.flag("headers_footers", false) ? LP_MARKDOWN_HEADERS_FOOTERS : 0;
    std::string& t = c.out.text;
    for (long p = first; p <= last; ++p) {
        Page pg;
        if (const lp_status st = load(c, p, true, pg); st != LP_OK) return c.out.error ? LP_OK : st;
        const std::string l = label(c.doc, int(p) - 1);
        printf_(t, "%s<!-- page %ld%s%s%s -->\n\n", t.empty() ? "" : "\n", p, l.empty() ? "" : " (", l.c_str(),
                l.empty() ? "" : ")");
        const std::string s = sized([&](char* b, size_t n) {
            return plain ? lp_text_utf8(pg.text, 0, lp_text_count(pg.text), b, n) : lp_text_markdown(pg.text, flags, b, n);
        });
        t += s;
        if (s.empty()) t += "(no text on this page; it may be a scan or a drawing: try region_image)\n";
        if (t.size() > size_t(max)) {
            size_t cut = size_t(max);
            while (cut > 0 && (static_cast<unsigned char>(t[cut]) & 0xC0) == 0x80) --cut;
            t.resize(cut);
            printf_(t, "\n\n[cut at %ld characters on page %ld; call again with page=%ld]", max, p, p);
            return LP_OK;
        }
    }
    if (last < c.pages() && c.args.get("last_page")) printf_(t, "\n\n[pages %ld-%ld of %d]", first, last, c.pages());
    return LP_OK;
}

struct Hits {
    std::string* out;
    lp_document* doc;
    long max = 0;
    int count;
};

int onHit(void* user, int page, int index, int count, const char* snippet, int off, int len) {
    auto* h = static_cast<Hits*>(user);
    if (h->count >= h->max) return 1;
    std::string& t = *h->out;
    if (h->count++) t += ",";
    printf_(t, "{\"page\":%d", page + 1);
    if (const std::string l = label(h->doc, page); !l.empty()) t += ",\"label\":", jstr(t, l);
    printf_(t, ",\"char\":%d,\"length\":%d,\"snippet\":", index, count);
    const std::string_view s(snippet);
    if (off >= 0 && len >= 0 && size_t(off) + size_t(len) <= s.size()) {
        std::string m(s.substr(0, size_t(off)));
        m += "**";
        m += s.substr(size_t(off), size_t(len));
        m += "**";
        m += s.substr(size_t(off) + size_t(len));
        jstr(t, m);
    } else {
        jstr(t, s);
    }
    t += "}";
    return 0;
}

lp_status search(Call& c) {
    const char* q = nullptr;
    if (!c.text("query", q)) return LP_OK;
    long first = 0, last = 0, max = 0, context = 0;
    if (!c.page("first_page", 1, first) || !c.page("last_page", c.pages(), last) ||
        !c.ordered("first_page", first, "last_page", last))
        return LP_OK;
    if (!c.integer("max_results", 50, 1, 1000, max) || !c.integer("context", 60, 0, 500, context)) return LP_OK;
    lp_search_options so;
    lp_search_options_init(&so);
    so.match_case = c.flag("match_case", false);
    so.whole_word = c.flag("whole_word", false);
    std::string& t = c.out.text;
    t = "{\"query\":";
    jstr(t, q);
    t += ",\"hits\":[";
    Hits h{&t, c.doc, max, 0};
    const lp_status st =
        lp_document_search_snippets(c.doc, q, &so, int(first) - 1, int(last) - 1, int(context), onHit, &h, c.cancel);
    if (st == LP_ERR_CANCELLED || st == LP_ERR_MEMORY) return st;
    printf_(t, "],\"count\":%d%s}", h.count, h.count >= max ? ",\"more\":true" : "");
    return LP_OK;
}

lp_status pageLayout(Call& c) {
    long p = 0;
    if (!c.page("page", p)) return LP_OK;
    Page pg;
    if (const lp_status st = load(c, p, true, pg); st != LP_OK) return c.out.error ? LP_OK : st;
    std::string& t = c.out.text;
    t = sized([&](char* b, size_t n) { return lp_text_json(pg.text, b, n); });
    if (t.empty() || t.back() != '}') return LP_OK;
    // The layout counts pages from 0; tools count them from 1.
    const std::string head = "{\"page\":";
    if (const size_t comma = t.find(','); t.compare(0, head.size(), head) == 0 && comma != std::string::npos) {
        std::string page;
        printf_(page, "%s%ld", head.c_str(), p);
        t.replace(0, comma, page);
    }
    t.pop_back();
    t += ",\"images\":[";
    for (int i = 0; i < lp_page_image_count(pg.page); ++i) {
        lp_page_image im;
        lp_page_image_init(&im);
        lp_page_get_image(pg.page, i, &im);
        if (i) t += ",";
        printf_(t, "{\"bbox\":[%.1f,%.1f,%.1f,%.1f],\"pixels\":[%d,%d]}", im.x0, im.y0, im.x1, im.y1, im.width, im.height);
    }
    t += "]}";
    return LP_OK;
}

lp_status regionImage(Call& c) {
    long p = 0, width = 0;
    if (!c.page("page", p) || !c.integer("width", 1024, 16, 2048, width)) return LP_OK;
    Page pg;
    if (const lp_status st = load(c, p, false, pg); st != LP_OK) return c.out.error ? LP_OK : st;
    lp_page_box box;
    lp_page_box_init(&box);
    lp_page_get_box(pg.page, &box);
    lp_render_params rp;
    lp_render_params_init(&rp);
    rp.cancel = c.cancel;
    double r[4] = {box.x0, box.y0, box.x1, box.y1};
    const Json* bb = c.args.get("bbox");
    const bool region = bb && bb->t != Json::Null;
    if (region) {
        if (bb->t != Json::Arr || bb->a.size() != 4)
            return c.problem("\"bbox\" must be [x0, y0, x1, y1] in page units (as page_layout gives them)."), LP_OK;
        for (const Json& v : bb->a)
            if (v.t != Json::Num) return c.problem("\"bbox\" must be four numbers."), LP_OK;
        const double ax = bb->a[0].n, ay = bb->a[1].n, bx = bb->a[2].n, by = bb->a[3].n;
        r[0] = std::max(std::min(ax, bx), box.x0), r[2] = std::min(std::max(ax, bx), box.x1);
        r[1] = std::max(std::min(ay, by), box.y0), r[3] = std::min(std::max(ay, by), box.y1);
        if (r[2] - r[0] < 1 || r[3] - r[1] < 1)
            return c.problem("The region is outside the page or smaller than 1 unit; the page is [%.1f, %.1f, %.1f, %.1f].",
                             box.x0, box.y0, box.x1, box.y1),
                   LP_OK;
    }
    auto matrix = [&](int w) {
        if (region) return lp_region_matrix(&box, r[0], r[1], r[2], r[3], w, rp.matrix);
        lp_fit_matrix(&box, w, 0, rp.matrix);
        return lp_fit_height(&box, w);
    };
    int h = matrix(int(width));
    if (h > 4096) {  // a tall region: narrower, within 4096 pixels
        width = std::max(1L, long(double(width) * 4096 / h));
        h = matrix(int(width));
    }
    if (h <= 0 || h > 4096) return c.problem("The region is too thin to draw."), LP_OK;
    std::vector<unsigned char> px(size_t(width) * size_t(h) * 4);
    lp_bitmap bm{px.data(), int(width), h, size_t(width) * 4, LP_RGBA8};
    const lp_status st = lp_page_render(pg.page, &rp, &bm);
    if (st == LP_ERR_CANCELLED || st == LP_ERR_MEMORY) return st;
    if (st != LP_OK) return c.problem("Page %ld cannot be drawn: %s", p, lp_error_message()), LP_OK;
    if (!png(c.out.png, px.data(), int(width), h)) return LP_ERR_MEMORY;
    printf_(c.out.text, "Page %ld, region [%.1f, %.1f, %.1f, %.1f] in page units, %ld x %d pixels.", p, r[0], r[1], r[2],
            r[3], width, h);
    return LP_OK;
}

// The text under a markup annotation's quadrilaterals.
std::string coveredText(const lp_text* text, const std::vector<lp_quad>& quads) {
    int lo = -1, hi = -1;
    const int n = lp_text_count(text);
    for (int i = 0; i < n; ++i) {
        lp_text_char ch;
        lp_text_char_init(&ch);
        if (lp_text_get_char(text, i, &ch) != LP_OK || ch.code_point == ' ' || ch.code_point == '\n') continue;
        const double cx = (ch.quad.x0 + ch.quad.x1 + ch.quad.x2 + ch.quad.x3) / 4;
        const double cy = (ch.quad.y0 + ch.quad.y1 + ch.quad.y2 + ch.quad.y3) / 4;
        for (const lp_quad& q : quads) {
            const double x0 = std::min({q.x0, q.x1, q.x2, q.x3}), x1 = std::max({q.x0, q.x1, q.x2, q.x3});
            const double y0 = std::min({q.y0, q.y1, q.y2, q.y3}), y1 = std::max({q.y0, q.y1, q.y2, q.y3});
            if (cx >= x0 && cx <= x1 && cy >= y0 && cy <= y1) {
                if (lo < 0) lo = i;
                hi = i;
                break;
            }
        }
    }
    if (lo < 0) return {};
    return sized([&](char* b, size_t cap) { return lp_text_plain(text, lo, hi - lo + 1, b, cap); });
}

lp_status annotations(Call& c) {
    long first = 0, last = 0, max = 0;
    if (!c.page("page", 1, first) || !c.page("last_page", c.args.get("page") ? first : c.pages(), last) ||
        !c.ordered("page", first, "last_page", last))
        return LP_OK;
    if (!c.integer("max_items", 500, 1, 10000, max)) return LP_OK;
    const bool all = c.flag("all", false);
    std::string& t = c.out.text;
    t = "{\"annotations\":[";
    long count = 0;
    bool more = false;
    for (long p = first; p <= last && !more; ++p) {
        if (lpCancelFired(c.cancel)) return LP_ERR_CANCELLED;
        lp_annots* an = nullptr;  // read without the page; it is loaded only for the text under markup
        if (const lp_status st = lpDocumentPageAnnots(c.doc, int(p) - 1, &an); st != LP_OK) {
            if (st == LP_ERR_MEMORY) return st;
            Page pg;
            if (const lp_status ls = load(c, p, false, pg); ls != LP_OK) return c.out.error ? LP_OK : ls;
            continue;
        }
        Page pg;
        const int n = lp_annots_count(an);
        for (int i = 0; i < n; ++i) {
            lp_annot a;
            lp_annot_init(&a);
            if (lp_annots_get(an, i, &a) != LP_OK) continue;
            const std::string_view type = a.type ? a.type : "";
            if (!all && (type == "Popup" || type == "Link" || type == "Widget" || (a.flags & LP_ANNOT_HIDDEN))) continue;
            if (count >= max) {
                more = true;
                break;
            }
            if (count++) t += ",";
            printf_(t, "{\"page\":%ld,\"index\":%d,\"type\":", p, i);
            jstr(t, type);
            printf_(t, ",\"bbox\":[%.1f,%.1f,%.1f,%.1f]", a.x0, a.y0, a.x1, a.y1);
            const std::pair<const char*, const char*> fields[] = {{"author", a.author},   {"subject", a.subject},
                                                                   {"contents", a.contents}, {"created", a.created},
                                                                   {"modified", a.modified}, {"state", a.state},
                                                                   {"file_name", a.file_name}};
            for (const auto& [k, v] : fields) {
                if (!v || !*v) continue;
                printf_(t, ",\"%s\":", k);
                jstr(t, v);
            }
            if (a.in_reply_to >= 0) printf_(t, ",\"in_reply_to\":%d", a.in_reply_to);
            if (a.quad_count > 0 && !pg.page) {
                if (const lp_status st = load(c, p, true, pg); st != LP_OK) {
                    lp_annots_close(an);
                    return c.out.error ? LP_OK : st;
                }
            }
            if (a.quad_count > 0) {
                std::vector<lp_quad> q(size_t(a.quad_count));
                lp_annots_quads(an, i, q.data(), a.quad_count);
                if (const std::string s = coveredText(pg.text, q); !s.empty()) t += ",\"text\":", jstr(t, s);
            }
            t += "}";
        }
        lp_annots_close(an);
    }
    printf_(t, "],\"count\":%ld%s}", count, more ? ",\"more\":true" : "");
    return LP_OK;
}

struct Chunks {
    std::string* out;
    long max = 0;
    long count = 0;
};

int onChunk(void* user, const lp_chunk* ch) {
    auto* x = static_cast<Chunks*>(user);
    if (x->count >= x->max) return 1;
    std::string& t = *x->out;
    if (x->count++) t += ",";
    printf_(t, "{\"start\":{\"page\":%d,\"char\":%d},\"end\":{\"page\":%d,\"char\":%d}", ch->first_page + 1, ch->first_char,
            ch->last_page + 1, ch->end_char);
    if (ch->headings && *ch->headings) t += ",\"headings\":", jstr(t, ch->headings);
    t += ",\"text\":";
    jstr(t, ch->text ? ch->text : "");
    t += "}";
    return 0;
}

lp_status chunks(Call& c) {
    long first = 0, last = 0, maxChars = 0, max = 0;
    int mode = 0;
    if (!c.page("first_page", 1, first) || !c.page("last_page", c.pages(), last) ||
        !c.ordered("first_page", first, "last_page", last))
        return LP_OK;
    if (!c.integer("max_chars", 2000, 0, 100000, maxChars) || !c.integer("max_chunks", 200, 1, 5000, max) ||
        !c.choice("mode", {"sections", "blocks"}, 0, mode))
        return LP_OK;
    lp_chunk_options co;
    lp_chunk_options_init(&co);
    co.mode = mode == 1 ? LP_CHUNK_BLOCKS : LP_CHUNK_SECTIONS;
    co.max_chars = int(maxChars);
    co.markdown = c.flag("markdown", true);
    std::string& t = c.out.text;
    t = "{\"chunks\":[";
    Chunks x{&t, max, 0};
    const lp_status st = lp_document_chunks(c.doc, &co, int(first) - 1, int(last) - 1, onChunk, &x, c.cancel);
    if (st == LP_ERR_CANCELLED || st == LP_ERR_MEMORY) return st;
    printf_(t, "],\"count\":%ld%s}", x.count, x.count >= max ? ",\"more\":true" : "");
    return LP_OK;
}

struct Tool {
    const char* name;
    lp_status (*run)(Call&);
    const char* description;
    const char* properties;  // the members of inputSchema.properties
    const char* required;    // inputSchema.required, a JSON array; "" for none
};

#define PAGE(k, d) "\"" k "\":{\"type\":\"integer\",\"minimum\":1,\"description\":\"" d "\"}"

const Tool kTools[] = {
    {"document_info", documentInfo,
     "Facts about the PDF: page count, title, author, subject, keywords, dates, producer, PDF version, whether it has "
     "an outline (bookmarks) or tags, attachments, the first page's size, and a fingerprint that identifies the file.",
     "", ""},
    {"outline", outline, "The document's table of contents (bookmarks): level, title and page of each entry.",
     "\"max_items\":{\"type\":\"integer\",\"minimum\":1,\"description\":\"At most this many entries (default 1000)\"}", ""},
    {"page_text", pageText,
     "The text of a page or a range of pages (at most 50 per call), as Markdown with headings, lists, emphasis and "
     "tables, or as plain text.",
     PAGE("page", "First page") "," PAGE("last_page", "Last page (default: page)")
     ",\"format\":{\"type\":\"string\",\"enum\":[\"markdown\",\"text\"]},\"headers_footers\":{\"type\":\"boolean\","
     "\"description\":\"Include running headers and footers\"},\"max_chars\":{\"type\":\"integer\",\"minimum\":100}",
     "[\"page\"]"},
    {"search", search,
     "Finds text in the document. Each hit gives its page, its position in the page's text and a snippet of the "
     "text around it with the hit in **bold**. Case and accents are ignored unless asked.",
     "\"query\":{\"type\":\"string\"},\"match_case\":{\"type\":\"boolean\"},\"whole_word\":{\"type\":\"boolean\"},"
     PAGE("first_page", "From this page") "," PAGE("last_page", "To this page")
     ",\"max_results\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":1000},\"context\":{\"type\":\"integer\",\"minimum\":0,"
     "\"maximum\":500,\"description\":\"Characters of context on each side (default 60)\"}",
     "[\"query\"]"},
    {"page_layout", pageLayout,
     "A page's structure as JSON: its size, its blocks (headings with their level, paragraphs, list items, captions, "
     "table cells with row and column, running headers and footers) with bounding boxes, character ranges, font size "
     "and text, and its images with bounding boxes and pixel sizes. Boxes are in page units (1/72 inch, origin at the "
     "bottom left of the page).",
     PAGE("page", "Page"), "[\"page\"]"},
    {"region_image", regionImage,
     "Draws a page, or a region of it, as a PNG image: for figures, charts, drawings, scanned pages and anything the "
     "text does not capture.",
     PAGE("page", "Page") ",\"bbox\":{\"type\":\"array\",\"items\":{\"type\":\"number\"},\"minItems\":4,\"maxItems\":4,"
     "\"description\":\"x0, y0, x1, y1 in page units, as page_layout gives them; the whole page when absent\"},"
     "\"width\":{\"type\":\"integer\",\"minimum\":16,\"maximum\":2048,\"description\":\"Image width in pixels (default 1024)\"}",
     "[\"page\"]"},
    {"annotations", annotations,
     "The comments and markup on pages (notes, highlights, underlines, ink, stamps, attachments…): type, box, author, "
     "comment text, dates, review state, the annotation it replies to, and the text under a highlight.",
     PAGE("page", "One page, or the first of a range (default: all pages)") "," PAGE("last_page", "Last page")
     ",\"all\":{\"type\":\"boolean\",\"description\":\"Also links, form fields, popups and hidden annotations\"},"
     "\"max_items\":{\"type\":\"integer\",\"minimum\":1}",
     ""},
    {"chunks", chunks,
     "The document's text in pieces, for reading it in parts or indexing it: by section (from a heading to the next) "
     "or by block, each with the headings above it and where it starts and ends.",
     "\"mode\":{\"type\":\"string\",\"enum\":[\"sections\",\"blocks\"]},\"max_chars\":{\"type\":\"integer\",\"minimum\":0,"
     "\"description\":\"Longest piece; 0 for no limit (default 2000)\"},\"markdown\":{\"type\":\"boolean\"},"
     PAGE("first_page", "From this page") "," PAGE("last_page", "To this page")
     ",\"max_chunks\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":5000}",
     ""},
};

std::string catalogue() {
    std::string t = "[";
    for (const Tool& tool : kTools) {
        if (t.size() > 1) t += ",";
        t += "{\"name\":";
        jstr(t, tool.name);
        t += ",\"description\":";
        jstr(t, tool.description);
        t += ",\"inputSchema\":{\"type\":\"object\",\"properties\":{";
        t += tool.properties;
        t += "}";
        if (*tool.required) t += ",\"required\":", t += tool.required;
        t += "},\"annotations\":{\"readOnlyHint\":true,\"openWorldHint\":false}}";
    }
    t += "]";
    return t;
}

}  // namespace

size_t lp_tools_json(char* buf, size_t cap) {
    try {
        static const std::string json = catalogue();
        if (buf && cap) {
            const size_t n = std::min(json.size(), cap - 1);
            std::memcpy(buf, json.data(), n);
            buf[n] = 0;
        }
        return json.size();
    } catch (...) {
        if (buf && cap) buf[0] = 0;
        return 0;
    }
}

lp_status lp_tool_call(lp_document* doc, const char* name, const char* arguments, lp_cancel* cancel,
                       lp_tool_result** out) {
    if (out) *out = nullptr;
    if (!doc || !name || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    try {
        const Tool* tool = nullptr;
        for (const Tool& t : kTools)
            if (!std::strcmp(t.name, name)) tool = &t;
        if (!tool) return fail(LP_ERR_ARGUMENT, "unknown tool");
        Json args;
        args.t = Json::Obj;
        if (arguments && *arguments) {
            Json parsed;
            if (!Parser(arguments, std::strlen(arguments)).parse(parsed) || parsed.t != Json::Obj)
                return fail(LP_ERR_ARGUMENT, "the arguments are not a JSON object");
            args = std::move(parsed);
        }
        auto* r = new lp_tool_result;
        Call c{doc, args, cancel, *r};
        const lp_status st = tool->run(c);
        if (st != LP_OK) {
            delete r;
            return st;
        }
        *out = r;
        return LP_OK;
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    } catch (...) {
        return fail(LP_ERR_FORMAT, "internal error");
    }
}

void lp_tool_result_close(lp_tool_result* r) { delete r; }

const char* lp_tool_result_text(const lp_tool_result* r) { return r ? r->text.c_str() : ""; }

int lp_tool_result_is_error(const lp_tool_result* r) { return r && r->error ? 1 : 0; }

const void* lp_tool_result_image(const lp_tool_result* r, size_t* size, const char** mime) {
    if (size) *size = r ? r->png.size() : 0;
    if (mime) *mime = r && !r->png.empty() ? "image/png" : nullptr;
    return r && !r->png.empty() ? r->png.data() : nullptr;
}
