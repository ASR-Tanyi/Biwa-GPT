# SPDX-License-Identifier: GPL-3.0-or-later

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile


TITLE_ID = "0000000000000042"
SOURCE = Path(__file__).resolve().parent


def tool(directory, name):
    return directory / (name + (".exe" if os.name == "nt" else ""))


def build_probe(devkitpro, work, mode):
    cross_bin = devkitpro / "devkitA64" / "bin"
    libnx = devkitpro / "libnx"
    elf = work / "libnx-probe.elf"
    nso = work / "main"
    compiler = "aarch64-none-elf-g++" if mode == "unwind" else "aarch64-none-elf-gcc"
    source = {
        "unwind": "unwind.cpp", "threads": "threads.c", "window": "window.c",
        "window-startup": "window.c", "headless": "main.c",
    }[mode]
    flags = (["-std=c++20", "-fexceptions", "-fno-optimize-sibling-calls"] if mode == "unwind" else
             ["-fno-builtin-memset", "-fno-builtin-memcpy"])
    if mode == "window-startup":
        flags.append("-DBIWA_WINDOW_STARTUP_CHECK")
    subprocess.run(
        [
            tool(cross_bin, compiler),
            "-O2", "-g0", "-Wall", "-Wextra", "-fPIE", "-ffunction-sections", "-fdata-sections",
            *flags,
            "-march=armv8-a+crc+crypto", "-mtune=cortex-a57", "-mbranch-protection=bti", "-D__SWITCH__",
            "-isystem", libnx / "include", f"-specs={libnx / 'switch.specs'}", "-Wl,--eh-frame-hdr",
            SOURCE / source, f"-L{libnx / 'lib'}", "-lnx", "-o", elf,
        ],
        check=True,
        env={**os.environ, "DEVKITPRO": str(devkitpro), "TMPDIR": str(work)},
    )
    subprocess.run([tool(devkitpro / "tools" / "bin", "elf2nso"), elf, nso], check=True)
    binary = nso.read_bytes()
    if len(binary) < 0x100 or binary[:4] != b"NSO0":
        raise ValueError("Unexpected NSO header.")
    checkpoint = None
    if mode == "unwind":
        symbols = subprocess.check_output([tool(cross_bin, "aarch64-none-elf-nm"), elf], text=True)
        for line in symbols.splitlines():
            fields = line.split()
            if len(fields) == 3 and fields[-1] == "biwa_unwind_checkpoint":
                checkpoint = int(fields[0], 16)
                break
        if checkpoint is None:
            raise ValueError("Missing unwind checkpoint symbol.")
    return binary, checkpoint


def publish(path, contents, work):
    if path.is_file() and path.read_bytes() == contents:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    staged = work / "staged"
    staged.write_bytes(contents)
    staged.replace(path)


def json_bytes(document):
    return (json.dumps(document, indent=2) + "\n").encode("utf-8")


def prepare(output, devkitpro, mode):
    output.mkdir(parents=True, exist_ok=True)
    port = output / ("libnx-probe" if mode == "headless" else f"libnx-{mode}")
    workspace = output / "workspace"
    with tempfile.TemporaryDirectory(prefix=".prepare-", dir=output) as temp:
        work = Path(temp)
        binary, checkpoint = build_probe(devkitpro, work, mode)
        modules = {
            "main": {"build_id": binary[0x40:0x60].hex(), "sha256": hashlib.sha256(binary).hexdigest()}
        }
        manifest = {"schema_version": 1, "title_id": TITLE_ID, "modules": modules}
        profile = {
            "schema_version": 1,
            "title_id": TITLE_ID,
            "revisions": [{
                "version": f"libnx-{mode}-1",
                "modules": {"main": {**modules["main"], "fallback_on_unsupported": True}},
                "runtime": {
                    "run_main_initializers": False,
                    "apply_main_relocations": False,
                    "condvar_timeout_reacquires": mode == "threads",
                    "main_thread_handle": 64,
                    "max_blocks": 2000000 if mode == "headless" else 50000000,
                },
            }],
        }
        if checkpoint is not None:
            profile["revisions"][0]["hooks"] = [{
                "module": "main", "offset": hex(checkpoint), "callback": "biwa_port_check_stack", "with_context": True,
            }]
        publish(workspace / "exefs" / "main", binary, work)
        publish(workspace / "manifest.json", json_bytes(manifest), work)
        host_source = "unwind_port.cpp" if mode == "unwind" else "port.cpp"
        publish(port / "port.cpp", (SOURCE / host_source).read_bytes(), work)
        publish(port / "port.json", json_bytes(profile), work)
    print(f"Port {port}\nWorkspace {workspace}")


def main():
    parser = argparse.ArgumentParser(description="Build the libnx probe NSO and prepare its Biwa port.")
    parser.add_argument("output", type=Path, help="directory for the generated port and workspace")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--unwind", dest="mode", action="store_const", const="unwind",
                       help="exercise C++ exceptions and longjmp")
    modes.add_argument("--threads", dest="mode", action="store_const", const="threads",
                       help="exercise thread startup, mutex handoff, condition waits and join")
    modes.add_argument("--window", dest="mode", action="store_const", const="window",
                       help="exercise application startup and the libnx framebuffer path")
    modes.add_argument("--window-startup", dest="mode", action="store_const", const="window-startup",
                       help="check the stock application startup and default window lifecycle")
    parser.set_defaults(mode="headless")
    args = parser.parse_args()
    devkitpro = os.environ.get("DEVKITPRO")
    if not devkitpro:
        parser.exit(1, "Set DEVKITPRO to the installed devkitPro directory.\n")
    try:
        prepare(args.output.resolve(), Path(devkitpro).resolve(), args.mode)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"Preparing the libnx probe failed. {error}\n")


if __name__ == "__main__":
    main()
