#ifndef TINYJIT_FFI_H
#define TINYJIT_FFI_H

#include "runtime.h"

TjValue ffi_construct(VM *vm, uint32_t sid, uint32_t arg_base, uint32_t argc);
TjValue ffi_call_extern(VM *vm, uint32_t exidx, uint32_t arg_base,
                        uint32_t argc);
bool ffi_cstruct_get(VM *vm, TjValue obj, uint32_t key, TjValue *out);
bool ffi_cstruct_set(VM *vm, TjValue obj, uint32_t key, TjValue value);
bool ffi_cstruct_set_nested(VM *vm, TjValue obj, uint32_t key1,
                            uint32_t key2, TjValue value);
bool ffi_struct_name(VM *vm, uint32_t sid, const char **name, uint32_t *len);
void ffi_vm_destroy(VM *vm);

#endif /* TINYJIT_FFI_H */
