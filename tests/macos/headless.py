"""Run the real host in a child so each fault is isolated from the test runner."""
import subprocess
import sys

host, module = sys.argv[1:]

def check(pc, arg, status, expected):
    result = subprocess.run([host, module, pc, arg], capture_output=True, text=True, timeout=5)
    output = result.stdout + result.stderr
    if result.returncode != status or expected not in output:
        raise SystemExit(f"{pc}: expected status {status} and {expected!r}, got {result.returncode}: {output}")
    print(output.strip())

check("0x10000", "0", 0, "exit=79800000")      # timebase frequency syscall
check("0x10020", "4294967298", 0, "exit=4294967298")  # thread_exit(r3)
check("0x10040", "0x1000", 3, "guest memory fault at 0x00001000")
check("0x10060", "0", 3, "unsupported syscall 32767")
check("0x10004", "0", 2, "invalid entry")
check("0x10001", "0", 2, "invalid entry")
