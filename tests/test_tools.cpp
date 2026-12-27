// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <leyendapdf/leyendapdf.h>

#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "pdf_builder.h"

using namespace leyenda::test;

namespace {

// Two pages of text; a highlight over "crank" with a reply; an outline entry; a title.
std::string toolsPdf() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R >>");                                       // 1
    b.add("<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>");                                         // 2
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R "
          "/Resources << /Font << /F1 7 0 R >> >> /Annots [11 0 R 12 0 R] >>");                       // 3
    b.add(streamObj("", "BT /F1 20 Tf 20 160 Td (Widgets) Tj ET "
                        "BT /F1 10 Tf 20 120 Td (The widget turns the crank.) Tj ET"));               // 4
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 6 0 R "
          "/Resources << /Font << /F1 7 0 R >> >> >>");                                               // 5
    b.add(streamObj("", "BT /F1 20 Tf 20 160 Td (Gears) Tj ET "
                        "BT /F1 10 Tf 20 120 Td (Gears mesh with the widget.) Tj ET"));               // 6
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");                                 // 7
    b.add("<< /Title (Tool test) /Author (Leyenda) >>");                                               // 8
    b.add("<< /Type /Outlines /First 10 0 R /Last 10 0 R /Count 1 >>");                               // 9
    b.add("<< /Title (Gears) /Parent 9 0 R /Dest [5 0 R /Fit] >>");                                   // 10
    // "crank" spans about x 128-155 at 10 pt Helvetica from x 20
    b.add("<< /Type /Annot /Subtype /Highlight /Rect [120 115 160 132] /QuadPoints [120 132 160 132 120 115 160 115] "
          "/Contents (Check this) /T (Ana) /C [1 1 0] >>");                                           // 11
    b.add("<< /Type /Annot /Subtype /Text /Rect [10 10 20 20] /IRT 11 0 R /Contents (Done) /T (Ben) >>");  // 12
    b.trailerExtra = "/Info 8 0 R";
    return b.build();
}

struct Doc {
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    std::string bytes = toolsPdf();
    Doc() {
        lp_context_create(nullptr, &ctx);
        lp_document_open_memory(ctx, bytes.data(), bytes.size(), nullptr, nullptr, nullptr, &doc);
    }
    ~Doc() {
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
    // The result text, "ERROR: …" for a tool problem, "STATUS n" for a failed call.
    std::string call(const char* name, const char* args, size_t* image = nullptr) {
        lp_tool_result* r = nullptr;
        const lp_status st = lp_tool_call(doc, name, args, nullptr, &r);
        if (st != LP_OK) return "STATUS " + std::to_string(int(st));
        std::string t = lp_tool_result_is_error(r) ? std::string("ERROR: ") + lp_tool_result_text(r) : lp_tool_result_text(r);
        size_t n = 0;
        const char* mime = nullptr;
        const void* png = lp_tool_result_image(r, &n, &mime);
        if (image) *image = png && mime && !std::strcmp(mime, "image/png") ? n : 0;
        lp_tool_result_close(r);
        return t;
    }
};

bool has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

}  // namespace

TEST_CASE("tools: catalogue") {
    const size_t n = lp_tools_json(nullptr, 0);
    std::string json(n, '\0');
    CHECK(lp_tools_json(json.data(), n + 1) == n);
    for (const char* t : {"document_info", "outline", "page_text", "search", "page_layout", "region_image",
                          "annotations", "chunks"})
        CHECK(has(json, (std::string("\"name\":\"") + t + "\"").c_str()));
    CHECK(has(json, "\"inputSchema\":{\"type\":\"object\",\"properties\":{"));
    CHECK(has(json, "\"required\":[\"query\"]"));
    char small[8];
    CHECK(lp_tools_json(small, sizeof small) == n && std::strlen(small) == 7);
}

