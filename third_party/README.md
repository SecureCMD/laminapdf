# Third-party components

LaminaPDF is MIT-licensed. The components below are linked into the library; their licences require
that the notices be shipped with binary distributions. OpenJPEG, Brotli and TF-PSA-Crypto are kept in this folder; the others
are fetched at build time from pinned upstream releases (verified by SHA-256).

| Component | Version | Licence | Use |
|---|---|---|---|
| [libdeflate](https://github.com/ebiggers/libdeflate) | 1.24 | MIT | Fast zlib decompression |
| [zlib](https://zlib.net) | 1.3.1 | Zlib | Streaming decompression of damaged streams; PNG output |
| [FreeType](https://freetype.org) | 2.14.1 | FreeType Licence (FTL) | Font program parsing |
| [libjpeg-turbo](https://libjpeg-turbo.org) | 3.1.2 | BSD-3-Clause, IJG | JPEG decoding |
| [OpenJPEG](https://www.openjpeg.org) | 2.5.4 + fixes, in [openjpeg](openjpeg) | BSD-2-Clause | JPEG 2000 decoding |
| [Brotli](https://github.com/google/brotli) | 1.2.1, in [brotli](brotli) | MIT | BrotliDecode streams |
| [TF-PSA-Crypto](https://github.com/Mbed-TLS/mbedtls) (Mbed TLS) | 4.3.0, in [mbedtls](mbedtls) | Apache-2.0 | Signature value checks |
| [Little-CMS](https://www.littlecms.com) | 2.20 | MIT | ICC colour management |
| [Liberation fonts](https://github.com/liberationfonts/liberation-fonts) | 2.1.5 | SIL OFL 1.1 | Substitutes for non-embedded fonts (data, not linked) |
| [TeX Gyre](https://www.gust.org.pl/projects/e-foundry/tex-gyre) Termes, Heros | 2.004 (package 2.501) | GUST Font License (LPPL 1.3c), in [tex-gyre](tex-gyre) | Substitutes for non-embedded fonts (data, not linked) |
| [TeX Gyre Termes Math](https://www.gust.org.pl/projects/e-foundry/tg-math) | 1.543 | GUST Font License (LPPL 1.3c), in [tex-gyre](tex-gyre) | Symbols of a non-embedded Symbol font (data, not linked) |
| [URW base-35 D050000L](https://github.com/ArtifexSoftware/urw-base35-fonts) | 20200910 (c151055) | AGPL 3 with a font exception (URW-base35-LICENSE.txt, URW-base35-COPYING.txt in the font folder) | Dingbats of a non-embedded ZapfDingbats (data, not linked) |
| [Noto Sans Symbols 2, Noto Sans Symbols](https://github.com/notofonts/symbols) | google/fonts 8b0a1d0 | SIL OFL 1.1 | Dingbats the font above lacks (data, not linked) |

## Included data

`core/color/cmyk_table.inc` is a DeviceCMYK to sRGB conversion grid sampled from PDFium's conversion,
Copyright 2014 The PDFium Authors, BSD-3-Clause; its licence is in [pdfium.LICENSE](pdfium.LICENSE).
Applications that do not want this data can select the formula-based or ICC-based conversion instead.

`core/font/cjk_data.inc` holds the predefined Chinese, Japanese and Korean CMaps and the CID to Unicode tables
of Adobe's CMap resources, Copyright 1990-2022 Adobe, BSD-3-Clause; its licence is in
[adobe-cmaps/LICENSE](adobe-cmaps/LICENSE).

`core/font/font.cpp` holds the glyph names and advance widths of the ZapfDingbats and Symbol standard fonts, and
`core/font/std14_widths.inc` those of the Helvetica, Times and Courier families, as in Adobe's Core 14 font
metrics, Copyright 1985-1997 Adobe Systems Incorporated (which may be used, copied and distributed for any purpose);
the notice is in [adobe-core14/LICENSE](adobe-core14/LICENSE).

`core/scan/handwriting_weights.inc` holds the weights of a small classifier telling handwriting from print. They
were trained on the [NAF dataset](https://github.com/herobd/NAF_dataset) (Community Data License Agreement -
Permissive 1.0), on the [READ dataset Bozen](https://doi.org/10.5281/zenodo.218236) of the ICFHR 2016 handwritten text recognition
competition (J. A. Sánchez, V. Romero, A. H. Toselli, E. Vidal; [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/)) and on
rendered printed pages. The weights are a result of that training; they hold none of the images.

Test fixtures are synthetic (generated bitmaps and hand-written PDF files), except
`tests/fixtures/handwriting_sample.inc`: a part of a scanned form from the NAF dataset, scaled down, under the
Community Data License Agreement - Permissive 1.0 ([text](../tests/fixtures/CDLA-Permissive-1.0.txt)).
