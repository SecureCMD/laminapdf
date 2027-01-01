// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for PostScript calculator functions (type 4) made of long runs of one repeated step: the program is
// compiled once into straight code over many points, each run into a loop that stops a point once its state
// stops changing or skips the periods of a state that cycles; and programs made of a long chain of integer
// rounds on two values, run in int32 once the values are proven to fit. Programs of another form, and anything
// not proven to give the general evaluator's result, stay on the general path.
#pragma once
#include <cstdint>
#include <memory>

#include "function/function.h"

namespace leyenda {

// The fast form of the calculator function o when its program fits (general: the same function as parsed by
// PdfFunction::parse, which the fast form keeps for what it does not do itself); otherwise general itself.
// paths: the FastPath bits in force (kFastCalcLanes16 among them).
std::unique_ptr<PdfFunction> fastCalculator(Document& doc, const Obj& o, std::unique_ptr<PdfFunction> general,
                                            uint32_t paths = 0xffffffffu);

}  // namespace leyenda
