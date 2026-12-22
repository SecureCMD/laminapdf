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

enum class PageTemplate { Blank, Lined, Grid, Dotted };

struct NewPage {
    double width = 595.2756, height = 841.8898;  // A4
    PageTemplate kind = PageTemplate::Blank;
    double spacing = 0;  // between rules, grid lines or dots, in points; 0: 24 for rules, 5 mm otherwise
};

// Inserts 'count' new pages before page 'at' (the page count: after the last), blank or ruled; one content
// stream serves them all. Page labels continue the numbering of the page before them. As arrangePages.
bool insertBlankPages(Document& doc, int at, int count, const NewPage& page, ArrangeResult& result,
                      std::string& err);

// Inserts copies of pages of 'src' (indices, in order) before page 'at' of 'doc', with what they use: objects
// copied (stream data decrypted, to be encrypted as 'doc' is when written), and their annotations other than
// widgets; links lead to the copies of the pages they led to, and are left out when that page is not copied.
// The other document is only read; its edits are copied too. Under both edit locks. As arrangePages.
bool insertPages(Document& doc, int at, Document& src, const std::vector<int>& pages, ArrangeResult& result,
                 std::string& err);

// Margins beyond page 'page', in points, as the page is shown (after its /Rotate): left, top, right, bottom,
// each 0 or more, measured from the page's original crop box. The crop box (and the media box, as far as it
// must) grow; the content stays; the original boxes are kept in the page's /PieceInfo, and a trim box is
// written when the page had none, so that the trim box stays the original page. All zero gives the page its
// original boxes back. 'date' is the /LastModified written (a PDF date). Under the edit lock; the pages are
// indexed again after. False with 'err', changing nothing, when the page is not an indirect object or the size
// would pass 14400 points.
bool setPageMargins(Document& doc, int page, const double margins[4], const std::string& date, std::string& err);
// The margins set on page 'page' (as setPageMargins takes them); zeros when none.
bool pageMargins(Document& doc, int page, double margins[4]);

// Adds 'degrees' (a multiple of 90) to the rotation of each listed page. Under the edit lock; the pages are
// indexed again after. False with 'err', changing nothing, when a page is not an indirect object.
bool rotatePages(Document& doc, const std::vector<int>& pages, int degrees, std::string& err);

}  // namespace leyenda
