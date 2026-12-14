#include "kernel/types.h"
#include "kernel/riscv.h"
#include "kernel/procinfo.h"
#include "kernel/fcntl.h"
#include "user/user.h"
#include "user/uthread.h"

static int sequence[6];
static int step;

static void
check(int ok, const char *message)
{
  if (!ok) {
    fprintf(2, "ossnippets: FAIL %s\n", message);
    exit(1);
  }
}

static void
worker(void *arg)
{
  int id = (int)(uint64)arg;
  for (int i = 0; i < 3; i++) {
    sequence[step++] = id;
    thread_yield();
  }
}

static void
test_vm(const volatile struct procinfo *info)
{
  volatile char *pages = sbrklazy(3 * PGSIZE);
  check(pages != (void *)SBRK_ERROR, "lazy allocation");
  uint64 faults = info->page_faults;
  check(pages[0] == 0, "first-touch page is zeroed");
  pages[0] = 19;
  check(info->page_faults == faults + 1, "one lazy page fault");

  int first = fork();
  check(first >= 0, "first fork");
  if (first == 0) {
    const volatile struct procinfo *child = procinfo();
    check(child->pid == (uint64)getpid(), "child owns counters");
    check(child->page_faults == 0, "child counters are fresh");
    check(pages[0] == 19, "fork preserves touched page contents");
    uint64 cow_before = child->cow_faults;
    pages[0] = 33;
    check(child->cow_faults == cow_before + 1, "write privately copies COW page");
    uint64 before = child->page_faults;
    check(pages[PGSIZE] == 0, "fork preserves lazy hole");
    check(child->page_faults == before + 1, "child faults in lazy hole");
    exit(17);
  }

  int second = fork();
  check(second >= 0, "second fork");
  if (second == 0)
    exit(23);

  check(waitpid(second, (int *)info) == -1, "copyout rejects read-only page");
  int status;
  check(waitpid(second, &status) == second && status == 23,
        "waitpid selects child and returns exit status");
  check(wait(&status) == first && status == 17, "wait reaps remaining child");
  check(waitpid(second, &status) == -1, "already reaped child");
  check(pages[0] == 19, "parent page remains independent");

  int bad = fork();
  check(bad >= 0, "protection fork");
  if (bad == 0) {
    *(volatile uint64 *)info = 0;
    exit(1);
  }
  check(waitpid(bad, &status) == bad && status == -1,
        "user store to read-only page traps");
  check(sbrk(-3 * PGSIZE) != SBRK_ERROR, "shrink across lazy holes");
}

// A full, aligned BSS segment tail is reserved by exec, then mapped on use.
static volatile char elf_zero[2 * PGSIZE] __attribute__((aligned(PGSIZE)));

static void
test_elf_zero(const volatile struct procinfo *info)
{
  int child = fork();
  check(child >= 0, "fork unmaterialized ELF pages");
  if (child == 0) {
    uint64 before = info->page_faults;
    check(elf_zero[PGSIZE] == 0, "child sees zero-filled ELF page");
    check(info->page_faults == before + 1, "child inherits ELF reservation");
    elf_zero[PGSIZE] = 41;
    exit(0);
  }
  int status;
  check(waitpid(child, &status) == child && status == 0, "ELF paging child");
  uint64 before = info->page_faults;
  check(elf_zero[PGSIZE] == 0, "parent ELF zero page is independent");
  check(info->page_faults == before + 1, "parent resolves its own ELF fault");
}

static void
test_threads(const volatile struct procinfo *info)
{
  check(thread_create(worker, (void *)1) >= 0, "create first thread");
  check(thread_create(worker, (void *)2) >= 0, "create second thread");
  uint64 before = info->syscalls;
  thread_run();
  check(info->syscalls == before + 2, "only two stack-release syscalls during thread run");
  check(step == 6, "both threads completed");
  for (int i = 0; i < step; i++)
    check(sequence[i] == 1 + i % 2, "threads alternate and preserve locals");

  step = 0;
  check(thread_create(worker, (void *)3) >= 0, "reuse finished thread slot");
  thread_run();
  check(step == 3 && sequence[2] == 3, "reused thread ran");

  int child = fork();
  check(child >= 0, "fork cooperative stack guard test");
  if (child == 0) {
    volatile char *top = ustackalloc();
    check(top != (void *)-1, "allocate guarded cooperative stack");
    top[-3 * PGSIZE] = 1;
    exit(1);
  }
  int status;
  check(waitpid(child, &status) == child && status == -1,
        "guard page rejects a stack overflow");
}

#define WORKERS 2
static volatile int kernel_threads_ready;
static volatile int kernel_threads_go;
static int kernel_threads_done;
static int leader_pid;
static volatile int *shared_lazy;

static void
kernel_worker(void *arg)
{
  int id = (int)(uint64)arg;
  check(getpid() == leader_pid, "worker shares process identity");
  __atomic_fetch_add(&kernel_threads_ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&kernel_threads_go, __ATOMIC_ACQUIRE))
    pause(1);

  __atomic_fetch_add(shared_lazy, 1, __ATOMIC_RELAXED);
  for (int i = 0; i < 1000; i++)
    __atomic_fetch_add(&kernel_threads_done, 1, __ATOMIC_RELAXED);
  exit(id);
}

