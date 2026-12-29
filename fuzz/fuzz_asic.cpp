// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// ZIP archives and signature containers: the input read as an archive with tight limits, its entries extracted,
// copied into a new archive and read back; and read as an ASiC container with its signatures checked.
#include <cstdint>
#include <string>

#include "io/zip.h"
#include "sign/asic.h"

using namespace leyenda;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    zip::Limits limits;
    limits.maxEntries = 64;
    limits.maxEntrySize = size_t(4) << 20;
    limits.maxTotalSize = size_t(8) << 20;
    std::string error;
    zip::Archive a;
    if (zip::read(data, size, a, error, limits)) {
        zip::Writer w;
        std::string out;
        for (const zip::Entry& e : a.entries) {
            if (zip::extract(data, size, e, out, error) && out.size() != e.size) __builtin_trap();
            w.copy(data, size, e);
        }
        const std::string again = w.finish();
        zip::Archive b;
        if (!again.empty() && !zip::read(reinterpret_cast<const uint8_t*>(again.data()), again.size(), b, error, limits))
            __builtin_trap();
    }
    asic::Container c;
    if (asic::read(data, size, size & 1 ? "x.asics" : "x.asice", c, error, limits))
        for (const asic::Signature& s : c.signatures)
            for (int o : s.covers)
                if (o < 0 || size_t(o) >= c.objects.size()) __builtin_trap();
    return 0;
}
