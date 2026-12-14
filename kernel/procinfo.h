#ifndef XV6_PROCINFO_H
#define XV6_PROCINFO_H

// Read-only mapping updated atomically by the kernel on behalf of the process.
// Each aligned field can be read independently.
struct procinfo {
  uint64 pid;
  uint64 syscalls;
  uint64 page_faults;
  uint64 cow_faults;
};

#endif
