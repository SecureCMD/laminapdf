# OpenJPEG

- Upstream: https://github.com/uclouvain/openjpeg
- Revision: 919663142e549b1f339da4ad12949da85e91e1d9 (2.5.4 and later fixes)
- Licence: BSD-2-Clause, see [LICENSE](LICENSE)

Only the decoder sources of `src/lib/openjp2` are included. `opj_config.h` and `opj_config_private.h`
replace the files that the upstream build generates.

## Local modifications

Fixes taken from the copy of OpenJPEG in PDFium (Copyright The PDFium Authors, BSD-3-Clause, see
[../pdfium.LICENSE](../pdfium.LICENSE)):

- `dwt.c`: bounds checks in the 5-3 inverse transform.
- `jp2.c`: palette application (component index, integer overflow, missing data, matching free);
  component mapping read as big-endian; header component array freed when read twice.
- `tcd.c`: empty tiles rejected; code-block count overflow rejected.
- `pi.c`: precinct index checked in the progression iterators.
- `j2k.c`: negative resolution bounds, out-of-range component numbers in COD/COC/QCD/QCC, MCT record
  count, null MCT data; codec functions called through pointers of their own type.
- `mct.c`: no SSE intrinsics in 32-bit x86 builds.
