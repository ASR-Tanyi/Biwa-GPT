# AArch64 sources

The decoder, CPU state, semantic helpers, and typed lowering in this directory come from [Biwa at dbc15bb](https://github.com/ASR-Tanyi/Biwa/tree/dbc15bb86e83720f61a0eb0dc0ef5ef8f85cc90e/src/a64), with the original SPDX headers. The source files are copied unchanged. The CMake file retains the decoder table generator and adapts the build targets to this repository.

The decoder tables come with their [own provenance and notice](../../third_party/dynarmic/UPSTREAM.md). The original interpreter, module analysis, and differential tests are candidates for reuse in the next milestones.
