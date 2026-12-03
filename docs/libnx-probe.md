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
```

The probe starts a guest worker on a supplied stack, waits for preemption in an atomic load loop, and checks mutex handoff, condition signaling, timeout, thread-local memory and join. It also sends a libnx `fsp-srv` content-path request with an HIPC X descriptor. The expected output includes `Biwa libnx threads probe passed` and `ExitProcess frames=0`. Development CI runs the unwind and thread probes on both hosts.

## Startup scope

The guest selects `AppletType_None` and a single filesystem session. Libnx's default app lifecycle opens SM, time and filesystem sessions. The headless time implementation supplies host POSIX time and a monotonic 19.2 MHz counter. Libnx continues with its own defaults when optional firmware, timezone or SD-card requests fail.

The generated profile gives the guest CRT ownership of relative relocations and initializers. It passes a bootstrap thread handle in X1 and runs the original NSO bytes. The module opts into checked fallback for instructions that Biwa cannot yet lower. Execution reports the guest PC if an unported path is reached.

## Application framebuffer

```sh
python3 ports/homebrew/libnx-probe/prepare.py probe-window --window
./biwa build --port probe-window/libnx-window --workspace probe-window/workspace --out probe-window/play
./probe-window/play/libnx-window --offscreen
```

The application probe selects `AppletType_Application` and draws an animated checkerboard into a double-buffered libnx framebuffer. Stock initialization opens APM, the applet proxy, HID, the default VI display, and its Binder buffer producer. The probe reaches `main` and checks that the default window is valid. It currently reports `Biwa libnx framebuffer needs nvdrv` and returns through libnx to `ExitProcess`. The presentation marker is `Biwa libnx presented a frame`.

Development CI uses `--window-startup` to check the stock application initialization and window teardown on both hosts. That variant exits after validating the default window and polling the applet event.
