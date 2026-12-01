# AArch64 sources

The decoder, CPU state, semantic helpers, typed lowering, and interpreter in this directory come from [Biwa at dbc15bb](https://github.com/ASR-Tanyi/Biwa/tree/dbc15bb86e83720f61a0eb0dc0ef5ef8f85cc90e/src/a64), with the original SPDX headers. The interpreter and semantic helpers retain their upstream implementation. Biwa's local changes share the headless instruction whitelist and let the C writer emit relocatable PC-relative values. The CMake file adapts the original decoder-table generator and build targets.

The decoder tables come with their [own provenance and notice](../../third_party/dynarmic/UPSTREAM.md). The original Unicorn differential tests are candidates for reuse as instruction coverage grows.
