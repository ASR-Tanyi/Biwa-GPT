# libnx kernel probe

The probe builds an AArch64 ELF with devkitA64 and libnx, converts it with `elf2nso`, and runs it through the standard Biwa build and launcher. It uses the libnx CRT and SVC stubs. The probe checks the process ID, allocates and queries a 2 MiB heap, and writes and reads a guest word. It returns through the relocated CRT exit address, prints the result with `OutputDebugString`, and issues `ExitProcess`. [libnx](https://github.com/switchbrew/libnx)

## Build on Linux

Install the devkitPro Switch development packages and set `DEVKITPRO` to their install directory. The tested versions are devkitA64 GCC 15.2.0, libnx 4.12.0, and switch-tools 1.13.1. Use the native Biwa kit, Python 3, CMake, Ninja, and Clang. From the extracted kit, run these commands. [devkitPro Switch development guide](https://switchbrew.org/wiki/Setting_up_Development_Environment)

```sh
python3 ports/homebrew/libnx-probe/prepare.py probe
./biwa build --port probe/libnx-probe --workspace probe/workspace --out probe/play
./probe/play/libnx-probe --offscreen
```

The success marker goes to standard error and the exit report goes to standard output.

```text
Biwa libnx kernel probe passed
ExitProcess frames=0
```

The generator pins the NSO's build ID and SHA-256 in the port profile and workspace manifest. It leaves matching generated files in place. Repeat the build with the same inputs to reuse prepared game data and native objects. Use a fresh output folder if the toolchain produces a different NSO. For a Windows run, copy the generated `probe/libnx-probe` and `probe/workspace` folders into the Windows kit and run the following commands.

```powershell
.\biwa.exe build --port .\probe\libnx-probe --workspace .\probe\workspace --out .\probe\play
.\probe\play\libnx-probe.exe --offscreen
```

## Startup scope

The probe supplies a minimal `__libnx_init`, a scalar `memset`, and an `exit` routine. The generated profile skips main initializer scheduling and patches the exact first word of `__nx_dynamic` to `RET`. Biwa applies the guest relocations and zeroes the writable image before handing control to the CRT.

A separate settings experiment uses standard libnx application startup and calls `setGetSystemLanguage`. Its executed startup trace reaches `memset`, passes `BTI c`, and stops on `DUP V0.16B, W1`. That observed path provides the next target for SIMD lowering.
