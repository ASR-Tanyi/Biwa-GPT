# Biwa architecture

Biwa builds native Windows x64 executables from Nintendo Switch AArch64 programs. A shared recompiler and runtime support ports for multiple games. Each port supplies version-specific analysis hints, patches, hooks, and host replacements for its own game. The player builds one executable per game from locally supplied inputs.

## Layout and dependencies

| Component | Responsibility |
| --- | --- |
| Input and workspace | Read prepared ExeFS modules and local RomFS data. Produce a versioned manifest of title identity, module identities, layout, and content digests. Keep extraction behind this boundary so a module-only build can use the same pipeline. |
| AArch64 core | Decode ARMv8-A EL0 instructions and define their effects on registers, memory, flags, and the FP environment. Share typed lowering between the interpreter and the C emitter. |
| Analysis and lifter | Parse NSO and NRO modules. Discover functions from symbols, unwind data, relocations, direct branches, coverage, and port hints. Emit C and a guest-address-to-native-entry table. |
| Build driver | Validate a workspace against a selected port revision, generate binding tables, and compile C, runtime libraries, and port code into one Windows x64 PE with llvm-mingw. |
| Runtime | Own guest address space, loading, relocation, TLS, execution, dispatch, threads, handles, SVCs, and IPC. Supply the ABI used by generated C and ports. |
| Windows backends | Implement NVN on Vulkan, presentation in Win32, audio through WASAPI, and input through XInput and keyboard. Keep platform headers behind the backend boundary. |
| Ports | Own title and revision selection, versioned metadata, C or C++ hooks, and per-title bring-up tests. A port can live in its own repository and pin the Biwa revision it builds with. |

```mermaid
flowchart TD
  Input["Local ExeFS and RomFS"] --> Workspace["Workspace manifest"]
  Workspace --> Lift["Analyze and emit C"]
  Port["Port profile and hooks"] --> Lift
  Port --> Build["Compile and link"]
  Lift --> Build
  Runtime["Shared runtime and Windows backends"] --> Build
  Build --> Game["Native Windows x64 executable"]
  Workspace --> Game
```

Generated C depends on C17 ABI headers. The analysis and CLI use C++23. The runtime depends on the shared CPU definitions and host backend interfaces. Title, revision, and offset checks belong to the port loader. Shared SVC, service, and graphics behavior belongs to the core when it models console behavior.

## CPU, loader, and dispatch

- Keep an explicit CPU state per guest thread. It holds the GPRs, SP, PC, NZCV, FP/SIMD state, TLS registers, and exclusive monitor. Materialize the state at hook, dispatch, interpreter, and SVC boundaries. Keep guest call/return semantics, including `X30`, independent of the host stack.
- Use module-relative offsets for analysis and metadata. At runtime map them through the loaded module table to guest virtual addresses. Represent guest addresses as integers and route memory access through the runtime's checked address space. Publish executable mappings and their dispatch entries together, and invalidate both when an NRO unloads.
- Read NSO/NRO segment layout, MOD0, dynamic symbols and relocations, and unwind info. Validate ranges before analysis or mapping. Prefer explicit, traceable entry evidence. Preserve uncertain indirect branches for runtime dispatch and record where analysis inferred a jump table.
- Emit one C entry per guest function initially. M1 emits one C entry per guest function and a table that maps block starts and call continuations to those entries. Direct transfers set a known PC and indirect transfers read their target from a guest register. Both resume through the same table. The dispatcher preserves guest return behavior without using the host stack as a guest call stack. Later, stable same-module calls can link directly, and imports and indirect transfers can resolve against the active module table.
- Use an interpreter for valid executable guest addresses that lack compiled coverage. Record module identity and offset so a later build can add those entries. Trap invalid addresses, undefined encodings, and unsupported behavior with a reason, guest PC, and module offset. The loader owns relocation or delegates a specific relocation to guest `rtld`; each relocation must have one owner.

## Port contract

The production profile is a versioned JSON file. A port declares the title ID and supported revisions by module name and exact build ID. The workspace manifest records digests of the specific inputs used for generation, and the launcher checks them before loading code or data. A revision selects its own hints, patches and bindings. The build rejects missing modules, mismatched revisions, duplicate bindings, unknown fields, and out-of-range or unaligned instruction offsets. An instruction patch declares the original words it expects and applies to the same private image for both the emitter and interpreter.

