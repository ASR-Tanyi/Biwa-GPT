# From a dumped NSP to a game window

The player builds a supported title once with `biwa.exe`, then launches the resulting game executable each time they play. A port pairs the title's supported revisions with its analysis hints, hooks, and build inputs. Biwa supplies the extractor, recompiler, loader, runtime, and platform backends shared by ports.

## Player workflow on Windows x64

The player needs a matching port, a local base NSP dump, and local keys for the first import. Pass a local update NSP with `--update` when the port targets that revision. The Biwa build kit supplies the CLI, matching runtime libraries and headers, and a build template. It uses llvm-mingw, CMake, and Ninja from `PATH`. Playing requires a Vulkan 1.3-capable Windows graphics driver.

For a port named `example`, build the base NSP and launch the resulting executable.

```powershell
.\biwa.exe build --port .\ports\example --nsp "D:\Dumps\Example Game.nsp" `
  --keys "D:\Dumps\prod.keys" --out .\play\example
.\play\example\example.exe
```

Launch `example.exe` from File Explorer or a shortcut after the build. The launcher locates its data relative to its own executable path. The dump, keys, compiler, and `biwa.exe` are setup inputs. Use a new play folder when switching to a different supported revision.

| Output under `play/example` | Purpose |
| --- | --- |
| `example.exe` | Windows x64 launcher with the generated game code, port hooks, and shared Biwa runtime linked into it. |
| `data/manifest.json` | Prepared title and revision identity, module layout, and content digests. |
| `data/exefs/` | The pinned NSOs that the loader maps and relocates, including their original data segments. |
| `data/romfs.bin` | Raw read-only game data, when present, opened through the runtime's filesystem service. |

Generated C, object files, and build logs live in a local build directory. The launcher stores player settings, logs, and eventually saves in a per-title directory under `%LOCALAPPDATA%\Biwa`. Rebuilding the title preserves that directory.

## What the build command does

| Stage | Behavior |
| --- | --- |
| Identify the title | Read the content metadata and check the base title against the selected port. Check that the update belongs to that base. Match the effective ExeFS using the port's expected module names, build IDs, and SHA-256 digests. |
| Prepare local input | Reuse the original Biwa extractor to verify and prepare the effective ExeFS modules and raw RomFS. Write a versioned manifest that records their identities. Keep keys in the extraction step and omit their values from logs and output. |
| Lift and link | Feed each configured module and its revision into the existing lifter. Compile the generated C and the port's hooks. Link them with the Biwa runtime and Windows backends into the single game executable. |
| Finish the play folder | Keep prepared data and build intermediates across iterations. Publish the game executable after linking succeeds. |

The NSP path accepts one base application and an optional update. It selects the primary program NCA from each archive. The update supplies each filesystem it contains, and the base supplies any remaining filesystem. For BKTR sections, Biwa resolves the ranges from both archives and verifies the resulting data against the update's section hashes. The builder writes one effective ExeFS and optional RomFS into the staged play folder. DLC import is a future milestone.

## Prepared workspaces

Run `biwa prepare --nsp <base.nsp> [--update <update.nsp>] [--keys <file>] --out <workspace>` to extract the effective ExeFS and RomFS without a port or compiler. Use the title and module identities in the resulting manifest to draft a port profile. Build from that workspace while iterating on the port, or use its extracted modules with `biwa inspect-nso`.

Biwa publishes the workspace after extraction succeeds. Repeating the same command with unchanged archives and workspace data skips extraction and the key file. Use a different workspace output when the effective modules or RomFS change.

For an already extracted directory, run `biwa prepare --exefs <directory> [--romfs <file>] --out <workspace>`. Biwa reads the title ID from `main.npdm` and records the NSO build IDs and SHA-256 digests. Supply a raw RomFS image of the matching revision when testing game data access. Repeating the same command reuses the verified prepared files.

The implemented `biwa build --port <port> --workspace <workspace> --out <play-folder>` uses the installed kit and the same launcher on Windows and Linux. The workspace directory holds `manifest.json`, `exefs/main`, any named companions under `exefs/`, and `romfs.bin` when declared. The manifest contains the following fields.

| Field | Value |
| --- | --- |
| `schema_version` | `1` |
| `title_id` | A string of 16 hexadecimal digits. |
| `modules` | An object keyed by module name. Each module supplies 64-digit hexadecimal `build_id` and `sha256` strings. `main` loads first, then companions in manifest order. |
| `revision` | Optional input revision name to resolve ambiguity. The play folder records the selected revision. |
| `romfs` | Optional object with a byte `size` and hexadecimal `sha256` for `romfs.bin`. Biwa hashes the image while copying it. The launcher verifies the installed size at startup. |

The port directory has a lowercase executable name and contains `port.json` and `port.cpp`. The profile supplies supported module identities and hook bindings. `port.cpp` defines the hooks and frame pipeline. The kit uses its own headers and static libraries to build the game with CMake and Ninja.

## Iterate on a port

Use the same `--nsp` or `--workspace` and `--out` for repeated builds of a title revision. The play folder contains the executable and its prepared data. Its sibling `<play-folder>.biwa-build` holds generated C, native objects, and validation records. Distribute or move the play folder as a unit.

| Edit | Work on the next build |
| --- | --- |
| Repeat with the same inputs | Reuse the prepared files and lifted modules. Ninja has no compilation or linking work. |
| Change a hook or an included shader header | Recompile the affected native source and relink. |
| Rebuild and install an SDK runtime library at the same kit path | Relink against the updated library. This covers changes to shaders compiled into the graphics library. |
| Change a module's analysis hints or hook bindings | Re-lift that module and compile its C if the generated output changes. |
| Change a revision's runtime settings | Recompile the launcher settings and relink using the generated guest code already on disk. |
| Select a different prepared revision or RomFS image | Build into a new play folder for that data. |

Biwa hashes data as it copies it for the first build. Later builds use file identity, size, and timestamps to reuse the verification records, and hash a file again if those properties change. A failed first compile keeps the verified data and intermediates for retry. A failed rebuild preserves the last playable executable. On Windows, close the running game to replace its executable.

The native build compiles the lifted bodies in fixed 128 KiB guest-address buckets. Each module has a separate C dispatch descriptor. Smaller buckets limit the C compiled by each Ninja job. Regeneration keeps byte-identical chunks in place. After a successful native build, Biwa removes generated chunk sources that are absent from the active source list. The standalone `lift-nso` command emits a single C file.

The extraction record tracks the base and optional update archives. An unchanged input set reuses the staged or published extraction and skips the key file. If an archive changes, Biwa checks the effective module pins and RomFS digest again. It reuses the prepared files when both match the existing play folder.

## How the game reaches the monitor

1. The game executable opens its manifest, checks that the title and revision match the compiled port, and verifies and maps the pinned NSOs. If the manifest lists a RomFS image, the launcher passes it through `BootOptions::romfs_image`.
2. The loader applies relocations, runs the module initializers, and transfers to the guest entry. Generated code handles lifted blocks. The interpreter handles supported instructions at valid guest targets the build did not cover. Horizon services provide the process environment.
3. The game creates its graphics objects and submits work through NVN. The shared NVN backend translates that work to Vulkan and presents the guest's frame through the Win32 window. On Windows the game opens a resizable 1280 × 720 window before guest boot. Use `--offscreen` for a run with neutral input and no host frame limiter.

Pass `--dump-frames <directory>` to save changed non-black presentations as numbered PPM images in windowed or offscreen mode. Filenames use the presentation number, so gaps indicate skipped black or repeated frames. Use a separate directory per run when comparing Checked and Fastmem. PPM files contain full-resolution RGB pixels and are uncompressed.

The launcher prints the guest module and offset, available symbol, and guest frame-pointer backtrace for unhandled SVCs, IPC issues, and NVN failures. `--trace <file>` records JSON Lines with first execution in each module, SVC and IPC requests and results, NVN calls, and terminal faults. It records RomFS read offsets and lengths. `--strict-ipc` stops at the first unknown service, unknown command, unsupported HIPC layout, or missing or unreadable RomFS data. The default lets the guest handle IPC errors.

### Window controls on Windows

The window samples the keyboard and first connected XInput controller together at each guest presentation. Gamepad face buttons follow physical position, so the right button (Xbox B) sends Switch A.

| Switch control | Keyboard |
| --- | --- |
| Left stick | W A S D |
| Right stick | Numeric keypad 8 4 2 6 with Num Lock on |
| D-pad | Arrow keys |
| A, B, X, Y | K, J, I, U |
| L, R, ZL, ZR | Q, E, Z, C |
| Left and right stick clicks | F, H |
| Plus, Minus | Enter, Backspace |

Keyboard stick directions above are listed in up, left, down, right order. Home, Capture, motion and physical rumble are unmapped. XInput uses per-axis inner deadzones of 7849 for the left stick and 8689 for the right. The remaining travel maps to ±32767 with positive Y up. A trigger becomes a digital press above 30. The first connected pad and keyboard can be used together.

Pass `--controls controls.txt` to override selected defaults. Write one case-sensitive control and value per line. Blank lines and comments beginning with `#` are allowed. Each control can appear once.

