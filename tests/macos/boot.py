"""Build an original PPC64 ELF for the ARM64 headless runner; no disc required."""
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def image():
    data = bytearray(0x300)
    ident = b"\x7fELF\x02\x02\x01".ljust(16, b"\0")
    struct.pack_into(">16sHHIQQQIHHHHHH", data, 0, ident, 2, 21, 1, 0x20000, 64,
                     0x240, 0, 64, 56, 3, 64, 3, 0)
    for i, fields in enumerate([(1, 5, 0x100, 0x10000, 0, 0xa4, 0xa4, 0x100),
                                (1, 6, 0x200, 0x20000, 0, 20, 64, 0x100),
                                (7, 4, 0x208, 0x20008, 0, 4, 8, 4)]):
        struct.pack_into(">IIQQQQQQ", data, 64 + 56*i, *fields)
    for line in Path(__file__).with_name("runtime_snippets.txt").read_text().splitlines():
        pc, *ops = (int(x, 16) for x in line.split())
        struct.pack_into(">" + "I" * len(ops), data, 0x100 + pc - 0x10000, *ops)
    struct.pack_into(">IIIII", data, 0x200, 0x10080, 0x20010, 23, 0, 15)
    struct.pack_into(">I", data, 0x1a0, 0x4e800020)  # blr: return to host
    for at, flags, addr, offset, size in [(0x280, 6, 0x10080, 0x180, 36), (0x2c0, 3, 0x20000, 0x200, 8)]:
        struct.pack_into(">IIQQQQIIQQ", data, at, 0, 1, flags, addr, offset, size, 0, 0, 4, 0)
    return data


def test(host, module, missing):
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "EBOOT.elf"
        def run(data, status, message, mode="--boot", lib=module):
            path.write_bytes(data)
            r = subprocess.run([host, mode, path, lib], capture_output=True, text=True, timeout=5)
            text = r.stdout + r.stderr
            if r.returncode != status or message not in text or (mode == "--check" and "exit=" in text):
                raise SystemExit(f"expected {status} {message}, got {r.returncode} {text}")
        run(image(), 0, "exit=85")  # TOC word + TLS word + argv[0][0] + BSS
        run(image(), 0, "missing=0", "--check")
        run(image(), 1, "test:DEADBEEF", "--check", missing)
        run(image()[:32], 2, "ELF header")
        for offset, fmt, value, error in [
            (5, 'B', 1, 'ELF header'), (18, 'H', 62, 'ELF header'),
            (32, 'Q', 2**64 - 1, 'program headers'), (24, 'Q', 0x2003c, 'descriptor'),
            (72, 'Q', 2**64 - 1, 'segment'), (96, 'Q', 0xa5, 'segment'),
            (136, 'Q', 0x10000, 'overlap'), (136, 'Q', 0x30000000, 'segment'),
            (192, 'Q', 0x80000, 'TLS'), (512, 'I', 0x10010, 'entry'),
        ]:
            data = image()
            struct.pack_into('>' + fmt, data, offset, value)
            run(data, 2, error)


if __name__ == "__main__":
    if sys.argv[1] == "--generate":
        Path(sys.argv[2]).write_bytes(image())
    else:
        test(*sys.argv[1:])