static void
worker_return(void)
{
  exit(0);
}

static void
lingering_worker(void *arg)
{
  (void)arg;
  for (;;)
    pause(1);
}

static void
test_kernel_threads(void)
{
  leader_pid = getpid();
  shared_lazy = (volatile int *)sbrklazy(PGSIZE);
  check(shared_lazy != (void *)SBRK_ERROR, "reserve shared lazy page");
  int ids[WORKERS];
  for (int i = 0; i < WORKERS; i++) {
    ids[i] = clone(kernel_worker, (void *)(uint64)(i + 1), worker_return);
    check(ids[i] > 0, "clone worker");
  }
  while (__atomic_load_n(&kernel_threads_ready, __ATOMIC_ACQUIRE) != WORKERS)
    pause(1);
  check(sbrk(PGSIZE) == SBRK_ERROR, "freeze heap resizing with workers");
  check(wait(0) == -1, "wait skips workers");
  __atomic_store_n(&kernel_threads_go, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < WORKERS; i++) {
    int status;
    check(join(ids[i], &status) == ids[i] && status == i + 1, "join status");
  }
  check(kernel_threads_done == WORKERS * 1000, "workers share heap and data");
  check(*shared_lazy == WORKERS, "workers share first-touch allocation");
  check(sbrk(-PGSIZE) != SBRK_ERROR, "resize heap after join");

  int owner = fork();
  check(owner >= 0, "fork thread owner");
  if (owner == 0) {
    check(clone(lingering_worker, 0, worker_return) > 0, "clone lingering worker");
    exit(42);
  }
  int status;
  check(waitpid(owner, &status) == owner && status == 42,
        "owner exit stops workers before releasing shared VM");
}

static void
join_kill_worker(void *arg)
{
    (void)arg;

    for (;;)
        asm volatile("nop");
}

static void
test_join_kill(void)
{
    int fd[2];
    check(pipe(fd) == 0, "create join-kill pipe");

    int child = fork();
    check(child >= 0, "fork join-kill owner");

    if (child == 0) {
        close(fd[0]);

        int tid = clone(join_kill_worker, 0,
                        worker_return);

        check(tid > 0, "clone join-kill worker");

        check(write(fd[1], "R", 1) == 1,
              "notify parent");

        close(fd[1]);

        join(tid, 0);
        exit(99);
    }

    close(fd[1]);

    char ready;
    check(read(fd[0], &ready, 1) == 1,
          "worker ready");

    close(fd[0]);

    pause(10);

    check(kill(child) == 0, "kill joining owner");

    int status;

    check(waitpid(child, &status) == child &&
          status == -1,
          "killed join owner exits correctly");

    printf("join/kill regression: PASS\n");
}

static void
test_log(void)
{
  const char data[] = "journal";
  char buffer[sizeof(data)];
  int fd = open("oss-log", O_CREATE | O_TRUNC | O_RDWR);
  check(fd >= 0, "open journal demo file");
  check(write(fd, data, sizeof(data)) == sizeof(data), "write journal demo");
  check(close(fd) == 0 && sync() == 0, "sync filesystem");
  fd = open("oss-log", O_RDONLY);
  check(fd >= 0, "reopen journal demo file");
  check(read(fd, buffer, sizeof(buffer)) == sizeof(buffer), "read journal demo");
  check(memcmp(data, buffer, sizeof(data)) == 0, "read back committed data");
  close(fd);
  check(unlink("oss-log") == 0, "remove journal demo file");
}

int
main(int argc, char **argv)
{
  if (argc == 3 && strcmp(argv[1], "journal-cut") == 0) {
    check(journalcut(atoi(argv[2])) == 0, "arm journal test kernel");
    link("README", "cutproof");
    check(0, "journal cut was not reached");
  }
  const volatile struct procinfo *info = procinfo();
  check(info->pid == (uint64)getpid(), "mapped process ID");
  uint64 before = info->syscalls;
  for (int i = 0; i < 100; i++)
    check(info->pid != 0, "mapped load");
  check(info->syscalls == before, "100 mapped reads issue zero syscalls");
  for (int i = 0; i < 100; i++)
    getpid();
  check(info->syscalls == before + 100, "100 getpid calls issue 100 syscalls");
  printf("procinfo: 100 mapped reads = 0 syscalls, 100 getpid calls = 100 syscalls\n");

  test_vm(info);
  test_elf_zero(info);
  printf("vm: lazy paging, fork, waitpid, and write protection passed\n");
  test_threads(info);
  printf("threads: round-robin, slot reuse, and syscall-free switching passed\n");
  test_kernel_threads();
  test_join_kill();
  printf("kernel threads: clone, shared memory, and join passed\n");
  test_log();
  printf("ossnippets: PASS\n");
  exit(0);
}