```text
A Space
B J
Plus Enter
LUp W
RDown VK98
LeftDeadzone 6000
RightDeadzone 9000
```

Buttons use the same names as input scripts. Stick controls are `LLeft`, `LRight`, `LUp`, `LDown` and the corresponding `RLeft`, `RRight`, `RUp`, `RDown`. Choose an uppercase letter, digit, `Enter`, `Backspace`, `Space`, `Tab`, `Left`, `Up`, `Right`, `Down`, or a decimal Windows virtual key such as `VK98` (numpad 2). `None` disables a keyboard binding. Deadzones range from 0 through 32766. Scripted input still overrides physical controls.

The Win32 message loop clears held keys on focus loss. Losing focus or minimizing sends neutral input at the next presentation. Short presses between frames can be missed. Closing the window signals the runtime to stop, wakes parked guest threads and waits for running host operations to finish. Only saves committed by the guest persist with a normal save directory.

#### Windows hardware check

Use the Windows x64 dev kit, a Vulkan 1.3 driver, CMake 3.28 or later, Ninja and the x64 UCRT llvm-mingw tools on `PATH`. Rebuild the play folder with this kit so the executable links the new runtime. For the pinned ExeFS and matching raw RomFS, run from the extracted kit directory in PowerShell. Change the local input paths as needed.

```powershell
.\biwa.exe prepare --exefs "D:\Dumps\EOW\ExeFS" --out .\eow-input
.\biwa.exe build --port .\ports\retail\echoes-of-wisdom --workspace .\eow-input --out .\eow-play
.\eow-play\echoes-of-wisdom.exe --stats --strict-ipc --ephemeral-save --romfs "D:\Dumps\EOW\romfs.bin" 2> .\checked.log
.\eow-play\echoes-of-wisdom.exe --fastmem --stats --strict-ipc --ephemeral-save --romfs "D:\Dumps\EOW\romfs.bin" 2> .\fastmem.log
```

`--stats` writes a line after each second of presentations and a whole-run summary at exit. FPS and nearest-rank P99 use host time between completed guest presents, including pacing and optional readback. The first present has no interval. Passes count Vulkan dynamic rendering scopes and barriers count pipeline barrier commands. Pipeline time is cumulative CPU time inside Vulkan graphics and compute pipeline creation calls.

`depth_reads` counts passes that sample their depth attachment in place. `depth_copies` and `color_copies` count pre-draw snapshots. `reused_reads` counts image reads already covered by the previous synchronization scope. `merged_barriers` counts NVN barriers removed between compatible draws. Use a run without frame dumps to measure interactive performance.

With `--stats`, 30 seconds without a completed guest present triggers a thread report on stderr. Use `--progress-timeout <seconds>` with a positive integer to set another interval or enable reporting independently. The report lists runnable guests, timers, wait handles, condition keys, mutex owners and guest call sites for parked threads. Reporting repeats while the frame count is unchanged. It does not reset signals or end the run. A long shader compile, instrumentation or an intentional pause can also trigger it.

The WASAPI summary counts endpoint event callbacks, the longest gap between callbacks, 5 ms blocks submitted, and blocks dropped when the host queue filled. An underrun is an observed empty endpoint after a successful refill. Repeated empty callbacks count once until the next refill. This estimate can miss short gaps. Offscreen runs report `bypassed`.

1. Run Checked first and close it before starting Fastmem. The window title updates once per second with the number of Vulkan presents accepted per second, their mean interval in milliseconds, the last active input source and the memory mode. The default interval uses FIFO VSync with a 60 Hz target. Guest intervals 2 through 5 pace against multiples of the 60 Hz period. Interval 0 disables software pacing and requests immediate presentation, falling back to mailbox or FIFO when required by the display. Offscreen runs do not wait for a display interval. The title cannot measure physical scanout or GPU execution time.
2. Check the upright room and doorway colors. Resize wider and taller than 16:9. Expect centered black bars, no stretching or gamma shifts. Minimize, restore and try a second monitor or refresh rate.
3. Try the keyboard, both sticks, triggers, and gamepad reconnect. Hold W, Alt+Tab, release it outside the game and switch back. Verify that movement stops. Try closing during loading.
4. The commands use disposable saves. For a persistence test replace `--ephemeral-save` with `--save-dir .\eow-test-save` on both runs and reopen after a guest save completes. Use an isolated directory.
5. Report the kit commit, GPU, driver, resolution, refresh rate, controller, title readings, last action and corresponding log. For a reproducible stop, add `--trace .\eow-stop.jsonl` before the stderr redirection. Detailed tracing can be large and affect timing. Keep game data, keys and saves private.

### Audio output

On Windows, a windowed launch uses the default WASAPI render endpoint. A missing endpoint leaves the game running silently. `--offscreen` bypasses the device. Add `--dump-audio <new.wav>` to either mode to write the same 48 kHz stereo PCM16 mix. Choose a new file for each run. The WAV follows elapsed playback time, including loading and pauses. A slow headless replay can produce a long recording. Allow about 11 MiB per minute and keep captures outside the repository.

```sh
./eow-play/echoes-of-wisdom --offscreen --strict-ipc --romfs /path/to/romfs.bin --save-dir ./save-copy --dump-audio ./movie.wav --frame-limit 245
```

For a saved reload, add the input script and extend the limit through gameplay. Check the movie and room intervals separately. The final audio summary counts frames from `audout:u` specifically. Renderer voices can be audible even when that count is zero. Run `ctest --test-dir build -R '^(audio_renderer|boot_ipc)$' --output-on-failure` for synthetic decoding, mixing, buffer event and shutdown checks.

### Echoes of Wisdom bring-up

The kit includes a bring-up port for the five ExeFS modules at EOWAnalysis revision `77a53f5`. The profile pins their contents and starts the title's own `rtld`. It lifts the loader and selected startup paths in the main program and SDK. The remaining guest code uses checked interpretation. [EOWAnalysis ExeFS](https://github.com/ASR-Tanyi/EOWAnalysis/tree/77a53f5357421108be7fad7112355db1a5f936f5/ExeFS)

Run from the kit directory on Linux. PowerShell uses `./biwa.exe` and `./eow-play/echoes-of-wisdom.exe`.

