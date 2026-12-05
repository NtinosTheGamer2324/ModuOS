#ifndef MODUOS_AMD64_SYSCALL64_H
#define MODUOS_AMD64_SYSCALL64_H

#include <stdint.h>

void amd64_syscall_init(void);
void amd64_syscall_init_percpu(void);

#endif