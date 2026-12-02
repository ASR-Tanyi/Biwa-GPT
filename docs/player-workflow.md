# From a dumped NSP to a game window

The player builds a supported title once with `biwa.exe`, then launches the resulting game executable each time they play. A port pairs the title's supported revisions with its analysis hints, hooks, and build inputs. Biwa supplies the extractor, recompiler, loader, runtime, and platform backends shared by ports.

## Player workflow on Windows x64

The player needs a matching port, a local NSP dump, and local keys if the dump is encrypted. The Biwa build kit supplies the CLI, matching runtime libraries and headers, and a build template. It checks for the kit's supported llvm-mingw, CMake, and Ninja tools before processing the dump. Playing requires a Vulkan 1.3-capable Windows graphics driver.

This is the proposed command and output for a port named `example`.

```powershell
.\biwa.exe build --port .\ports\example --nsp "D:\Dumps\Example Game.nsp" `
  --keys "D:\Dumps\prod.keys" --out .\play\example
.\play\example\example.exe
```

Launch `example.exe` from File Explorer or a shortcut after the build. The launcher locates its data relative to its own executable path. The dump, keys, compiler, and `biwa.exe` are setup inputs. Run the build again to switch to a different supported revision.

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
| Identify the title | Read the NSP content metadata and check its title ID against the selected port before extracting the bulk data. Match the revision using the expected module names, build IDs, and SHA-256 digests. Report unsupported revisions with the detected identity and the supported revisions. |
| Prepare local input | Reuse the original Biwa extractor to verify and prepare the ExeFS modules and raw RomFS. Write a versioned manifest that records their identities. Keep keys in the extraction step and omit their values from logs and output. |
| Lift and link | Feed each configured module and its revision into the existing lifter. Compile the generated C and the port's hooks. Link them with the Biwa runtime and Windows backends into the single game executable. |
| Finish the play folder | Stage new outputs until preparation and linking succeed so a failed rebuild leaves the previous playable output intact. Reuse generated code on a repeated build when the input identities, port sources, Biwa and compiler versions, and build options match. |

The first NSP import milestone accepts one base NSP. For a port that requires an update, the planned `--update` input supplies the local update NSP. Preparation resolves the effective ExeFS and RomFS before checking the port's pinned revision.

## Prepared workspaces

The implemented `biwa build --port <port> --workspace <workspace> --out <new-folder>` uses the installed kit and the same launcher on Windows and Linux. The workspace directory holds `manifest.json`, `exefs/main`, any named companions under `exefs/`, and `romfs.bin` when declared. The manifest contains the following fields.

| Field | Value |
| --- | --- |
| `schema_version` | `1` |
| `title_id` | A string of 16 hexadecimal digits. |
| `modules` | An object keyed by module name. Each module supplies 64-digit hexadecimal `build_id` and `sha256` strings. `main` loads first, then companions in manifest order. |
| `revision` | Optional input revision name to resolve ambiguity. The play folder records the selected revision. |
| `romfs` | Optional object with a byte `size` and hexadecimal `sha256` for `romfs.bin`. Biwa hashes the image while copying it. The launcher verifies the installed size at startup. |

The port directory has a lowercase executable name and contains `port.json` and `port.cpp`. The profile supplies supported module identities and hook bindings. `port.cpp` defines the hooks and frame pipeline. The kit uses its own headers and static libraries to build the game with CMake and Ninja. It stages the build beside the output and publishes a fresh play folder on success. Choosing an existing output path returns an error.

## How the game reaches the monitor

1. The game executable opens its manifest, checks that the title and revision match the compiled port, and verifies and maps the pinned NSOs. If the manifest lists a RomFS image, the launcher passes it through `BootOptions::romfs_image`.
2. The loader applies relocations, runs the module initializers, and transfers to the guest entry. Generated code handles lifted blocks. The interpreter handles supported instructions at valid guest targets the build did not cover. Horizon services provide the process environment.
3. The game creates its graphics objects and submits work through NVN. The shared NVN backend translates that work to Vulkan and presents the guest's frame through the Win32 window. First-frame acceptance means that a frame drawn by the guest appears on screen. Input, audio, and saves are gameplay milestones.

The launcher reports startup failures with the port revision and the missing file, incompatible module, or Vulkan error. Runtime failures include the guest module and offset and, when relevant, the service or graphics call that stopped execution.

## Which executables ship

| Package | Executables exposed to its user |
| --- | --- |
| Biwa build kit | `biwa.exe` for setup and the lower-level tooling commands. |
| Local game build | One `<port>.exe` alongside that title's data. |
| Windows and Linux `dev` archives | The Biwa CLI and one synthetic frame example under `examples/first-frame/`, including its prepared workspace. |

Keep the flat, hook, takeover, and boot launchers as build-tree fixtures for CTest. A port release can distribute its profile, hooks, and build files. Players generate the game executable and data from their local dump.

## Implementation and acceptance

The prepared-workspace build now lifts and links the frame fixture through the common launcher. Tests launch the generated game from a different working directory, compare its Vulkan readback when a driver is available, and boot the linked fixture with its RomFS. The `dev` archive smoke tests build the example after extraction.

1. Bring the original extractor behind the workspace boundary and feed a generated NSP fixture through the same build. Verify the title and revision before lifting.
2. Add rebuild reuse and verify that a failed rebuild preserves the last good play folder.
3. Use a supported title revision to validate the full Windows path. The player builds from its local NSP, opens the resulting executable, and sees a frame submitted by the guest on the monitor.

[Current runtime and port design](architecture.md) · [Original Biwa extraction design](https://github.com/ASR-Tanyi/Biwa/blob/dbc15bb86e83720f61a0eb0dc0ef5ef8f85cc90e/docs/design/03-extract.md)