```bash
./biwa prepare --exefs /path/to/EOWAnalysis/ExeFS --out eow-input
./biwa build --port ports/retail/echoes-of-wisdom --workspace eow-input --out eow-play
./eow-play/echoes-of-wisdom --offscreen --strict-ipc --trace eow-boot.jsonl
```

With these inputs the retail program reaches `nnMain` and requests its RomFS at `fsp-srv` command `200`. The port enables SDK virtual memory and sets the pinned `nninitStartup` heap request to 768 MiB. `GetInfo` reports a 2.5 GiB heap region. `SetHeapSize` and committed SDK alias pages share that backing budget, which includes room for the 257 MiB `/region_common/effect/Common.ptcl` allocation.

With a startup capture covering the RomFS metadata and vibration data reads, the game opens the preselected local user, initializes Npad, and opens its managed display layer through `vi:m`. The port redirects `nvnBootstrapLoader` to Biwa after the SDK records its guest graphics workspace. With the shader directory captured, the replay initializes the display textures, clears and blits a 1280×720 R11G11B10 float target, and submits an indexed draw using the title's translated vertex and fragment shaders. It presents three black startup images, uploads a 32×32×32 RGBA8 texture, initializes its fonts, and starts its REV15 headless audio renderer. With the shader-directory capture alone, boot stops at the first read of `/region_common/audio/edward.bfsar`. The archive is about 766 MiB. Use a live RomFS capture to record the ranges the game actually reads.

For a complete local RomFS, run from the kit directory with a disposable save and a writable temporary directory.

```bash
./eow-play/echoes-of-wisdom --fastmem --offscreen --strict-ipc --ephemeral-save \
  --romfs /path/to/romfs.bin --trace eow-boot.jsonl --dump-frames eow-frames
```

Omit `--fastmem` for Checked mode. Use separate dump directories and trace paths when comparing runs. Frame dumps can consume several gigabytes during loading. Omit `--dump-frames` to skip readback to disk.

For a graphics translation error, the SHA-256 prefix identifies the shader from its header and code bytes. The vertex input string lists locations 0 through 15 in order. A dash means disabled, `f` means floating point, `i` means signed integer and `u` means unsigned integer. Any selector values shown reflect the uniforms in effect at submission.

With `--trace`, match the serial in `Biwa vertex bind`, `Biwa vertex call` and `Biwa vertex draw` to follow a layout across `CallCommands`. The bind records the original count and one two-digit format per entry. On draws that use defaults, bit N of `enabled` identifies an enabled location and bit N of `defaults` identifies a disabled location read by the shader. The launch summary counts each defaulted location once per draw, regardless of the number of components or vertices.

The separate `NVN interstage defaults` line counts statically missing float components once per linked draw. `initialized` counts components supplied by the vertex vector initializer. `folded` counts components replaced by constants for completely absent slots. The totals exclude conditional stores whose execution varies by vertex.

If the shader pair fails to link, `a[0x9c] (1.w)` identifies the W component of interstage location 1. Check the vertex stores and fragment reads at that address. The `Biwa fragment link UBO` events contain the submitted fragment uniform words in hexadecimal. Application constant bank 3 corresponds to UBO slot 0.

#### Full RomFS replay checkpoint

Checked and Fastmem both presented the first recognizable 3D dungeon room on Linux x64 with Mesa lavapipe using the presentation code at `ad8d2d1`. Both runs used the pinned ExeFS and full RomFS with `--offscreen --strict-ipc --ephemeral-save --trace <file> --dump-frames <directory>`. Fastmem also used `--fastmem`. Align the captures by the room fade because the animated loading icon can last a different number of frames.

Both traces resolved the origin and crop setters without invoking them before the room appeared. The native window therefore used the VI handheld default. The trace shows `Biwa present 1920x1080 crop 0,0 1280x720 origin lower-left`.

Fastmem frames 796–855 and Checked frames 919–978 matched byte for byte across 60 consecutive PPM files. The last pair had SHA-256 `72cdac70674b1a9ea81d927b751ca9280b0a50c6e7a036e9cf35bef5837679b2`. The upright dungeon extends across 1920 × 1080, with the floor below the doorway and carved wall panels. For a presentation check, crop the first 1280 × 720 pixels of the earlier inverted Fastmem frame 963 at `36800e1`, reverse the rows and bilinearly resize in linear light. After conversion back to sRGB, every channel matched the new frame 855 within one 8-bit level. This checks that the transform preserved the rendered geometry and colors. Accuracy against console output and further gameplay remain unverified.

The following shader pairs exercise independent default-value rules.

- Vertex `f1cae13d7a5b8c4a` with fragment `f164f5cd08cb1346` uses a ten-entry attribute bind inherited via `CallCommands`. Mask `0x0241` enables 0, 6 and 9. The vertex `ALD` at `+0xdf8` defaults slot 10 (`0x0400`), whose XYZ components modulate sampled RGB in the fragment stage.
- The stage linker pairs vertex `5ede9fcede6e4653` and fragment `b5459c20afd2c29d` (mask `0x02c3`). The vertex program writes `1.xyz` only. Fragment `IPA` at `+0x188` reads `1.w` and feeds matrix multiply-adds. UBO 1 offsets `0x2ac`, `0x2bc`, `0x2cc` and `0x2dc` are all nonzero in both modes. Scanning every instruction bundle before branch specialization finds 51 direct scalar stores. The only stores to location 1 are at `+0x1198`, `+0x11b0` and `+0x11c8` for X, Y and Z respectively. The generic mask at SPH byte offset `0x36` is `0x0fff6b36f773`, matching the stores. Its location 1 nibble is `0x7`. Both pairs use the vertex entry initializer for W.

The next particle draws use vertex programs `6e6b360a079f3913` and `ed018e3452a030e0` from `Common.ptcl`. Both modes reached the following pair after 68 draws with initialized components, zero folded components and three draws with disabled vertex reads. The next vertex program, `c3ebc1b487e064fa`, has generic mask `0x7773ff7f` and stores `5.xyz` at `+0x1e50`, `+0x1e90` and `+0x1ea8`. Fragment `99a0803ef7d4e9b3` reads `5.w` at `+0xf8` from `a[0xdc]`. The pair links with one initialized component. Both modes reached 74 draws with initialized components, zero folded components and three draws with disabled vertex reads at the attachment feedback checkpoint. Supporting color and depth reads from the active render targets then allowed presentation of the room.

### Override the shared fonts

The executable embeds open-source shared fonts. Install your own dumped font files in the play folder's `data/fonts/` directory or pass `--shared-fonts <directory>`. Each slot accepts a TrueType file or a BFTTF from a decrypted firmware archive. Biwa tries `.ttf` before `.bfttf` and uses its bundled substitution for any missing slot.

| Font type | Filename without extension |
| --- | --- |
| 0 Standard | `standard` |
| 1 Chinese Simplified | `chinese-simplified` |
| 2 Extended Chinese Simplified | `chinese-simplified-extended` |
| 3 Chinese Traditional | `chinese-traditional` |
| 4 Korean | `korean` |
| 5 Nintendo Extended | `nintendo-extended` |

To use the Switch controller glyphs while keeping the bundled text face, place `nintendo-extended.ttf` or `nintendo-extended.bfttf` in the selected directory. The six faces together must fit inside the 17 MiB shared-memory region.

### Save data and clean replays

The launcher stores an account save under `save/<program-id>/account/<uid>/` beside the game executable. The first mount for the local account creates an empty save. Use `--save-dir <directory>` to select a different save root. For a clean run, use `--ephemeral-save` to start with a private temporary directory that Biwa removes on normal exit.

The guest's save commit publishes the working files to `0/`. Biwa reconstructs the working directory `1/` from the committed files on each mount. When copying a save between runs, close the game and copy `0/`. A mount may stay active while any of its file or directory handles are open.

