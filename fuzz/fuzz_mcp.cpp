// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The MCP example server's message handling, serving one small document.
extern "C" {
#include "mcp.h"
}
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

static mcp_server* make_server() {
    const std::string content = "BT /F1 12 Tf 20 150 Td (Heading) Tj 0 -20 Td (Some text on the page.) Tj ET";
    std::string pdf = "%PDF-1.7\n";
    const std::string objs[] = {
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> >>",
        "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    };
    std::string xref = "xref\n0 6\n0000000000 65535 f \n";
    for (int i = 0; i < 5; ++i) {
        char off[32];
        std::snprintf(off, sizeof off, "%010zu 00000 n \n", pdf.size());
        xref += off;
        pdf += std::to_string(i + 1) + " 0 obj\n" + objs[i] + "\nendobj\n";
    }
    const size_t at = pdf.size();
    pdf += xref + "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n" + std::to_string(at) + "\n%%EOF\n";
    const char* dir = std::getenv("TMPDIR");
    static std::string path = std::string(dir ? dir : "/tmp") + "/fuzz_mcp.pdf";
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(pdf.data(), 1, pdf.size(), f);
        std::fclose(f);
    }
    const char* paths[] = {path.c_str()};
    return mcp_create(paths, 1);
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static mcp_server* server = make_server();
    char* reply = mcp_handle(server, reinterpret_cast<const char*>(data), size);
    std::free(reply);
    return 0;
}
