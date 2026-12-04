# Standard libnx startup probe

The probe builds an AArch64 ELF with devkitA64 and libnx, converts it with `elf2nso`, and runs it through the standard Biwa build and launcher. It uses the stock libnx CRT, libc, app initialization and teardown. At `main` it checks the constructor count, process and thread identity, RELRO permissions, the system clock, and the `en-US` settings response. It allocates a buffer on the guest heap and verifies every byte written by newlib's `memset` and `memcpy`. It reports the result through `OutputDebugString` and returns through libnx to `ExitProcess`. [libnx startup](https://github.com/switchbrew/libnx/blob/v4.12.0/nx/source/runtime/init.c)

## Build on Linux

Install the devkitPro Switch development packages and set `DEVKITPRO` to their install directory. The tested versions are devkitA64 GCC 15.2.0, libnx 4.12.0, and switch-tools 1.13.1. Use the native Biwa kit, Python 3, CMake, Ninja, and Clang. From the extracted kit, run these commands. [devkitPro Switch development guide](https://switchbrew.org/wiki/Setting_up_Development_Environment)

```sh
python3 ports/homebrew/libnx-probe/prepare.py probe
./biwa build --port probe/libnx-probe --workspace probe/workspace --out probe/play
./probe/play/libnx-probe --offscreen
```

The success marker goes to standard error and the exit report goes to standard output.

```text
Biwa standard libnx probe passed
ExitProcess frames=0
```

The generator pins the NSO's build ID and SHA-256 in the port profile and workspace manifest. It leaves matching generated files in place. Repeat the build with the same inputs to reuse prepared game data and native objects. Use a fresh output folder when replacing the earlier kernel probe or changing the guest toolchain. For a Windows run, copy the generated `probe/libnx-probe` and `probe/workspace` folders into the Windows kit and run the following commands.

```powershell
.\biwa.exe build --port .\probe\libnx-probe --workspace .\probe\workspace --out .\probe\play
.\probe\play\libnx-probe.exe --offscreen
```

## C++ exceptions and longjmp

Generate the C++ probe into a fresh workspace. It checks destructor execution and a typed catch beyond two ordinary call frames. A second loop checks `setjmp` and `longjmp` across two frames. Each loop runs 256 times, and a port hook checks that the host stack address stays fixed at the corresponding checkpoint.

```sh
python3 ports/homebrew/libnx-probe/prepare.py probe-unwind --unwind
./biwa build --port probe-unwind/libnx-unwind --workspace probe-unwind/workspace --out probe-unwind/play
./probe-unwind/play/libnx-unwind --offscreen
```

The expected output includes `Biwa libnx throw loop passed`, `Biwa libnx unwind probe passed`, and `ExitProcess frames=0`. The Windows kit can build the same workspace and port. Run `libnx-unwind.exe --offscreen` in Windows or under 64-bit Wine. The synthetic NSO test also propagates a host C++ exception through generated C and checks for PE unwind entries on Windows.

## Threads

```sh
python3 ports/homebrew/libnx-probe/prepare.py probe-threads --threads
./biwa build --port probe-threads/libnx-threads --workspace probe-threads/workspace --out probe-threads/play
./probe-threads/play/libnx-threads --offscreen
./probe-threads/play/libnx-threads --offscreen --fastmem
```

The probe checks that an ordinary same-value store by a worker invalidates the main thread's `LDXR` reservation. Four workers then contend on a mutex using `LDAXR` and `STLXR`, exercise kernel handoff and simultaneous exclusive increments, and check guest priority and FIFO order. Condition waits cover one signal, broadcasts with counts of `-1` and `0`, the guest waiter hint, raw timeouts with the mutex released, and relocking through stock libnx. Worker IDs, TLRs, and joins are checked before the guest sends the `fsp-srv` HIPC X descriptor request.

Both runs should print `Biwa libnx threads probe passed` and `ExitProcess frames=0`. CI runs them on Windows and Linux, including a Linux ThreadSanitizer build. The separate `threads_checked` and `threads_fastmem` tests cover guest progress during blocked host output and zero and positive raw timeouts. [Guest thread runtime](architecture.md#guest-threads)

## Startup scope

The guest selects `AppletType_None` and a single filesystem session. Libnx's default app lifecycle opens SM, time and filesystem sessions. The headless time implementation supplies host POSIX time and a monotonic 19.2 MHz counter. Libnx continues with its own defaults when optional firmware, timezone or SD-card requests fail.

The generated profile gives the guest CRT ownership of relative relocations and initializers. It passes a bootstrap thread handle in X1 and runs the original NSO bytes. The module opts into checked fallback for instructions that Biwa cannot yet lower. Execution reports the guest PC if an unported path is reached.

## Application window

```sh
python3 ports/homebrew/libnx-probe/prepare.py probe-window-startup --window-startup
./biwa build --port probe-window-startup/libnx-window-startup --workspace probe-window-startup/workspace --out probe-window-startup/play
./probe-window-startup/play/libnx-window-startup --offscreen
```

The startup probe uses `AppletType_Application` and opens APM, the applet proxy, HID, the default VI display, and its Binder buffer producer through stock libnx initialization. At `main` it validates the default window and polls the applet event. Development CI checks for `Biwa libnx window-startup probe passed` and `ExitProcess frames=0` on both hosts.

The framebuffer variant uses the same startup and then requests `nvdrv` to set up a double-buffered checkerboard.

```sh
python3 ports/homebrew/libnx-probe/prepare.py probe-window --window
./biwa build --port probe-window/libnx-window --workspace probe-window/workspace --out probe-window/play
./probe-window/play/libnx-window --offscreen
```

With the current runtime, it reports `Biwa libnx framebuffer needs nvdrv` and exits with `frames=0`. Use the synthetic NVN port to test Vulkan frame presentation. [Graphics boundary](architecture.md#graphics-boundary)
