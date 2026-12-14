#!/usr/bin/env python3
"""Terminate QEMU at each live journal barrier and verify the same disk."""
import os
from pathlib import Path
import selectors
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def collect(vm, marker):
    output = bytearray()
    deadline = time.monotonic() + 20
    with selectors.DefaultSelector() as selector:
        selector.register(vm.stdout, selectors.EVENT_READ)
        while marker not in output:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not selector.select(remaining):
                raise RuntimeError(output.decode(errors="replace"))
            chunk = os.read(vm.stdout.fileno(), 4096)
            if not chunk:
                raise RuntimeError(output.decode(errors="replace"))
            output.extend(chunk)
    return bytes(output)


def run_vm(image, kernel, command, marker):
    argv = [
        os.environ.get("QEMU", "qemu-system-riscv64"),
        "-machine", "virt", "-bios", "none", "-kernel", kernel,
        "-m", "128M", "-smp", "1", "-nographic",
        "-global", "virtio-mmio.force-legacy=false",
        "-drive", f"file={image},if=none,format=raw,id=x0,cache=writeback",
        "-device", "virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0",
    ]
    with subprocess.Popen(argv, cwd=ROOT, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as vm:
        try:
            collect(vm, b"$ ")
            vm.stdin.write(command.encode() + b"\n")
            vm.stdin.flush()
            return collect(vm, marker)
        finally:
            vm.kill()
            vm.wait(timeout=5)


def main():
    pristine = (ROOT / "fs.img").read_bytes()
    with tempfile.TemporaryDirectory(prefix="xv6-cut-") as directory:
        disk = Path(directory) / "disk.img"
        for phase in (1, 2, 3):
            disk.write_bytes(pristine)
            run_vm(disk, "kernel/kernel-cut", f"ossnippets journal-cut {phase}",
                   b"panic: journal cut")
            output = run_vm(disk, "kernel/kernel", "ls cutproof", b"$ ")
            if phase == 1:
                assert b"cannot open cutproof" in output, output
            else:
                assert any(line.startswith(b"cutproof ") for line in output.splitlines()), output
            print(f"journal power cut: phase {phase} passed")


if __name__ == "__main__":
    main()
