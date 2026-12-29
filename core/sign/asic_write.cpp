// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cstdio>
#include <set>

#include "sign/asic.h"

namespace leyenda::asic {

namespace {

constexpr std::string_view kMetaInf = "META-INF/";
constexpr int kMaxNumber = 999;  // META-INF/signature001.p7s ... signature999.p7s

bool startsWith(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(0, p.size()) == p; }

bool endsWithNoCase(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    for (size_t i = 0; i < suffix.size(); ++i) {
        char c = s[s.size() - suffix.size() + i];
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        if (c != suffix[i]) return false;
    }
    return true;
}

std::string base64(const uint8_t* p, size_t n) {
    static const char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v =
            uint32_t(p[i]) << 16 | (i + 1 < n ? uint32_t(p[i + 1]) << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        o += k[v >> 18 & 63];
        o += k[v >> 12 & 63];
        o += i + 1 < n ? k[v >> 6 & 63] : '=';
        o += i + 2 < n ? k[v & 63] : '=';
    }
    return o;
}

// An entry name as a URI reference: bytes other than unreserved characters and '/' percent-encoded.
std::string uriOf(std::string_view name) {
    static const char hex[] = "0123456789ABCDEF";
    std::string o;
    for (const char ch : name) {
        const auto b = static_cast<unsigned char>(ch);
        if ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '-' || b == '.' ||
            b == '_' || b == '~' || b == '/') {
            o += ch;
        } else {
            o += '%';
            o += hex[b >> 4];
            o += hex[b & 15];
        }
    }
    return o;
}

std::string xmlAttr(std::string_view v) {
    std::string o;
    for (const char ch : v) switch (ch) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            default: o += ch;
        }
    return o;
}

std::string_view digestUri(crypto::Hash::Algorithm a) {
    switch (a) {
        case crypto::Hash::Sha1: return "http://www.w3.org/2000/09/xmldsig#sha1";
        case crypto::Hash::Sha256: return "http://www.w3.org/2001/04/xmlenc#sha256";
        case crypto::Hash::Sha384: return "http://www.w3.org/2001/04/xmldsig-more#sha384";
        case crypto::Hash::Sha512: return "http://www.w3.org/2001/04/xmlenc#sha512";
    }
    return {};
}

struct ManifestRef {
    std::string name;
    std::string mimeType;
    const std::string* data;
    bool rootfile;
};

std::string manifestXml(std::string_view sigName, std::string_view sigMime, const std::vector<ManifestRef>& refs,
                        crypto::Hash::Algorithm a) {
    std::string x = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"no\"?>\n";
    x += "<asic:ASiCManifest xmlns:asic=\"" + std::string(kManifestNs) + "\" xmlns:ds=\"" + std::string(kXmlDsigNs) +
         "\">\n";
    x += "<asic:SigReference MimeType=\"" + xmlAttr(sigMime) + "\" URI=\"" + xmlAttr(uriOf(sigName)) + "\"/>\n";
    for (const ManifestRef& r : refs) {
        x += "<asic:DataObjectReference MimeType=\"" + xmlAttr(r.mimeType) + "\"";
        if (r.rootfile) x += " Rootfile=\"true\"";
        x += " URI=\"" + xmlAttr(uriOf(r.name)) + "\">\n";
        x += "<ds:DigestMethod Algorithm=\"" + std::string(digestUri(a)) + "\"/>\n";
        const der::Bytes d = cms::digest(a, reinterpret_cast<const uint8_t*>(r.data->data()), r.data->size());
        x += "<ds:DigestValue>" + base64(d.data(), d.size()) + "</ds:DigestValue>\n";
        x += "</asic:DataObjectReference>\n";
    }
    x += "</asic:ASiCManifest>\n";
    return x;
}

// The first number free for a pair of names "META-INF/<a>NNN<as>" and "META-INF/<b>NNN<bs>"; 0 when none.
int freeNumber(const Container& c, std::string_view a, std::string_view as, std::string_view b, std::string_view bs,
               std::string& nameA, std::string& nameB) {
    for (int n = 1; n <= kMaxNumber; ++n) {
        char num[8];
        std::snprintf(num, sizeof num, "%03d", n);
        std::string x = std::string(kMetaInf) + std::string(a) + num + std::string(as);
        std::string y = std::string(kMetaInf) + std::string(b) + num + std::string(bs);
        if (c.archive.find(x) < 0 && c.archive.find(y) < 0) {
            nameA = std::move(x);
            nameB = std::move(y);
            return n;
        }
    }
    return 0;
}

void dosTimeOf(int64_t t, uint16_t& time, uint16_t& date) {
    time = 0;
    date = 0x21;
    if (t <= 0) return;
    int y, mo, d, h, mi, s;
    der::civilFromSeconds(t, y, mo, d, h, mi, s);
    if (y < 1980 || y > 2107) return;
    time = uint16_t(h << 11 | mi << 5 | s / 2);
    date = uint16_t((y - 1980) << 9 | mo << 5 | d);
}

}  // namespace

