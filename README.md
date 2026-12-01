# Biwa

Biwa is a Nintendo Switch static recompilation framework targeting Windows x64. It translates AArch64 machine code to C ahead of time, then links that code with a shared runtime and a version-specific game port. Ports own their configuration and hooks. The core owns reusable CPU, operating-system, and graphics behavior.

The [architecture](docs/architecture.md) describes the pipeline, port contract, reuse from the original Biwa, and bring-up milestones.

## Current milestone

Biwa lifts a synthetic NSO through the original project's NSO/MOD0 reader and control-flow analysis. The build checks the [port profile](ports/synthetic/nso/port.json) against the module's build ID and SHA-256. The generated C and the port's callbacks link into `biwa-demo-nso`.

| Executable | Configured behavior | Output |
| --- | --- | --- |
| `biwa-demo-nso` | Execute direct and indirect guest calls with a JSON-selected hook | `x0=23` |
| `biwa-demo-plain` | Run the original flat fixture | `x0=42` |
| `biwa-demo-hook` | Change an input to the flat fixture's addition | `x0=122` |
| `biwa-demo-takeover` | Replace the flat fixture's guest function | `x0=7` |

The NSO tests compare the compiled guest state against Biwa's interpreter and cover a JSON-selected takeover, direct and indirect calls, bad transfer targets, and revision mismatches. The next milestone adds checked guest memory, loader relocation, and headless homebrew boot.

## Build and test

Use CMake 3.28 or newer, Python 3, and Clang with a C++23 standard library. On first configure, CMake fetches pinned LZ4, Mbed TLS, and nlohmann/json releases. On Windows, put Ninja and the x64 UCRT [llvm-mingw toolchain](https://github.com/mstorsjo/llvm-mingw) on PATH.

```powershell
cmake -S . -B build/win -G Ninja -DCMAKE_C_COMPILER=x86_64-w64-mingw32-clang -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-clang++
cmake --build build/win
ctest --test-dir build/win --output-on-failure
.\build\win\biwa-demo-nso.exe
```

For Linux x64 development and tests:

```sh
cmake -S . -B build/linux -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build/linux
ctest --test-dir build/linux --output-on-failure
./build/linux/biwa-demo-nso
```

To cross-build from Linux, build the Linux tree first and put the Linux-hosted llvm-mingw toolchain on PATH. Configure a separate tree with `CMAKE_SYSTEM_NAME=Windows`, `CMAKE_SYSTEM_PROCESSOR=AMD64`, the Windows compiler names from above, and `BIWA_HOST_LIFTER` set to the absolute path of the Linux `biwa` executable. CMake can run the cross-built tests if you set `CMAKE_CROSSCOMPILING_EMULATOR` to a Windows executable runner.

To regenerate the NSO fixture's C after building on Linux:

```sh
./build/linux/biwa lift-nso ports/synthetic/nso/port.json fixture-1 build/linux/synthetic-main.nso build/linux/synthetic-module.c
```

The lifter takes a profile, a revision name, and one prepared `main` NSO. It emits C for the discovered functions and a dispatch table. The original `biwa lift-words <input.hex> <output.c>` demonstration remains available.

Keep game inputs and generated game files local. Repository fixtures are synthetic or redistributable homebrew.

[GPL-3.0](LICENSE)