| Profile field | Role |
| --- | --- |
| `schema_version`, `title_id`, `revisions` | Select compatible revisions and bind them to concrete module identities. |
| `modules.main.entry` | Select a known startup offset for a module with a header at the start of `.text`. |
| `entries`, `data_ranges`, `jump_tables`, `nros` | Guide analysis and enumerate optional code modules stored in RomFS. |
| `hooks` | Run a named C ABI callback before the guest instruction at a module-relative offset in both execution paths. |
| `takeovers` | Replace a guest function at a validated entry or a uniquely resolved symbol. Dispatch resolves the replacement before entering its body. |
| `patches`, `runtime` | Apply checked instruction edits and declared runtime options for the selected revision. |

For example, a port can bind a frame-pacing hook to one instruction in `main` and replace an internal movie decoder at a known entry. Hooks can inspect and modify CPU state and access guest memory through runtime helpers. A pre-instruction hook continues at the bound instruction. A takeover observes the AArch64 calling convention and returns through the same guest return path as emitted code. Keep host callbacks trusted and link them with the port. Publish a versioned C ABI when the first real port needs it. Keep compatibility explicit in generated module descriptors and port bindings.

The [M1 profile](../ports/synthetic/nso/port.json) implements `schema_version: 1`, revision selection, a required `main` module and optional named companions, and `entries`, `hooks`, and `takeovers` arrays. Each module has its own 32-byte build ID and SHA-256. `lift-nso --module <name>` selects the module's analysis inputs and emits `biwa_nso_program_<name>` for companions. The optional `modules.<name>.entry` offset is a discovery seed and becomes the generated program entry. It must point to a decoded instruction in `.text`. The default is the start of `.text`. The title ID is profile metadata until a workspace supplies its own title ID. Each binding uses a four-byte-aligned, module-relative hexadecimal offset. Hooks require discovered instructions. Takeovers require discovered function entries and replace execution at entry. The callback name begins with `biwa_port_`. The default signature is `void (BiwaCpu*)`. A binding with `"with_context": true` uses `BiwaNsoResult (BiwaCpu*, BiwaNsoContext*)`. Its context provides the guest base, checked memory operations, and per-run port state supplied by the launcher. A non-success result stops execution at the callback. A hook observes the bound PC and execution continues at that instruction. A successful takeover returns through the guest link register.

## Runtime and backends