std::string create(Kind kind, const std::vector<NewObject>& objects, int64_t time, std::string& error) {
    if (objects.empty()) {
        error = "a container needs a data object";
        return {};
    }
    if (kind == Kind::Simple && objects.size() != 1) {
        error = "an ASiC-S container holds exactly one data object";
        return {};
    }
    std::set<std::string_view> names;
    for (const NewObject& o : objects) {
        if (!zip::safeName(o.name) || o.name.back() == '/' || !zip::validUtf8(o.name)) {
            error = "a data object's name is not a relative file path";
            return {};
        }
        if (o.name == "mimetype" || startsWith(o.name, kMetaInf)) {
            error = "a data object's name is reserved: " + o.name;
            return {};
        }
        if (!names.insert(o.name).second) {
            error = "two data objects have the same name: " + o.name;
            return {};
        }
    }
    zip::Writer w;
    uint16_t dt, dd;
    dosTimeOf(time, dt, dd);
    w.setTime(dt, dd);
    w.add("mimetype", kind == Kind::Simple ? kMimeAsicS : kMimeAsicE, false);
    for (const NewObject& o : objects) w.add(o.name, o.data, true);
    std::string out = w.finish();
    if (out.empty()) error = "the container would be too large";
    return out;
}

std::string rewrite(const uint8_t* data, size_t size, const std::vector<NewObject>& replaced,
                    const std::vector<NewObject>& added, int64_t time, std::string& error,
                    const std::vector<Rename>& renamed) {
    zip::Archive a;
    if (!zip::read(data, size, a, error)) return {};
    std::vector<bool> used(replaced.size());
    std::set<std::string_view> names;
    for (const zip::Entry& e : a.entries) names.insert(e.name);
    for (const Rename& r : renamed) {
        if (!names.erase(r.from) ||
            std::any_of(replaced.begin(), replaced.end(), [&](const NewObject& o) { return o.name == r.from; })) {
            error = "the container has no entry " + r.from + " to rename";
            return {};
        }
    }
    for (const Rename& r : renamed)
        if (!zip::safeName(r.to) || !names.insert(r.to).second) {
            error = "the container already has an entry " + r.to;
            return {};
        }
    for (const NewObject& o : added)
        if (!zip::safeName(o.name) || !names.insert(o.name).second) {
            error = "the container already has an entry " + o.name;
            return {};
        }
    zip::Writer w;
    for (const zip::Entry& e : a.entries) {
        const auto it =
            std::find_if(replaced.begin(), replaced.end(), [&](const NewObject& o) { return o.name == e.name; });
        if (it == replaced.end()) {
            const auto rn =
                std::find_if(renamed.begin(), renamed.end(), [&](const Rename& r) { return r.from == e.name; });
            if (!w.copy(data, size, e, rn == renamed.end() ? std::string_view() : std::string_view(rn->to))) {
                error = "an entry cannot be copied: " + e.name;
                return {};
            }
            continue;
        }
        used[size_t(it - replaced.begin())] = true;
        w.setTime(e.dosTime, e.dosDate);
        w.add(e.name, it->data, true);
    }
    for (size_t i = 0; i < replaced.size(); ++i)
        if (!used[i]) {
            error = "the container has no entry " + replaced[i].name;
            return {};
        }
    uint16_t dt, dd;
    dosTimeOf(time, dt, dd);
    w.setTime(dt, dd);
    for (const NewObject& o : added) w.add(o.name, o.data, true);
    std::string out = w.finish();
    if (out.empty()) error = "the container would be too large";
    return out;
}

bool prepareSignature(const Container& c, const std::vector<std::string>& objects, std::string_view rootfile,
                      crypto::Hash::Algorithm digest, SignatureParts& out, std::string& error) {
    out = SignatureParts();
    if (c.objects.empty()) {
        error = "the container has no data object to sign";
        return false;
    }
    if (c.kind == Kind::Simple) {
        if (c.objects.size() != 1) {
            error = "an ASiC-S container with more than one data object cannot be signed";
            return false;
        }
        if (!objects.empty() && (objects.size() != 1 || objects[0] != c.objects[0].name)) {
            error = "an ASiC-S signature covers the container's single data object";
            return false;
        }
        if (!c.signatures.empty() || c.archive.find("META-INF/signature.p7s") >= 0 ||
            c.archive.find("META-INF/timestamp.tst") >= 0 || c.archive.find("META-INF/signatures.xml") >= 0) {
            error = "an ASiC-S container holds one signature, and this one has it already";
            return false;
        }
        const std::string& d = c.data[c.objects[0].entry];
        out.signatureName = "META-INF/signature.p7s";
        out.messageDigest = cms::digest(digest, reinterpret_cast<const uint8_t*>(d.data()), d.size());
        return true;
    }
    std::vector<int> chosen;
    if (objects.empty()) {
        for (size_t i = 0; i < c.objects.size(); ++i) chosen.push_back(int(i));
    } else {
        for (const std::string& n : objects) {
            int k = -1;
            for (size_t i = 0; i < c.objects.size() && k < 0; ++i)
                if (c.objects[i].name == n) k = int(i);
            if (k < 0) {
                error = "the container has no data object " + n;
                return false;
            }
            if (std::find(chosen.begin(), chosen.end(), k) != chosen.end()) {
                error = "a data object is named twice: " + n;
                return false;
            }
            chosen.push_back(k);
        }
    }
    int root = -1;
    if (!rootfile.empty()) {
        for (int k : chosen)
            if (c.objects[size_t(k)].name == rootfile) root = k;
        if (root < 0) {
            error = "the root file is not among the data objects signed";
            return false;
        }
    } else if (std::find(chosen.begin(), chosen.end(), c.mainObject) != chosen.end()) {
        root = c.mainObject;
    }
    if (!freeNumber(c, "ASiCManifest", ".xml", "signature", ".p7s", out.manifestName, out.signatureName)) {
        error = "the container has no free name for another signature";
        return false;
    }
    std::vector<ManifestRef> refs;
    for (int k : chosen) {
        const DataObject& o = c.objects[size_t(k)];
        const std::string type = o.mimeType.empty() ? "application/octet-stream" : o.mimeType;
        refs.push_back({o.name, type, &c.data[o.entry], k == root});
    }
    out.manifest = manifestXml(out.signatureName, kMimeCades, refs, digest);
    out.messageDigest =
        cms::digest(digest, reinterpret_cast<const uint8_t*>(out.manifest.data()), out.manifest.size());
    return true;
}