### Share a RomFS startup capture

The game can read the original RomFS in place with `--romfs`. Reuse the ExeFS-only play folder. This PowerShell command records the startup trace and captures the bytes returned by RomFS reads.

```powershell
.\eow-play\echoes-of-wisdom.exe --offscreen --strict-ipc `
  --romfs "D:\Dumps\romfs.bin" --trace eow-boot.jsonl --capture-romfs eow-boot.brfs
```

Share `eow-boot.jsonl` for the call trace and `eow-boot.brfs` to reproduce the game reads. The capture keeps the original offsets and logical image size and stores overlapping bytes once. The output path must be new. Capture and replay default to a 64 MiB file limit. For larger bundles, pass `--romfs-limit-mib 256` on both commands. Under `--strict-ipc`, hitting the capture limit stops at the first range that would exceed it. A run that stops on an unimplemented call still leaves a usable capture.

Use `--include-prefix` with `--capture-romfs` to pack files before boot, even if the game stops before opening them. The launcher includes the RomFS metadata and prints the file count, payload size, and initial capture size. Repeat the option for multiple directories or exact file paths. A selection that exceeds the cap is reported before creating the capture. The remaining space is available for files the game reads during boot.

```powershell
.\eow-play\echoes-of-wisdom.exe --offscreen --strict-ipc `
  --romfs "D:\Dumps\romfs.bin" --trace eow-next.jsonl --capture-romfs eow-next.brfs `
  --include-prefix "region_common/shader/"
```

Prefixes are relative to the RomFS root and accept an optional leading slash. In Git Bash, use the form above so the shell leaves the prefix intact. With an older launcher that requires a leading slash, put `MSYS2_ARG_CONV_EXCL='/region_common/shader/'` before the executable on your Git Bash command line. [MSYS2 argument conversion](https://www.msys2.org/docs/filesystem-paths/#process-arguments)

Replay from an executable built for the same ExeFS revision.

```powershell
.\eow-play\echoes-of-wisdom.exe --offscreen --strict-ipc `
  --replay-romfs eow-boot.brfs --trace eow-replay.jsonl
```

A read beyond the captured ranges reports the first missing byte range and its guest caller. A prepared play folder can also use its bundled `data/romfs.bin` as the capture source by omitting `--romfs`.

For follow-up captures, pass the previous bundle with `--capture-base`. Biwa checks its bytes against the raw RomFS and writes only newly covered ranges, including files selected with `--include-prefix`. Keep the base bundle alongside the delta to replay them together.

```powershell
.\eow-play\echoes-of-wisdom.exe --offscreen --strict-ipc `
  --romfs "D:\Dumps\romfs.bin" --capture-base eow-boot.brfs `
  --capture-romfs eow-delta.brfs --trace eow-delta.jsonl --romfs-limit-mib 256

.\eow-play\echoes-of-wisdom.exe --offscreen --strict-ipc `
  --replay-romfs eow-boot.brfs --replay-romfs eow-delta.brfs --romfs-limit-mib 256
```

Repeat `--capture-base` or `--replay-romfs` to stack more layers. Each layer uses the same game manifest and logical RomFS size, and overlapping bytes must match. The limit applies to each file.

## Which executables ship

| Package | Executables exposed to its user |
| --- | --- |
| Biwa build kit | `biwa.exe` for setup and the lower-level tooling commands. |
| Local game build | One `<port>.exe` alongside that title's data. |
| Windows and Linux `dev` archives | The Biwa CLI and one synthetic frame example under `examples/first-frame/`, including its prepared workspace, base NSP, update NSP, and test keys. |

Keep the flat, hook, takeover, and boot launchers as build-tree fixtures for CTest. A port release can distribute its profile, hooks, and build files. Players generate the game executable and data from their local dump.

## Implementation and acceptance

The prepared-workspace build lifts and links the frame fixture through the common launcher. The NSP tests use encrypted base and update archives with synthetic keys. They check update ownership, effective ExeFS and RomFS bytes, integrity of ranges inherited from the base, and a no-op rebuild. The `dev` archive smoke tests build the included base and update pair. Linux checks the resulting frame pixels.

The same tests use `prepare` without the SDK, check that the resulting workspace matches the selected port, and verify that failed or changed imports preserve the workspace output.

Retail validation targets a supported title revision. The player builds from its local NSP, opens the resulting executable, and sees a frame submitted by the guest on the monitor.

[Current runtime and port design](architecture.md) · [Original Biwa extraction design](https://github.com/ASR-Tanyi/Biwa/blob/dbc15bb86e83720f61a0eb0dc0ef5ef8f85cc90e/docs/design/03-extract.md)

## Scripted controller replay

Pass `--input-script actions.txt` to the game with or without `--offscreen`. Each line gives a positive, strictly increasing presentation number, a complete button state and optionally four signed axes in LX LY RX RY order. Each axis ranges from -32767 to 32767 with positive Y up. Omitted axes center both sticks. Use `-` for no buttons. Lines may contain `#` comments.

```text
1 -
30 Plus
34 -
60 A+B 0 32767 0 0
75 - 0 32767 0 0
100 -
```

Names are case sensitive. Use A, B, X, Y, LS, RS, L, R, ZL, ZR, Plus, Minus, Left, Up, Right and Down. Join simultaneous presses with `+`. The script replaces live input and publishes one Npad sample after each successful present, initially neutral. State holds between events and after the last one. Window close still works. Use `--frame-limit 120` to stop after 120 presents. Loading times can vary across hosts and runs, so align scene comparisons by content. The input sequence is deterministic, while guest scheduling is not.

Use `--profile-fallback samples.txt` with a new output path to count sampled interpreted PCs by module and offset. The first line reports total interpreted instructions and sample stride. For runs that keep executing without presenting, add `--block-limit 50000000` to cap the shared guest block budget. Exhausting the budget stops the run with a nonzero status and reports the guest PC, presents and interpreted instructions. The fallback profile is still written. A block budget cannot time out a blocked host call. For a restart test reuse the same isolated `--save-dir` on both launches and check that the guest actually committed a save before exiting.

### Matching a scene and measuring cache reuse

For an identical endpoint across runs, pass `--dump-frames frames --stop-on-frame <sha256> --frame-limit 1800`. Supply the SHA-256 of an entire binary PPM file from a prior run, including its header. Biwa exits cleanly on a match. Reaching the limit first reports a miss and a nonzero exit status. Frame dumping skips all-black and consecutive duplicate images. Use a separate output directory for each run.

To measure a cold run, add `--cache-dir <new-directory>`. Reuse that directory for the warm run, keeping the executable, GPU driver, input, save snapshot and endpoint fixed. The cache is opt-in. Use a private local directory you trust and keep it separate from the save directory. It contains game-specific translated code and driver data. Do not share these files. Checksums detect accidental corruption and cannot authenticate downloaded caches. You can remove the directory while the game is closed.

The cache namespace includes the Biwa version, translator and renderer source hashes, device and driver UUIDs, driver version and Vulkan pipeline cache UUID. Shader records include the stage metadata, linked interface and specialization inputs. Interrupted writes leave existing records intact. Failed reads fall back to translation or an empty pipeline cache. Shader hit and miss counts exclude in-memory hits. A loaded pipeline blob means Vulkan accepted the initial data. Drivers may return only a header and do their own caching. The player also reports skipped buffer and image upload bytes. Upload reuse does not require a disk cache.

### Checking the opening save across restarts

