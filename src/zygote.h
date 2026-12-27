#ifndef TINYJIT_ZYGOTE_H
#define TINYJIT_ZYGOTE_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

/*
 * Start a prewarmed zygote server.  `vm` must already have completed its
 * top-level bootstrap (tj_vm_run) and must be quiescent: no active fibers,
 * pthread workers, network event loops, or child processes.  Each client
 * connection is handled in a fresh COW child process.
 */
int tj_zygote_serve(const char *socket_path, VM *vm);

/*
 * Submit one task to a zygote server.  Integer arguments are passed to the
 * named task function in order and are also exposed through arg(); an
 * optional string is appended as the final function argument and exposed
 * through str_arg().  Returns 0 on success, 1 on VM error, 2 on local/
 * protocol error.
 */
int tj_zygote_call(const char *socket_path, const char *function_name,
                   const int32_t *int_args, uint32_t n_int_args,
                   const char *str_arg, bool has_str_arg);

#endif /* TINYJIT_ZYGOTE_H */
