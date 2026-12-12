# Distribution scope

[Manual](README.md) · [FPGA integration](artifact/hardware/fpga.md)

The standalone C²Sight artifact includes the MIT License in its root `LICENSE` file. It covers the contributors’ original source code, monitor RTL, documentation and included measurement data to the extent copyright applies. Retain attribution, the license and all applicable file-level notices. The MIT grant excludes third-party material, the paper and the surrounding research repository.

The artifact includes the project's traffic monitor SystemVerilog sources. It excludes the surrounding Intel R-Tile example project, generated IP, Quartus software, programming files, vendor manuals and third-party papers. Obtain the design example, IP, tools and documentation separately from their providers under the applicable terms. The local development branch retains FPGA integration sources and history. Do not publish the branch as the release archive.

The Python environment is specified in [requirements.lock](artifact/requirements.lock). Install those distributions separately. GCC, GNU Make, NUMA, Zstandard, Poppler and optional QEMU support are external dependencies. The candidate does not bundle their installations.

The conference manuscript is separate from this repository. Consult the accepted version supplied for evaluation. Do not redistribute a confidential review copy.

## Figure typeface

The offline renderer loads the unmodified `extras/ttf/Inter-Medium.ttf` from [Inter 4.1](https://github.com/rsms/inter/releases/tag/v4.1). Copyright (c) 2016 The Inter Project Authors. The [SIL Open Font License 1.1](artifact/fonts/LICENSE.txt) applies to this font. The upstream release archive `Inter-4.1.zip` has SHA-256 `9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e`.
