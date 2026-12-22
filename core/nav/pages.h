// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Organising pages (ISO 32000-2 7.7.3): the page tree rearranged and pages rotated, as edits of the document.
#pragma once
#include <string>
#include <vector>

namespace leyenda {

class Document;

struct ArrangeResult {
    // Pages (new indices) that show something else than the page that had their index before: another page,
    // or the same page with links taken away.
    std::vector<int> changed;
};

// The document's pages become 'order': indices of its current pages in their new order. A page listed again
// is copied at each further place, with its annotations other than form fields' widgets; a page not listed
// is deleted, and the links, outline items and open action that lead to it lose that target. Page labels
// follow their pages. Only the page tree nodes that change are written, and the pages that move to another
// node (with what they inherited). Under the edit lock; the pages are indexed again after. False with 'err',
// changing nothing, when the tree cannot be edited: a damaged tree, or a page or node that is not an indirect
// object.
bool arrangePages(Document& doc, const std::vector<int>& order, ArrangeResult& result, std::string& err);

// Adds 'degrees' (a multiple of 90) to the rotation of each listed page. Under the edit lock; the pages are
// indexed again after. False with 'err', changing nothing, when a page is not an indirect object.
bool rotatePages(Document& doc, const std::vector<int>& pages, int degrees, std::string& err);

}  // namespace leyenda
