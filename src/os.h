#ifndef TINYJIT_OS_H
#define TINYJIT_OS_H

#include "runtime.h"

/*
 * Process, environment, filesystem, path, time, crypto, URL and minimal HTTP
 * builtins.  Returns true when `bid` belongs to this module and writes the
 * result to `out`.
 */
bool os_builtin_call(VM *vm, uint32_t bid, uint32_t arg_base, uint32_t argc,
                     TjValue *out);
bool tj_os_async_wait_pid(VM *vm, int pid, uint64_t timeout_ms,
                          bool has_timeout, bool *timed_out);
void os_vm_destroy(VM *vm);

#endif /* TINYJIT_OS_H */
