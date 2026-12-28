// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Editing through the C API: annotations, markup, form values, undo and redo, then the incremental save and the
// copy written anew, each opened again; then signed in two steps, with validation data and a document
// time-stamp. The last byte of the input chooses the edits.
#include <leyendapdf/leyendapdf.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include <vector>

#include "../tests/fixtures/sign_pki.inc"

namespace {

std::string tempPath() {
    char p[] = "/tmp/leyenda-fuzz-edit-XXXXXX";
    const int fd = mkstemp(p);
    if (fd >= 0) close(fd);
    return p;
}

std::vector<uint8_t> readAll(const std::string& path) {
    std::vector<uint8_t> v;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        uint8_t b[65536];
        size_t n;
        while ((n = std::fread(b, 1, sizeof b, f)) > 0 && v.size() < (64u << 20)) v.insert(v.end(), b, b + n);
        std::fclose(f);
    }
    return v;
}

// Reads back what a saved file holds: pages, annotations, form values.
void check(lp_context* ctx, const std::vector<uint8_t>& bytes, const char* password) {
    lp_document* d = nullptr;
    lp_open_options oo;
    lp_open_options_init(&oo);
    oo.password = password;
    if (lp_document_open_memory(ctx, bytes.data(), bytes.size(), &oo, nullptr, nullptr, &d) != LP_OK) return;
    lp_document_info info;
    lp_document_info_init(&info);
    lp_document_get_info(d, &info);
    for (int p = 0; p < info.page_count && p < 2; ++p) {
        lp_page* page = nullptr;
        if (lp_page_load(d, p, nullptr, &page) != LP_OK) continue;
        lp_annots* a = nullptr;
        if (lp_page_annots(page, &a) == LP_OK) {
            lp_annot an;
            lp_annot_init(&an);
            for (int i = 0; i < lp_annots_count(a); ++i) lp_annots_get(a, i, &an);
            lp_annots_close(a);
        }
        lp_page_close(page);
    }
    lp_form* form = nullptr;
    if (lp_document_form(d, &form) == LP_OK) {
        lp_field f;
        lp_field_init(&f);
        for (int i = 0; i < lp_form_count(form) && i < 64; ++i) lp_form_get(form, i, &f);
        lp_form_close(form);
    }
    lp_signatures* sigs = nullptr;
    if (lp_document_signatures(d, &sigs) == LP_OK) lp_signatures_close(sigs);
    lp_document_close(d);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2) return 0;
    const unsigned ops = data[size - 1];
    --size;
    static lp_context* ctx = [] {
        lp_context* c = nullptr;
        lp_context_create(nullptr, &c);
        return c;
    }();
    static const std::string path = tempPath(), copy = path + "-copy";
    const char* passwords[] = {nullptr, "user", "owner"};
    const char* password = passwords[(ops >> 6) % 3];
    lp_document* doc = nullptr;
    lp_open_options oo;
    lp_open_options_init(&oo);
    oo.password = password;
    if (lp_document_open_memory(ctx, data, size, &oo, nullptr, nullptr, &doc) != LP_OK) return 0;

    lp_document_info info;
    lp_document_info_init(&info);
    lp_document_get_info(doc, &info);
    const int page = info.page_count > 1 && (ops & 1) ? 1 : 0;
    char id[LP_ANNOT_ID_MAX] = "", id2[LP_ANNOT_ID_MAX] = "";

    // Ink, with pressure.
    const float pts[] = {10, 10, 40, 60, 80, 20, -1e30f, 1e30f};
    const float widths[] = {1, 3, 0.5f, 2};
    lp_ink_stroke s = {pts, (ops & 2) ? widths : nullptr, (ops & 4) ? 4 : 3};
    lp_ink_style style;
    lp_ink_style_init(&style);
    lp_document_add_ink(doc, page, &s, 1, &style, id, sizeof id);

    // A markup of one kind, then its comment and its look changed.
    lp_markup m;
    lp_markup_init(&m, 1 + int(ops % 12));
    const lp_quad q = {10, 50, 90, 50, 10, 40, 90, 40};
    m.quads = &q;
    m.quad_count = 1;
    m.points = pts;
    m.point_count = (ops & 8) ? 4 : 3;
    m.x0 = 10, m.y0 = 10, m.x1 = 120, m.y1 = 60;
    m.text = (ops & 16) ? "Text \xC3\xA9\xE2\x82\xAC \xF0\x9F\x98\x80 (paren) \\" : "";
    m.contents = "comment";
    m.has_fill = (ops >> 5) & 1;
    m.line_start = LP_LINE_END_CLOSED_ARROW;
    lp_document_add_markup(doc, page, &m, id2, sizeof id2);
    if (*id2) {
        lp_document_set_annot_contents(doc, page, id2, "changed \xC3\xBC");
        m.width = 3;
        lp_document_set_markup(doc, page, id2, &m);
    }
    if (*id) {
        style.width = 5;
        lp_document_set_ink_style(doc, page, id, &style);
    }

    // Free text intents and alignment; replaced and inserted text, changed, then deleted with its group.
    lp_markup_init(&m, LP_MARKUP_FREE_TEXT);
    m.x0 = 20, m.y0 = 20, m.x1 = (ops & 64) ? 20 : 120, m.y1 = 60;
    m.intent = int(ops % 4);  // 3 is refused
    m.align = int((ops >> 2) % 4);
    m.points = pts;
    m.point_count = 1 + int((ops >> 4) & 1);
    m.line_start = int(ops % 5);
    m.text = "Callout (\xC3\xA9)";
    char fid[LP_ANNOT_ID_MAX] = "";
    lp_document_add_markup(doc, page, &m, fid, sizeof fid);
    if (*fid) lp_document_set_annot_contents(doc, page, fid, (ops & 8) ? "" : "new text \xE2\x82\xAC");
    lp_markup_init(&m, (ops & 1) ? LP_MARKUP_REPLACE : LP_MARKUP_CARET);
    const lp_quad rq[2] = {{10, 50, 90, 50, 90, 40, 10, 40}, {0, 0, 0, 0, 0, 0, 0, 0}};
    m.quads = rq;
    m.quad_count = 1 + int((ops >> 1) & 1);
    m.text = (ops & 4) ? "replacement" : nullptr;
    char rid[LP_ANNOT_ID_MAX] = "";
    lp_document_add_markup(doc, page, &m, rid, sizeof rid);
    if (*rid) {
        m.quad_count = 1;
        lp_document_set_markup(doc, page, rid, &m);
        if (ops & 2) lp_document_delete_annot(doc, page, rid);
    }

    // Tape lifted and laid, a file attached (the input as its bytes), both moved into and out of a layer.
    lp_markup_init(&m, LP_MARKUP_TAPE);
    m.x0 = 5, m.y0 = 5, m.x1 = (ops & 64) ? 5 : 120, m.y1 = 30;
    char tid[LP_ANNOT_ID_MAX] = "";
    lp_document_add_markup(doc, page, &m, tid, sizeof tid);
    lp_file_annot fa;
    lp_file_annot_init(&fa);
    fa.x = (ops & 128) ? 1e9 : 40, fa.y = 60;
    fa.data = data, fa.data_size = size;
    fa.file_name = (ops & 8) ? "f\xC3\xA9.bin" : "f.bin";
    fa.icon = int(ops % 5);
    char faid[LP_ANNOT_ID_MAX] = "";
    lp_document_add_file_annot(doc, page, &fa, faid, sizeof faid);
    if (*tid) {
        lp_document_set_annot_hidden(doc, page, tid, int(ops & 1));
        lp_document_set_annot_layer(doc, page, tid, (ops & 2) ? "Notes \xE2\x82\xAC" : "Notes");
    }
    if (*faid) lp_document_set_annot_layer(doc, page, faid, (ops & 4) ? nullptr : "Notes");
    if ((ops & 16) && *tid) lp_document_undo(doc, nullptr);

    // XFDF out and back in: the document's annotations and fields replaced by themselves.
    if (lp_xfdf* x = nullptr; lp_document_export_xfdf(doc, LP_XFDF_ANNOTS | LP_XFDF_FIELDS, nullptr, &x) == LP_OK) {
        size_t n = 0;
        const char* xd = lp_xfdf_data(x, &n);
        lp_document_import_xfdf(doc, xd, n, LP_XFDF_ANNOTS | LP_XFDF_FIELDS, nullptr);
        lp_xfdf_close(x);
    }

    // The outline: items added, changed, moved and deleted, on whatever outline the input has.
    lp_outline_edit oe;
    lp_outline_edit_init(&oe);
    oe.title = (ops & 8) ? "Item \xC3\xA9" : "Item";
    oe.page = (ops & 4) ? page : -1;
    oe.has_top = int(ops & 1), oe.top = 50, oe.open = int(ops & 2);
    int oi = -1;
    lp_document_add_outline_item(doc, int(ops % 3) - 1, -1, &oe, &oi);
    lp_document_add_outline_item(doc, oi, -1, &oe, nullptr);
    lp_document_set_outline_item(doc, int(ops % 5), &oe);
    lp_document_move_outline_item(doc, int(ops % 4), int(ops % 3) - 1, -1);
    lp_document_move_outline_item(doc, 0, oi, -1);
    if (ops & 32) lp_document_delete_outline_item(doc, int(ops % 2));

    // Stamps: a standard one with a second line, an image (the input taken as a JPEG, or pixels), moved.
    lp_markup_init_stamp(&m, lp_standard_stamp(int(ops % 15)) ? lp_standard_stamp(int(ops % 15)) : "Custom");
    m.x0 = 5, m.y0 = 5, m.x1 = (ops & 64) ? 5 : 200, m.y1 = 80;
    m.text = (ops & 16) ? "Approved\nsecond \xC3\xA9 (line)" : m.text;
    char sid[LP_ANNOT_ID_MAX] = "";
    lp_document_add_markup(doc, page, &m, sid, sizeof sid);
    lp_image_stamp img;
    lp_image_stamp_init(&img);
    img.x0 = 0, img.y0 = 0, img.x1 = 50, img.y1 = 50;
    img.opacity = (ops & 128) ? 0.5f : 1;
    if (ops & 32) {
        img.jpeg = data, img.jpeg_size = size;
    } else {
        img.rgba = data, img.width = int(size / 16 > 0 ? 4 : 1), img.height = int(size / 16 > 0 ? size / 16 : 1);
        img.stride = 16;
    }
    char iid[LP_ANNOT_ID_MAX] = "";
    if (img.jpeg || size >= 16) lp_document_add_image_stamp(doc, page, &img, iid, sizeof iid);
    if (*iid) lp_document_set_annot_rect(doc, page, iid, 10, 10, 30, 90);
    if (*sid) lp_document_set_annot_rect(doc, page, sid, 0, 0, 1e-3, 1e-3);
    if (*id2) lp_document_set_annot_rect(doc, page, id2, 0, 0, 10, 10);

    // Every form field, up to a limit, set to a value that suits it or not.
    lp_form* form = nullptr;
    if (lp_document_form(doc, &form) == LP_OK) {
        std::vector<std::string> names, values;
        lp_field f;
        lp_field_init(&f);
        for (int i = 0; i < lp_form_count(form) && i < 16; ++i)
            if (lp_form_get(form, i, &f) == LP_OK && f.name) {
                names.push_back(f.name);
                const char* exp = nullptr;
                const char* disp = nullptr;
                if (f.option_count > 0 && lp_form_option(form, i, 0, &exp, &disp) == LP_OK && exp)
                    values.push_back(exp);
                else
                    values.push_back(i % 3 == 0 ? "Yes" : i % 3 == 1 ? "a longer value, on two\nlines" : "");
            }
        lp_form_close(form);
        for (size_t i = 0; i < names.size(); ++i) {
            lp_document_set_field(doc, names[i].c_str(), values[i].c_str());
            const char* two[] = {values[i].c_str(), "Off"};
            if (i == 0) lp_document_set_field_values(doc, names[i].c_str(), two, 2);
        }
    }
    if (*id && (ops & 32)) lp_document_delete_annot(doc, page, id);

    // Pages rearranged (moved, copied, one deleted) and rotated; a page extracted.
    lp_document_get_info(doc, &info);
    if (info.page_count > 0 && info.page_count < 64) {
        std::vector<int> order;
        for (int i = info.page_count - 1; i >= 0; --i)
            if (i != int(ops >> 3) % info.page_count || info.page_count == 1) order.push_back(i);
        order.push_back(0);
        lp_document_arrange_pages(doc, order.data(), int(order.size()));
        const int first = 0;
        lp_document_rotate_pages(doc, &first, 1, (ops & 2) ? 90 : -270);
        if (ops & 128) lp_document_extract_pages(doc, &first, 1, copy.c_str(), 0);
    }

    // Margins beyond the first page, then fewer.
    const double mg[4] = {double(ops & 15), 3, 40, 0.5};
    if (lp_document_set_page_margins(doc, 0, mg) == LP_OK) {
        const double less[4] = {0, 0, double(ops & 7), 0};
        lp_document_set_page_margins(doc, 0, less);
    }

    // A ruled page inserted; the pages of the same bytes, opened again, inserted too.
    lp_new_page np;
    lp_new_page_init(&np);
    np.width = 100 + (ops & 63), np.height = 150;
    np.template_kind = int(ops % 4);
    lp_document_insert_blank_pages(doc, 0, 1, &np);
    lp_document* other = nullptr;
    if (info.page_count > 0 && info.page_count < 16 &&
        lp_document_open_memory(ctx, data, size, &oo, nullptr, nullptr, &other) == LP_OK) {
        lp_document_insert_pages(doc, 1, other, nullptr, 0);
        lp_document_close(other);
    }

    // Undo some steps, redo some.
    const int undo = int(ops % 5);
    for (int i = 0; i < undo; ++i) lp_document_undo(doc, nullptr);
    for (int i = 0; i < undo / 2; ++i) lp_document_redo(doc, nullptr);

    // Saved both ways and opened again.
    if (lp_document_save_copy(doc, copy.c_str(), (ops & 64) ? LP_SAVE_DECRYPT : 0) == LP_OK)
        check(ctx, readAll(copy), (ops & 64) ? nullptr : password);
    if (lp_document_save(doc, path.c_str()) == LP_OK) {
        check(ctx, readAll(path), password);
        // Edited after the save, then undone across it.
        char id3[LP_ANNOT_ID_MAX];
        lp_document_add_ink(doc, page, &s, 1, &style, id3, sizeof id3);
        while (lp_document_undo(doc, nullptr) == LP_OK) {
        }
        if (lp_document_save(doc, path.c_str()) == LP_OK) check(ctx, readAll(path), password);
    }

    // Signed in two steps: prepared, stored and loaded again, completed, written and opened again.
    lp_sign_options so;
    lp_sign_options_init(&so);
    so.certificate = kPkiLeaf;
    so.certificate_size = sizeof kPkiLeaf;
    so.key_type = LP_SIGN_ECDSA;
    so.page = page;
    so.rect[2] = (ops & 4) ? 100 : 0;
    so.rect[3] = (ops & 4) ? 40 : 0;
    so.field = (ops & 8) ? "Signature1" : nullptr;
    so.reason = (ops & 16) ? "Raz\xC3\xB3n (1)" : nullptr;
    lp_sign_session* ses = nullptr;
    if (lp_document_sign_prepare(doc, &so, &ses) == LP_OK) {
        std::vector<uint8_t> stored(size_t(lp_sign_session_data(ses, LP_SIGN_DATA_SESSION, nullptr, 0)));
        lp_sign_session_data(ses, LP_SIGN_DATA_SESSION, stored.data(), stored.size());
        lp_sign_session* back = nullptr;
        if (lp_sign_session_load(stored.data(), stored.size(), &back) == LP_OK) {
            uint8_t rs[64];
            for (int i = 0; i < 64; ++i) rs[i] = uint8_t(i * 7 + ops);
            if (lp_sign_session_set_signature(back, rs, sizeof rs, LP_SIGN_ECDSA_RAW) == LP_OK) {
                // the input as the authority's reply (refused, nearly always), then the session written
                if (ops & 32) (void)lp_sign_session_set_timestamp(back, data, size);
                if (lp_sign_session_write(back, doc, path.c_str()) == LP_OK) check(ctx, readAll(path), password);
            }
            lp_sign_session_close(back);
        }
        lp_sign_session_close(ses);
    }
    // Validation data: what the signatures need, the input offered as an answer, the store added and saved.
    lp_validation* val = nullptr;
    if (lp_document_validation_begin(doc, &val) == LP_OK) {
        lp_validation_need need;
        lp_validation_need_init(&need);
        for (int i = 0; i < lp_validation_need_count(val) && i < 8; ++i) {
            (void)lp_validation_get_need(val, i, &need);
            (void)lp_validation_request(val, i, nullptr, 0);
        }
        (void)lp_validation_add(val, data, size);
        (void)lp_validation_add(val, kPkiOcspResponse, sizeof kPkiOcspResponse);
        if (lp_validation_apply(val, doc) == LP_OK && lp_document_save(doc, path.c_str()) == LP_OK)
            check(ctx, readAll(path), password);
        lp_validation_close(val);
    }
    // A document time-stamp prepared; the input as its token.
    lp_timestamp_options tso;
    lp_timestamp_options_init(&tso);
    lp_sign_session* tss = nullptr;
    if ((ops & 64) && lp_document_timestamp_prepare(doc, &tso, &tss) == LP_OK) {
        if (lp_sign_session_set_timestamp(tss, data, size) == LP_OK && lp_sign_session_write(tss, doc, path.c_str()) == LP_OK)
            check(ctx, readAll(path), password);
        lp_sign_session_close(tss);
    }
    lp_document_close(doc);
    // The input as a stored session.
    lp_sign_session* junk = nullptr;
    if (lp_sign_session_load(data, size, &junk) == LP_OK) lp_sign_session_close(junk);
    return 0;
}
