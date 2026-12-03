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


def build_probe(devkitpro, work, unwind):
    cross_bin = devkitpro / "devkitA64" / "bin"
    libnx = devkitpro / "libnx"
    elf = work / "libnx-probe.elf"
    nso = work / "main"
    compiler = "aarch64-none-elf-g++" if unwind else "aarch64-none-elf-gcc"
    source = "unwind.cpp" if unwind else "main.c"
    flags = (["-std=c++20", "-fexceptions", "-fno-optimize-sibling-calls"] if unwind else
             ["-fno-builtin-memset", "-fno-builtin-memcpy"])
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
    if unwind:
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


def prepare(output, devkitpro, unwind=False):
    output.mkdir(parents=True, exist_ok=True)
    port = output / ("libnx-unwind" if unwind else "libnx-probe")
    workspace = output / "workspace"
    with tempfile.TemporaryDirectory(prefix=".prepare-", dir=output) as temp:
        work = Path(temp)
        binary, checkpoint = build_probe(devkitpro, work, unwind)
        modules = {
            "main": {"build_id": binary[0x40:0x60].hex(), "sha256": hashlib.sha256(binary).hexdigest()}
        }
        manifest = {"schema_version": 1, "title_id": TITLE_ID, "modules": modules}
        profile = {
            "schema_version": 1,
            "title_id": TITLE_ID,
            "revisions": [{
                "version": "libnx-unwind-1" if unwind else "libnx-headless-1",
                "modules": {"main": {**modules["main"], "fallback_on_unsupported": True}},
                "runtime": {
                    "run_main_initializers": False,
                    "apply_main_relocations": False,
                    "main_thread_handle": 64,
                    "max_blocks": 50000000 if unwind else 2000000,
                },
            }],
        }
        if checkpoint is not None:
            profile["revisions"][0]["hooks"] = [{
                "module": "main", "offset": hex(checkpoint), "callback": "biwa_port_check_stack", "with_context": True,
            }]
        publish(workspace / "exefs" / "main", binary, work)
        publish(workspace / "manifest.json", json_bytes(manifest), work)
        publish(port / "port.cpp", (SOURCE / ("unwind_port.cpp" if unwind else "port.cpp")).read_bytes(), work)
        publish(port / "port.json", json_bytes(profile), work)
    print(f"Port {port}\nWorkspace {workspace}")


def main():
    parser = argparse.ArgumentParser(description="Build the libnx probe NSO and prepare its Biwa port.")
    parser.add_argument("output", type=Path, help="directory for the generated port and workspace")
    parser.add_argument("--unwind", action="store_true", help="exercise C++ exceptions and longjmp")
    args = parser.parse_args()
    devkitpro = os.environ.get("DEVKITPRO")
    if not devkitpro:
        parser.exit(1, "Set DEVKITPRO to the installed devkitPro directory.\n")
    try:
        prepare(args.output.resolve(), Path(devkitpro).resolve(), args.unwind)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"Preparing the libnx probe failed. {error}\n")


if __name__ == "__main__":
    main()
