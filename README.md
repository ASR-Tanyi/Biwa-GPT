# Biwa

Biwa is a Nintendo Switch static recompilation framework targeting Windows x64. It translates AArch64 machine code to C ahead of time, then links that code with a shared runtime and a version-specific game port. Ports own their configuration and hooks. The core owns reusable CPU, operating-system, and graphics behavior.

The [architecture](docs/architecture.md) describes the pipeline, port contract, reuse from the original Biwa, and bring-up milestones.

The build driver accepts a local base NSP with an optional update, or a prepared workspace for a matching port. The synthetic frame example exercises the path to a Windows game executable. [Player workflow](docs/player-workflow.md)

## Development downloads

The [dev prerelease](https://github.com/ASR-Tanyi/Biwa-GPT/releases/tag/dev) contains Windows x64 and Linux x64 `.tar.zst` archives for the latest published build from `main`. The archive names identify the source commit. CI runs only on `main`. Each build also keeps its packages in the corresponding [Actions run](https://github.com/ASR-Tanyi/Biwa-GPT/actions/workflows/dev.yml).

Extract the archive for your platform. It contains the Biwa CLI, native build kit, and one first-frame example. From the extracted directory, run the example on Windows with a Vulkan 1.3 driver.

```powershell
.\examples\first-frame\biwa-demo-frame.exe .\examples\first-frame\exefs\main
```

On Linux, the example renders offscreen and prints the sampled pixel colors.

```sh
./examples/first-frame/biwa-demo-frame examples/first-frame/exefs/main --offscreen
```

## Build a game folder

Use the installed kit with CMake 3.28 or newer, Ninja, and native x64 Clang on `PATH`. Use llvm-mingw with its C++23 standard library for the Windows kit. From a source build, `cmake --install build/linux --prefix build/kit` creates a local Linux kit with the same layout.

Build the packaged workspace and launch the resulting Windows executable.

```powershell
.\biwa.exe build --port .\ports\synthetic\frame --workspace .\examples\first-frame --out .\play\frame
.\play\frame\frame.exe
```

On Linux, use `./biwa` and `./play/frame/frame --offscreen`. Run the same build command again after editing the port or updating the SDK. The prepared files in `play/frame/data` travel with the executable. Biwa reuses generated C and native objects in the sibling `play/frame.biwa-build` directory. A successful link replaces the game executable.

Pass `--fastmem` to the built game to use the reserved guest memory window. The flag also works with `--offscreen`. [Memory backend](docs/architecture.md#cpu-loader-and-dispatch)

The prepared workspace supplies a manifest and pinned ExeFS modules. The port supplies the profile and native hooks. [Workspace format](docs/player-workflow.md#prepared-workspaces)

## Build from an NSP

Use a local base NSP and its matching port. Biwa reads the NCA3 headers and verifies the section hashes. It checks the title and ExeFS revision before copying RomFS into the play folder. Supply the local key file on the first import.

```powershell
.\biwa.exe build --port .\ports\example --nsp "D:\Dumps\Example Game.nsp" `
  --keys "D:\Dumps\prod.keys" --out .\play\example
.\play\example\example.exe
```

Add `--update <update.nsp>` to use one update for the same title. Biwa uses the update's ExeFS when present and applies its BKTR RomFS patch over the base. The port must match the effective ExeFS. Use a new output folder when the effective game data changes. Repeat the build with the same archive inputs and output folder to reuse the extraction without opening the key file. [NSP import and iteration](docs/player-workflow.md)

The native `dev` archives include an encrypted synthetic base NSP, its update, and test keys. This command builds the updated frame example.

```powershell
.\biwa.exe build --port .\ports\synthetic\frame --nsp .\examples\first-frame\base.nsp `
  --update .\examples\first-frame\update.nsp --keys .\examples\first-frame\synthetic.keys `
  --out .\play\frame-updated
.\play\frame-updated\frame.exe
```

## Prepare an NSP for port development

`biwa prepare` reads a base NSP and optional update before a port exists. It writes the effective ExeFS modules and RomFS to a workspace. Its `manifest.json` supplies the title ID, module build IDs, and SHA-256 digests for `port.json`.

Use the prepared workspace for repeated builds. The kit includes synthetic archives to try this workflow.

```powershell
.\biwa.exe prepare --nsp .\examples\first-frame\base.nsp `
  --update .\examples\first-frame\update.nsp --keys .\examples\first-frame\synthetic.keys `
  --out .\workspaces\frame-updated
.\biwa.exe build --port .\ports\synthetic\frame --workspace .\workspaces\frame-updated --out .\play\frame-dev
.\play\frame-dev\frame.exe
```

Preparation uses the CLI and local keys. The compiler is only needed for the build. Repeat `prepare` with the same archives to reuse the workspace without reopening the key file. [Prepared workspaces](docs/player-workflow.md#prepared-workspaces)

## Current milestone

The standard libnx probe builds a homebrew NSO with devkitA64 and runs it through the packaged Biwa launcher. It exercises guest relocation, libc memory routines, the default headless app lifecycle and settings IPC through `ExitProcess`. [Run the libnx probe](docs/libnx-probe.md)

Biwa can boot a synthetic NSO at a nonzero guest address and run a small NVN command sequence through the shared Vulkan backend. The frame port pins its NSO revision and binds the NVN bootstrap to a host takeover. Guest code resolves the remaining procedures by name, calls them through guest addresses, and owns object initialization and teardown. [Frame port profile](ports/synthetic/frame/port.json)

| Executable | Configured behavior | Output |
| --- | --- | --- |
| `biwa-demo-frame` | Initialize guest NVN objects, submit two command handles with clears and a draw, present, and finalize | Win32 presentation or offscreen readback of the triangle and background |
| `biwa-demo-boot` | Boot the relocated NSO, call a host import, and report one missed guest function | `ExitProcess x0=42 interpreted=9` |
| `biwa-demo-boot-covered` | Boot with the missed function lifted | `ExitProcess x0=42 interpreted=0` |
| `biwa-demo-nso` | Execute direct and indirect guest calls with a JSON-selected hook | `x0=23` |
| `biwa-demo-plain` | Run the original flat fixture | `x0=42` |
| `biwa-demo-hook` | Change an input to the flat fixture's addition | `x0=122` |
| `biwa-demo-takeover` | Replace the flat fixture's guest function | `x0=7` |

The boot fixture exercises checked AArch64 stack pairs, signed literal loads, register-indexed loads, an exclusive counter increment, and a named import bound to a host callback. The tests replay boot coverage through the lifter, verify that the rebuilt fixture executes without fallback, and check that faulting memory instructions stop at the guest PC without committing writeback. The graphics fixture initializes one device, queue, cached memory pool, vertex buffer, RGBA8 texture, window, and command buffer. Retail bring-up needs the full loader, broader AArch64 lowering, Horizon services, and support for guest shaders and more NVN state.

## Build and test

Use CMake 3.28 or newer, Python 3, and Clang 19 or newer with a C++23 standard library. On first configure, CMake fetches pinned LZ4, Mbed TLS, nlohmann/json, and Vulkan headers. On Windows, put Ninja and the x64 UCRT [llvm-mingw toolchain](https://github.com/mstorsjo/llvm-mingw) on PATH.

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

The lifter takes a profile, a revision name, and one prepared `main` NSO. It emits C for the discovered functions and a dispatch table. If startup is at a known offset after a module header, set `modules.main.entry` in that revision to the aligned hexadecimal offset. Without an override, startup defaults to the beginning of `.text`. The original `biwa lift-words <input.hex> <output.c>` demonstration remains available.

When a revision lists additional NSOs under `modules`, pass `--module <name>` to lift one of them. Its generated program descriptor uses the module name as a suffix. The launcher supplies each companion's NSO path, guest base, and descriptor through `BootOptions::companions`.

The synthetic linked boot runs the companion's `DT_INIT`, two relocated `DT_INIT_ARRAY` functions, and then the main initializer. Main checks the combined result before calling the companion's `biwa_fixture_tick` export. Main allocates the heap with `SetHeapSize` and reads its capacity with `GetInfo`. The companion inspects the heap with `QueryMemory` and opens `set` and `fsp-srv` over TIPC. It reads the configured language and a short language list through `set`. It also opens a CMIF domain `IStorage` object through `fsp-srv`, queries the backing file's size, and reads four bytes at offset `0x44` into the guest stack. The synthetic launcher uses its main NSO as the backing file so the packaged demo needs only the two fixtures. Both modules are compiled in this command, which prints `ExitProcess x0=42 interpreted=0`.

```sh
./build/linux/biwa-demo-boot-covered build/linux/boot-main.nso --peer build/linux/boot-peer.nso
```

A port launcher can set `BootOptions::romfs_image` to a local, raw RomFS image. The guest opens it through `fsp-srv` and reads its contents through `IStorage`.

Inspect a local NSO before configuring a port. The command reports the segment layout and counts of symbols, imports, relocations by AArch64 ABI type, and unwind entries. It also shows initializer metadata when present. With `--analyze`, it also reports entry and function discovery. The first discovered entry is ordered by address.

```sh
./build/linux/biwa inspect-nso /path/to/main.nso --analyze
```

## Run the first-frame fixture

The frame demo opens the Vulkan loader at runtime and requires a Vulkan 1.3 device. The draw pipeline uses Vulkan dynamic rendering. On Windows, the fixture opens a fixed-size window and keeps the frame visible until the window closes.

```powershell
.\build\win\biwa-demo-frame.exe .\build\win\frame-main.nso
```

The offscreen path renders at the guest texture's extent and reads back the center and corner pixels. The fixture draws a triangle from guest vertex data with a built-in position/color shader. It modifies both the clear-color data and the vertex data after recording, then submits two handles in one call. The `frame_readback` test expects center RGBA `224,48,16,255` and corner RGBA `32,128,192,255`. Mesa lavapipe can run it without a GPU.

```sh
./build/linux/biwa-demo-frame build/linux/frame-main.nso --offscreen
```

## Replay boot coverage

Pass an output path to the launcher to save a coverage snapshot from that run. Feed it back to `lift-nso` to add the missed entry. The covered demo built by CMake uses the [expected snapshot](ports/synthetic/boot/coverage.json). The integration test checks that the captured snapshot emits the same C and that the covered demo reaches the same SVC without fallback.

```sh
./build/linux/biwa-demo-boot build/linux/boot-main.nso build/linux/captured-coverage.json
./build/linux/biwa lift-nso ports/synthetic/boot/port.json boot-12 build/linux/boot-main.nso build/linux/replayed.c --coverage build/linux/captured-coverage.json
./build/linux/biwa-demo-boot-covered build/linux/boot-main.nso
```

Keep game inputs and generated game files local. Repository fixtures are synthetic or redistributable homebrew.

[GPL-3.0](LICENSE)
