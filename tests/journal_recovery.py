#!/usr/bin/env python3
"""Boot independent disk snapshots at journal commit and replay boundaries."""
import os
from pathlib import Path
import selectors
import struct
import subprocess
import tempfile
import time

BLOCK = 1024
ROOT = Path(__file__).resolve().parents[1]
LOG_BLOCKS = 30


def block_at(image, index):
    return image[index * BLOCK : (index + 1) * BLOCK]


def put_block(image, index, data):
    assert len(data) == BLOCK
    image[index * BLOCK : (index + 1) * BLOCK] = data


def checksum(count, destinations, payloads):
    data = struct.pack("<3I", count, *destinations) + b"".join(payloads)
    result = 2166136261
    for byte in data:
        result = ((result ^ byte) * 16777619) & 0xFFFFFFFF
    return result


def boot(path, marker):
    command = [
        os.environ.get("QEMU", "qemu-system-riscv64"),
        "-machine", "virt", "-bios", "none", "-kernel", "kernel/kernel",
        "-m", "128M", "-smp", "1", "-nographic",
        "-global", "virtio-mmio.force-legacy=false",
        "-drive", f"file={path},if=none,format=raw,id=x0,cache=writethrough",
        "-device", "virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0",
    ]
    with subprocess.Popen(command, cwd=ROOT, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as vm:
        output = bytearray()
        try:
            with selectors.DefaultSelector() as selector:
                selector.register(vm.stdout, selectors.EVENT_READ)
                deadline = time.monotonic() + 15
                while marker not in output and time.monotonic() < deadline:
                    if selector.select(max(0, deadline - time.monotonic())):
                        chunk = os.read(vm.stdout.fileno(), 4096)
                        if not chunk:
                            break
                        output.extend(chunk)
            if marker not in output:
                raise RuntimeError(output.decode(errors="replace"))
        finally:
            if vm.poll() is None:
                vm.terminate()
            vm.wait(timeout=5)


def main():
    original = (ROOT / "fs.img").read_bytes()
    _, size, _, _, nlog, log_start, _, bitmap = struct.unpack_from(
        "<8I", original, BLOCK
    )
    assert nlog == LOG_BLOCKS + 1
    destinations = (size - 2, size - 1)
    for dest in destinations:
        assert not block_at(original, bitmap)[dest // 8] & (1 << (dest % 8))
    payloads = (b"A" * BLOCK, b"B" * BLOCK)
    old_blocks = tuple(block_at(original, dest) for dest in destinations)

    scenarios = {
        "before commit": (0, False, False),
        "after commit": (-2, False, False),
        "during installation": (-2, True, False),
        "corrupt payload": (-2, False, True),
        "legacy header": (2, False, False),
    }
    with tempfile.TemporaryDirectory(prefix="xv6-journal-") as directory:
        path = Path(directory) / "disk.img"
        for name, (count, partial, corrupt) in scenarios.items():
            image = bytearray(original)
            header = bytearray(BLOCK)
            if count:
                struct.pack_into("<i2I", header, 0, count, *destinations)
                if count < 0:
                    struct.pack_into("<I", header, 4 * (1 + LOG_BLOCKS),
                                     checksum(2, destinations, payloads))
            put_block(image, log_start, header)
            for i, payload in enumerate(payloads, 1):
                put_block(image, log_start + i, payload)
            if partial:
                put_block(image, destinations[0], payloads[0])
            if corrupt:
                image[(log_start + 2) * BLOCK] ^= 1
            path.write_bytes(image)

            marker = b"panic: log: checksum mismatch" if corrupt else b"init: starting sh"
            boot(path, marker)

            result = path.read_bytes()
            expected = payloads if count and not corrupt else old_blocks
            assert tuple(block_at(result, dest) for dest in destinations) == expected, name
            expected_header = header if corrupt else bytes(BLOCK)
            assert block_at(result, log_start) == expected_header, name
            print(f"journal recovery: {name} passed")


if __name__ == "__main__":
    main()
