#!/usr/bin/env python3
"""Run the generated reader with fake health, fbdev and a protected BAR."""
import contextlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch


HEALTHY = "wedged 0\nrecovering 0\nrecovery_attempts 0\n"
LOST = (
    "wedged 1\nrecovering 0\nrecovery_attempts 0\n",
    "wedged 0\nrecovering 1\nrecovery_attempts 0\n",
    "wedged 0\nrecovering 0\nrecovery_attempts 1\n",
    None,
    "unknown report\n",
)


def run_reader(code, fault=None, fault_check=0):
    state = {}
    checks = reads = 0
    allowed = True

    def fake_open(path, *args, **kwargs):
        nonlocal checks, allowed
        if str(path).endswith("/wildcat_health"):
            report = HEALTHY
            if fault_check and checks + 1 >= fault_check:
                report = fault
                allowed = False
            checks += 1
            if report is None:
                raise FileNotFoundError(path)
            return io.StringIO(report)
        assert str(path) == "/root/wildcat/frame.bin", path
        return io.BytesIO(b"fake framebuffer")

    def fake_device_open(path, flags):
        assert allowed, "device opened after observed loss"
        assert path in ("/dev/fb0", "/sys/bus/pci/devices/0003:00:02.0/resource0")
        return 42

    class Aperture:
        def __getitem__(self, key):
            nonlocal reads
            assert allowed, "BAR reached after observed loss"
            x, y, pixel = state["samples"][reads]
            assert key.start == y * state["ST"] + x * 4
            assert key.stop == key.start + 4
            reads += 1
            return bytes((pixel >> 16 & 255, pixel >> 8 & 255, pixel & 255, 0))

    def fake_mmap(*args, **kwargs):
        assert allowed, "BAR mapped after observed loss"
        return Aperture()

    output = io.StringIO()
    with patch("builtins.open", fake_open), \
         patch("os.open", fake_device_open), \
         patch("os.pwrite", lambda fd, data, off: len(data)), \
         patch("os.close"), patch("time.sleep"), \
         patch("mmap.mmap", fake_mmap), contextlib.redirect_stdout(output):
        try:
            exec(code, state)
        except SystemExit as error:
            assert fault_check, error
            assert "BAR left alone" in str(error), error
            assert reads == max(0, fault_check - 3), (fault_check, reads)
        else:
            assert not fault_check, "lost device was accepted"
            assert reads == len(state["samples"]) == 1260
            assert "PASS (byte-exact)" in output.getvalue()


def main():
    generator = Path(__file__).with_name("gen_geomprobe.py").resolve()
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([sys.executable, str(generator)], cwd=tmp,
                       check=True, capture_output=True, text=True)
        code = compile((Path(tmp) / "geomprobe.py").read_text(), "geomprobe.py", "exec")
    run_reader(code)
    # Before any fbdev access, before BAR mapping, and after ten good samples.
    for check in (1, 2, 13):
        for fault in LOST:
            if check == 1 and fault == LOST[2]:
                continue  # Any generation is valid at the first check.
            run_reader(code, fault, check)
    print("PASS: generated Python reader rejects 14 loss cases before BAR access")


if __name__ == "__main__":
    main()
