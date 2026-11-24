# Self-Contained Build and Embedded QuickJS-ng Sandbox

Status: superseded by [ADR-0014](./0014-zero-legacy-coding-engine-architecture.md)

To guarantee zero-friction clone-and-build on any Linux host without `vcpkg`, `Boost`, `OpenSSL`, `ICU`, or `WasmEdge`, Pike relies only on a C++23 toolchain and system `libcurl`, fetching header/source libraries (`abseil-cpp`, `glaze`, `doctest`, and single-file `utf8proc`/`md4c`) directly via CMake `FetchContent`. The Codemode execution sandbox embeds `QuickJS-ng` directly in C with strict memory limits and interrupt deadlines instead of running QuickJS inside a `WasmEdge` VM, eliminating multi-gigabyte dependency trees and Wasm serialization overhead.
