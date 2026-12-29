Apple Lossless Audio Codec (ALAC) decoder - decoder-side files only.
Source: https://github.com/macosforge/alac (commit c38887c5c5e64a4b31108733bd79ca9b2496d987)
Licence: Apache License 2.0 (see LICENSE-ALAC-Apache-2.0.txt); Copyright (c) 2011 Apple Inc.

AirUSB changes to the upstream files
- Normalize trailing whitespace and indentation. Preserve the licence headers.
- EndianPortable.c detects little-endian Xtensa, RISC-V and ARM targets.
- ALACAudioTypes.h uses explicit hexadecimal four-character codes to avoid
  compiler-dependent multi-character character constants on embedded targets.