bool prepareArchive(const Container& c, crypto::Hash::Algorithm digest, SignatureParts& out, std::string& error) {
    out = SignatureParts();
    if (c.kind != Kind::Extended) {
        error = "an archive manifest is for ASiC-E containers";
        return false;
    }
    if (c.signatures.empty()) {
        error = "the container has no signature to archive";
        return false;
    }
    std::string unused;
    out.manifestName = std::string(kMetaInf) + "ASiCArchiveManifest.xml";
    if (!freeNumber(c, "timestamp", ".tst", "timestamp", ".tst", out.signatureName, unused) ||
        (c.archive.find(out.manifestName) >= 0 &&
         !freeNumber(c, "ASiCArchiveManifest", ".xml", "ASiCArchiveManifest", ".xml", out.renamed.to, unused))) {
        error = "the container has no free name for another archive manifest";
        return false;
    }
    if (!out.renamed.to.empty()) out.renamed.from = out.manifestName;
    std::vector<ManifestRef> refs;
    for (size_t i = 0; i < c.archive.entries.size(); ++i) {
        const zip::Entry& e = c.archive.entries[i];
        if (e.directory() || e.name == "mimetype") continue;
        const std::string& name = e.name == out.renamed.from ? out.renamed.to : e.name;
        std::string type;
        for (const DataObject& o : c.objects)
            if (o.entry == i) type = o.mimeType;
        if (startsWith(e.name, kMetaInf)) {
            if (endsWithNoCase(e.name, ".p7s") || endsWithNoCase(e.name, ".p7m")) type = kMimeCades;
            else if (endsWithNoCase(e.name, ".tst")) type = kMimeTimestamp;
            else if (endsWithNoCase(e.name, ".xml")) type = "text/xml";
        }
        refs.push_back({name, type.empty() ? "application/octet-stream" : type, &c.data[i], false});
    }
    out.manifest = manifestXml(out.signatureName, kMimeTimestamp, refs, digest);
    out.messageDigest =
        cms::digest(digest, reinterpret_cast<const uint8_t*>(out.manifest.data()), out.manifest.size());
    return true;
}

bool prepareArchiveV3(const Container& c, crypto::Hash::Algorithm digest, SignatureParts& out, der::Bytes& hashIndex,
                      std::string& error) {
    out = SignatureParts();
    hashIndex.clear();
    if (c.kind != Kind::Simple) {
        error = "an archive-time-stamp-v3 is for ASiC-S containers";
        return false;
    }
    const int e = c.archive.find("META-INF/signature.p7s");
    if (c.objects.size() != 1 || e < 0) {
        error = "the container has no CAdES signature over a single data object to archive";
        return false;
    }
    const std::string& file = c.data[size_t(e)];
    const auto* p = reinterpret_cast<const uint8_t*>(file.data());
    cms::SignedData sd;
    cms::AtsHashes h;
    if (!cms::parseSignedData(p, file.size(), sd) || sd.signers.size() != 1 ||
        !cms::atsHashes(p, file.size(), 0, digest, h)) {
        error = "the signature is not a CMS signature of one signer";
        return false;
    }
    const std::string& d = c.data[c.objects[0].entry];
    hashIndex = cms::atsHashIndexV3(h, digest);
    out.signatureName = c.archive.entries[size_t(e)].name;
    out.messageDigest = cms::atsV3Imprint(p, file.size(), 0, digest,
                                          cms::digest(digest, reinterpret_cast<const uint8_t*>(d.data()), d.size()),
                                          hashIndex);
    if (out.messageDigest.empty()) {
        error = "the signature is not a CMS signature of one signer";
        return false;
    }
    return true;
}

}  // namespace leyenda::asic
