# Biwa

Biwa is a Nintendo Switch static recompilation framework targeting Windows x64. It translates AArch64 machine code to C ahead of time, then links that code with a shared runtime and a version-specific game port. Ports own their configuration and hooks. The core owns reusable CPU, operating-system, and graphics behavior.

The [architecture](docs/architecture.md) describes the pipeline, port contract, reuse from the original Biwa, and bring-up milestones.

## Current milestone

Biwa can boot a synthetic NSO at a nonzero guest address. It maps the module and stack with guest permissions, applies relative relocations, and executes compiled code with checked interpreter fallback. The build and loader verify the NSO against the build ID and SHA-256 in the [boot port profile](ports/synthetic/boot/port.json).

| Executable | Configured behavior | Output |
| --- | --- | --- |
| `biwa-demo-boot` | Boot the relocated NSO and report one missed guest function | `ExitProcess x0=42 interpreted=3` |
| `biwa-demo-boot-covered` | Boot with the missed function lifted | `ExitProcess x0=42 interpreted=0` |
| `biwa-demo-nso` | Execute direct and indirect guest calls with a JSON-selected hook | `x0=23` |
| `biwa-demo-plain` | Run the original flat fixture | `x0=42` |
| `biwa-demo-hook` | Change an input to the flat fixture's addition | `x0=122` |
| `biwa-demo-takeover` | Replace the flat fixture's guest function | `x0=7` |

The tests replay a boot coverage snapshot through the lifter, verify that the rebuilt fixture executes without fallback, and check that invalid memory accesses stop at the guest PC. Retail title bring-up still needs the full loader, Horizon services, and Windows backends.

## Build and test

Use CMake 3.28 or newer, Python 3, and Clang with a C++23 standard library. On first configure, CMake fetches pinned LZ4, Mbed TLS, and nlohmann/json releases. On Windows, put Ninja and the x64 UCRT [llvm-mingw toolchain](https://github.com/mstorsjo/llvm-mingw) on PATH.

```powershell
cmake -S . -B build/win -G Ninja -DCMAKE_C_COMPILER=x86_64-w64-mingw32-clang -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-clang++
cmake --build build/win
ctest --test-dir build/win --output-on-failure
.\build\win\biwa-demo-boot.exe .\build\win\boot-main.nso
```

For Linux x64 development and tests:

```sh
cmake -S . -B build/linux -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build/linux
ctest --test-dir build/linux --output-on-failure
./build/linux/biwa-demo-boot build/linux/boot-main.nso
```

To cross-build from Linux, build the Linux tree first and put the Linux-hosted llvm-mingw toolchain on PATH. Configure a separate tree with `CMAKE_SYSTEM_NAME=Windows`, `CMAKE_SYSTEM_PROCESSOR=AMD64`, the Windows compiler names from above, and `BIWA_HOST_LIFTER` set to the absolute path of the Linux `biwa` executable. CMake can run the cross-built tests if you set `CMAKE_CROSSCOMPILING_EMULATOR` to a Windows executable runner.

To regenerate the NSO fixture's C after building on Linux:

```sh
./build/linux/biwa lift-nso ports/synthetic/nso/port.json fixture-1 build/linux/synthetic-main.nso build/linux/synthetic-module.c
```

The lifter takes a profile, a revision name, and one prepared `main` NSO. It emits C for the discovered functions and a dispatch table. The original `biwa lift-words <input.hex> <output.c>` demonstration remains available.

## Replay boot coverage

Pass an output path to the launcher to save a coverage snapshot from that run. Feed it back to `lift-nso` to add the missed entry. The covered demo built by CMake uses the [expected snapshot](ports/synthetic/boot/coverage.json). The integration test checks that the captured snapshot emits the same C and that the covered demo reaches the same SVC without fallback.

```sh
./build/linux/biwa-demo-boot build/linux/boot-main.nso build/linux/captured-coverage.json
./build/linux/biwa lift-nso ports/synthetic/boot/port.json boot-1 build/linux/boot-main.nso build/linux/replayed.c --coverage build/linux/captured-coverage.json
./build/linux/biwa-demo-boot-covered build/linux/boot-main.nso
```

Keep game inputs and generated game files local. Repository fixtures are synthetic or redistributable homebrew.

[GPL-3.0](LICENSE)
