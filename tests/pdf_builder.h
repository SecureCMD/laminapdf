// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Builds small PDF files in memory for tests.
#pragma once
#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace leyenda::test {

inline std::string zlibCompress(const std::string& in) {
    uLongf n = compressBound(uLong(in.size()));
    std::string out(n, '\0');
    compress(reinterpret_cast<Bytef*>(out.data()), &n, reinterpret_cast<const Bytef*>(in.data()), uLong(in.size()));
    out.resize(n);
    return out;
}

inline std::string streamObj(const std::string& dictBody, const std::string& data) {
    return "<< " + dictBody + " /Length " + std::to_string(data.size()) + " >>\nstream\n" + data + "\nendstream";
}

class PdfBuilder {
public:
    // Object bodies, numbered from 1 in order.
    std::vector<std::string> objects;
    std::string trailerExtra;

    int add(const std::string& body) {
        objects.push_back(body);
        return int(objects.size());
    }

    // Classic cross-reference table.
    std::string build(const std::string& rootRef = "1 0 R") const {
        std::string out = "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n";
        std::vector<size_t> offs;
        for (size_t i = 0; i < objects.size(); ++i) {
            offs.push_back(out.size());
            out += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
        }
        size_t x = out.size();
        out += "xref\n0 " + std::to_string(objects.size() + 1) + "\n0000000000 65535 f \n";
        char line[32];
        for (size_t o : offs) {
            std::snprintf(line, sizeof line, "%010zu 00000 n \n", o);
            out += line;
        }
        out += "trailer\n<< /Size " + std::to_string(objects.size() + 1) + " /Root " + rootRef + " " + trailerExtra +
               " >>\nstartxref\n" + std::to_string(x) + "\n%%EOF\n";
        return out;
    }

    // Objects other than streams packed into one compressed object stream, indexed by a compressed
    // cross-reference stream.
    std::string buildCompressed(const std::string& rootRef = "1 0 R") const {
        std::string out = "%PDF-1.7\n";
        const int n = int(objects.size());
        const int objstm = n + 1, xrefNum = n + 2;
        std::vector<int> packed;
        std::vector<size_t> offs(size_t(n + 3), 0);
        std::vector<int> index(size_t(n + 3), -1);
        for (int i = 0; i < n; ++i) {
            if (objects[size_t(i)].find("stream\n") != std::string::npos) {
                offs[size_t(i + 1)] = out.size();
                out += std::to_string(i + 1) + " 0 obj\n" + objects[size_t(i)] + "\nendobj\n";
            } else {
                index[size_t(i + 1)] = int(packed.size());
                packed.push_back(i + 1);
            }
        }
        std::string header, body;
        for (int num : packed) {
            header += std::to_string(num) + " " + std::to_string(body.size()) + " ";
            body += objects[size_t(num - 1)] + "\n";
        }
        std::string data = zlibCompress(header + body);
        offs[size_t(objstm)] = out.size();
        out += std::to_string(objstm) + " 0 obj\n" +
               streamObj("/Type /ObjStm /N " + std::to_string(packed.size()) + " /First " +
                             std::to_string(header.size()) + " /Filter /FlateDecode",
                         data) +
               "\nendobj\n";
        offs[size_t(xrefNum)] = out.size();
        std::string rows;
        auto row = [&](int type, uint32_t f2, uint32_t f3) {
            rows += char(type);
            for (int k = 3; k >= 0; --k) rows += char((f2 >> (8 * k)) & 0xff);
            rows += char(f3 & 0xff);
        };
        row(0, 0, 255);
        for (int num = 1; num <= xrefNum; ++num) {
            if (index[size_t(num)] >= 0) row(2, uint32_t(objstm), uint32_t(index[size_t(num)]));
            else row(1, uint32_t(offs[size_t(num)]), 0);
        }
        size_t x = out.size();
        out += std::to_string(xrefNum) + " 0 obj\n" +
               streamObj("/Type /XRef /Size " + std::to_string(xrefNum + 1) + " /W [1 4 1] /Root " + rootRef +
                             " " + trailerExtra + " /Filter /FlateDecode",
                         zlibCompress(rows)) +
               "\nendobj\nstartxref\n" + std::to_string(x) + "\n%%EOF\n";
        return out;
    }
};

}  // namespace leyenda::test