The pinned full RomFS replay at `c4f1a0b` reached the overhead dungeon room and committed an opening save in both Checked and Fastmem. Each run used a separate save root. In each root, the committed and working copies matched byte for byte. In addition to `save.meta` (2,656 bytes), `slot00/file01` contained `main.bin` (44,416 bytes), `maps.bin` (28,016 bytes) and `thumb.bin` (110,608 bytes).

Restart with the same save root in the same memory mode. The guest read the slot thumbnail on restart in both modes. The runtime also copies committed files into its working directory when mounting the save. Those host-side reads alone cannot confirm that the guest loaded the player's progress. Check for guest reads of the working slot data after selecting the slot and compare the resumed scene with the saved location.

At recovery commit `9b6e888`, both restarts registered four guest-backed movie buffers through NvMap and stopped when opening `/dev/nvhost-ctrl`. Neither run confirmed a player-state reload. On an earlier fresh launch the game changed its presentation interval from one to two after committing the opening save. White rectangles still obscured parts of the HUD. The scripted input events alone do not establish player control.

The following recovery checkpoints narrowed down input and playback issues.

- At `37be9a2`, the SDK could read the handheld ring after style notification. It treats an odd record guard as an incomplete write. Completed records now have an even guard while their sample numbers still advance by one. With neutral input, Fastmem matched the reference image below at present 422.
- At `d03b3b5`, separate Checked and Fastmem restarts with repeated A presses reached the NVDEC buffer mapping request (`0xc06c0009`) inside `NvRmChannelSubmit` after controller selection, channel setup and multimedia clock requests. Both read the working thumbnail and left the save trees byte-identical to the originals. Checked reported no Vulkan synchronization validation errors. This checkpoint stops before executing the submission. It does not verify movie playback or loading the selected player state.
- At `2130c70`, both restarts mapped 12 guest buffers on the decoder channel and reached `0xc1bc0001`, the actual NVDEC submit request. Both reported two command buffers totaling 69 words, 19 relocations, one syncpoint increment record, one fence and a 1,000 ms timeout. Biwa checks the submission layout and command buffer ranges, then stops without executing video commands or signaling completion. Both save roots matched the originals after exit. The Checked run used synchronization validation with no reported errors.
- At `1b9502f`, both restarts verified all 19 patched addresses against the channel mappings. The host1x stream contained 22 NVDEC method writes and one execute request. Its application ID was 9, [VP9 in NVIDIA's video class definitions](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/clc5b0.h). The player reports this in the failure message. Decoding, surface writes and signaling completion remain unimplemented. Both save trees were unchanged after the thumbnail reads.
- At `5d0b2ca`, Checked and Fastmem both reported a 1920×1080 VP9 keyframe with luma and chroma strides of 1920. The 212-byte input range was mapped, but its start did not contain a standard VP9 keyframe prefix. This is a check of the input at the submitted address. It does not determine how much header data the guest supplied separately. A decoder integration needs to account for the Tegra picture parameters before treating this buffer as a complete frame.
- At `25e7df5`, both restarts reconstructed the first title movie keyframe from the NVDEC picture, probability table and tile payload. The reconstructed packet contained 18 bytes of uncompressed header, 12 bytes of compressed header and 212 bytes of tile data. Its SHA-256 matched the first video packet demuxed from the local WebM. The built-in libvpx decoder produced a 1920×1080 NV12 image whose SHA-256 matched FFmpeg's native VP9 decode in both modes. Both runs read the working thumbnail and left the save directories unchanged. Checked reported no Vulkan synchronization validation errors.

The decoder check at that revision supports independent profile 0 keyframes without segmentation, with even dimensions up to 4096×4096. It reports hashes for the reconstructed packet and the visible NV12 image. That revision stopped at NVDEC submit before writing guest surfaces or signaling a fence. Continuous playback, title selection and loading a saved player position remain unverified.

For an independent comparison, use the local movie that supplied the first submission. These examples produce only checksums. The player and dev kit do not require FFmpeg.

```sh
ffmpeg -v error -i "$movie" -map 0:v:0 -c:v copy -frames:v 1 -f data - | sha256sum
ffmpeg -v error -c:v vp9 -i "$movie" -map 0:v:0 -frames:v 1 -pix_fmt nv12 -f rawvideo - | sha256sum
```

With the controller fixes, the fresh Fastmem run at `43fc2d5` using repeated A presses matched the reference image at present 357. A fresh Checked run at `89cf4df` with Plus, A and B presses matched it at present 483. Those matches verify early rendering.

### Scripted movement and keyframe completion

In the fresh Checked run at `89cf4df`, the script held B and pushed the left stick fully left at present 1790. The character crossed the room to the left wall and stopped after the stick returned to neutral at 1824. The script pressed A and moved right at 1870. The character took a bomb back toward the center by 1902. Fastmem at `43fc2d5` showed a bomb overhead after A at 1675 and a thrown bomb after the next A at 1690. A prior idle run stayed centered. HUD elements still appeared as white rectangles or inverted text in some captures.

These runs exposed two different graphics stops. The effect shader `c9e2570572f3c5a4` used Maxwell `PSET.AND.AND` to write a register mask. The copy at `main+0x5b100` used `MIRROR_Y` (0x8). At `ad0a0c0` the shader and its fragment partner `542b24b9e27422d5` translate and link, and NVN mirrors the specified texture rectangle independently of presentation origin. Synthetic Vulkan readbacks cover both cases. Fresh reruns matched the reference fade at presents 357 (Fastmem) and 506 (Checked). The earlier action sequences establish scripted control. The fade matches alone do not establish that the new runs passed both gameplay stops.

At `d543dc5`, two saved restarts wrote the first VP9 keyframe to block-linear Y and UV surfaces and progressed through the fence wait and AArch64 CSDB instruction. The driver supports one synchronous keyframe with two GOBs per block, a decoder status record and one completion increment. It reports decoded and intra block counts without hardware performance statistics. The SDK wait checks the published threshold. Pending blocking waits still stop explicitly.

Both modes then reached the next 1920×1080 VP9 submit with a 32-byte payload, `key_frame=false` and `syncpoint=1 threshold=1`. Both accessed the working thumbnail and left their save trees unchanged. Checked used Vulkan synchronization validation with no reported errors. Decoding interframes needs persistent reference pictures and entropy state. Continuous movie playback, title selection and restoring a player position remain unverified.

### Gameplay reruns and persistent VP9 decoding

Both fresh reruns at `ad0a0c0` passed the previous graphics stops. The explosion is visible at Fastmem present 1788. Checked showed the bomb at 1902 and inventory at 1932. Both runs continued to the room exit and stopped at `main+0x25a088` on `FMINP V0.2S, V0.2S, V1.2S` after 2238 Fastmem presents and 2477 Checked presents. White HUD blocks and vertically inverted menu lettering still reproduce. The pairwise vector lowering at `dbd04cd` passes the vector interpreter comparison. Fresh reruns with that fix reached the requested 2,800 presents in both memory modes. Both fallback profiles sampled instructions beyond the failing pairwise minimum in the same basic block. Both sets of captures show the character reaching the door, a bomb explosion at present 2580 and inventory at 2670. The white HUD rectangles and inverted inventory text persist.

Each NVDEC channel owns a libvpx decoder. Complete VP9 packets carry their own reference indices, refresh flags, visibility, reset mode and entropy context index. The [NVIDIA picture and probability layouts](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h) used by the SDK instead supply tile data, three resolved reference surfaces and an updated probability table. The SDK selects the reference to display, including reuse of an existing surface. Biwa never presents an image just because NVDEC decoded it. It writes the block-linear NV12 planes, status and symbol counts before releasing the output fence. Freeing an allocation retires its reference identity. Temporary DMA mappings may change between submissions.

Set `BIWA_TRACE_VP9=1` to log submitted picture information, guest reference addresses and SHA-256 hashes of visible NV12 rectangles to stderr. Keep these diagnostic logs local. To compare a sequence with FFmpeg, account for hidden frames in VP9 superframes. The first two hidden pictures in the title movie are submissions 4 and 9. FFmpeg normally omits both from its displayed output.

At `c693dbb`, the saved launches decoded 11 pictures in Fastmem and 12 in Checked. All displayed hashes matched FFmpeg's native decoder. Both hidden pictures also matched when independently decoded with their display bit set and their intra-only bit removed. Both runs advanced through the transition to submit-time relocations after the eighth picture. These checks cover the start of the movie only. A working thumbnail read does not establish a player-state reload.

At `e37c851`, both saved restarts passed the title movie, channel waits, UTC calendar conversion and save-selector alpha test. The Fastmem run decoded 338 pictures including 20 hidden pictures. Checked decoded 222 including 15 hidden pictures. Every displayed picture in each run matched the corresponding independent FFmpeg NV12 hash. The runs interrupted the movie with scripted input. These checks cover decoding through the transition to the save selector, not the full two-minute movie or the movie background on screen.

The Suthorn Ruins thumbnail, hearts and equipment appeared in both save selectors. Some menu lettering was missing and the title logo was inverted. Repeated A presses cycled between the slot list and the confirmation dialog. Neither run read the working player or map data before reaching its block limit. Earlier restarts also intermittently faulted in `NvOsSemaphoreDestroy` at movie teardown.

NVN draws now compare fragment alpha against the reference supplied with the draw. The Vulkan regression exercises all eight comparisons at three thresholds with the same guest shader. The linked SPIR-V validation fixture includes a GREATER comparison and discard.

The kit includes [reload.txt](../ports/retail/echoes-of-wisdom/reload.txt) for the opening Suthorn Ruins autosave. Use a separate copy of the save root for each launch. For example, run the following from the kit directory, replacing the game and RomFS paths with your own.

```powershell
.\game\echoes-of-wisdom.exe --offscreen --strict-ipc --romfs .\romfs.bin --save-dir .\save-copy --input-script .\ports\retail\echoes-of-wisdom\reload.txt --dump-frames .\reload-frames --frame-limit 960
```

Add `--fastmem` for the other memory mode. The script presses Up at present 162 and A at 180. Repeated A presses alone accepted the default cancel option. Menu timing varies with the host. Check that the confirmation dialog is visible before the Up press and allow time for the loading fade.

### Verified player reload

On Linux with Lavapipe, the same input events opened the working copies of `slot00/file01/maps.bin` and `main.bin` in both modes after confirmation. Both loaded the player at the south doorway in the overhead Suthorn Ruins room. The room was visible by present 540 in Fastmem and 699 in Checked. The left-stick input from 700 to 735 moved the player from the doorway to the left wall in both runs. Both runs showed a bomb after A, movement back toward the center, the inventory after Plus, and a return to the room. Both reached present 960 with their save roots identical to their respective source copies. The HUD still includes white rectangles and some lettering is vertically inverted.

Fastmem decoded 286 title pictures, including 18 hidden pictures. Checked decoded 239, including 16 hidden pictures. The first 239 decoded NV12 hashes agreed across modes, including hidden frames. All 268 displayed Fastmem pictures and 223 displayed Checked pictures matched FFmpeg. The two runs included additional logging of decoder lifetime events. The logging was removed from the kit. The earlier intermittent null semaphore fault at movie teardown remains unresolved. These results establish a successful reload in each mode without establishing reliability across all launches.

The focused regression runs without a game or a Vulkan device.

```sh
ctest --test-dir build -R '^nvdec_vp9$' --output-on-failure
```

A follow-up restart with the uninstrumented `81d1727` kit reached present 112 in Checked. Fastmem reproduced the guest memory fault at address `0x10` in `NvOsSemaphoreDestroy`, called from `subsdk1+0x52a58`. Both save copies remained unchanged. Two Fastmem runs and one Checked run with focused diagnostics all passed present 112. They showed a valid semaphore until the guest destroyed it, then cleared the field. This does not explain why an earlier call received a null pointer.

### HUD and movie shutdown checks

At `f440441`, both memory modes reached present 1240 with unchanged save copies on Lavapipe. For this replay, A at 155, 200 and 243 opened the slot confirmation, Up at 275 selected Yes and A at 300 confirmed. Gameplay inputs started at 1040. Check both rows of hearts, the Y/X/A equipment icons and the Place and Toss prompts over the room. The Key Items screen should show the complete upright sword description and both inline Y prompts. These frames used the bundled fonts. Other private-use symbols may require the optional extended font.

The movie worker can retry the Idle to Loaded transition after decoder release succeeds and other cleanup remains pending. The release routine destroys the decoder semaphore and clears its handle. The caller clears the ownership flag on success. The pinned `subsdk1` patch checks that flag before release on each attempt. An unowned decoder proceeds directly to port cleanup. A failed release retains its existing error path, and a new session can acquire and release its own decoder.

Run `ctest --test-dir build -R '^echoes_movie_retry$' --output-on-failure` to exercise the patched control flow with synthetic state. For a saved restart, confirm the save picker appears after interrupting the title movie. A frame limit alone can expire before the transition.

### Full VP9 stream comparison

Use a constant-size, even-dimension 8-bit VP9 video and a local test build. The test reads IVF packets, splits superframes, and passes every picture through one decoder session. It prints a SHA-256 hash for each displayed NV12 rectangle to stdout and the picture totals to stderr. On Linux, compare these hashes to FFmpeg's native VP9 decoder with the following commands in an empty scratch directory. Set `TEST` to the absolute path of `build/tests/biwa_nvn_calls_test` and `VIDEO` to the local input path.

```bash
set -euo pipefail
ffmpeg -v error -i "$VIDEO" -map 0:v:0 -c:v copy -f ivf video.ivf
"$TEST" --vp9-ivf video.ivf > biwa.sha256
ffmpeg -v error -c:v vp9 -i video.ivf -map 0:v:0 -fps_mode passthrough -pix_fmt nv12 \
    -f framehash -hash sha256 - | awk '/^0,/ {print $NF}' > ffmpeg.sha256
cmp biwa.sha256 ffmpeg.sha256
```

The full two-minute 1920×1080 title movie produced 7,543 pictures, including 338 hidden pictures. All 7,205 displayed NV12 hashes matched the native FFmpeg decode in order. The same display hashes were obtained with grouped packets and with an independently split stream.

The packet comparison runs independently of the guest SDK. Use the saved restart to check the SDK probability buffers, block-linear writes, fences, and transition out of the title.

### Full RomFS benchmark reference

On Linux x64 with Lavapipe, the pinned game at Biwa `b93a2f9` reached the same dungeon fade image in Checked and Fastmem. The PPM SHA-256 was `316b742de6a6989579db0a239f78685a1310c19736673f3ba525483dd9a5c613`. The two isolated Fastmem runs used two Lavapipe workers, an existing Mesa driver cache, the same saved metadata and neutral input through the endpoint. Both enabled frame dumping, strict IPC and fallback sampling.

| Biwa disk cache | Presents | Interpreted instructions | Shader hits / misses | Elapsed |
| --- | ---: | ---: | ---: | ---: |
| Empty | 524 | 259,466,237 | 0 / 72 | 170.0 s |
| Reused | 527 | 258,705,783 | 72 / 0 | 177.3 s |

These single runs verify cache reuse and matching output. They do not establish a cache speedup. This Lavapipe version returned only the 32-byte Vulkan pipeline header. A desktop driver may store more data. The Checked validation run reached the same image at present 421 under concurrent load.

The next AOT pass used paired Checked and Fastmem profiles through the opening sword strike. Biwa accepted 62 additional main entries and 40 SDK entries for this revision. At recovery commit `2705b8f`, the same procedure produced the following results.

| Biwa disk cache | Presents | Interpreted instructions | Shader hits / misses | Elapsed |
| --- | ---: | ---: | ---: | ---: |
| Empty | 459 | 202,408,665 | 0 / 74 | 169.7 s |
| Reused | 476 | 204,348,030 | 74 / 0 | 181.3 s |

Both Fastmem runs matched the reference PPM. Checked matched at present 398 with synchronization validation enabled and a reused cache. Startup scheduling changed the number of presents. Interpreted work fell by about 21% compared with the first pair, with little change in elapsed time. The Vulkan driver accepted the warm pipeline cache. Neither pair demonstrates a wall-clock gain from disk caching.

For the next pass, samples from both memory modes through the overhead dungeon room were mapped to function boundaries in the pinned modules' unwind tables. Biwa accepted another 64 main and 48 SDK entries at recovery commit `0257140`. The isolated Fastmem runs on a resumed Linux cloud host used the same reference image, two Lavapipe workers and separate copies of the same save metadata.

| Biwa disk cache | Presents | Interpreted instructions | Shader hits / misses | Elapsed |
| --- | ---: | ---: | ---: | ---: |
| Empty | 386 | 165,044,290 | 0 / 74 | 295.1 s |
| Reused | 384 | 164,843,493 | 74 / 0 | 295.4 s |

Both PPM hashes matched the reference. Vulkan accepted the pipeline cache on the second run. The runs skipped about 5.6 MB and 3.9 MB of buffer uploads respectively. Neither skipped image uploads before this endpoint. The instruction counts fell by about 19% from the preceding pair. Host conditions and present counts varied between pairs, so the elapsed times cannot isolate the effect of the new AOT entries. Within the new pair the warm cache provided no measurable timing benefit.

At recovery commit `9b6e888`, paired profiles identified 81 hot AArch64 linkage stubs by instruction pattern and another 72 functions by unwind range. The build accepted all 78 additional main entries and 75 SDK entries. The Fastmem runs used the same reference image, two Lavapipe workers, separate copies of the initial save metadata and an existing Mesa cache. Input remained neutral through the match.

| Biwa disk cache | Presents | Interpreted instructions | Shader hits / misses | Elapsed |
| --- | ---: | ---: | ---: | ---: |
| Empty | 363 | 123,258,512 | 0 / 74 | 384.2 s |
| Reused | 374 | 122,930,834 | 74 / 0 | 386.2 s |

Both Fastmem runs matched the reference. Checked matched at present 563 with synchronization validation enabled and no reported validation errors. The warm runs loaded the pipeline cache. Interpreted work fell about 25% from the previous Fastmem pair. Elapsed time increased on the resumed host and the warm run again showed no timing advantage.

### Saved title benchmark

The saved title replay uses the Suthorn Ruins slot and a fresh copy of the same save directory per launch. Use an input file with A at presents 155, 200 and 243, Up at 275, and releases at 161, 206, 249 and 280 respectively. The confirmation dialog with Yes selected is the target. Set `LP_NUM_THREADS=2` on Lavapipe and use the same driver cache across launches.

```sh
./eow-play/echoes-of-wisdom --offscreen --strict-ipc --fastmem --romfs /path/to/romfs.bin \
    --save-dir ./save-copy --input-script title.txt --cache-dir ./local-cache \
    --dump-frames ./frames --frame-limit 309 \
    --stop-on-frame a2d12df11b49c7ea930b6e974c55e4ca1a2306a6f141285a9b2a6b608f18021c
```

Paired Checked and Fastmem profiles from the title and saved reload supplied 96 additional main entries, 64 SDK entries and 54 subsdk1 entries. The lifter accepted all 214. These isolated Fastmem runs matched the reference PPM byte for byte at present 295.

| Revision | Biwa cache | Interpreted instructions | Shader hits / misses | Elapsed |
| --- | --- | ---: | ---: | ---: |
| `356629a` | Empty | 287,447,868 | 0 / 42 | 186.2 s |
| `296a159` | Empty | 90,018,857 | 0 / 42 | 175.2 s |
| `296a159` | Reused | 88,778,666 | 42 / 0 | 164.7 s |

The optimized runs reused 245,366,784 bytes of full image uploads with zero image bytes hashed. The renderer retains up to 16 MiB of upload snapshots, then uses per-slice digests for overflow. GPU writes and partial uploads invalidate prior snapshots. Immutable packaged textures use the initialized Vulkan mip and layer directly. The warm run accepted 32 bytes of pipeline data, just the Vulkan header on this driver. Single-run timing differences include scheduling and shader translation, so they cannot isolate the benefit of driver pipeline caching.

### Extended Suthorn Ruins replay and profiles

Use the same opening save, copied into a disposable directory. The shipped script selects the first slot, waits for loading, opens Key Items and System, presses Minus, and moves north onto the descending platform. A frame limit of 2320 ends on the lower landing after the second menu visit. The optional tail through 2600 adds a bomb throw, sword inputs and movement. Continue to 3200 for the staircase and upper landing or to 10300 for the opening boss fight. The longer route writes and rotates autosaves. To compare memory modes, make a second copy of the original save, choose a new profile and frame directory, and add `--fastmem`.

```sh
./eow-play/echoes-of-wisdom --offscreen --strict-ipc --stats --romfs /path/to/romfs.bin \
    --save-dir ./save-copy --cache-dir ./local-cache --profile-fallback ./ruins.profile \
    --input-script ./ports/retail/echoes-of-wisdom/ruins.txt --frame-limit 2320 --dump-frames ./ruins-frames
```

On Lavapipe the two menus and platform descent were visible in both modes. Minus did not open a visible map in this part of the game. Check the images because loading time varies. The Checked replay reached 2320 with synchronization validation enabled and all 147 shader records reused. The original save directory stayed unchanged.

The saved title and gameplay profiles supplied 432 additional entries. The fresh opening and corridor supplied 208 more. The lifter also recognizes an unsigned byte shifted right to index a jump table. On the same host the sampled Fastmem title benchmark above fell from 95,708,380 interpreted instructions at `5dc119c` to 39,963,684 at `036cb2b`, with 42 shader hits and a byte-identical image at 295. The earlier warm baseline was 88,778,666. Fresh Fastmem through 2150 fell from 636,273,194 to 284,022,848. The 3D opening at baseline present 550 matched a separate optimized run at 337 using `--stop-on-frame 23a2ee8470a77631fd55bfe1478c91d221fd25e673d704560a1bb035092eff2c`. These runs shared the host with other replays. Use instruction counts and image matches for comparison, leaving wall-clock performance for isolated runs.

The lower corridor exposed a missing `CMLT V0.4S, V0.4S, #0` lowering after the bomb exploded at present 2471. At `cb846cd` both Checked and Fastmem completed the 2600-present route with 188 shader hits each, unchanged saves and clean Checked synchronization validation. Fourteen sampled title and loading images matched byte for byte. Animated effects differed slightly between modes. Both showed the explosion, jump prompt and movement past the obstacle to the stairs.

An isolated warm Fastmem repeat of the saved title benchmark at `cb846cd` matched present 295 with 38,553,049 interpreted instructions and 42 shader hits. With `--stats` and frame dumping enabled, Lavapipe recorded 1,650 rendering scopes, 18,936 barriers and 40 pipeline creations totaling 1,258.3 ms. P99 was 2,384.17 ms between guest presentations. These software-rendering measurements exercise the counters. Measure windowed performance and WASAPI callbacks separately on the target PC.

### RomFS coverage and the upper landing

The offline audit of the full local RomFS checked 20,057 texture records across 23 formats. All computed mip offsets and storage sizes matched. All 65,998 attributes in 11,236 vertex streams fit their strides and buffer sizes. Lavapipe supported all 20 vertex formats. The scan included embedded containers. Its scripts, game data and generated modules stay outside the repository.

All 29,033 program variations translated. They use 4,747 distinct vertex stages, 4,209 fragment stages and 35 compute stages. All 7,089 distinct graphics pairs passed the varying checks. The 8,991 standalone modules and 4,215 fragment variants linked against actual vertex output masks passed `spirv-val --target-env vulkan1.3`. The offline harness enabled floating-point vertex inputs and used RGBA8 storage image bindings for compute. Actual vertex classes, textures, descriptor bindings and render targets depend on the draw or dispatch. Offline validation cannot establish visual correctness for every combination.

Device creation enables supported clip distances, fragment stores and atomics, and extended storage image formats. Vulkan reports subgroup support per stage. Biwa checks for basic, ballot and shuffle operations and a subgroup size of at most 32 before using those shaders in fragment or compute pipelines. Lavapipe reported eight lanes. ASTC uses the CPU fallback on this driver.

At `b06b6aa` the script ended at present 3200. Both modes reached the closed wall on the upper landing and picked up a bomb. Both disposable saves matched the original. Fourteen sampled title and loading frames from 200 through 750 matched the earlier captures byte for byte in both modes. Animated gameplay frames can differ in timing.

| First 2,600 presents | Passes at `6ccfc66` | Passes after | Barriers at `6ccfc66` | Barriers after |
| --- | ---: | ---: | ---: | ---: |
| Fastmem | 108,487 | 73,796 | 749,925 | 337,326 |
| Checked | 95,243 | 66,537 | 659,715 | 305,829 |

Counts are sums of `--stats` intervals through present 2600. Loading duration can change the mix of frames. Fastmem averaged 59.74 passes and 402.67 barriers per present over 961–1200 before the change, then 40 and 174. The renderer sampled depth in place once per present in this interval. It retained snapshots when a draw could write depth or stencil. Over the first 2,600 Fastmem presents, 219,333 previously synchronized reads needed no further barrier and 49 compatible draw barriers were merged. The biggest savings came from read reuse and depth sampling.

With 580 additional profiled AOT entries, Fastmem completed 3,200 presents with 295,263,768 interpreted instructions and Checked with 282,044,391. Both runs recorded zero image bytes hashed. Checked ran with Vulkan synchronization validation.

The isolated warm Fastmem title run matched the reference at present 295 with 22,548,640 interpreted instructions, down 41.5% from 38,553,049. It reused all 42 shaders. The title run recorded 1,678 passes and 10,825 barriers. These counts vary with the loading sequence.

### From the upper landing to the boss room

Use a fresh copy of the opening save for each run. **The game cycles through five autosaves and eventually replaces the opening slot.** To check the second save in isolation, stop near present 4050 and make another copy. Use `ruins-guards.txt` only if the east staircase thumbnail is on the second row. The script taps Down for one present. Holding it longer can skip the intended row.

| Present | What to check in `ruins.txt` |
| ---: | --- |
| 3060 and 3300 | Two rightward jumps clear low sections of the rubble. No bomb is needed here. |
| 4120–4560 | The east door closes behind the player. ZL and sword attacks clear three guards and open the north exit. |
| 4700–6700 | Take the stairs past the crates, recover from falls and cross the fallen pillar diagonally. |
| 8123–8250 | Jump from the lower column after 13 presents of westward movement, then use the west door. |
| 8580–9000 | Climb the torchlit staircase and check the boss introduction and the first dialogue box. |
| 9331–10300 | Advance the dialogue, watch the sword draw and test bombs, sword attacks and bow shots in the arena. |

Both modes completed 10,300 presents through the opening exchanges of the fight. The boss defeat and subsequent escape remain unverified. Both runs matched the title reference at 295 byte for byte. Animated frames varied slightly. At 10,300 the normalized mean absolute pixel difference between the two modes was 0.71%. Each save copy contained five complete entries with matching working and committed snapshots. The original save stayed untouched.

The long replays used an external observer to record NVN state and extend the input at neutral checkpoints. This adds pauses, so use a separate run for elapsed time. The stock Fastmem player restored the second autosave at the east stairs and the rotated first slot at the boss stairs. Both reloads completed 1010 presents without changing the save copies. The east staircase WAV peaked at 11,731 with no clipped samples. The loading stall seen near presents 319–320 is described below.

The save check interrupted a two-file Linux commit after each copy, file or directory flush and rename. All 15 simulated process exits recovered either the entire old snapshot or the entire new snapshot on remount. Power failure and physical Windows storage remain untested.

### Loading stall during title movie shutdown

A stalled Fastmem load at present 320 showed the main thread polling for completion every 100 ms. The movie worker, a producer and the shutdown sender were all waiting for space in the same 128-entry queue. Every entry was a work notification. The only consumer was trying to post another notification before returning to its receive loop.

The port redirects four consumer calls to the guest SDK's nonblocking send. Media buffers remain on separate work lists. A full queue already has a wakeup pending, so the consumer can safely return to receiving. The producer and shutdown messages retain blocking delivery. The regression runs the original and replacement calls against a bounded queue, including a pending stop. A separate IPC regression checks delivery of controller style changes to a sleeping guest. The load trace showed no controller style change at the stall.

### Runtime coverage and rendering costs

An offline scan identified 534 NVN procedure slots and 388 references to 210 procedures. One wrapper referenced indexed indirect drawing. Its argument handling is covered by GPU readback and retry tests. The replay did not issue an indexed indirect draw. The observed states used all four color channels, a sample count of zero, disabled alpha-to-coverage and alpha comparisons GREATER and ALWAYS. No active logic operation or explicit depth resolve appeared. The scan only recognizes particular reference patterns and cannot rule out other paths.

The scan found references to 159 audio imports. Live renderer updates enabled six-channel Delay and Reverb on a 24-channel mix, with a 160 ms delay, 60 ms reverb predelay and 2 s decay. The new mixer processes these sends before stereo downmix. The reverb response is approximate. Guard targeting exposed a missing vector CMHI comparison. The CPU tests now cover signed and unsigned register comparisons, including overlapping source and destination registers.

The table sums `--stats` intervals on Lavapipe. The comparison is against `b06b6aa`. The shorter interval isolates the bomb sequence. Differences in loading duration affect the longer totals.

| Presents and mode | Passes before → after | Barriers before → after | Depth copies before → after |
| --- | ---: | ---: | ---: |
| 1–2600 Checked | 66,537 → 64,589 | 305,829 → 292,723 | 5,926 → 52 |
| 1–2600 Fastmem | 73,796 → 70,682 | 337,326 → 319,004 | 5,880 → 52 |
| 2350–2459 Checked | 8,631 → 4,601 | 40,836 → 19,978 | 4,318 → 52 |
| 2350–2459 Fastmem | 8,583 → 4,601 | 40,596 → 19,978 | 4,270 → 52 |

Over the full 10,300 presents, Checked recorded 373,968 passes and 1,661,566 barriers. Fastmem recorded 380,034 passes and 1,687,291 barriers. Both made 1,426 depth copies and hashed zero image bytes. Checked ran with Vulkan synchronization validation and reported no errors.

The profile identified 229 frequently used four-instruction procedure linkage table stubs and 91 more entries in the extended route. The port lists those entry points explicitly. In an isolated warm Fastmem run with four Lavapipe threads, the saved title used 17,017,059 interpreted instructions through present 295, down 24.5% from 22,548,640 at `b06b6aa`. The image matched byte for byte and all 42 shaders came from cache.
