#ifndef TINYJIT_PTHREAD_RT_H
#define TINYJIT_PTHREAD_RT_H

#include "runtime.h"

bool pthread_builtin_call(VM *vm, uint32_t bid, uint32_t arg_base,
                          uint32_t argc, TjValue *out);
TjValue pthread_spawn_call(VM *vm, uint32_t fid, TjValue closure_env,
                           uint32_t arg_base, uint32_t argc);
bool pthread_try_join_value(VM *vm, TjValue handle, TjValue *out);
void pthread_vm_destroy(VM *vm);
void pthread_vm_after_fork(VM *vm);

/* Serialize language-level output from concurrent worker VMs. */
void tj_io_lock(void);
void tj_io_unlock(void);

#endif /* TINYJIT_PTHREAD_RT_H */
