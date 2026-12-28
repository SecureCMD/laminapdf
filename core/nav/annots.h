// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Annotations as data (ISO 32000-2 12.5): comments, reply threads and review states; embedded files
// (7.11.4) attached to the document or to annotations.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "syntax/object.h"

namespace leyenda {

class Document;

struct EmbeddedFile {
    std::string name;         // file name
    std::string description;
    std::string mime;         // e.g. "application/pdf"; empty when not given
    std::string created, modified;  // as written ("D:2024…")
    int64_t size = -1;        // declared size; -1 when not given
    const Stream* stream = nullptr;
};

struct AnnotInfo {
    std::string type;  // the /Subtype: Text, Highlight, FreeText, Popup, Link, Widget, …
    double rect[4] = {0, 0, 0, 0};
    std::string contents, author, subject, name, modified, created;
    std::string state, stateModel;  // review state of a reply: Accepted, Rejected, Marked, …
    int inReplyTo = -1;    // index of the annotation this one replies to, on the same page
    bool replyGroup = false;  // /RT /Group: grouped with it rather than a reply
    int popup = -1;        // index of its popup annotation
    int parent = -1;       // a popup: index of the annotation it belongs to
    uint32_t flags = 0;    // /F
    bool hasColor = false;
    float color[3] = {0, 0, 0};
    float opacity = 1;
    std::vector<double> quads;  // /QuadPoints, 8 numbers per quadrilateral
    std::vector<double> points; // x, y pairs: an ink's strokes (/InkList), a line's ends (/L), vertices (/Vertices)
    std::vector<std::string> inkWords;  // handwriting read by the app's recogniser (/LPInkWords)
    std::vector<double> inkQuads;       // 8 numbers per word
    bool snapped = false;  // a text markup made from ink, the ink kept in it (/LPSrcInk)
    bool hasFile = false;  // a file attachment annotation
    EmbeddedFile file;
    std::string layer;     // the /Name of its optional content group (/OC); empty when none
    bool tape = false;     // a Square laid as tape (kTapeKey)
};

// The entry that marks a Square annotation as tape.
inline constexpr const char* kTapeKey = "LeyendaTape";

std::vector<AnnotInfo> readAnnots(Document& doc, const Dict* page);
// Files embedded in the document (the /EmbeddedFiles name tree), in tree order.
std::vector<EmbeddedFile> readAttachments(Document& doc);
// A file specification's embedded file (its name, description, type, dates; no stream when not embedded).
EmbeddedFile fileSpec(Document& doc, const Obj& spec);
// The decoded contents of an embedded file; false when it cannot be decoded.
bool readEmbeddedFile(Document& doc, const EmbeddedFile& f, std::vector<uint8_t>& out);

}  // namespace leyenda
