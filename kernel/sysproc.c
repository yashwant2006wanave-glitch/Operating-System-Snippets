#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "vm.h"

uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  kexit(n);
  return 0; // not reached
}

uint64
sys_getpid(void)
{
  struct proc *p = myproc();
  return p->leader ? p->leader->pid : p->pid;
}

uint64
sys_fork(void)
{
  return kfork();
}

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return kwait(-1, p);
}

uint64
sys_sbrk(void)
{
  uint64 addr;
  int t;
  int n;

  argint(0, &n);
  argint(1, &t);
  struct proc *p = myproc();
  addr = p->sz;
  if (n != 0 && (p->leader || p->threads))
    return -1;

  if (t == SBRK_EAGER || n < 0) {
    if (growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
    if (addr + n < addr)
      return -1;
    if (addr + n > UHEAPTOP)
      return -1;
    myproc()->sz += n;
  }
  return addr;
}

uint64
sys_pause(void)
{
  int n;
  uint ticks0;

  argint(0, &n);
  if (n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while (ticks - ticks0 < n) {
    if (killed(myproc())) {
      release(&tickslock);
      return -1;
    }
    sleep_prepare(&ticks);
    release(&tickslock);
    sleep();
    acquire(&tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kkill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}

uint64
sys_waitpid(void)
{
  int pid;
  uint64 status;

  argint(0, &pid);
  argaddr(1, &status);
  if (pid < 1)
    return -1;
  return kwait(pid, status);
}

uint64
sys_procinfo(void)
{
  return UPROCINFO;
}

// Prefault a writable page before switching to a lazy user thread stack.
uint64
sys_vmpopulate(void)
{
  uint64 addr;
  argaddr(0, &addr);

  struct proc *p = myproc();
  if (addr >= p->sz)
    return -1;
  if (!ismapped(p->pagetable, PGROUNDDOWN(addr)))
    return vmfault(p->pagetable, p->sz, addr, PTE_W) ? 0 : -1;

  pte_t *pte = walk(p->pagetable, addr, 0);
  if (*pte & PTE_COW)
    return cowfault(p->pagetable, addr);
  return (*pte & (PTE_U | PTE_W)) == (PTE_U | PTE_W) ? 0 : -1;
}

uint64
sys_clone(void)
{
  uint64 entry, arg, cleanup;
  argaddr(0, &entry);
  argaddr(1, &arg);
  argaddr(2, &cleanup);
  return kclone(entry, arg, cleanup);
}

uint64
sys_join(void)
{
  int tid;
  uint64 status;
  argint(0, &tid);
  argaddr(1, &status);
  if (tid < 1)
    return -1;
  return kjoin(tid, status);
}

uint64
sys_ustackalloc(void)
{
  struct proc *p = myproc();
  if (p->leader || p->threads)
    return -1;

  for (int i = 0; i < USTACKS; i++) {
    if (p->ustacks & (1U << i))
      continue;
    uint64 top = USTACK_TOP(i);
    if (uvmalloc(p->pagetable, top - 2 * PGSIZE, top, PTE_W) == 0)
      return -1;
    p->ustacks |= 1U << i;
    return top;
  }
  return -1;
}

uint64
sys_ustackfree(void)
{
  struct proc *p = myproc();
  uint64 top;
  argaddr(0, &top);
  for (int i = 0; i < USTACKS; i++) {
    if (top != USTACK_TOP(i) || !(p->ustacks & (1U << i)))
      continue;
    uint64 base = top - 2 * PGSIZE;
    uint64 sp = p->trapframe->sp;
    if (sp >= base && sp <= top)
      return -1;
    uvmunmap(p->pagetable, base, 2, 1);
    p->ustacks &= ~(1U << i);
    return 0;
  }
  return -1;
}
