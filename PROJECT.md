# xv6 OS Extensions

This project extends MIT's xv6-riscv teaching kernel in C and RISC-V assembly. It starts from upstream commit `fa2ddcb7ca87a77af579380a6eafd5aff163b44f`. The upstream license is in `LICENSE`.

## Run on Ubuntu or WSL

The xv6 Makefile requires QEMU 7.2 or newer with VirtIO block cache flush support.

```bash
sudo apt update
sudo apt install build-essential gcc-riscv64-linux-gnu binutils-riscv64-linux-gnu qemu-system-misc bc python3
make -j4 qemu
```

Enter `ossnippets` at the xv6 shell. Two child processes deliberately fault, one on the read-only process-info page and one on a thread stack guard. A successful run ends with `ossnippets: PASS`. Enter `usertests -q` for the quick regression suite. Press **Ctrl+A**, then **X**, to close QEMU.

Run the crash tests from the Linux shell.

```bash
make -j4 kernel/kernel kernel/kernel-cut fs.img
python3 tests/journal_recovery.py
python3 tests/journal_powercut.py
```

The journal tests use temporary disk images. The power-cut test builds with the test-only kernel, kills QEMU at each selected durability boundary, and reboots the same image with the regular kernel.

## Implementation

| Feature | Behavior | Source |
| --- | --- | --- |
| Demand-paged virtual memory | `exec()` reserves whole zero-filled ELF pages in invalid PTEs that carry access permissions. Hardware page faults materialize these pages on first touch. `fork()` inherits those reservations and shares resident pages using copy-on-write. Kernel writes through `copyout()` resolve COW as well. | `kernel/exec.c`, `kernel/vm.c`, `kernel/trap.c` |
| Kernel page tables and process lifecycle | Each schedulable context has a private kernel page-table root and kernel-stack mapping. The scheduler installs that table on dispatch and returns to the scheduler table on switch back. Trap entry restores the active context's kernel table. `exit()` releases user pages, and `wait()` or `waitpid()` reaps the remaining page tables and kernel stack. | `kernel/proc.c`, `kernel/vm.c`, `kernel/trampoline.S` |
| Memory-mapped process statistics | `procinfo()` exposes read-only counters for PID, syscalls, demand-zero faults, and user-mode COW faults. The demo verifies that after setup, 100 reads of the mapped PID use zero syscalls. `vmpopulate()` materializes a writable page ahead of access. | `kernel/procinfo.h`, `kernel/sysproc.c` |
| Write-ahead log and atomic commit | VirtIO flush barriers order journal payload writes, publication of the checksummed commit header, writes to home blocks, and clearing the header. Boot validates committed data before replay and accepts older journal headers. | `kernel/log.c`, `kernel/virtio_disk.c` |
| Cooperative user-level threads | `ustackalloc()` and `ustackfree()` let the kernel track and manage per-process guarded thread stack slots. Round-robin scheduling and register switching happen in user space. The demo verifies that scheduling two threads incurs only the two stack-release syscalls on return to the main stack. | `kernel/sysproc.c`, `user/uthread.c`, `user/thread_switch.S` |
| Kernel-backed threads | `clone(entry, arg, cleanup)` starts a worker with a kernel stack, trapframe, and guarded user stack. Workers share the leader's user page table. `join(tid, &status)` reaps them, and leader exit stops and reaps outstanding workers. | `kernel/proc.c`, `kernel/trampoline.S` |

## Scope

Executable bytes present in the ELF file are loaded eagerly. Whole zero-filled pages and private copies of shared writable pages are materialized on demand. Private kernel tables share the immutable direct-map and device page-table branches.

The cooperative scheduler runs on one kernel execution context. Active cooperative stacks prevent `fork()`, `exec()`, and `clone()` until the library releases the stacks. Kernel-backed workers can run concurrently. Heap resizing, `fork()`, and `exec()` are disabled while workers exist, including workers waiting to be joined. File descriptors are duplicated at creation.

The journal assumes the backing device honors flushes and that a durable commit record can be read after reboot. The live tests exercise QEMU process termination with write-back caching at three completed flush boundaries.
