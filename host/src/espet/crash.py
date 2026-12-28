"""Explains crashes, with the ELF file of the firmware that crashed."""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

from .errors import EspetError


def _run(tool: str, args: list[str], files: list[Path]) -> str:
    """Runs an ESP-IDF tool: the one on PATH, or the one in the Docker image that
    scripts/idf.sh uses. `files` are the paths among `args`."""
    if shutil.which(tool):
        command = [tool, *args]
    elif shutil.which("docker"):
        # Their real names could be anything, so give them plain ones.
        inside = {str(f): f"/crash/{i}{f.suffix}" for i, f in enumerate(files)}
        command = ["docker", "run", "--rm", "--network", "none", "-u", f"{os.getuid()}:{os.getgid()}", "-e", "HOME=/tmp"]
        for f in files:
            command += ["--mount", f"type=bind,source={f.resolve()},target={inside[str(f)]},readonly"]
        command += [f"espressif/idf:{os.environ.get('IDF_VERSION', 'v5.5.7')}", tool, *(inside.get(a, a) for a in args)]
    else:
        raise EspetError(f"{tool} is needed. Activate ESP-IDF, or install Docker")
    r = subprocess.run(command, capture_output=True, text=True)
    if r.returncode:
        raise EspetError(f"{tool} failed:\n{(r.stderr or r.stdout).strip()[-2000:]}")
    return r.stdout


def locate(elf: Path, addresses: list[str]) -> list[str]:
    """`function at file:line` for each address. Inlined callers follow on lines of their own."""
    if not addresses:
        return []
    with elf.open("rb") as f:
        riscv = int.from_bytes(f.read(20)[18:20], "little") == 243
    tool = "riscv32-esp-elf-addr2line" if riscv else "xtensa-esp32-elf-addr2line"
    out = _run(tool, ["-pfiaC", "-e", str(elf), *addresses], [elf])
    # ESP-IDF's container announces itself on stdout first.
    lines = [line for line in out.splitlines() if line.startswith((*addresses, " (inlined by)"))]
    return lines


def report(elf: Path, dump: Path, chip: str) -> str:
    """Registers and the backtrace of every task."""
    out = _run("esp-coredump", ["--chip", chip, "info_corefile", "--core", str(dump), "--core-format", "raw", str(elf)], [elf, dump])
    start = out.find("===============================================================")
    return out[max(start, 0) :]
