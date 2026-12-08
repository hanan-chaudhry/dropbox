#ifndef WORKER_H
#define WORKER_H

#include"common.h"
void worker_execute(Storage *st, Task *t);
void *worker_main(void *arg);

#endif