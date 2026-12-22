// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A document written as a new file: its objects with the edits, renumbered, under a new cross-reference table.
#pragma once
#include <cstdint>
#include <string>
#include <unordered_set>

namespace leyenda {

class Document;

struct RewriteOptions {
    bool keepEncryption = true;  // an encrypted document stays encrypted, with its passwords and permissions
    // Objects left out: references to them are written as null, and what only they lead to is not written.
    std::unordered_set<uint32_t> dropped;
};

// The objects reachable from the trailer (/Root, /Info and, when kept, /Encrypt), numbered from 1 in the
// order they are reached. False with 'err' when the document has no catalog. Under the edit lock.
bool rewriteDocument(Document& doc, const RewriteOptions& o, std::string& out, std::string& err);

}  // namespace leyenda
