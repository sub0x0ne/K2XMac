"""Opt-in AppKit smoke test using only the synthetic ELF and runtime fixture."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from boot import image

host, module = sys.argv[1:]
with tempfile.TemporaryDirectory() as work:
    elf = Path(work) / "example.elf"
    elf.write_bytes(image())
    for mode, value, expected, window in [
        ("--check", "1", "missing=0", False),
        ("--boot", "0", "exit=85", False),
        ("--boot", "10", "exit=85", False),
        ("--boot", "1", "exit=85", True),
    ]:
        result = subprocess.run([host, mode, elf, module], timeout=10, text=True,
                                env=dict(os.environ, KZ_WINDOW=value, KZ_USER=work), capture_output=True)
        output = result.stderr + result.stdout
        if result.returncode or expected not in output or ("Metal window:" in output) != window:
            raise SystemExit(f"KZ_WINDOW={value} {mode}: expected window={window}, {expected}; got {output}")
