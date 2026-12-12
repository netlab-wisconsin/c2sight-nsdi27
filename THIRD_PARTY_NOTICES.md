# Distribution scope

[Manual](README.md) · [FPGA integration](artifact/hardware/fpga.md)

This is a local review candidate. The authors have not selected a project license. No blanket permission to redistribute the project or third-party material is asserted. Preserve contributor and file-level notices. Confirm licensing and authorship before publication.

The candidate archive includes the project's traffic monitor SystemVerilog sources. It excludes the surrounding Intel R-Tile example project, generated IP, Quartus software, programming files, vendor manuals and third-party papers. Obtain the design example, IP, tools and documentation separately from their providers under the applicable terms. The local development branch retains FPGA integration sources and history. Do not publish the branch as the release archive.

The Python environment is specified in [requirements.lock](artifact/requirements.lock). Install those distributions separately. GCC, GNU Make, NUMA, Zstandard, Poppler and optional QEMU support are external dependencies. The candidate does not bundle their installations.

The supplied conference manuscript carries a confidential reviewer watermark. The archive omits this file. Use the final authorized paper for reference panels and submission. The local reference SHA-256 was `260ecab813b746cec71ab9c3cc5f208a87dd14dcec4cb45e5d51610f3cbd1f74`.

## Figure typeface

The offline renderer loads the unmodified `extras/ttf/Inter-Medium.ttf` from [Inter 4.1](https://github.com/rsms/inter/releases/tag/v4.1). Copyright (c) 2016 The Inter Project Authors. The [SIL Open Font License 1.1](artifact/fonts/LICENSE.txt) applies to this font. The upstream release archive `Inter-4.1.zip` has SHA-256 `9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e`.