TEST_CASE("tools: calls") {
    Doc d;
    CHECK(d.doc != nullptr);
    std::string r = d.call("document_info", nullptr);
    CHECK(has(r, "\"pages\":2") && has(r, "\"title\":\"Tool test\"") && has(r, "\"outline_items\":1") &&
          has(r, "\"fingerprint\":\""));
    r = d.call("outline", "");
    CHECK(has(r, "\"title\":\"Gears\"") && has(r, "\"page\":2"));
    r = d.call("page_text", "{\"page\":1,\"last_page\":2}");
    CHECK(has(r, "<!-- page 1 -->") && has(r, "# Widgets") && has(r, "turns the crank") && has(r, "<!-- page 2 -->"));
    r = d.call("page_text", "{\"page\":2,\"format\":\"text\"}");
    CHECK(has(r, "Gears mesh") && !has(r, "#"));
    r = d.call("search", "{\"query\":\"WIDGET\"}");
    CHECK(has(r, "\"count\":3") && has(r, "**widget**") && has(r, "\"page\":2"));
    r = d.call("search", "{\"query\":\"WIDGET\",\"match_case\":true}");
    CHECK(has(r, "\"count\":0"));
    r = d.call("page_layout", "{\"page\":1}");
    CHECK(has(r, "{\"page\":1,") && has(r, "\"blocks\"") && has(r, "\"heading\"") && has(r, "\"images\":[]"));
    r = d.call("page_layout", "{\"page\":2}");
    CHECK(has(r, "{\"page\":2,") && has(r, "Gears"));  // counted from 1, as the argument
    size_t png = 0;
    r = d.call("region_image", "{\"page\":1,\"bbox\":[0,100,300,200],\"width\":300}", &png);
    CHECK(has(r, "300 x 100 pixels") && png > 100);
    r = d.call("region_image", "{\"page\":2}", &png);
    CHECK(has(r, "1024 x 683 pixels") && png > 100);
    r = d.call("annotations", nullptr);
    CHECK(has(r, "\"count\":2") && has(r, "\"type\":\"Highlight\"") && has(r, "\"author\":\"Ana\"") &&
          has(r, "\"text\":\"crank") && has(r, "\"in_reply_to\":0") && has(r, "\"contents\":\"Done\""));
    r = d.call("annotations", "{\"page\":2}");
    CHECK(has(r, "\"count\":0"));
    r = d.call("chunks", "{\"mode\":\"sections\"}");
    CHECK(has(r, "\"count\":2") && has(r, "\"start\":{\"page\":2,\"char\":0}") && has(r, "# Gears\\n\\nGears mesh"));
}

