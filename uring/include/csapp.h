/*
 * Minimal stand-in for csapp.h so account.c compiles unchanged.
 * The uring server does not use csapp's wrappers, which exit(0) on error.
 */
#ifndef URING_CSAPP_SHIM_H
#define URING_CSAPP_SHIM_H

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static inline void *Malloc(size_t n) { return malloc(n); }
static inline void Free(void *p) { free(p); }

#endif
