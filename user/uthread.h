#ifndef XV6_UTHREAD_H
#define XV6_UTHREAD_H

int thread_create(void (*start)(void *), void *arg);
void thread_yield(void);
void thread_run(void);

#endif