TEST_CASE("tools: problems and failures") {
    Doc d;
    CHECK(has(d.call("page_text", "{\"page\":3}"), "ERROR: \"page\" must be a page number from 1 to 2"));
    CHECK(has(d.call("page_text", "{\"page\":1.5}"), "ERROR:"));
    CHECK(has(d.call("page_text", "{\"page\":\"1\"}"), "ERROR:"));
    CHECK(has(d.call("search", "{}"), "ERROR: Missing argument \"query\""));
    // Required, typed and ordered arguments are checked, not taken by default.
    CHECK(has(d.call("page_text", "{}"), "ERROR: Missing argument \"page\""));
    CHECK(has(d.call("page_text", "{\"page\":null}"), "ERROR: Missing argument \"page\""));
    CHECK(has(d.call("page_layout", nullptr), "ERROR: Missing argument \"page\""));
    CHECK(has(d.call("region_image", "{}"), "ERROR: Missing argument \"page\""));
    CHECK(has(d.call("page_text", "{\"page\":2,\"last_page\":1}"), "ERROR: \"last_page\" (1) must not be before"));
    CHECK(has(d.call("page_text", "{\"page\":1,\"format\":\"html\"}"), "ERROR: \"format\" must be markdown or text"));
    CHECK(has(d.call("page_text", "{\"page\":1,\"format\":2}"), "ERROR: \"format\""));
    CHECK(has(d.call("chunks", "{\"mode\":\"words\"}"), "ERROR: \"mode\" must be sections or blocks"));
    CHECK(has(d.call("chunks", "{\"first_page\":2,\"last_page\":1}"), "ERROR:"));
    CHECK(has(d.call("annotations", "{\"page\":2,\"last_page\":1}"), "ERROR:"));
    CHECK(has(d.call("search", "{\"query\":\"x\",\"first_page\":2,\"last_page\":1}"), "ERROR:"));
    CHECK(has(d.call("search", "{\"query\":12}"), "ERROR: \"query\" must be a string"));
    CHECK(has(d.call("search", "{\"query\":\"\"}"), "ERROR: \"query\" must not be empty"));
    CHECK(has(d.call("search", "{\"query\":\"\\u0000gear\"}"), "ERROR: \"query\" must not contain NUL"));
    CHECK(has(d.call("page_text", "{\"page\":1,\"format\":\"text\"}"), "Widgets"));
    CHECK(has(d.call("chunks", "{\"mode\":\"blocks\"}"), "\"chunks\""));
    CHECK(has(d.call("search", "{\"query\":\"x\",\"max_results\":1e300}"), "ERROR:"));
    CHECK(has(d.call("region_image", "{\"page\":1,\"bbox\":[1,2,3]}"), "ERROR:"));
    CHECK(has(d.call("region_image", "{\"page\":1,\"bbox\":[\"a\",2,3,4]}"), "ERROR:"));
    CHECK(has(d.call("region_image", "{\"page\":1,\"bbox\":[400,400,500,500]}"), "ERROR: The region is outside"));
    CHECK(d.call("nope", nullptr) == "STATUS 1");
    CHECK(d.call("outline", "[1]") == "STATUS 1");
    CHECK(d.call("outline", "{\"a\":") == "STATUS 1");
    CHECK(d.call("outline", "{\"a\":1} x") == "STATUS 1");
    CHECK(has(d.call("outline", "{\"unknown\":[1,{\"x\":null}],\"max_items\":1}"), "Gears"));
    lp_tool_result* r = reinterpret_cast<lp_tool_result*>(1);
    CHECK(lp_tool_call(nullptr, "outline", nullptr, nullptr, &r) == LP_ERR_ARGUMENT && r == nullptr);
    CHECK(lp_tool_call(d.doc, nullptr, nullptr, nullptr, &r) == LP_ERR_ARGUMENT);
    CHECK(std::string(lp_tool_result_text(nullptr)).empty() && lp_tool_result_is_error(nullptr) == 0);
    lp_tool_result_close(nullptr);
    // a fired token
    lp_cancel* cancel = nullptr;
    lp_cancel_create(&cancel);
    lp_cancel_fire(cancel);
    CHECK(lp_tool_call(d.doc, "region_image", "{\"page\":1}", cancel, &r) == LP_ERR_CANCELLED && r == nullptr);
    CHECK(lp_tool_call(d.doc, "search", "{\"query\":\"gear\"}", cancel, &r) == LP_ERR_CANCELLED);
    lp_cancel_destroy(cancel);
}

TEST_CASE("tools: calls from several threads") {
    Doc d;
    const std::string want = d.call("page_text", "{\"page\":1,\"last_page\":2}");
    std::vector<std::thread> threads;
    std::vector<int> ok(8, 0);
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([&, i] {
            int good = 1;
            for (int k = 0; k < 20; ++k) {
                lp_tool_result* r = nullptr;
                const char* name = k % 2 ? "page_text" : "region_image";
                const char* args = k % 2 ? "{\"page\":1,\"last_page\":2}" : "{\"page\":2,\"width\":64}";
                if (lp_tool_call(d.doc, name, args, nullptr, &r) != LP_OK) good = 0;
                else if (k % 2 && want != lp_tool_result_text(r)) good = 0;
                lp_tool_result_close(r);
            }
            ok[size_t(i)] = good;
        });
    for (auto& t : threads) t.join();
    for (int v : ok) CHECK(v == 1);
}
