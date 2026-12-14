#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"
#include "user/uthread.h"

// Matches thread_switch.S. The compiler saves caller-saved registers.
struct thread_context {
  uint64 ra;
  uint64 sp;
  uint64 s[12];
};

struct thread {
  struct thread_context context;
  void (*start)(void *);
  void *arg;
  int runnable;
  void *stack_top;
};

static struct thread threads[USTACKS];
static struct thread_context scheduler;
static struct thread *current;

void thread_switch(struct thread_context *, struct thread_context *);

static void
thread_start(void)
{
  current->start(current->arg);
  current->runnable = 0;
  thread_switch(&current->context, &scheduler);
  exit(1); // A finished context must never be scheduled again.
}

int
thread_create(void (*start)(void *), void *arg)
{
  if (start == 0)
    return -1;

  for (int i = 0; i < USTACKS; i++) {
    struct thread *t = &threads[i];
    if (t->stack_top)
      continue;

    void *top = ustackalloc();
    if (top == (void *)-1)
      return -1;
    t->stack_top = top;

    memset(&t->context, 0, sizeof(t->context));
    t->context.ra = (uint64)thread_start;
    t->context.sp = (uint64)top;
    t->start = start;
    t->arg = arg;
    t->runnable = 1;
    return i;
  }
  return -1;
}

void
thread_yield(void)
{
  if (current)
    thread_switch(&current->context, &scheduler);
}

void
thread_run(void)
{
  if (current)
    return;

  for (;;) {
    int ran = 0;
    for (int i = 0; i < USTACKS; i++) {
      if (!threads[i].runnable)
        continue;
      ran = 1;
      current = &threads[i];
      thread_switch(&scheduler, &current->context);
      current = 0;
    }
    if (!ran)
      break;
  }
  // Reap after the scheduling loop so yielding and switching never
  // require a kernel entry. We are back on the main stack here.
  for (int i = 0; i < USTACKS; i++) {
    struct thread *t = &threads[i];
    if (t->stack_top && ustackfree(t->stack_top) == 0)
      t->stack_top = 0;
  }
}
