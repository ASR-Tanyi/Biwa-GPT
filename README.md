# Biwa

Biwa is a Nintendo Switch static recompilation framework targeting Windows x64. It translates AArch64 machine code to C ahead of time, then links that code with a shared runtime and a version-specific game port. Ports own their configuration and hooks. The core owns reusable CPU, operating-system, and graphics behavior.

The [architecture](docs/architecture.md) describes the pipeline, port contract, reuse from the original Biwa, and bring-up milestones.

## Current milestone

Biwa compiles one synthetic AArch64 function made up of move-wide and add/subtract immediate instructions, ending in `RET X30`. Each of the three [example configurations](ports/synthetic) links the same generated C and runtime.

| Executable | Configured behavior | Output |
| --- | --- | --- |
| `biwa-demo-plain` | Run the original instructions | `x0=42` |
| `biwa-demo-hook` | Set `x0` just before the addition | `x0=122` |
| `biwa-demo-takeover` | Replace the whole guest function | `x0=7` |

The next milestone adds NSO loading, control-flow analysis, and JSON port profiles. Retail game support also depends on the guest loader, Horizon services, and the Windows backends.

## Build and test

Use CMake 3.28 or newer and Clang with a C++23 standard library. On Windows, put Ninja and the x64 UCRT [llvm-mingw toolchain](https://github.com/mstorsjo/llvm-mingw) on PATH.

```powershell
cmake -S . -B build/win -G Ninja -DCMAKE_C_COMPILER=x86_64-w64-mingw32-clang -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-clang++
cmake --build build/win
ctest --test-dir build/win --output-on-failure
.\build\win\biwa-demo-hook.exe
```

For Linux x64 development and tests:

```sh
cmake -S . -B build/linux -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build/linux
ctest --test-dir build/linux --output-on-failure
./build/linux/biwa-demo-hook
```

To cross-build from Linux, build the Linux tree first and put the Linux-hosted llvm-mingw toolchain on PATH. Configure a separate tree with `CMAKE_SYSTEM_NAME=Windows`, `CMAKE_SYSTEM_PROCESSOR=AMD64`, the Windows compiler names from above, and `BIWA_HOST_LIFTER` set to the absolute path of the Linux `biwa` executable. CMake can run the cross-built tests if you set `CMAKE_CROSSCOMPILING_EMULATOR` to a Windows executable runner.

The build calls `biwa lift-words ports/synthetic/function.hex build/linux/synthetic.c` in the Linux example. The input is whitespace-separated eight-digit instruction words. The command prints a content fingerprint that the compiled port descriptor uses to identify the fixture revision.

Keep game inputs and generated game files local. Repository fixtures are synthetic or redistributable homebrew.

[GPL-3.0](LICENSE)