The launcher supplies a verified `main` NSO and can add pinned companions at distinct page-aligned guest bases. Each image supplies RX text and read-only data. The loader provides a writable stack for the process. The writable data mapping includes the zero-filled tail reserved by the NSO header. MOD0 BSS must fit within that tail, which can include alignment padding before and after BSS. Before startup it applies `R_AARCH64_RELATIVE` from RELA and RELR, as well as `ABS64`, `GLOB_DAT`, and `JUMP_SLOT` for supported symbols. An ordinary definition resolves relative to the module base, an absolute definition uses its symbol value, and an unresolved weak reference uses zero as its symbol value. A port can bind a named function import to an existing guest thunk slot via `BootOptions::imports`. A required import with no binding stops boot and identifies the symbol and relocation offset. The linker maps all images before applying relocations. An undefined symbol can use an explicit host binding or the first visible export in launch order, beginning with `main`. A named lookup skips local, hidden, and internal definitions and rejects a selected definition with an incompatible symbol type. The linker stores guest addresses in the image. Dependency discovery, TLS relocations, and NROs remain part of later loader work. [Arm AArch64 ELF ABI](https://github.com/ARM-software/abi-aa/blob/main/aaelf64/aaelf64.rst)

After relocation, Biwa runs companion initializers in reverse order of the supplied module list, followed by the main module's initializers. Within each image, it calls `DT_INIT` first and then the non-null `DT_INIT_ARRAY` entries in array order. It validates the relocated array pointers against executable guest mappings before starting any initializer. The lifter seeds `DT_INIT` directly and discovers local array targets through relocations. Each call starts from the launcher's general-register state and shares the same guest memory and dispatch budget. Updates to the guest thread pointer in `TPIDR_EL0` survive initializer returns. An initializer that fails to return successfully stops startup before main. A port that delegates initialization to guest startup code can disable Biwa's calls for the affected images. [ELF dynamic linking](https://gabi.xinuos.com/elf/08-dynamic.html)

The dispatcher selects the active module from the guest PC and uses that module's base for its generated code. A companion's exported function can return to the caller through the guest link register. A companion with no compiled blocks can use the checked interpreter. Coverage offsets from companions are recorded separately from the main module's snapshot.

The lifter and headless fallback share typed register and scalar memory lowering. Unsigned and signed loads, literal addressing, indexed loads and stores, and general-register pairs go through the checked guest address space. Pair operations validate the complete span within one mapping. A fault leaves destination registers, the writeback register, and guest memory unchanged. Missing executable entries are recorded as offsets in a JSON snapshot pinned to the NSO build ID and SHA-256. `lift-nso --coverage` uses those offsets as discovery seeds. The runtime resumes at the instruction after a handled SVC. The launcher treats `ExitProcess` as the process stop and reports an unhandled SVC with its guest PC.

The current single-thread runtime serializes ordinary and ordered memory accesses. `LDXR` and `LDAXR` reserve an aligned guest span, including the paired forms. Overlapping writes invalidate the reservation even when they write the same value. `STXR` and `STLXR` consume the CPU monitor and report success only when the memory reservation is still valid. `LDAR`, `STLR`, and `CLREX` use the same checked execution path. A guest with multiple threads will need shared memory ordering and reservation invalidation across threads. [Arm A64 synchronization guide](https://documentation-service.arm.com/static/68c223238a337a2bc6645c0a)

Headless boot maps a zero-filled writable page and exposes the main thread's 0x200-byte Thread Local Region through `TPIDRRO_EL0`. The shared lowering supports reads of `TPIDRRO_EL0` and reads and writes of `TPIDR_EL0`. The boot runtime answers `GetProcessId` and `GetThreadId` for kernel pseudo-handles and an optional bootstrap thread handle. Ports supply guest IDs through `BootOptions::identity`. Unrecognized handles return the Horizon invalid-handle result to guest code. [Switch Thread Local Region](https://switchbrew.org/wiki/Thread_Local_Region) · [libnx SVC definitions](https://github.com/switchbrew/libnx/blob/master/nx/source/kernel/svc.s)

The headless process reserves a configurable heap address range through `BootOptions`, with a default capacity of 256 MiB. `SetHeapSize` changes the writable portion in 2 MiB units. Growth retains existing bytes and zeroes the added range. Shrinking removes access and clears exclusive reservations that overlap the removed range. `QueryMemory` writes the 64-bit `MemoryInfo` result through checked guest memory and reports the exact tracked mappings and unmapped gaps. This includes sub-page NSO segment boundaries in the current loader. [Horizon memory SVCs](https://switchbrew.org/wiki/SVC) · [libnx MemoryInfo](https://switchbrew.github.io/libnx/structMemoryInfo.html)

Start with a headless runtime so loader, CPU, and SVC failures are reproducible before graphics enters the picture. Add address mapping, basic process and thread state, and handles first. Parse HIPC/CMIF/TIPC once and route requests to services. Start with filesystem, settings, time, applet and HID behavior that the first port reaches. At an unsupported call, report the SVC number or service and command ID, the guest caller, and the selected revision.

The runtime can reserve a range of four-byte guest procedure slots outside mapped module and stack memory. The range has no guest read, write, or execute permission. The dispatcher recognizes aligned registered slot addresses, calls their host adapters, and resumes at the guest link register on success. The host pointers stay in the dispatcher table. Invalid slot addresses stop before fallback.

The first-frame port replaces NVN bootstrap by module offset. The guest resolves `nvnDeviceGetProcAddress`, then looks up the object and rendering functions through checked guest strings. Unknown names return zero. Biwa implements guest initialization and finalization for one device, queue, cached memory pool, vertex buffer, 2D RGBA8 texture, window, and command buffer. Copyable builder records occupy the prefixes of their opaque guest storage. Object state lives on the host and is keyed by the guest address. The initializer checks the complete writable spans, rejects overlapping objects, and verifies that buffer and texture storage fit inside the pool. Finalization checks live dependencies and recorded command handles. Finalization leaves the guest storage available for reuse. The host display stays open until the launcher closes it. [Original Biwa's NVN design](https://github.com/ASR-Tanyi/Biwa/blob/dbc15bb86e83720f61a0eb0dc0ef5ef8f85cc90e/docs/design/06-gpu-nvn-vulkan.md) · [NVN object sizes and signatures](https://code.botw.link/uking/uking/lib/NintendoSDK/include/nvn/nvn.h.html)

The guest acquires texture zero, binds the color target and records clears and a draw. The frame port selects a built-in position/color pipeline. It accepts one triangle per draw from stream zero, with two float32 clip-space coordinates and four RGBA8 channels per vertex. It bounds the bound stream and draw against the guest NVN buffer and snapshots the vertices during recording. Submission validates the batch before applying handles in order. A full clear discards previous draws. A partial clear after a draw reports an unsupported operation. Guest texture tiling, GPU memory coherence, and programmable graphics state remain part of retail bring-up.

The shared Vulkan backend uses dynamic rendering for draws and push constants to supply positions and colors to the fixture shaders. Offscreen rendering uses the guest texture size and reads back the center and corner. Win32 renders to the swapchain with one graphics/present queue. Both use the same command recording and fence completion path. [Vulkan dynamic rendering](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdBeginRendering.html) · [Vulkan presentation](https://docs.vulkan.org/refpages/latest/refpages/source/vkQueuePresentKHR.html)

Translate the NVN API at its guest ABI and keep Vulkan resources in the graphics backend. Retain a guest-visible model for queues, memory pools, resource lifetime and synchronization. Where a port reaches a Maxwell shader, translate it to SPIR-V and version local caches by the shader, behavior-affecting state, backend version and device. Grow audio, input, movies, saves and DLC from observed title requirements.

## Implementation order

| Milestone | Acceptance |
| --- | --- |
| M0. Native synthetic function | Reuse Biwa's decoder and typed lowering to emit C for one integer-only synthetic function. Link the same output against two compiled port configurations and prove both a pre-instruction hook and an entry takeover work. Reject a stale fixture identifier and unsupported instructions. |
| M1. Module-aware lift and build | Bring over NSO, MOD0, and CFG analysis from Biwa. Load a synthetic NSO, validate a JSON revision, compile direct and indirect guest calls, and match interpreter results on synthetic tests. |
| M2. Headless module boot | Add checked mappings and fallback dispatch. Boot a small homebrew program through module load, relocation, and an observable SVC. Record missed offsets and show they are compiled on rebuild. |
| M3. First title and first frame | Choose one title and exact revision. Reach its main entry and then present one Vulkan frame on Windows. Use a Win32 surface and add services and NVN calls as the title reaches them. |
| M4. Compatibility | Reach title screen and gameplay, then verify input, audio and saves. Bring up a second title with its own port, and use it to verify the core boundary. Measure AOT coverage, compile time and frame time before optimizing. |

M0 uses hex-encoded instruction words, a single zero-based guest function, and a compiled C port descriptor with a fixture content fingerprint. M1 loads one NSO for analysis and emits straight-line integer operations, PC-relative addresses, NOP and common A64 branches. It dispatches module-relative PCs in a headless executable. The M1 standalone launcher stops at an undiscovered transfer. M2 loads the same revision at a nonzero guest base, applies relative relocations, and uses checked interpreter fallback for undiscovered executable addresses. Linux x64 can build and test portable components. Windows x64 is the release target.

## Reuse and verification

The original Biwa already has extraction, an NSO parser and module analysis, a table-driven decoder, a tested interpreter, and typed operand lowering. Its `lift` command reports analysis. M1 reuses the original Biwa's NSO reader and storage, module analysis, interpreter, and supporting file, JSON, and SHA-256 helpers from the pinned revision below. The imports retain their original notices. Local changes reject duplicate JSON object keys, bound compressed input to the LZ4 integer API, and require complete instructions within .text. The interpreter provides a reference for the synthetic fixture in M1. The original semantics include direct host-pointer memory access. Route new atomic and SIMD memory forms through the checked address space as they are implemented. Preserve differential tests against the interpreter and Unicorn as coverage grows. [Original Biwa design and implementation](https://github.com/ASR-Tanyi/Biwa/tree/dbc15bb86e83720f61a0eb0dc0ef5ef8f85cc90e)

N64Recomp and XenonRecomp show how literal translation, address-driven dispatch, and per-port analysis metadata can work in an ahead-of-time pipeline. Biwa targets AArch64 and owns the Switch-facing runtime as part of its shared core. [N64Recomp](https://github.com/N64Recomp/N64Recomp) · [XenonRecomp](https://github.com/hedge-dev/XenonRecomp)

Keep retail binaries, assets, keys, firmware, lifted retail C, shader records, and generated game executables local. Use synthetic or redistributable homebrew fixtures in CI.
