#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "module_cache.h"
#include "runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

_Static_assert(TJ_JIT_HELPER_SLOTS == (uint32_t)TJ_RT_HELPER_COUNT,
               "update TJ_JIT_HELPER_SLOTS when runtime helper table grows");
_Static_assert(TJ_JIT_COLD_STUB_SLOTS == (uint32_t)TJ_COLD_STUB_COUNT,
               "update TJ_JIT_COLD_STUB_SLOTS when cold stub table grows");

#if defined(__linux__)
#include <sys/syscall.h>
#endif

#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#if defined(MSG_NOSIGNAL)
#define TJ_SOCKET_SEND_FLAGS MSG_NOSIGNAL
#else
#define TJ_SOCKET_SEND_FLAGS 0
#endif

typedef struct {
  uint64_t dev;
  uint64_t ino;
  uint64_t size;
  int64_t mtime_sec;
  int64_t mtime_nsec;
  int64_t ctime_sec;
  int64_t ctime_nsec;
  uint64_t hash;
  uint32_t path_off;
  uint32_t path_len;
} TjArtifactDep;

_Static_assert(sizeof(TjArtifactHeader) == 216u,
               "module artifact header layout changed");
_Static_assert(sizeof(TjArtifactDep) == 72u,
               "module artifact dependency record layout changed");
_Static_assert(sizeof(TjJitCodeBlob) == 128u,
               "JIT code blob header layout changed");
_Static_assert(offsetof(TjJitCodeBlob, abi_sig) == 96u,
               "JIT code blob ABI signature offset changed");
_Static_assert(offsetof(TjJitCodeBlob, blob_hash) == 120u,
               "JIT code blob hash offset changed");
_Static_assert(sizeof(TjJitReloc) == 16u,
               "JIT relocation record layout changed");

static void put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put64(uint8_t *p, uint64_t v) {
  put32(p, (uint32_t)v);
  put32(p + 4, (uint32_t)(v >> 32));
}

static uint64_t get64(const uint8_t *p) {
  return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

static size_t align8(size_t v) {
  return (v + 7u) & ~(size_t)7u;
}

static uint64_t hash_u32_le(uint64_t h, uint32_t v) {
  uint8_t b[4];
  b[0] = (uint8_t)(v & 0xFFu);
  b[1] = (uint8_t)((v >> 8) & 0xFFu);
  b[2] = (uint8_t)((v >> 16) & 0xFFu);
  b[3] = (uint8_t)((v >> 24) & 0xFFu);
  return tj_hash64_update(h, b, sizeof(b));
}

static uint64_t hash_bytes_le(uint64_t h, const void *p, size_t n) {
  if (n && p) {
    h = tj_hash64_update(h, (const uint8_t *)p, n);
  }
  return h;
}

/*
 * Hash the immutable compile-time Program fields used by the Scheme C cache.
 * Artifacts precompute this once in the daemon/compiler child; clients read it
 * from the artifact header instead of rescanning every section on first JIT.
 */
uint64_t tj_program_jit_hash(const Program *p) {
  uint64_t h = 1469598103934665603ULL;
  if (!p) {
    return 0;
  }
  h = hash_u32_le(h, (uint32_t)TJ_JIT_CACHE_VERSION);
  h = hash_u32_le(h, (uint32_t)TJ_JIT_COMPILER_VERSION);
  h = hash_u32_le(h, p->code_len);
  h = hash_bytes_le(h, p->code, p->code_len);
  h = hash_u32_le(h, p->nconsts);
  h = hash_bytes_le(h, p->consts, (size_t)p->nconsts * 8u);
  h = hash_u32_le(h, p->strings_len);
  h = hash_bytes_le(h, p->strings, p->strings_len);
  h = hash_u32_le(h, p->names_len);
  h = hash_bytes_le(h, p->names, p->names_len);
  h = hash_u32_le(h, p->nkeys);
  for (uint32_t i = 0; i < p->nkeys; i++) {
    h = hash_u32_le(h, p->keys[i].off);
    h = hash_u32_le(h, p->keys[i].len);
  }
  h = hash_u32_le(h, p->asm_len);
  h = hash_bytes_le(h, p->asm_words, (size_t)p->asm_len * 4u);
  h = hash_u32_le(h, p->nasm);
  for (uint32_t i = 0; i < p->nasm; i++) {
    h = hash_u32_le(h, p->asm_snips[i].off);
    h = hash_u32_le(h, p->asm_snips[i].count);
  }
  h = hash_u32_le(h, p->nfuncs);
  for (uint32_t i = 0; i < p->nfuncs; i++) {
    const TjFunc *f = &p->funcs[i];
    h = hash_u32_le(h, f->code_off);
    h = hash_u32_le(h, f->code_len);
    h = hash_u32_le(h, f->name_off);
    h = hash_u32_le(h, f->name_len);
    h = hash_u32_le(h, f->arity);
    h = hash_u32_le(h, f->min_arity);
    h = hash_u32_le(h, f->variadic);
    h = hash_u32_le(h, f->nregs);
    h = hash_u32_le(h, (uint32_t)f->flags & TJ_JIT_STATIC_FUNC_FLAGS);
    h = hash_u32_le(h, f->reserved);
  }
  h = hash_u32_le(h, p->entry_fn);
  h = hash_u32_le(h, p->scalarized_objects);
  h = hash_u32_le(h, p->nexterns);
  for (uint32_t i = 0; i < p->nexterns; i++) {
    const TjExtern *ex = &p->externs[i];
    h = hash_u32_le(h, ex->lib_off);
    h = hash_u32_le(h, ex->sym_off);
    h = hash_u32_le(h, ex->lib_len);
    h = hash_u32_le(h, ex->sym_len);
    h = hash_u32_le(h, ex->ret_type);
    h = hash_u32_le(h, ex->nargs);
    h = hash_u32_le(h, ex->reserved);
    for (uint32_t a = 0; a < TJ_FFI_MAX_ARGS; a++) {
      h = hash_u32_le(h, ex->arg_types[a]);
    }
  }
  h = hash_u32_le(h, p->nffi_structs);
  for (uint32_t i = 0; i < p->nffi_structs; i++) {
    const TjFfiStruct *st = &p->ffi_structs[i];
    h = hash_u32_le(h, st->size);
    h = hash_u32_le(h, st->align);
    h = hash_u32_le(h, st->nfields);
    for (uint32_t k = 0; k < st->nfields; k++) {
      const TjFfiField *f = &st->fields[k];
      h = hash_u32_le(h, f->off);
      h = hash_u32_le(h, f->size);
      h = hash_u32_le(h, f->type);
      h = hash_u32_le(h, f->key);
    }
  }
  h = hash_u32_le(h, (uint32_t)TJ_RT_HELPER_COUNT);
  h = hash_u32_le(h, TJ_JIT_DEOPT_ABI);
  h = hash_u32_le(h, TJ_JIT_GC_ROOT_ABI);
  return h;
}

static bool failf(char *err, size_t errcap, const char *msg) {
  if (err && errcap) {
    snprintf(err, errcap, "%s", msg);
  }
  return false;
}

static void cache_release_allocator_pages(void) {
#if defined(__APPLE__)
  malloc_zone_pressure_relief(malloc_default_zone(), 0);
#elif defined(__GLIBC__)
  malloc_trim(0);
#endif
}

uint64_t tj_module_artifact_hash(const uint8_t *data, size_t size) {
  uint64_t h = 1469598103934665603ULL;
  size_t hash_off = offsetof(TjArtifactHeader, hash64);
  if (size <= hash_off) {
    return tj_hash64_update(h, data, size);
  }
  h = tj_hash64_update(h, data, hash_off);
  size_t skip = hash_off + 8u;
  if (size > skip) {
    h = tj_hash64_update(h, data + skip, size - skip);
  }
  return h;
}

uint64_t tj_jit_blob_hash(const uint8_t *data, size_t size) {
  uint64_t h = 1469598103934665603ULL;
  size_t hash_off = offsetof(TjJitCodeBlob, blob_hash);
  if (size <= hash_off) {
    return tj_hash64_update(h, data, size);
  }
  h = tj_hash64_update(h, data, hash_off);
  size_t skip = hash_off + 8u;
  if (size > skip) {
    h = tj_hash64_update(h, data + skip, size - skip);
  }
  return h;
}

static bool jit_key_from_fields(uint32_t version, uint32_t arch,
                                uint32_t compiler_version, uint32_t fid,
                                int32_t osr_bc, uint32_t code_len,
                                uint32_t flags, uint64_t abi_sig,
                                uint64_t program_hash,
                                uint64_t feedback_hash, char *out,
                                size_t cap) {
  if (!out || cap == 0) {
    return false;
  }
  int n = snprintf(out, cap,
                   "%u:%08x:%08x:%u:%d:%08x:%08x:%016" PRIx64 ":%016" PRIx64
                   ":%016" PRIx64,
                   version, arch, compiler_version, fid, osr_bc, code_len,
                   flags, abi_sig, program_hash, feedback_hash);
  return n > 0 && (size_t)n < cap;
}

static bool jit_cache_key_string(const TjJitCacheKey *key, char *out,
                                 size_t cap) {
  if (!key) {
    return false;
  }
  return jit_key_from_fields(key->version, key->arch,
                             key->compiler_version, key->fid, key->osr_bc,
                             key->code_len, key->flags, key->abi_sig,
                             key->program_hash, key->feedback_hash, out, cap);
}

static void jit_blob_parse_header(const uint8_t *data, TjJitCodeBlob *h) {
  memset(h, 0, sizeof(*h));
  h->magic = get32(data + offsetof(TjJitCodeBlob, magic));
  h->version = get32(data + offsetof(TjJitCodeBlob, version));
  h->header_size = get32(data + offsetof(TjJitCodeBlob, header_size));
  h->flags = get32(data + offsetof(TjJitCodeBlob, flags));
  h->arch = get32(data + offsetof(TjJitCodeBlob, arch));
  h->compiler_version =
      get32(data + offsetof(TjJitCodeBlob, compiler_version));
  h->fid = get32(data + offsetof(TjJitCodeBlob, fid));
  h->osr_bc = (int32_t)get32(data + offsetof(TjJitCodeBlob, osr_bc));
  h->code_len = get32(data + offsetof(TjJitCodeBlob, code_len));
  h->code_size = get32(data + offsetof(TjJitCodeBlob, code_size));
  h->code_off = get32(data + offsetof(TjJitCodeBlob, code_off));
  h->osr_off = get32(data + offsetof(TjJitCodeBlob, osr_off));
  h->nregs = get32(data + offsetof(TjJitCodeBlob, nregs));
  h->frame_bytes = get32(data + offsetof(TjJitCodeBlob, frame_bytes));
  h->save_mask = get32(data + offsetof(TjJitCodeBlob, save_mask));
  h->hoist_kind = get32(data + offsetof(TjJitCodeBlob, hoist_kind));
  h->hoist_param = get32(data + offsetof(TjJitCodeBlob, hoist_param));
  h->deopt_abi = get32(data + offsetof(TjJitCodeBlob, deopt_abi));
  h->gc_root_abi = get32(data + offsetof(TjJitCodeBlob, gc_root_abi));
  h->reloc_count = get32(data + offsetof(TjJitCodeBlob, reloc_count));
  h->reloc_off = get32(data + offsetof(TjJitCodeBlob, reloc_off));
  h->total_size = get32(data + offsetof(TjJitCodeBlob, total_size));
  h->reserved = get32(data + offsetof(TjJitCodeBlob, reserved));
  h->abi_sig = get64(data + offsetof(TjJitCodeBlob, abi_sig));
  h->program_hash = get64(data + offsetof(TjJitCodeBlob, program_hash));
  h->feedback_hash = get64(data + offsetof(TjJitCodeBlob, feedback_hash));
  h->blob_hash = get64(data + offsetof(TjJitCodeBlob, blob_hash));
}

static void jit_blob_write_header(uint8_t *data, const TjJitCodeBlob *h) {
  put32(data + offsetof(TjJitCodeBlob, magic), h->magic);
  put32(data + offsetof(TjJitCodeBlob, version), h->version);
  put32(data + offsetof(TjJitCodeBlob, header_size), h->header_size);
  put32(data + offsetof(TjJitCodeBlob, flags), h->flags);
  put32(data + offsetof(TjJitCodeBlob, arch), h->arch);
  put32(data + offsetof(TjJitCodeBlob, compiler_version),
        h->compiler_version);
  put32(data + offsetof(TjJitCodeBlob, fid), h->fid);
  put32(data + offsetof(TjJitCodeBlob, osr_bc), (uint32_t)h->osr_bc);
  put32(data + offsetof(TjJitCodeBlob, code_len), h->code_len);
  put32(data + offsetof(TjJitCodeBlob, code_size), h->code_size);
  put32(data + offsetof(TjJitCodeBlob, code_off), h->code_off);
  put32(data + offsetof(TjJitCodeBlob, osr_off), h->osr_off);
  put32(data + offsetof(TjJitCodeBlob, nregs), h->nregs);
  put32(data + offsetof(TjJitCodeBlob, frame_bytes), h->frame_bytes);
  put32(data + offsetof(TjJitCodeBlob, save_mask), h->save_mask);
  put32(data + offsetof(TjJitCodeBlob, hoist_kind), h->hoist_kind);
  put32(data + offsetof(TjJitCodeBlob, hoist_param), h->hoist_param);
  put32(data + offsetof(TjJitCodeBlob, deopt_abi), h->deopt_abi);
  put32(data + offsetof(TjJitCodeBlob, gc_root_abi), h->gc_root_abi);
  put32(data + offsetof(TjJitCodeBlob, reloc_count), h->reloc_count);
  put32(data + offsetof(TjJitCodeBlob, reloc_off), h->reloc_off);
  put32(data + offsetof(TjJitCodeBlob, total_size), h->total_size);
  put32(data + offsetof(TjJitCodeBlob, reserved), h->reserved);
  put64(data + offsetof(TjJitCodeBlob, abi_sig), h->abi_sig);
  put64(data + offsetof(TjJitCodeBlob, program_hash), h->program_hash);
  put64(data + offsetof(TjJitCodeBlob, feedback_hash), h->feedback_hash);
  put64(data + offsetof(TjJitCodeBlob, blob_hash), h->blob_hash);
}

static bool jit_blob_validate_impl(const uint8_t *data, size_t size,
                                   const TjJitCacheKey *key,
                                   TjJitCodeBlob *out, char *err,
                                   size_t errcap) {
  if (!data || size < sizeof(TjJitCodeBlob)) {
    return failf(err, errcap, "JIT blob is too small");
  }
  if (size > TJ_JIT_MAX_BLOB_SIZE) {
    return failf(err, errcap, "JIT blob is too large");
  }
  TjJitCodeBlob h;
  jit_blob_parse_header(data, &h);
  if (h.magic != TJ_JIT_BLOB_MAGIC ||
      h.version != TJ_JIT_CACHE_VERSION ||
      h.header_size != sizeof(TjJitCodeBlob)) {
    return failf(err, errcap, "invalid JIT blob header");
  }
  if (h.total_size != (uint64_t)size) {
    return failf(err, errcap, "JIT blob size mismatch");
  }
  if (h.arch != TJ_JIT_ARCH_ARM64 ||
      h.compiler_version != TJ_JIT_COMPILER_VERSION) {
    return failf(err, errcap, "JIT blob architecture/compiler mismatch");
  }
  if (h.flags & ~TJ_JIT_BLOB_FLAG_FAST_NATIVE) {
    return failf(err, errcap, "JIT blob has unknown flags");
  }
  if (h.osr_bc < -1 ||
      (h.osr_bc >= 0 && (uint32_t)h.osr_bc > h.code_len)) {
    return failf(err, errcap, "JIT blob has invalid OSR bytecode offset");
  }
  if (h.blob_hash != tj_jit_blob_hash(data, size)) {
    return failf(err, errcap, "JIT blob hash mismatch");
  }
  if (h.code_size == 0 || (h.code_size & 3u) ||
      h.code_size > TJ_JIT_MAX_BLOB_SIZE ||
      h.code_off != align8(sizeof(TjJitCodeBlob))) {
    return failf(err, errcap, "JIT blob code range is invalid");
  }
  if ((uint64_t)h.code_off + (uint64_t)h.code_size > size) {
    return failf(err, errcap, "JIT blob code exceeds blob size");
  }
  uint64_t expect_reloc_off =
      align8((uint64_t)h.code_off + (uint64_t)h.code_size);
  if (h.reloc_off != expect_reloc_off ||
      h.reloc_count > TJ_JIT_MAX_BLOB_SIZE / sizeof(TjJitReloc)) {
    return failf(err, errcap, "JIT blob relocation table is invalid");
  }
  uint64_t expect_total =
      align8((uint64_t)h.reloc_off +
             (uint64_t)h.reloc_count * sizeof(TjJitReloc));
  if (h.total_size != expect_total || expect_total > TJ_JIT_MAX_BLOB_SIZE) {
    return failf(err, errcap, "JIT blob total size is invalid");
  }
  if (h.nregs > 255u || h.frame_bytes < 32u ||
      h.frame_bytes > (1024u * 1024u) || (h.frame_bytes & 15u) != 0 ||
      h.save_mask > 0x7Fu || h.hoist_kind > 255u ||
      h.hoist_param > 255u || h.deopt_abi != TJ_JIT_DEOPT_ABI ||
      h.gc_root_abi != TJ_JIT_GC_ROOT_ABI) {
    return failf(err, errcap, "JIT blob runtime metadata is invalid");
  }
  if ((h.flags & TJ_JIT_BLOB_FLAG_FAST_NATIVE) && h.osr_bc >= 0) {
    return failf(err, errcap, "fast-native JIT blob cannot have OSR");
  }
  if (h.osr_bc < 0 && h.osr_off != 0) {
    return failf(err, errcap, "non-OSR JIT blob has an OSR entry");
  }
  if (h.osr_off &&
      (h.osr_off >= h.code_size || (h.osr_off & 3u) != 0)) {
    return failf(err, errcap, "JIT blob OSR entry is out of range");
  }
  if (key) {
    if (key->version != TJ_JIT_CACHE_VERSION ||
        key->arch != h.arch ||
        key->compiler_version != h.compiler_version ||
        key->fid != h.fid || key->osr_bc != h.osr_bc ||
        key->code_len != h.code_len || key->abi_sig != h.abi_sig ||
        key->program_hash != h.program_hash ||
        key->feedback_hash != h.feedback_hash ||
        key->flags != h.reserved) {
      return failf(err, errcap, "JIT blob cache key mismatch");
    }
  }
  for (uint32_t i = 0; i < h.reloc_count; i++) {
    const uint8_t *r = data + h.reloc_off +
                       (size_t)i * sizeof(TjJitReloc);
    uint32_t off = get32(r + 0);
    uint32_t kind = get32(r + 4);
    uint32_t helper = get32(r + 8);
    uint32_t reserved = get32(r + 12);
    if (reserved != 0 || (off & 3u) != 0 || off > h.code_size ||
        h.code_size - off < 4u) {
      return failf(err, errcap, "JIT relocation offset is invalid");
    }
    switch (kind) {
      case TJ_JIT_RELOC_HELPER_TABLE:
        if (helper >= TJ_JIT_HELPER_SLOTS) {
          return failf(err, errcap, "JIT helper relocation is invalid");
        }
        break;
      case TJ_JIT_RELOC_COLD_STUB:
        if (helper >= TJ_JIT_COLD_STUB_SLOTS) {
          return failf(err, errcap, "JIT cold-stub relocation is invalid");
        }
        break;
      case TJ_JIT_RELOC_NUMERIC_STUB:
        if ((int)helper < (int)OP_ADD || (int)helper > (int)OP_GE) {
          return failf(err, errcap, "JIT numeric-stub relocation is invalid");
        }
        break;
      case TJ_JIT_RELOC_NUMERIC_NEG:
      case TJ_JIT_RELOC_NUMERIC_SQRT:
        if (helper != 0) {
          return failf(err, errcap, "JIT unary relocation is invalid");
        }
        break;
      default:
        return failf(err, errcap, "unknown JIT relocation kind");
    }
  }
  if (out) {
    *out = h;
  }
  return true;
}

uint8_t *tj_jit_blob_build(const TjJitCacheKey *key, uint32_t flags,
                           uint32_t osr_off, uint32_t nregs,
                           uint32_t frame_bytes, uint32_t save_mask,
                           uint32_t hoist_kind, uint32_t hoist_param,
                           const uint32_t *code_words, uint32_t code_size,
                           const TjJitReloc *relocs, uint32_t nrelocs,
                           size_t *out_size, char *err, size_t errcap) {
  if (out_size) {
    *out_size = 0;
  }
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!key || !out_size || !code_words || code_size == 0 ||
      (code_size & 3u) != 0 || (nrelocs && !relocs)) {
    failf(err, errcap, "invalid JIT blob build arguments");
    return NULL;
  }
  if (key->version != TJ_JIT_CACHE_VERSION ||
      key->arch != TJ_JIT_ARCH_ARM64 ||
      key->compiler_version != TJ_JIT_COMPILER_VERSION) {
    failf(err, errcap, "invalid JIT blob cache key");
    return NULL;
  }
  if (code_size > TJ_JIT_MAX_BLOB_SIZE ||
      nrelocs > TJ_JIT_MAX_BLOB_SIZE / sizeof(TjJitReloc)) {
    failf(err, errcap, "JIT blob is too large");
    return NULL;
  }
  uint64_t code_off = align8(sizeof(TjJitCodeBlob));
  uint64_t reloc_off = align8(code_off + code_size);
  uint64_t total64 =
      align8(reloc_off + (uint64_t)nrelocs * sizeof(TjJitReloc));
  if (total64 > TJ_JIT_MAX_BLOB_SIZE || total64 > SIZE_MAX) {
    failf(err, errcap, "JIT blob is too large");
    return NULL;
  }
  size_t total = (size_t)total64;
  uint8_t *blob = calloc(1, total);
  if (!blob) {
    failf(err, errcap, "out of memory building JIT blob");
    return NULL;
  }
  TjJitCodeBlob h;
  memset(&h, 0, sizeof(h));
  h.magic = TJ_JIT_BLOB_MAGIC;
  h.version = TJ_JIT_CACHE_VERSION;
  h.header_size = (uint32_t)sizeof(h);
  h.flags = flags;
  h.arch = key->arch;
  h.compiler_version = key->compiler_version;
  h.fid = key->fid;
  h.osr_bc = key->osr_bc;
  h.code_len = key->code_len;
  h.code_size = code_size;
  h.code_off = (uint32_t)code_off;
  h.osr_off = osr_off;
  h.nregs = nregs;
  h.frame_bytes = frame_bytes;
  h.save_mask = save_mask;
  h.hoist_kind = hoist_kind;
  h.hoist_param = hoist_param;
  h.deopt_abi = TJ_JIT_DEOPT_ABI;
  h.gc_root_abi = TJ_JIT_GC_ROOT_ABI;
  h.reloc_count = nrelocs;
  h.reloc_off = (uint32_t)reloc_off;
  h.total_size = (uint32_t)total;
  h.reserved = key->flags;
  h.abi_sig = key->abi_sig;
  h.program_hash = key->program_hash;
  h.feedback_hash = key->feedback_hash;
  uint32_t code_words_n = code_size / 4u;
  for (uint32_t i = 0; i < code_words_n; i++) {
    put32(blob + code_off + (size_t)i * 4u, code_words[i]);
  }
  for (uint32_t i = 0; i < nrelocs; i++) {
    uint8_t *r = blob + reloc_off + (size_t)i * sizeof(TjJitReloc);
    put32(r + 0, relocs[i].offset);
    put32(r + 4, relocs[i].kind);
    put32(r + 8, relocs[i].helper);
    put32(r + 12, relocs[i].reserved);
  }
  h.blob_hash = 0;
  jit_blob_write_header(blob, &h);
  h.blob_hash = tj_jit_blob_hash(blob, total);
  put64(blob + offsetof(TjJitCodeBlob, blob_hash), h.blob_hash);
  if (!jit_blob_validate_impl(blob, total, key, NULL, err, errcap)) {
    free(blob);
    return NULL;
  }
  *out_size = total;
  return blob;
}

bool tj_jit_blob_validate(const uint8_t *data, size_t size,
                          const TjJitCacheKey *key, char *err,
                          size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!key) {
    return failf(err, errcap, "JIT blob validation requires a cache key");
  }
  return jit_blob_validate_impl(data, size, key, NULL, err, errcap);
}

static uint64_t dep_paths_total(const TjImportDeps *deps) {
  if (!deps) {
    return 0;
  }
  uint64_t total = 0;
  for (uint32_t i = 0; i < deps->nfiles; i++) {
    if (!deps->files[i].path) {
      return 0;
    }
    total += (uint64_t)strlen(deps->files[i].path) + 1u;
  }
  return total;
}

uint8_t *tj_module_artifact_serialize(const Program *p,
                                      const TjImportDeps *deps,
                                      size_t *out_size, char *err,
                                      size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!p || !out_size) {
    failf(err, errcap, "invalid artifact serialize arguments");
    return NULL;
  }
  uint32_t dep_count = deps ? deps->nfiles : 0u;
  uint64_t dep_paths_len = dep_paths_total(deps);
  uint64_t nffi_fields = 0;
  for (uint32_t i = 0; i < p->nffi_structs; i++) {
    nffi_fields += p->ffi_structs[i].nfields;
  }
  if (nffi_fields > UINT32_MAX) {
    failf(err, errcap, "too many FFI fields");
    return NULL;
  }
  TjArtifactHeader h;
  memset(&h, 0, sizeof(h));
  h.magic = TJ_ARTIFACT_MAGIC;
  h.version = TJ_ARTIFACT_VERSION;
  h.header_size = (uint32_t)sizeof(h);
  h.graph_hash = deps ? deps->graph_hash : 0;
  h.jit_program_hash = tj_program_jit_hash(p);
  h.code_len = p->code_len;
  h.nconsts = p->nconsts;
  h.strings_len = p->strings_len;
  h.names_len = p->names_len;
  h.nkeys = p->nkeys;
  h.asm_len = p->asm_len;
  h.nasm = p->nasm;
  h.nfuncs = p->nfuncs;
  h.entry_fn = p->entry_fn;
  h.scalarized_objects = p->scalarized_objects;
  h.nexterns = p->nexterns;
  h.nffi_structs = p->nffi_structs;
  h.nffi_fields = (uint32_t)nffi_fields;
  h.dep_count = dep_count;
  h.dep_paths_len = dep_paths_len;

  uint64_t cur = sizeof(h);
#define TJ_SEC(field, bytes)                                                \
  do {                                                                      \
    uint64_t tj_bytes = (uint64_t)(bytes);                                  \
    if (cur > UINT64_MAX - tj_bytes - 8u) {                                 \
      failf(err, errcap, "artifact is too large");                          \
      return NULL;                                                          \
    }                                                                       \
    h.field = cur;                                                          \
    cur = align8((size_t)(cur + tj_bytes));                                 \
  } while (0)

  TJ_SEC(off_code, p->code_len);
  TJ_SEC(off_consts, (uint64_t)p->nconsts * 8u);
  TJ_SEC(off_strings, p->strings_len);
  TJ_SEC(off_names, p->names_len);
  TJ_SEC(off_keys, (uint64_t)p->nkeys * 8u);
  TJ_SEC(off_asm_words, (uint64_t)p->asm_len * 4u);
  TJ_SEC(off_asm_snips, (uint64_t)p->nasm * 8u);
  TJ_SEC(off_funcs, (uint64_t)p->nfuncs * sizeof(TjFunc));
  TJ_SEC(off_externs, (uint64_t)p->nexterns * 32u);
  TJ_SEC(off_ffi_structs, (uint64_t)p->nffi_structs * 16u);
  TJ_SEC(off_ffi_fields, nffi_fields * 16u);
  TJ_SEC(off_dep_records, (uint64_t)dep_count * sizeof(TjArtifactDep));
  TJ_SEC(off_dep_paths, dep_paths_len);
  if (cur > SIZE_MAX) {
    failf(err, errcap, "artifact is too large");
    return NULL;
  }
  size_t total = (size_t)cur;
  h.total_size = (uint64_t)total;
  uint8_t *blob = calloc(1, total);
  if (!blob) {
    failf(err, errcap, "out of memory creating artifact");
    return NULL;
  }
  memcpy(blob, &h, sizeof(h));
  if (p->code_len && p->code) {
    memcpy(blob + h.off_code, p->code, p->code_len);
  }
  for (uint32_t i = 0; i < p->nconsts * 2u; i++) {
    put32(blob + h.off_consts + (size_t)i * 4u,
          p->consts ? p->consts[i] : 0u);
  }
  if (p->strings_len && p->strings) {
    memcpy(blob + h.off_strings, p->strings, p->strings_len);
  }
  if (p->names_len && p->names) {
    memcpy(blob + h.off_names, p->names, p->names_len);
  }
  for (uint32_t i = 0; i < p->nkeys; i++) {
    uint8_t *q = blob + h.off_keys + (size_t)i * 8u;
    put32(q, p->keys[i].off);
    put32(q + 4, p->keys[i].len);
  }
  for (uint32_t i = 0; i < p->asm_len; i++) {
    put32(blob + h.off_asm_words + (size_t)i * 4u,
          p->asm_words ? p->asm_words[i] : 0u);
  }
  for (uint32_t i = 0; i < p->nasm; i++) {
    uint8_t *q = blob + h.off_asm_snips + (size_t)i * 8u;
    put32(q, p->asm_snips[i].off);
    put32(q + 4, p->asm_snips[i].count);
  }
  for (uint32_t i = 0; i < p->nfuncs; i++) {
    const TjFunc *f = &p->funcs[i];
    uint8_t *q = blob + h.off_funcs + (size_t)i * sizeof(TjFunc);
    put32(q + 0, f->code_off);
    put32(q + 4, f->code_len);
    put32(q + 8, f->name_off);
    q[12] = (uint8_t)(f->name_len & 0xFFu);
    q[13] = (uint8_t)(f->name_len >> 8);
    q[14] = f->arity;
    q[15] = f->min_arity;
    q[16] = f->variadic;
    q[17] = f->nregs;
    q[18] = (uint8_t)(f->flags & ~(F_COMPILED | F_COMPILING));
    q[19] = f->reserved;
    put32(q + 20, f->reserved2);
  }
  for (uint32_t i = 0; i < p->nexterns; i++) {
    const TjExtern *ex = &p->externs[i];
    uint8_t *q = blob + h.off_externs + (size_t)i * 32u;
    put32(q + 0, ex->lib_off);
    put32(q + 4, ex->sym_off);
    put32(q + 8, (uint32_t)ex->lib_len | ((uint32_t)ex->sym_len << 16));
    put32(q + 12, (uint32_t)ex->ret_type |
                      ((uint32_t)ex->nargs << 16) |
                      ((uint32_t)ex->reserved << 24));
    for (uint32_t a = 0; a < 4u; a++) {
      uint32_t w = (uint32_t)ex->arg_types[a * 2u] |
                   ((uint32_t)ex->arg_types[a * 2u + 1u] << 16);
      put32(q + 16 + a * 4u, w);
    }
  }
  uint32_t field_start = 0;
  for (uint32_t i = 0; i < p->nffi_structs; i++) {
    const TjFfiStruct *st = &p->ffi_structs[i];
    uint8_t *q = blob + h.off_ffi_structs + (size_t)i * 16u;
    put32(q + 0, st->size);
    put32(q + 4, st->align);
    put32(q + 8, st->nfields);
    put32(q + 12, field_start);
    for (uint32_t k = 0; k < st->nfields; k++) {
      const TjFfiField *f = &st->fields[k];
      uint8_t *fq = blob + h.off_ffi_fields +
                    (size_t)(field_start + k) * 16u;
      put32(fq + 0, f->off);
      put32(fq + 4, f->size);
      put32(fq + 8, f->type);
      put32(fq + 12, f->key);
    }
    field_start += st->nfields;
  }
  uint32_t path_off = 0;
  for (uint32_t i = 0; i < dep_count; i++) {
    const TjModuleFileInfo *fi = &deps->files[i];
    uint32_t plen = (uint32_t)strlen(fi->path) + 1u;
    uint8_t *q = blob + h.off_dep_records +
                 (size_t)i * sizeof(TjArtifactDep);
    put64(q + 0, fi->dev);
    put64(q + 8, fi->ino);
    put64(q + 16, fi->size);
    put64(q + 24, (uint64_t)fi->mtime_sec);
    put64(q + 32, (uint64_t)fi->mtime_nsec);
    put64(q + 40, (uint64_t)fi->ctime_sec);
    put64(q + 48, (uint64_t)fi->ctime_nsec);
    put64(q + 56, fi->hash);
    put32(q + 64, path_off);
    put32(q + 68, plen);
    memcpy(blob + h.off_dep_paths + path_off, fi->path, plen);
    path_off += plen;
  }
#undef TJ_SEC
  uint64_t hash = tj_module_artifact_hash(blob, total);
  h.hash64 = hash;
  memcpy(blob, &h, sizeof(h));
  *out_size = total;
  return blob;
}

static bool sec_range(const uint8_t *data, size_t size, uint64_t off,
                      uint64_t len) {
  (void)data;
  return off <= size && len <= (uint64_t)size - off;
}

static bool artifact_header_parse(const uint8_t *data, size_t size,
                                  TjArtifactHeader *out) {
  if (!data || size < sizeof(TjArtifactHeader)) {
    return false;
  }
  TjArtifactHeader h;
  memcpy(&h, data, sizeof(h));
  if (h.magic != TJ_ARTIFACT_MAGIC ||
      h.version != TJ_ARTIFACT_VERSION ||
      h.header_size != sizeof(TjArtifactHeader) ||
      h.total_size != (uint64_t)size) {
    return false;
  }
  if (h.nfuncs) {
    if (h.entry_fn >= h.nfuncs) {
      return false;
    }
  } else if (h.entry_fn != 0) {
    return false;
  }
  if ((h.off_consts & 3u) || (h.off_keys & 3u) ||
      (h.off_asm_words & 3u) || (h.off_asm_snips & 3u)) {
    return false;
  }
  if (!sec_range(data, size, h.off_code, h.code_len) ||
      !sec_range(data, size, h.off_consts, (uint64_t)h.nconsts * 8u) ||
      !sec_range(data, size, h.off_strings, h.strings_len) ||
      !sec_range(data, size, h.off_names, h.names_len) ||
      !sec_range(data, size, h.off_keys, (uint64_t)h.nkeys * 8u) ||
      !sec_range(data, size, h.off_asm_words,
                 (uint64_t)h.asm_len * 4u) ||
      !sec_range(data, size, h.off_asm_snips, (uint64_t)h.nasm * 8u) ||
      !sec_range(data, size, h.off_funcs,
                 (uint64_t)h.nfuncs * sizeof(TjFunc)) ||
      !sec_range(data, size, h.off_externs,
                 (uint64_t)h.nexterns * 32u) ||
      !sec_range(data, size, h.off_ffi_structs,
                 (uint64_t)h.nffi_structs * 16u) ||
      !sec_range(data, size, h.off_ffi_fields,
                 (uint64_t)h.nffi_fields * 16u) ||
      !sec_range(data, size, h.off_dep_records,
                 (uint64_t)h.dep_count * sizeof(TjArtifactDep)) ||
      !sec_range(data, size, h.off_dep_paths, h.dep_paths_len)) {
    return false;
  }
  const uint8_t *paths = data + h.off_dep_paths;
  for (uint32_t i = 0; i < h.dep_count; i++) {
    const uint8_t *q = data + h.off_dep_records +
                       (size_t)i * sizeof(TjArtifactDep);
    uint32_t poff = get32(q + 64);
    uint32_t plen = get32(q + 68);
    if (plen == 0 || (uint64_t)poff + plen > h.dep_paths_len ||
        paths[poff + plen - 1u] != 0) {
      return false;
    }
  }
  if (out) {
    *out = h;
  }
  return true;
}

static bool artifact_header_valid(const uint8_t *data, size_t size,
                                  TjArtifactHeader *out) {
  TjArtifactHeader h;
  if (!artifact_header_parse(data, size, &h)) {
    return false;
  }
  if (h.hash64 != tj_module_artifact_hash(data, size)) {
    return false;
  }
  if (out) {
    *out = h;
  }
  return true;
}

bool tj_module_artifact_validate(const uint8_t *data, size_t size,
                                 uint64_t expected_hash,
                                 TjArtifactHeader *out) {
  TjArtifactHeader h;
  if (!artifact_header_parse(data, size, &h)) {
    return false;
  }
  uint64_t actual = tj_module_artifact_hash(data, size);
  if (h.hash64 != actual ||
      (expected_hash != 0 && actual != expected_hash)) {
    return false;
  }
  if (out) {
    *out = h;
  }
  return true;
}

bool tj_module_artifact_parse_header(const uint8_t *data, size_t size,
                                     TjArtifactHeader *out) {
  return artifact_header_parse(data, size, out);
}

static bool artifact_load_deps_from_header(const uint8_t *data,
                                           const TjArtifactHeader *h,
                                           TjImportDeps *out) {
  if (!data || !h || !out) {
    return false;
  }
  tj_import_deps_init(out);
  out->graph_hash = h->graph_hash;
  if (h->dep_count == 0) {
    return true;
  }
  out->files = calloc(h->dep_count, sizeof(TjModuleFileInfo));
  if (!out->files) {
    return false;
  }
  out->cap = h->dep_count;
  const uint8_t *paths = data + h->off_dep_paths;
  for (uint32_t i = 0; i < h->dep_count; i++) {
    const uint8_t *q = data + h->off_dep_records +
                       (size_t)i * sizeof(TjArtifactDep);
    uint32_t poff = get32(q + 64);
    uint32_t plen = get32(q + 68);
    if (plen == 0 || (uint64_t)poff + plen > h->dep_paths_len ||
        paths[poff + plen - 1u] != 0) {
      tj_import_deps_free(out);
      return false;
    }
    TjModuleFileInfo *fi = &out->files[i];
    fi->path = strdup((const char *)(paths + poff));
    if (!fi->path) {
      tj_import_deps_free(out);
      return false;
    }
    fi->dev = get64(q + 0);
    fi->ino = get64(q + 8);
    fi->size = get64(q + 16);
    fi->mtime_sec = (int64_t)get64(q + 24);
    fi->mtime_nsec = (int64_t)get64(q + 32);
    fi->ctime_sec = (int64_t)get64(q + 40);
    fi->ctime_nsec = (int64_t)get64(q + 48);
    fi->hash = get64(q + 56);
    out->nfiles++;
  }
  return true;
}

bool tj_module_artifact_deps_fresh_validated(const uint8_t *data,
                                             size_t size,
                                             const TjArtifactHeader *h) {
  (void)size;
  if (!data || !h) {
    return false;
  }
  const uint8_t *paths = data + h->off_dep_paths;
  for (uint32_t i = 0; i < h->dep_count; i++) {
    const uint8_t *q = data + h->off_dep_records +
                       (size_t)i * sizeof(TjArtifactDep);
    uint64_t dev = get64(q + 0);
    uint64_t ino = get64(q + 8);
    uint64_t fsize = get64(q + 16);
    int64_t mtime_sec = (int64_t)get64(q + 24);
    int64_t mtime_nsec = (int64_t)get64(q + 32);
    int64_t ctime_sec = (int64_t)get64(q + 40);
    int64_t ctime_nsec = (int64_t)get64(q + 48);
    uint32_t poff = get32(q + 64);
    const char *path = (const char *)(paths + poff);
    TjModuleFileInfo now;
    memset(&now, 0, sizeof(now));
    if (!tj_module_file_stat(path, &now)) {
      return false;
    }
    bool same = now.dev == dev && now.ino == ino && now.size == fsize &&
                now.mtime_sec == mtime_sec &&
                now.mtime_nsec == mtime_nsec &&
                now.ctime_sec == ctime_sec &&
                now.ctime_nsec == ctime_nsec;
    free(now.path);
    if (!same) {
      return false;
    }
  }
  return true;
}

bool tj_module_artifact_deps_fresh(const uint8_t *data, size_t size) {
  TjArtifactHeader h;
  if (!artifact_header_valid(data, size, &h)) {
    return false;
  }
  return tj_module_artifact_deps_fresh_validated(data, size, &h);
}

Program *tj_module_artifact_open_validated(void *map, size_t size,
                                           const TjArtifactHeader *hdr,
                                           char *err, size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  const uint8_t *data = (const uint8_t *)map;
  if (!data || !hdr) {
    failf(err, errcap, "invalid module artifact");
    return NULL;
  }
  TjArtifactHeader h = *hdr;
  Program *p = calloc(1, sizeof(*p));
  if (!p) {
    failf(err, errcap, "out of memory opening artifact");
    return NULL;
  }
  p->code = h.code_len ? (uint8_t *)map + h.off_code : NULL;
  p->code_len = h.code_len;
  p->code_cap = h.code_len;
  p->consts = h.nconsts ? (uint32_t *)((uint8_t *)map + h.off_consts) : NULL;
  p->nconsts = h.nconsts;
  p->const_cap = h.nconsts * 2u;
  p->strings = h.strings_len ? (uint8_t *)map + h.off_strings : NULL;
  p->strings_len = h.strings_len;
  p->strings_cap = h.strings_len;
  p->names = h.names_len ? (uint8_t *)map + h.off_names : NULL;
  p->names_len = h.names_len;
  p->names_cap = h.names_len;
  p->keys = h.nkeys ? (TjKey *)((uint8_t *)map + h.off_keys) : NULL;
  p->nkeys = h.nkeys;
  p->key_cap = h.nkeys;
  p->asm_words =
      h.asm_len ? (uint32_t *)((uint8_t *)map + h.off_asm_words) : NULL;
  p->asm_len = h.asm_len;
  p->asm_cap = h.asm_len;
  p->asm_snips =
      h.nasm ? (TjAsmSnippet *)((uint8_t *)map + h.off_asm_snips) : NULL;
  p->nasm = h.nasm;
  p->asm_snip_cap = h.nasm;
  p->entry_fn = h.entry_fn;
  p->scalarized_objects = h.scalarized_objects;
  if (h.nfuncs) {
    p->funcs = (TjFunc *)((uint8_t *)map + h.off_funcs);
    p->func_cap = h.nfuncs;
    p->nfuncs = h.nfuncs;
  }
  if (h.nexterns) {
    p->externs = calloc(h.nexterns, sizeof(TjExtern));
    if (!p->externs) {
      goto oom;
    }
    p->extern_cap = h.nexterns;
    for (uint32_t i = 0; i < h.nexterns; i++) {
      const uint8_t *q = data + h.off_externs + (size_t)i * 32u;
      TjExtern *ex = &p->externs[i];
      ex->lib_off = get32(q + 0);
      ex->sym_off = get32(q + 4);
      uint32_t w2 = get32(q + 8);
      ex->lib_len = (uint16_t)(w2 & 0xFFFFu);
      ex->sym_len = (uint16_t)((w2 >> 16) & 0xFFFFu);
      uint32_t w3 = get32(q + 12);
      ex->ret_type = (uint16_t)(w3 & 0xFFFFu);
      ex->nargs = (uint8_t)((w3 >> 16) & 0xFFu);
      ex->reserved = (uint8_t)((w3 >> 24) & 0xFFu);
      for (uint32_t a = 0; a < 4u; a++) {
        uint32_t w = get32(q + 16 + a * 4u);
        ex->arg_types[a * 2u] = (uint16_t)(w & 0xFFFFu);
        ex->arg_types[a * 2u + 1u] = (uint16_t)((w >> 16) & 0xFFFFu);
      }
    }
    p->nexterns = h.nexterns;
  }
  if (h.nffi_structs) {
    p->ffi_structs = calloc(h.nffi_structs, sizeof(TjFfiStruct));
    if (!p->ffi_structs) {
      goto oom;
    }
    p->ffi_struct_cap = h.nffi_structs;
    for (uint32_t i = 0; i < h.nffi_structs; i++) {
      const uint8_t *q = data + h.off_ffi_structs + (size_t)i * 16u;
      TjFfiStruct *st = &p->ffi_structs[i];
      st->size = get32(q + 0);
      st->align = get32(q + 4);
      st->nfields = get32(q + 8);
      uint32_t fstart = get32(q + 12);
      if ((uint64_t)fstart + st->nfields > h.nffi_fields) {
        goto corrupt;
      }
      if (st->nfields) {
        st->fields = calloc(st->nfields, sizeof(TjFfiField));
        if (!st->fields) {
          goto oom;
        }
        for (uint32_t k = 0; k < st->nfields; k++) {
          const uint8_t *fq = data + h.off_ffi_fields +
                              (size_t)(fstart + k) * 16u;
          st->fields[k].off = get32(fq + 0);
          st->fields[k].size = get32(fq + 4);
          st->fields[k].type = (uint16_t)get32(fq + 8);
          st->fields[k].key = (uint16_t)get32(fq + 12);
        }
      }
      p->nffi_structs = i + 1u;
    }
  }
  p->artifact_map = map;
  p->artifact_map_size = size;
  p->artifact_views = true;
  p->jit_program_hash = h.jit_program_hash;
  p->jit_program_hash_valid = true;
  return p;

corrupt:
  failf(err, errcap, "corrupt module artifact metadata");
  goto cleanup;
oom:
  failf(err, errcap, "out of memory opening artifact");
cleanup:
  if (p->ffi_structs) {
    for (uint32_t i = 0; i < p->nffi_structs; i++) {
      free(p->ffi_structs[i].fields);
    }
    free(p->ffi_structs);
  }
  free(p->externs);
  free(p);
  return NULL;
}

Program *tj_module_artifact_open(void *map, size_t size, char *err,
                                 size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  TjArtifactHeader h;
  if (!artifact_header_valid((const uint8_t *)map, size, &h)) {
    failf(err, errcap, "invalid module artifact");
    return NULL;
  }
  return tj_module_artifact_open_validated(map, size, &h, err, errcap);
}

bool tj_module_artifact_store_file(const char *path, const uint8_t *data,
                                   size_t size, char *err, size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!path || !*path || !data || size == 0) {
    return failf(err, errcap, "invalid artifact file store arguments");
  }
  char tmp[PATH_MAX];
  int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
  if (n <= 0 || (size_t)n >= sizeof(tmp)) {
    return failf(err, errcap, "artifact cache path is too long");
  }
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) {
    char msg[256];
    snprintf(msg, sizeof(msg), "cannot create artifact cache temp file: %s",
             strerror(errno));
    return failf(err, errcap, msg);
  }
  const uint8_t *p = data;
  size_t left = size;
  bool ok = true;
  while (left) {
    ssize_t w = write(fd, p, left);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      ok = false;
      break;
    }
    if (w == 0) {
      ok = false;
      break;
    }
    p += (size_t)w;
    left -= (size_t)w;
  }
  if (close(fd) != 0) {
    ok = false;
  }
  if (ok && rename(tmp, path) != 0) {
    ok = false;
  }
  if (!ok) {
    int saved = errno;
    (void)unlink(tmp);
    char msg[256];
    snprintf(msg, sizeof(msg), "cannot store artifact cache file: %s",
             strerror(saved));
    return failf(err, errcap, msg);
  }
  return true;
}

Program *tj_module_artifact_open_path(const char *path, bool check_deps,
                                      char *err, size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!path || !*path) {
    failf(err, errcap, "invalid artifact path");
    return NULL;
  }
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    char msg[256];
    snprintf(msg, sizeof(msg), "cannot open artifact '%s': %s", path,
             strerror(errno));
    failf(err, errcap, msg);
    return NULL;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0) {
    close(fd);
    failf(err, errcap, "cannot stat artifact file");
    return NULL;
  }
  size_t size = (size_t)st.st_size;
  void *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (map == MAP_FAILED) {
    failf(err, errcap, "cannot map artifact file");
    return NULL;
  }
  TjArtifactHeader h;
  if (!tj_module_artifact_validate((const uint8_t *)map, size, 0, &h) ||
      (check_deps &&
       !tj_module_artifact_deps_fresh_validated((const uint8_t *)map, size,
                                                &h))) {
    munmap(map, size);
    failf(err, errcap, "artifact is invalid or stale");
    return NULL;
  }
  Program *p = tj_module_artifact_open_validated(map, size, &h, err, errcap);
  if (!p) {
    munmap(map, size);
  }
  return p;
}

bool tj_compile_file_to_artifact(const char *input_path,
                                 const char *output_path, char *err,
                                 size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!input_path || !output_path) {
    return failf(err, errcap, "missing compile-artifact path");
  }
  size_t src_len = 0;
  char *src = tj_module_cache_read_file(input_path, &src_len, NULL, err,
                                        errcap);
  if (!src) {
    return false;
  }
  TjImportDeps deps;
  tj_import_deps_init(&deps);
  Program *p = tj_compile_ex_deps(src, src_len, input_path, err, errcap,
                                  &deps);
  free(src);
  if (!p) {
    tj_import_deps_free(&deps);
    return false;
  }
  size_t blob_size = 0;
  uint8_t *blob =
      tj_module_artifact_serialize(p, &deps, &blob_size, err, errcap);
  tj_program_free(p);
  tj_import_deps_free(&deps);
  if (!blob) {
    return false;
  }
  bool ok = tj_module_artifact_store_file(output_path, blob, blob_size, err,
                                          errcap);
  free(blob);
  return ok;
}

/* ========================================================================= */
/* Cache daemon + client IPC                                                 */
/* ========================================================================= */

#define CACHE_REQ_SIZE 24u
#define CACHE_RESP_SIZE 40u
#define CACHE_MAX_PATH (1024u * 1024u)
#define CACHE_MAX_CWD (64u * 1024u)
#define CACHE_MAX_TJPATH (1024u * 1024u)
#define CACHE_STATS_PAYLOAD 128u

static bool sock_write_all(int fd, const void *buf, size_t n) {
  const uint8_t *p = (const uint8_t *)buf;
  while (n) {
    ssize_t w = send(fd, p, n, TJ_SOCKET_SEND_FLAGS);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (w == 0) {
      return false;
    }
    p += (size_t)w;
    n -= (size_t)w;
  }
  return true;
}

static bool sock_read_all(int fd, void *buf, size_t n) {
  uint8_t *p = (uint8_t *)buf;
  while (n) {
    ssize_t r = read(fd, p, n);
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (r == 0) {
      return false;
    }
    p += (size_t)r;
    n -= (size_t)r;
  }
  return true;
}

static int cache_connect(const char *socket_path) {
  if (!socket_path || !*socket_path) {
    return -1;
  }
  struct sockaddr_un sun;
  memset(&sun, 0, sizeof(sun));
  sun.sun_family = AF_UNIX;
  if (strlen(socket_path) >= sizeof(sun.sun_path)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  memcpy(sun.sun_path, socket_path, strlen(socket_path) + 1u);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
  {
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  }
#endif
  return fd;
}

typedef struct {
  char *path;
  int fd;
  pid_t pid;
} JitThreadConn;

static _Thread_local JitThreadConn g_jit_conn = {NULL, -1, 0};

static void cache_jit_conn_close(void) {
  if (g_jit_conn.fd >= 0) {
    close(g_jit_conn.fd);
  }
  free(g_jit_conn.path);
  g_jit_conn.path = NULL;
  g_jit_conn.fd = -1;
  g_jit_conn.pid = 0;
}

static int cache_jit_conn_get(const char *socket_path) {
  pid_t pid = getpid();
  if (g_jit_conn.fd >= 0 && g_jit_conn.pid == pid &&
      g_jit_conn.path && strcmp(g_jit_conn.path, socket_path) == 0) {
    return g_jit_conn.fd;
  }
  cache_jit_conn_close();
  int fd = cache_connect(socket_path);
  if (fd < 0) {
    return -1;
  }
  char *copy = strdup(socket_path);
  if (!copy) {
    close(fd);
    errno = ENOMEM;
    return -1;
  }
  g_jit_conn.path = copy;
  g_jit_conn.fd = fd;
  g_jit_conn.pid = pid;
  return fd;
}

static bool cache_send_request(int fd, uint32_t op, const char *path,
                               const char *cwd, const char *tj_path) {
  uint32_t plen = path ? (uint32_t)strlen(path) : 0u;
  uint32_t clen = cwd ? (uint32_t)strlen(cwd) : 0u;
  uint32_t tlen = tj_path ? (uint32_t)strlen(tj_path) : 0u;
  if (plen > CACHE_MAX_PATH || clen > CACHE_MAX_CWD ||
      tlen > CACHE_MAX_TJPATH) {
    return false;
  }
  uint8_t hdr[CACHE_REQ_SIZE];
  put32(hdr + 0, TJ_CACHE_DAEMON_MAGIC);
  put32(hdr + 4, TJ_CACHE_PROTO_VERSION);
  put32(hdr + 8, op);
  put32(hdr + 12, plen);
  put32(hdr + 16, clen);
  put32(hdr + 20, tlen);
  if (!sock_write_all(fd, hdr, sizeof(hdr))) {
    return false;
  }
  if (plen && !sock_write_all(fd, path, plen)) {
    return false;
  }
  if (clen && !sock_write_all(fd, cwd, clen)) {
    return false;
  }
  if (tlen && !sock_write_all(fd, tj_path, tlen)) {
    return false;
  }
  return true;
}

typedef struct {
  uint32_t op;
  char *path;
  char *cwd;
  char *tj_path;
} CacheRequest;

typedef struct {
  char *buf;
  size_t cap;
} CacheRequestArena;

static bool cache_read_request(int fd, CacheRequest *r,
                               CacheRequestArena *arena) {
  memset(r, 0, sizeof(*r));
  uint8_t hdr[CACHE_REQ_SIZE];
  if (!sock_read_all(fd, hdr, sizeof(hdr))) {
    return false;
  }
  if (get32(hdr + 0) != TJ_CACHE_DAEMON_MAGIC ||
      get32(hdr + 4) != TJ_CACHE_PROTO_VERSION) {
    return false;
  }
  r->op = get32(hdr + 8);
  uint32_t plen = get32(hdr + 12);
  uint32_t clen = get32(hdr + 16);
  uint32_t tlen = get32(hdr + 20);
  if (plen > CACHE_MAX_PATH || clen > CACHE_MAX_CWD ||
      tlen > CACHE_MAX_TJPATH ||
      (uint64_t)plen + clen + tlen > 4u * 1024u * 1024u) {
    return false;
  }
  size_t need = (size_t)plen + (size_t)clen + (size_t)tlen + 3u;
  if (arena->cap < need) {
    char *grown = realloc(arena->buf, need);
    if (!grown) {
      return false;
    }
    arena->buf = grown;
    arena->cap = need;
  }
  char *p = arena->buf;
  r->path = p;
  r->cwd = p + plen + 1u;
  r->tj_path = r->cwd + clen + 1u;
  r->path[plen] = '\0';
  r->cwd[clen] = '\0';
  r->tj_path[tlen] = '\0';
  if ((plen && !sock_read_all(fd, r->path, plen)) ||
      (clen && !sock_read_all(fd, r->cwd, clen)) ||
      (tlen && !sock_read_all(fd, r->tj_path, tlen))) {
    return false;
  }
  if ((plen && memchr(r->path, '\0', plen) != NULL) ||
      (clen && memchr(r->cwd, '\0', clen) != NULL) ||
      (tlen && memchr(r->tj_path, '\0', tlen) != NULL)) {
    return false;
  }
  return true;
}

static bool cache_send_response(int fd, uint32_t status, uint32_t flags,
                                uint64_t size, uint64_t hash,
                                const void *payload, uint32_t payload_len,
                                const char *err, int pass_fd) {
  uint8_t hdr[CACHE_RESP_SIZE];
  uint32_t elen = err ? (uint32_t)strlen(err) : 0u;
  put32(hdr + 0, TJ_CACHE_RESP_MAGIC);
  put32(hdr + 4, TJ_CACHE_PROTO_VERSION);
  put32(hdr + 8, status);
  put32(hdr + 12, flags);
  put64(hdr + 16, size);
  put64(hdr + 24, hash);
  put32(hdr + 32, payload_len);
  put32(hdr + 36, elen);
  struct iovec iov;
  iov.iov_base = hdr;
  iov.iov_len = sizeof(hdr);
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  union {
    struct cmsghdr align;
    uint8_t buf[CMSG_SPACE(sizeof(int))];
  } cbuf;
  if (pass_fd >= 0) {
    memset(&cbuf, 0, sizeof(cbuf));
    msg.msg_control = cbuf.buf;
    msg.msg_controllen = sizeof(cbuf.buf);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
  }
  for (;;) {
    ssize_t n = sendmsg(fd, &msg, 0);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if ((size_t)n < sizeof(hdr)) {
      if (!sock_write_all(fd, hdr + n, sizeof(hdr) - (size_t)n)) {
        return false;
      }
    }
    break;
  }
  if (payload && payload_len &&
      !sock_write_all(fd, payload, payload_len)) {
    return false;
  }
  if (err && elen && !sock_write_all(fd, err, elen)) {
    return false;
  }
  return true;
}

static bool cache_recv_response(int fd, uint8_t hdr[CACHE_RESP_SIZE],
                                int *out_fd, uint8_t **payload_out,
                                uint32_t *payload_len_out, char **err_out) {
  if (out_fd) {
    *out_fd = -1;
  }
  if (payload_out) {
    *payload_out = NULL;
  }
  if (payload_len_out) {
    *payload_len_out = 0;
  }
  if (err_out) {
    *err_out = NULL;
  }
  struct iovec iov;
  iov.iov_base = hdr;
  iov.iov_len = CACHE_RESP_SIZE;
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  union {
    struct cmsghdr align;
    uint8_t buf[CMSG_SPACE(sizeof(int))];
  } cbuf;
  memset(&cbuf, 0, sizeof(cbuf));
  msg.msg_control = cbuf.buf;
  msg.msg_controllen = sizeof(cbuf.buf);
  ssize_t n = -1;
  for (;;) {
    n = recvmsg(fd, &msg, 0);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (n <= 0) {
    return false;
  }
  for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm;
       cm = CMSG_NXTHDR(&msg, cm)) {
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
        cm->cmsg_len >= (socklen_t)CMSG_LEN(sizeof(int))) {
      int got = -1;
      memcpy(&got, CMSG_DATA(cm), sizeof(int));
      if (out_fd && *out_fd < 0) {
        *out_fd = got;
      } else {
        close(got);
      }
    }
  }
  if ((size_t)n < CACHE_RESP_SIZE &&
      !sock_read_all(fd, hdr + n, CACHE_RESP_SIZE - (size_t)n)) {
    return false;
  }
  if (get32(hdr + 0) != TJ_CACHE_RESP_MAGIC ||
      get32(hdr + 4) != TJ_CACHE_PROTO_VERSION) {
    return false;
  }
  uint32_t status = get32(hdr + 8);
  uint32_t plen = get32(hdr + 32);
  uint32_t elen = get32(hdr + 36);
  if (status > TJ_CACHE_STATUS_WAIT || plen > 64u * 1024u * 1024u ||
      elen > 1024u * 1024u) {
    return false;
  }
  if (plen) {
    uint8_t *buf = malloc(plen);
    if (!buf || !sock_read_all(fd, buf, plen)) {
      free(buf);
      return false;
    }
    if (payload_out) {
      *payload_out = buf;
      if (payload_len_out) {
        *payload_len_out = plen;
      }
    } else {
      free(buf);
    }
  }
  if (elen) {
    char *eb = malloc((size_t)elen + 1u);
    if (!eb || !sock_read_all(fd, eb, elen)) {
      free(eb);
      return false;
    }
    eb[elen] = '\0';
    if (err_out) {
      *err_out = eb;
    } else {
      free(eb);
    }
  }
  return true;
}

static int cache_make_shared_fd(const void *data, size_t size) {
  int fd = -1;
#if defined(__linux__) && defined(SYS_memfd_create)
  {
    extern long syscall(long number, ...);
    /* Prefer MFD_EXEC on kernels that support it; fall back for older ones. */
    fd = (int)syscall(SYS_memfd_create, "tinyjit-cache", 0x0001u | 0x0010u);
    if (fd < 0) {
      fd = (int)syscall(SYS_memfd_create, "tinyjit-cache", 0x0001u);
    }
  }
#endif
  if (fd < 0) {
    char tmpl[512];
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) {
      dir = "/tmp";
    }
    int n = snprintf(tmpl, sizeof(tmpl), "%s/tinyjit-cache-XXXXXX", dir);
    if (n <= 0 || (size_t)n >= sizeof(tmpl)) {
      return -1;
    }
    fd = mkstemp(tmpl);
    if (fd < 0) {
      snprintf(tmpl, sizeof(tmpl), "/tmp/tinyjit-cache-XXXXXX");
      fd = mkstemp(tmpl);
      if (fd < 0) {
        return -1;
      }
    }
    (void)unlink(tmpl);
  }
  if (ftruncate(fd, (off_t)size) != 0) {
    close(fd);
    return -1;
  }
  const uint8_t *p = (const uint8_t *)data;
  size_t off = 0;
  while (off < size) {
    ssize_t w = pwrite(fd, p + off, size - off, (off_t)off);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      close(fd);
      return -1;
    }
    if (w == 0) {
      close(fd);
      return -1;
    }
    off += (size_t)w;
  }
  (void)lseek(fd, 0, SEEK_SET);
  return fd;
}

typedef struct DaemonEntry {
  char *key;
  uint64_t size;
  uint64_t hash;
  int fd;
  TjImportDeps deps;
  uint64_t lru;
  struct DaemonEntry *next;
} DaemonEntry;

typedef struct JitDaemonEntry {
  char *key;
  uint64_t size;
  uint64_t hash;
  int fd;
  uint64_t lru;
  struct JitDaemonEntry *next;
} JitDaemonEntry;

#define JIT_SEEN_SLOTS 1024u
#define JIT_PENDING_SLOTS 256u

typedef struct {
  uint64_t hash;
  uint8_t count;
} JitSeenEntry;

typedef struct CompileWaiter {
  int fd;
  struct CompileWaiter *next;
} CompileWaiter;

typedef struct CompileJob {
  int result_fd;
  pid_t pid;
  char *key;
  CompileWaiter *waiters;
  uint64_t started_ms;
  struct CompileJob *next;
} CompileJob;

typedef struct {
  DaemonEntry *entries;
  uint64_t hits;
  uint64_t misses;
  uint64_t compiles;
  uint64_t invalidations;
  uint64_t evictions;
  uint64_t bytes;
  uint64_t max_bytes;
  uint64_t lru;
  uint32_t entries_count;
  JitDaemonEntry *jit_entries;
  uint64_t jit_hits;
  uint64_t jit_misses;
  uint64_t jit_puts;
  uint64_t jit_evictions;
  uint64_t jit_bytes;
  uint64_t jit_max_bytes;
  uint64_t jit_admit_limit;
  uint32_t jit_entries_count;
  JitSeenEntry *jit_seen;
  uint64_t jit_pending_hash[JIT_PENDING_SLOTS];
  uint64_t jit_pending_until_ms[JIT_PENDING_SLOTS];
  char *cache_dir;
  uint32_t compile_max;
  uint32_t active_compiles;
  CompileJob *jobs;
} CacheDaemon;

static void daemon_entry_free(DaemonEntry *e, CacheDaemon *d) {
  if (!e) {
    return;
  }
  if (d) {
    if (d->bytes >= e->size) {
      d->bytes -= e->size;
    } else {
      d->bytes = 0;
    }
    if (d->entries_count) {
      d->entries_count--;
    }
  }
  free(e->key);
  if (e->fd >= 0) {
    close(e->fd);
  }
  tj_import_deps_free(&e->deps);
  free(e);
}

static bool daemon_deps_fresh(const TjImportDeps *deps) {
  for (uint32_t i = 0; i < deps->nfiles; i++) {
    if (!tj_module_file_info_matches(&deps->files[i],
                                     deps->files[i].path)) {
      return false;
    }
  }
  return true;
}

static DaemonEntry *daemon_find(CacheDaemon *d, const char *key) {
  for (DaemonEntry *e = d->entries; e; e = e->next) {
    if (strcmp(e->key, key) == 0) {
      e->lru = ++d->lru;
      return e;
    }
  }
  return NULL;
}

static void daemon_remove(CacheDaemon *d, DaemonEntry *victim) {
  DaemonEntry **pp = &d->entries;
  while (*pp && *pp != victim) {
    pp = &(*pp)->next;
  }
  if (*pp) {
    *pp = victim->next;
    daemon_entry_free(victim, d);
  }
}

static void daemon_evict(CacheDaemon *d) {
  while (d->bytes > d->max_bytes && d->entries) {
    DaemonEntry **bestp = &d->entries;
    uint64_t best = d->entries->lru;
    for (DaemonEntry **pp = &d->entries; *pp; pp = &(*pp)->next) {
      if ((*pp)->lru < best) {
        best = (*pp)->lru;
        bestp = pp;
      }
    }
    DaemonEntry *victim = *bestp;
    *bestp = victim->next;
    d->evictions++;
    daemon_entry_free(victim, d);
  }
}

static void jit_daemon_entry_free(JitDaemonEntry *e, CacheDaemon *d) {
  if (!e) {
    return;
  }
  if (d) {
    if (d->jit_bytes >= e->size) {
      d->jit_bytes -= e->size;
    } else {
      d->jit_bytes = 0;
    }
    if (d->jit_entries_count) {
      d->jit_entries_count--;
    }
  }
  free(e->key);
  if (e->fd >= 0) {
    close(e->fd);
  }
  free(e);
}

static JitDaemonEntry *jit_daemon_find(CacheDaemon *d, const char *key) {
  for (JitDaemonEntry *e = d->jit_entries; e; e = e->next) {
    if (strcmp(e->key, key) == 0) {
      e->lru = ++d->lru;
      return e;
    }
  }
  return NULL;
}

static void jit_daemon_remove(CacheDaemon *d, JitDaemonEntry *victim) {
  JitDaemonEntry **pp = &d->jit_entries;
  while (*pp && *pp != victim) {
    pp = &(*pp)->next;
  }
  if (*pp) {
    *pp = victim->next;
    jit_daemon_entry_free(victim, d);
  }
}

static void jit_daemon_evict(CacheDaemon *d) {
  while (d->jit_bytes > d->jit_max_bytes && d->jit_entries) {
    JitDaemonEntry **bestp = &d->jit_entries;
    uint64_t best = d->jit_entries->lru;
    for (JitDaemonEntry **pp = &d->jit_entries; *pp; pp = &(*pp)->next) {
      if ((*pp)->lru < best) {
        best = (*pp)->lru;
        bestp = pp;
      }
    }
    JitDaemonEntry *victim = *bestp;
    *bestp = victim->next;
    d->jit_evictions++;
    jit_daemon_entry_free(victim, d);
  }
}

static char *daemon_make_key(const char *path, const char *cwd,
                             const char *tj_path) {
  const char *c = cwd ? cwd : "";
  const char *t = tj_path ? tj_path : "";
  size_t n = strlen(path) + strlen(c) + strlen(t) + 3u;
  char *k = malloc(n);
  if (k) {
    snprintf(k, n, "%s\n%s\n%s", path, c, t);
  }
  return k;
}

static char *daemon_disk_path(const char *dir, const char *key) {
  if (!dir || !*dir || !key) {
    return NULL;
  }
  uint64_t h = 1469598103934665603ULL;
  h = hash_u32_le(h, TJ_ARTIFACT_VERSION);
  h = hash_u32_le(h, TJ_CACHE_PROTO_VERSION);
  h = tj_hash64_update(h, (const uint8_t *)key, strlen(key));
  size_t n = strlen(dir) + 1u + 16u + 5u + 1u;
  char *path = malloc(n);
  if (!path) {
    return NULL;
  }
  snprintf(path, n, "%s/%016" PRIx64 ".tjma", dir, h);
  return path;
}

static char *daemon_jit_disk_path(const char *dir, const char *key) {
  if (!dir || !*dir || !key) {
    return NULL;
  }
  uint64_t h = 1469598103934665603ULL;
  h = hash_u32_le(h, TJ_JIT_CACHE_VERSION);
  h = hash_u32_le(h, TJ_CACHE_PROTO_VERSION);
  h = tj_hash64_update(h, (const uint8_t *)key, strlen(key));
  size_t n = strlen(dir) + 1u + 16u + 5u + 1u;
  char *path = malloc(n);
  if (!path) {
    return NULL;
  }
  snprintf(path, n, "%s/%016" PRIx64 ".tjmb", dir, h);
  return path;
}

static bool daemon_write_all_fd(int fd, const uint8_t *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    off += (size_t)w;
  }
  return true;
}

static void daemon_jit_disk_store(CacheDaemon *d, const char *key,
                                  const uint8_t *blob, size_t len) {
  if (!d || !d->cache_dir || !*d->cache_dir || !key || !blob || !len) {
    return;
  }
  char *path = daemon_jit_disk_path(d->cache_dir, key);
  if (!path) {
    return;
  }
  static uint64_t tmp_seq = 0;
  char tmp[PATH_MAX];
  int n = snprintf(tmp, sizeof(tmp), "%s/.tjit.%ld.%llu.tmp",
                   d->cache_dir, (long)getpid(),
                   (unsigned long long)++tmp_seq);
  if (n <= 0 || (size_t)n >= sizeof(tmp)) {
    free(path);
    return;
  }
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) {
    free(path);
    return;
  }
  bool ok = daemon_write_all_fd(fd, blob, len);
  if (close(fd) != 0) {
    ok = false;
  }
  if (ok) {
    (void)rename(tmp, path);
  } else {
    (void)unlink(tmp);
  }
  free(path);
}

/*
 * Open a persistent JIT blob and validate both its internal hash/layout and
 * its canonical cache key.  The returned regular-file fd is immutable once
 * renamed into place and can be passed directly to clients for MAP_SHARED
 * mmap, so page cache pages are shared across all runtimes on the host.
 */
static int daemon_jit_disk_load(CacheDaemon *d, const char *key,
                                uint64_t *size_out, uint64_t *hash_out) {
  if (!d || !d->cache_dir || !*d->cache_dir || !key) {
    return -1;
  }
  char *path = daemon_jit_disk_path(d->cache_dir, key);
  if (!path) {
    return -1;
  }
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    free(path);
    return -1;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0 ||
      (uint64_t)st.st_size > TJ_JIT_MAX_BLOB_SIZE) {
    close(fd);
    (void)unlink(path);
    free(path);
    return -1;
  }
  size_t size = (size_t)st.st_size;
  void *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    close(fd);
    free(path);
    return -1;
  }
  TjJitCodeBlob h;
  char err[256];
  err[0] = '\0';
  char canonical[TJ_JIT_KEY_HEX_MAX];
  bool ok = jit_blob_validate_impl((const uint8_t *)map, size, NULL, &h,
                                   err, sizeof(err)) &&
            jit_key_from_fields(h.version, h.arch, h.compiler_version,
                                h.fid, h.osr_bc, h.code_len, h.reserved,
                                h.abi_sig, h.program_hash, h.feedback_hash,
                                canonical, sizeof(canonical)) &&
            strcmp(canonical, key) == 0;
  munmap(map, size);
  if (!ok) {
    close(fd);
    (void)unlink(path);
    free(path);
    return -1;
  }
  free(path);
  if (size_out) {
    *size_out = size;
  }
  if (hash_out) {
    *hash_out = h.blob_hash;
  }
  return fd;
}

/*
 * Return a persistent artifact file fd on a valid, dependency-fresh hit.
 * The fd stays owned by the memory LRU entry once installed.
 */
static int daemon_disk_load(CacheDaemon *d, const char *key,
                            size_t *out_size, uint64_t *out_hash,
                            TjImportDeps *out_deps) {
  if (!d->cache_dir || !*d->cache_dir) {
    return -1;
  }
  char *path = daemon_disk_path(d->cache_dir, key);
  if (!path) {
    return -1;
  }
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    free(path);
    return -1;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0) {
    close(fd);
    free(path);
    return -1;
  }
  size_t size = (size_t)st.st_size;
  void *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    close(fd);
    free(path);
    return -1;
  }
  TjArtifactHeader h;
  bool ok = tj_module_artifact_validate((const uint8_t *)map, size, 0, &h) &&
            tj_module_artifact_deps_fresh_validated((const uint8_t *)map,
                                                    size, &h) &&
            artifact_load_deps_from_header((const uint8_t *)map, &h,
                                           out_deps);
  munmap(map, size);
  if (!ok) {
    close(fd);
    (void)unlink(path);
    free(path);
    return -1;
  }
  free(path);
  *out_size = size;
  *out_hash = h.hash64;
  return fd;
}

static uint64_t daemon_jit_seen_hash(const char *key) {
  uint64_t h = 1469598103934665603ULL;
  return tj_hash64_update(h, (const uint8_t *)key, strlen(key));
}

static uint64_t cache_now_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/*
 * Singleflight for concurrent JIT misses.  The first GET reserves the key and
 * returns MISS; later GETs for the same key return WAIT and retry once the
 * first client publishes the blob.  No daemon thread blocks while a client
 * compiles, and the reservation expires if that client crashes or declines
 * admission.
 */
static bool daemon_jit_pending_active(CacheDaemon *d, const char *key) {
  uint64_t h = daemon_jit_seen_hash(key);
  size_t slot = (size_t)h & (JIT_PENDING_SLOTS - 1u);
  uint64_t now = cache_now_ms();
  if (d->jit_pending_hash[slot] == h &&
      d->jit_pending_until_ms[slot] > now) {
    return true;
  }
  if (d->jit_pending_until_ms[slot] <= now) {
    d->jit_pending_hash[slot] = 0;
    d->jit_pending_until_ms[slot] = 0;
  }
  return false;
}

static void daemon_jit_pending_set(CacheDaemon *d, const char *key) {
  uint64_t h = daemon_jit_seen_hash(key);
  size_t slot = (size_t)h & (JIT_PENDING_SLOTS - 1u);
  d->jit_pending_hash[slot] = h;
  d->jit_pending_until_ms[slot] = cache_now_ms() + 1000u;
}

static void daemon_jit_pending_clear(CacheDaemon *d, const char *key) {
  uint64_t h = daemon_jit_seen_hash(key);
  size_t slot = (size_t)h & (JIT_PENDING_SLOTS - 1u);
  if (d->jit_pending_hash[slot] == h) {
    d->jit_pending_hash[slot] = 0;
    d->jit_pending_until_ms[slot] = 0;
  }
}

static uint8_t daemon_jit_seen_count(CacheDaemon *d, const char *key) {
  if (!d->jit_seen || !key) {
    return 0;
  }
  uint64_t h = daemon_jit_seen_hash(key);
  JitSeenEntry *e = &d->jit_seen[h & (JIT_SEEN_SLOTS - 1u)];
  if (e->hash != h) {
    return 0;
  }
  return e->count;
}

static void daemon_jit_seen_touch(CacheDaemon *d, const char *key) {
  if (!d->jit_seen || !key) {
    return;
  }
  uint64_t h = daemon_jit_seen_hash(key);
  JitSeenEntry *e = &d->jit_seen[h & (JIT_SEEN_SLOTS - 1u)];
  if (e->hash != h) {
    e->hash = h;
    e->count = 1;
  } else if (e->count < 255) {
    e->count++;
  }
}

static void cache_encode_stats(const CacheDaemon *d,
                               uint8_t payload[CACHE_STATS_PAYLOAD]) {
  memset(payload, 0, CACHE_STATS_PAYLOAD);
  put64(payload + 0, TJ_CACHE_PROTO_VERSION);
  put64(payload + 8, d->hits);
  put64(payload + 16, d->misses);
  put64(payload + 24, d->compiles);
  put64(payload + 32, d->invalidations);
  put64(payload + 40, d->evictions);
  put64(payload + 48, d->bytes);
  put64(payload + 56, d->entries_count);
  put64(payload + 64, d->max_bytes);
  put64(payload + 72, d->jit_hits);
  put64(payload + 80, d->jit_misses);
  put64(payload + 88, d->jit_puts);
  put64(payload + 96, d->jit_evictions);
  put64(payload + 104, d->jit_bytes);
  put64(payload + 112, d->jit_entries_count);
  put64(payload + 120, d->jit_max_bytes);
}

static bool cache_decode_stats(const uint8_t *p, uint32_t len,
                               TjCacheDaemonStats *out) {
  if (!out || len < CACHE_STATS_PAYLOAD) {
    return false;
  }
  memset(out, 0, sizeof(*out));
  out->version = (uint32_t)get64(p + 0);
  out->hits = get64(p + 8);
  out->misses = get64(p + 16);
  out->compiles = get64(p + 24);
  out->invalidations = get64(p + 32);
  out->evictions = get64(p + 40);
  out->bytes = get64(p + 48);
  out->entries = get64(p + 56);
  out->max_bytes = get64(p + 64);
  out->jit_hits = get64(p + 72);
  out->jit_misses = get64(p + 80);
  out->jit_puts = get64(p + 88);
  out->jit_evictions = get64(p + 96);
  out->jit_bytes = get64(p + 104);
  out->jit_entries = get64(p + 112);
  out->jit_max_bytes = get64(p + 120);
  return true;
}

static void daemon_compile_child(const CacheRequest *req,
                                 const char *cache_dir, int out_fd) {
  char err[512];
  err[0] = '\0';
  /*
   * This child exists for a single compile and exits immediately afterward;
   * keeping Phase 1 raw/expanded caches alive only duplicates the source in
   * memory and raises the cold-compile RSS peak.  Imports still resolve and
   * expand normally with the cache disabled.
   */
  tj_module_cache_configure(false, 0);
  if (req->cwd && req->cwd[0] && chdir(req->cwd) != 0) {
    snprintf(err, sizeof(err), "cache daemon chdir failed: %s",
             strerror(errno));
    goto send_error;
  }
  if (req->tj_path && req->tj_path[0]) {
    (void)setenv("TJ_PATH", req->tj_path, 1);
  } else {
    (void)unsetenv("TJ_PATH");
  }
  size_t src_len = 0;
  char *src = tj_module_cache_read_file(req->path, &src_len, NULL, err,
                                        sizeof(err));
  if (!src) {
    if (!err[0]) {
      snprintf(err, sizeof(err), "cannot read module '%s'", req->path);
    }
    goto send_error;
  }
  TjImportDeps deps;
  tj_import_deps_init(&deps);
  Program *p = tj_compile_ex_deps(src, src_len, req->path, err,
                                  sizeof(err), &deps);
  free(src);
  if (!p) {
    if (!err[0]) {
      snprintf(err, sizeof(err), "cannot compile module '%s'", req->path);
    }
    tj_import_deps_free(&deps);
    goto send_error;
  }
  size_t artifact_size = 0;
  uint8_t *blob = tj_module_artifact_serialize(p, &deps, &artifact_size,
                                               err, sizeof(err));
  tj_program_free(p);
  tj_import_deps_free(&deps);
  if (!blob) {
    goto send_error;
  }
  uint64_t ahash = tj_module_artifact_hash(blob, artifact_size);
  if (cache_dir && *cache_dir) {
    char *disk_key = daemon_make_key(req->path, req->cwd, req->tj_path);
    char *disk_path =
        disk_key ? daemon_disk_path(cache_dir, disk_key) : NULL;
    if (disk_path) {
      (void)tj_module_artifact_store_file(disk_path, blob, artifact_size,
                                          NULL, 0);
    }
    free(disk_path);
    free(disk_key);
  }
  int shared_fd = cache_make_shared_fd(blob, artifact_size);
  free(blob);
  cache_release_allocator_pages();
  if (shared_fd < 0) {
    snprintf(err, sizeof(err), "cannot create shared cache mapping: %s",
             strerror(errno));
    goto send_error;
  }
  (void)cache_send_response(out_fd, 0, TJ_ARTIFACT_VERSION, artifact_size,
                            ahash, NULL, 0, NULL, shared_fd);
  close(shared_fd);
  return;

send_error:
  (void)cache_send_response(out_fd, 1, 0, 0, 0, NULL, 0,
                            err[0] ? err : "cache compile failed", -1);
}

static CompileJob *daemon_find_job(CacheDaemon *d, const char *key) {
  for (CompileJob *j = d->jobs; j; j = j->next) {
    if (strcmp(j->key, key) == 0) {
      return j;
    }
  }
  return NULL;
}

static void daemon_job_add_waiter(CompileJob *job, int fd) {
  CompileWaiter *w = calloc(1, sizeof(*w));
  if (!w) {
    close(fd);
    return;
  }
  w->fd = fd;
  w->next = job->waiters;
  job->waiters = w;
}

static void daemon_job_remove(CacheDaemon *d, CompileJob *job) {
  CompileJob **pp = &d->jobs;
  while (*pp && *pp != job) {
    pp = &(*pp)->next;
  }
  if (*pp) {
    *pp = job->next;
  }
  if (d->active_compiles) {
    d->active_compiles--;
  }
  while (job->waiters) {
    CompileWaiter *w = job->waiters;
    job->waiters = w->next;
    close(w->fd);
    free(w);
  }
  if (job->result_fd >= 0) {
    close(job->result_fd);
  }
  free(job->key);
  free(job);
}

static void daemon_job_fail(CacheDaemon *d, CompileJob *job, const char *msg) {
  for (CompileWaiter *w = job->waiters; w; w = w->next) {
    (void)cache_send_response(w->fd, 1, 0, 0, 0, NULL, 0,
                              msg ? msg : "cache compile failed", -1);
  }
  int status = 0;
  while (waitpid(job->pid, &status, 0) < 0 && errno == EINTR) {
  }
  daemon_job_remove(d, job);
}

static CompileJob *daemon_job_spawn(CacheDaemon *d, const CacheRequest *req,
                                    const char *key, char *err,
                                    size_t errcap) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
    snprintf(err, errcap, "cache compiler socketpair failed: %s",
             strerror(errno));
    return NULL;
  }
  (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
  (void)fcntl(sv[1], F_SETFD, FD_CLOEXEC);
  pid_t pid = fork();
  if (pid < 0) {
    snprintf(err, errcap, "cache compiler fork failed: %s",
             strerror(errno));
    close(sv[0]);
    close(sv[1]);
    return NULL;
  }
  if (pid == 0) {
    close(sv[0]);
    daemon_compile_child(req, d->cache_dir, sv[1]);
    close(sv[1]);
    _exit(0);
  }
  close(sv[1]);
  CompileJob *job = calloc(1, sizeof(*job));
  if (!job) {
    close(sv[0]);
    kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    snprintf(err, errcap, "out of memory tracking cache compile");
    return NULL;
  }
  job->key = strdup(key);
  if (!job->key) {
    free(job);
    close(sv[0]);
    kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    snprintf(err, errcap, "out of memory tracking cache compile");
    return NULL;
  }
  job->pid = pid;
  job->result_fd = sv[0];
  job->started_ms = cache_now_ms();
  job->next = d->jobs;
  d->jobs = job;
  d->active_compiles++;
  return job;
}

static void daemon_job_finish(CacheDaemon *d, CompileJob *job) {
  uint8_t hdr[CACHE_RESP_SIZE];
  int shared_fd = -1;
  char *rerr = NULL;
  bool ok = cache_recv_response(job->result_fd, hdr, &shared_fd, NULL,
                                NULL, &rerr);
  close(job->result_fd);
  job->result_fd = -1;
  int status = 0;
  while (waitpid(job->pid, &status, 0) < 0 && errno == EINTR) {
  }
  if (!ok || get32(hdr + 8) != 0) {
    if (shared_fd >= 0) {
      close(shared_fd);
    }
    const char *msg =
        !ok ? "cache compiler response failed"
            : (rerr && *rerr ? rerr : "cache compiler failed");
    for (CompileWaiter *w = job->waiters; w; w = w->next) {
      (void)cache_send_response(w->fd, 1, 0, 0, 0, NULL, 0, msg, -1);
    }
    free(rerr);
    daemon_job_remove(d, job);
    return;
  }
  free(rerr);
  uint64_t size64 = get64(hdr + 16);
  uint64_t hash = get64(hdr + 24);
  if (shared_fd < 0 || size64 == 0 || size64 > SIZE_MAX) {
    if (shared_fd >= 0) {
      close(shared_fd);
    }
    daemon_job_fail(d, job, "cache compiler returned invalid artifact");
    return;
  }
  size_t size = (size_t)size64;
  struct stat st;
  if (fstat(shared_fd, &st) != 0 || (uint64_t)st.st_size != size64) {
    close(shared_fd);
    daemon_job_fail(d, job, "cache compiler artifact size mismatch");
    return;
  }
  void *map = mmap(NULL, size, PROT_READ, MAP_SHARED, shared_fd, 0);
  if (map == MAP_FAILED) {
    close(shared_fd);
    daemon_job_fail(d, job, "cache compiler artifact mmap failed");
    return;
  }
  TjArtifactHeader ah;
  TjImportDeps deps;
  tj_import_deps_init(&deps);
  bool meta_ok =
      artifact_header_parse((const uint8_t *)map, size, &ah) &&
      artifact_load_deps_from_header((const uint8_t *)map, &ah, &deps);
  munmap(map, size);
  if (!meta_ok) {
    tj_import_deps_free(&deps);
    close(shared_fd);
    daemon_job_fail(d, job, "cache compiler artifact metadata invalid");
    return;
  }
  d->compiles++;
  bool cached = false;
  if (size <= d->max_bytes) {
    DaemonEntry *ne = calloc(1, sizeof(*ne));
    if (ne) {
      ne->key = strdup(job->key);
      if (ne->key) {
        ne->size = size;
        ne->hash = hash;
        ne->fd = shared_fd;
        ne->deps = deps;
        memset(&deps, 0, sizeof(deps));
        ne->lru = ++d->lru;
        ne->next = d->entries;
        d->entries = ne;
        d->bytes += size;
        d->entries_count++;
        daemon_evict(d);
        cached = true;
      } else {
        free(ne);
      }
    }
  }
  tj_import_deps_free(&deps);
  for (CompileWaiter *w = job->waiters; w; w = w->next) {
    (void)cache_send_response(w->fd, 0, TJ_ARTIFACT_VERSION, size64, hash,
                              NULL, 0, NULL, shared_fd);
  }
  if (!cached) {
    close(shared_fd);
  }
  daemon_job_remove(d, job);
}

static bool daemon_handle_get(CacheDaemon *d, int client_fd,
                              const CacheRequest *req, bool *detached) {
  *detached = false;
  char err[512];
  err[0] = '\0';
  if (!req->path || req->path[0] != '/') {
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "cache request path must be absolute", -1);
    return true;
  }
  char *key = daemon_make_key(req->path, req->cwd, req->tj_path);
  if (!key) {
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "out of memory building cache key", -1);
    return true;
  }
  DaemonEntry *e = daemon_find(d, key);
  if (e) {
    if (daemon_deps_fresh(&e->deps)) {
      d->hits++;
      (void)cache_send_response(client_fd, 0, TJ_ARTIFACT_VERSION,
                                e->size, e->hash, NULL, 0, NULL, e->fd);
      free(key);
      return true;
    }
    d->invalidations++;
    daemon_remove(d, e);
  }
  CompileJob *job = daemon_find_job(d, key);
  if (job) {
    /* Coalesced singleflight waiter: no extra compile is needed. */
    d->hits++;
    daemon_job_add_waiter(job, client_fd);
    *detached = true;
    free(key);
    return true;
  }
  if (d->cache_dir && *d->cache_dir) {
    size_t disk_size = 0;
    uint64_t disk_hash = 0;
    TjImportDeps disk_deps;
    tj_import_deps_init(&disk_deps);
    int disk_fd = daemon_disk_load(d, key, &disk_size, &disk_hash,
                                   &disk_deps);
    if (disk_fd >= 0) {
      d->hits++;
      bool cached = false;
      if (disk_size <= d->max_bytes) {
        DaemonEntry *ne = calloc(1, sizeof(*ne));
        if (ne) {
          ne->key = key;
          key = NULL;
          ne->size = disk_size;
          ne->hash = disk_hash;
          ne->fd = disk_fd;
          ne->deps = disk_deps;
          memset(&disk_deps, 0, sizeof(disk_deps));
          ne->lru = ++d->lru;
          ne->next = d->entries;
          d->entries = ne;
          d->bytes += disk_size;
          d->entries_count++;
          daemon_evict(d);
          cached = true;
        }
      }
      tj_import_deps_free(&disk_deps);
      (void)cache_send_response(client_fd, 0, TJ_ARTIFACT_VERSION, disk_size,
                                disk_hash, NULL, 0, NULL, disk_fd);
      if (!cached) {
        close(disk_fd);
      }
      free(key);
      return true;
    }
    tj_import_deps_free(&disk_deps);
  }
  if (d->active_compiles >= d->compile_max) {
    (void)cache_send_response(client_fd, TJ_CACHE_STATUS_WAIT, 0, 0, 0,
                              NULL, 0, NULL, -1);
    free(key);
    return true;
  }
  d->misses++;
  job = daemon_job_spawn(d, req, key, err, sizeof(err));
  free(key);
  if (!job) {
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0, err, -1);
    return true;
  }
  daemon_job_add_waiter(job, client_fd);
  *detached = true;
  return true;
}

static void daemon_handle_jit_get(CacheDaemon *d, int client_fd,
                                  const CacheRequest *req) {
  if (!req->path || !req->path[0] ||
      strlen(req->path) >= TJ_JIT_KEY_HEX_MAX) {
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "invalid JIT cache key", -1);
    return;
  }
  JitDaemonEntry *e = jit_daemon_find(d, req->path);
  if (!e && d->cache_dir && *d->cache_dir) {
    uint64_t disk_size = 0;
    uint64_t disk_hash = 0;
    int disk_fd =
        daemon_jit_disk_load(d, req->path, &disk_size, &disk_hash);
    if (disk_fd >= 0) {
      if (disk_size <= d->jit_max_bytes) {
        JitDaemonEntry *ne = calloc(1, sizeof(*ne));
        char *kcopy = ne ? strdup(req->path) : NULL;
        if (ne && kcopy) {
          ne->key = kcopy;
          ne->size = disk_size;
          ne->hash = disk_hash;
          ne->fd = disk_fd;
          ne->lru = ++d->lru;
          ne->next = d->jit_entries;
          d->jit_entries = ne;
          d->jit_bytes += disk_size;
          d->jit_entries_count++;
          jit_daemon_evict(d);
          daemon_jit_pending_clear(d, req->path);
          d->jit_hits++;
          (void)cache_send_response(client_fd, 0, TJ_JIT_CACHE_VERSION,
                                    ne->size, ne->hash, NULL, 0, NULL,
                                    ne->fd);
          return;
        }
        free(kcopy);
        free(ne);
      }
      close(disk_fd);
    }
  }
  if (!e) {
    if (daemon_jit_pending_active(d, req->path)) {
      (void)cache_send_response(client_fd, TJ_CACHE_STATUS_WAIT, 0, 0, 0,
                                NULL, 0, NULL, -1);
      return;
    }
    daemon_jit_pending_set(d, req->path);
    d->jit_misses++;
    daemon_jit_seen_touch(d, req->path);
    (void)cache_send_response(client_fd, TJ_CACHE_STATUS_MISS, 0, 0, 0,
                              NULL, 0, NULL, -1);
    return;
  }
  daemon_jit_pending_clear(d, req->path);
  d->jit_hits++;
  (void)cache_send_response(client_fd, 0, TJ_JIT_CACHE_VERSION, e->size,
                            e->hash, NULL, 0, NULL, e->fd);
}

static bool daemon_handle_jit_put(CacheDaemon *d, int client_fd,
                                  const CacheRequest *req) {
  if (req->path && req->path[0]) {
    daemon_jit_pending_clear(d, req->path);
  }
  char err[512];
  err[0] = '\0';
  uint8_t len_buf[4];
  if (!sock_read_all(client_fd, len_buf, sizeof(len_buf))) {
    return false;
  }
  uint32_t blob_len = get32(len_buf);
  if (blob_len == 0 || blob_len > TJ_JIT_MAX_BLOB_SIZE) {
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "invalid JIT blob length", -1);
    return true;
  }
  uint8_t *blob = malloc(blob_len);
  if (!blob) {
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "out of memory receiving JIT blob", -1);
    return true;
  }
  if (!sock_read_all(client_fd, blob, blob_len)) {
    free(blob);
    return false;
  }
  TjJitCodeBlob h;
  if (!jit_blob_validate_impl(blob, blob_len, NULL, &h, err, sizeof(err))) {
    free(blob);
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0, err, -1);
    return true;
  }
  char canonical[TJ_JIT_KEY_HEX_MAX];
  if (!req->path || !req->path[0] ||
      strlen(req->path) >= sizeof(canonical) ||
      !jit_key_from_fields(h.version, h.arch, h.compiler_version, h.fid,
                           h.osr_bc, h.code_len, h.reserved, h.abi_sig,
                           h.program_hash, h.feedback_hash, canonical,
                           sizeof(canonical)) ||
      strcmp(req->path, canonical) != 0) {
    free(blob);
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "JIT cache key/blob mismatch", -1);
    return true;
  }
  if (blob_len > d->jit_max_bytes) {
    free(blob);
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "JIT blob exceeds cache budget", -1);
    return true;
  }
  uint64_t hash = h.blob_hash;
  JitDaemonEntry *old = jit_daemon_find(d, req->path);
  if (old && old->size == blob_len && old->hash == hash) {
    d->jit_puts++;
    free(blob);
    (void)cache_send_response(client_fd, 0, TJ_JIT_CACHE_VERSION,
                              old->size, old->hash, NULL, 0, NULL, -1);
    return true;
  }
  /*
   * Admission control: under cache pressure, OSR blobs are kept only after
   * the key has been requested more than once.  One-shot OSR functions in a
   * unique-function workload otherwise flood the LRU and spend most of their
   * time in serialization/temp-fd churn.  Normal-entry code and warm keys are
   * admitted immediately.
   */
  if (!old && h.osr_bc >= 0 &&
      daemon_jit_seen_count(d, req->path) < 2u &&
      d->jit_bytes >= d->jit_admit_limit) {
    free(blob);
    (void)cache_send_response(client_fd, TJ_CACHE_STATUS_SKIPPED, 0, 0, 0,
                              NULL, 0, NULL, -1);
    return true;
  }
  if (old) {
    jit_daemon_remove(d, old);
  }
  int shared_fd = cache_make_shared_fd(blob, blob_len);
  if (shared_fd >= 0 && d->cache_dir && *d->cache_dir) {
    daemon_jit_disk_store(d, req->path, blob, blob_len);
  }
  free(blob);
  if (shared_fd < 0) {
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "cannot create shared JIT mapping", -1);
    return true;
  }
  JitDaemonEntry *ne = calloc(1, sizeof(*ne));
  if (!ne) {
    close(shared_fd);
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "out of memory storing JIT blob", -1);
    return true;
  }
  ne->key = strdup(req->path);
  if (!ne->key) {
    close(shared_fd);
    free(ne);
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "out of memory storing JIT key", -1);
    return true;
  }
  ne->size = blob_len;
  ne->hash = hash;
  ne->fd = shared_fd;
  ne->lru = ++d->lru;
  ne->next = d->jit_entries;
  d->jit_entries = ne;
  d->jit_bytes += blob_len;
  d->jit_entries_count++;
  d->jit_puts++;
  jit_daemon_evict(d);
  (void)cache_send_response(client_fd, 0, TJ_JIT_CACHE_VERSION, blob_len,
                            hash, NULL, 0, NULL, -1);
  return true;
}

static void daemon_prepare_client(int client_fd) {
  struct timeval tv;
  tv.tv_sec = 5;
  tv.tv_usec = 0;
  (void)setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  (void)fcntl(client_fd, F_SETFD, FD_CLOEXEC);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
  {
    int one = 1;
    (void)setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  }
#endif
}

static bool daemon_handle_client_once(CacheDaemon *d, int client_fd,
                                      CacheRequestArena *arena,
                                      bool *detached) {
  *detached = false;
  CacheRequest req;
  if (!cache_read_request(client_fd, &req, arena)) {
    return false;
  }
  bool ok = true;
  if (req.op == TJ_CACHE_OP_GET) {
    ok = daemon_handle_get(d, client_fd, &req, detached);
  } else if (req.op == TJ_CACHE_OP_JIT_GET) {
    daemon_handle_jit_get(d, client_fd, &req);
  } else if (req.op == TJ_CACHE_OP_JIT_PUT) {
    ok = daemon_handle_jit_put(d, client_fd, &req);
  } else if (req.op == TJ_CACHE_OP_STATS) {
    uint8_t payload[CACHE_STATS_PAYLOAD];
    cache_encode_stats(d, payload);
    (void)cache_send_response(client_fd, 0, TJ_CACHE_PROTO_VERSION, 0, 0,
                              payload, sizeof(payload), NULL, -1);
  } else {
    (void)cache_send_response(client_fd, 1, 0, 0, 0, NULL, 0,
                              "unknown cache daemon operation", -1);
  }
  return ok;
}

static volatile sig_atomic_t g_cache_stop = 0;

static void cache_signal(int sig) {
  (void)sig;
  g_cache_stop = 1;
}

int tj_module_cache_daemon_ex(const char *socket_path, uint64_t max_bytes,
                              const char *cache_dir,
                              uint32_t compile_jobs) {
  if (!socket_path || !*socket_path) {
    fprintf(stderr, "tinyjit: invalid module cache socket\n");
    return 2;
  }
  if (compile_jobs == 0) {
    compile_jobs = 1;
  }
  if (compile_jobs > 16) {
    compile_jobs = 16;
  }
  if (cache_dir && *cache_dir) {
    struct stat dst;
    if (stat(cache_dir, &dst) != 0) {
      if (errno != ENOENT || mkdir(cache_dir, 0700) != 0) {
        fprintf(stderr, "tinyjit: cannot create cache dir '%s': %s\n",
                cache_dir, strerror(errno));
        return 2;
      }
    } else if (!S_ISDIR(dst.st_mode)) {
      fprintf(stderr, "tinyjit: cache dir '%s' is not a directory\n",
              cache_dir);
      return 2;
    }
  }
  struct sockaddr_un sun;
  memset(&sun, 0, sizeof(sun));
  sun.sun_family = AF_UNIX;
  if (strlen(socket_path) >= sizeof(sun.sun_path)) {
    fprintf(stderr, "tinyjit: module cache socket path too long\n");
    return 2;
  }
  memcpy(sun.sun_path, socket_path, strlen(socket_path) + 1u);
  struct stat st;
  if (lstat(socket_path, &st) == 0) {
    if (!S_ISSOCK(st.st_mode)) {
      fprintf(stderr,
              "tinyjit: module cache path '%s' exists and is not a socket\n",
              socket_path);
      return 2;
    }
    (void)unlink(socket_path);
  }
  int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (listen_fd < 0) {
    fprintf(stderr, "tinyjit: module cache socket: %s\n", strerror(errno));
    return 2;
  }
  if (bind(listen_fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
    fprintf(stderr, "tinyjit: module cache bind '%s': %s\n", socket_path,
            strerror(errno));
    close(listen_fd);
    return 2;
  }
  (void)chmod(socket_path, 0600);
  if (listen(listen_fd, 128) != 0) {
    fprintf(stderr, "tinyjit: module cache listen: %s\n", strerror(errno));
    close(listen_fd);
    (void)unlink(socket_path);
    return 2;
  }
  signal(SIGINT, cache_signal);
  signal(SIGTERM, cache_signal);
  signal(SIGPIPE, SIG_IGN);
  CacheDaemon daemon;
  memset(&daemon, 0, sizeof(daemon));
  daemon.max_bytes = max_bytes ? max_bytes : (64u * 1024u * 1024u);
  daemon.jit_max_bytes = daemon.max_bytes;
  daemon.jit_admit_limit =
      daemon.jit_max_bytes >= (16u * 1024u * 1024u)
          ? daemon.jit_max_bytes / 4u
          : daemon.jit_max_bytes;
  daemon.jit_seen = calloc(JIT_SEEN_SLOTS, sizeof(JitSeenEntry));
  daemon.compile_max = compile_jobs;
  if (cache_dir && *cache_dir) {
    daemon.cache_dir = strdup(cache_dir);
    if (!daemon.cache_dir) {
      free(daemon.jit_seen);
      close(listen_fd);
      (void)unlink(socket_path);
      return 2;
    }
  }
  daemon.lru = 0;
  g_cache_stop = 0;
  fprintf(stderr,
          "tinyjit: module cache daemon ready on %s (pid %ld, max_bytes=%" PRIu64
          ", compile_jobs=%u%s%s)\n",
          socket_path, (long)getpid(), daemon.max_bytes, daemon.compile_max,
          daemon.cache_dir ? ", disk_cache=" : "",
          daemon.cache_dir ? daemon.cache_dir : "");

  /*
   * Keep client sockets open for persistent JIT connections while still
   * serving every other client.  A blocking one-connection-at-a-time accept
   * loop deadlocks as soon as the first persistent client waits for its next
   * request: the daemon is blocked reading that socket and never accepts a
   * second client.  A tiny poll multiplexer is enough because requests are
   * small and short-lived, and avoids per-connection threads/stacks.
   */
  int *clients = NULL;
  size_t nclients = 0;
  size_t clients_cap = 0;
  struct pollfd *pfds = NULL;
  size_t pfds_cap = 0;
  CacheRequestArena req_arena;
  memset(&req_arena, 0, sizeof(req_arena));
  while (!g_cache_stop) {
    uint64_t now_ms = cache_now_ms();
    for (CompileJob *j = daemon.jobs; j;) {
      CompileJob *next = j->next;
      if (j->started_ms && now_ms > j->started_ms + 60000u) {
        kill(j->pid, SIGKILL);
        daemon_job_fail(&daemon, j, "cache compile timed out");
      }
      j = next;
    }
    /*
     * Snapshot the number of connections actually represented in pfds before
     * accept() can append a new client; that new fd is handled next poll.
     */
    size_t polled_clients = nclients;
    size_t polled_jobs = 0;
    for (CompileJob *j = daemon.jobs; j; j = j->next) {
      polled_jobs++;
    }
    size_t nfds = polled_clients + polled_jobs + 1u;
    if (pfds_cap < nfds) {
      size_t next = clients_cap ? clients_cap + polled_jobs + 1u : 17u;
      if (next < nfds) {
        next = nfds;
      }
      struct pollfd *grown = realloc(pfds, next * sizeof(*pfds));
      if (!grown) {
        break;
      }
      pfds = grown;
      pfds_cap = next;
    }
    memset(pfds, 0, nfds * sizeof(*pfds));
    pfds[0].fd = listen_fd;
    pfds[0].events = POLLIN;
    for (size_t i = 0; i < polled_clients; i++) {
      pfds[i + 1u].fd = clients[i];
      pfds[i + 1u].events = POLLIN;
    }
    CompileJob **polled_job_ptrs = NULL;
    if (polled_jobs) {
      polled_job_ptrs =
          malloc(polled_jobs * sizeof(*polled_job_ptrs));
      if (!polled_job_ptrs) {
        break;
      }
      size_t ji = 0;
      for (CompileJob *j = daemon.jobs; j; j = j->next) {
        polled_job_ptrs[ji] = j;
        pfds[1u + polled_clients + ji].fd = j->result_fd;
        pfds[1u + polled_clients + ji].events = POLLIN;
        ji++;
      }
    }
    int pr = poll(pfds, (nfds_t)nfds, 200);
    if (pr < 0) {
      free(polled_job_ptrs);
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (pr > 0 && (pfds[0].revents & POLLIN)) {
      int cfd = accept(listen_fd, NULL, NULL);
      if (cfd >= 0) {
        daemon_prepare_client(cfd);
        if (nclients == clients_cap) {
          size_t next = clients_cap ? clients_cap * 2u : 16u;
          int *grown = realloc(clients, next * sizeof(*clients));
          if (!grown) {
            close(cfd);
          } else {
            clients = grown;
            clients_cap = next;
            clients[nclients++] = cfd;
          }
        } else {
          clients[nclients++] = cfd;
        }
      }
    }
    /*
     * Process at most one request per ready connection.  Handle connections
     * from the end so unlinking an entry does not invalidate indices still to
     * be visited.
     */
    for (size_t i = polled_clients; i > 0; i--) {
      size_t ci = i - 1u;
      short rev = pfds[ci + 1u].revents;
      if (!rev) {
        continue;
      }
      bool keep = false;
      bool detached = false;
      if (rev & POLLIN) {
        keep = daemon_handle_client_once(&daemon, clients[ci],
                                         &req_arena, &detached);
      }
      if (detached) {
        clients[ci] = clients[nclients - 1u];
        nclients--;
      } else if (!keep || (rev & (POLLHUP | POLLERR | POLLNVAL))) {
        close(clients[ci]);
        clients[ci] = clients[nclients - 1u];
        nclients--;
      }
    }
    for (size_t ji = 0; ji < polled_jobs; ji++) {
      short rev = pfds[1u + polled_clients + ji].revents;
      if (rev & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
        daemon_job_finish(&daemon, polled_job_ptrs[ji]);
      }
    }
    free(polled_job_ptrs);
  }
  free(pfds);
  free(req_arena.buf);
  while (daemon.jobs) {
    CompileJob *j = daemon.jobs;
    kill(j->pid, SIGKILL);
    daemon_job_remove(&daemon, j);
  }
  for (size_t i = 0; i < nclients; i++) {
    close(clients[i]);
  }
  free(clients);
  while (daemon.entries) {
    DaemonEntry *n = daemon.entries->next;
    daemon_entry_free(daemon.entries, &daemon);
    daemon.entries = n;
  }
  while (daemon.jit_entries) {
    JitDaemonEntry *n = daemon.jit_entries->next;
    jit_daemon_entry_free(daemon.jit_entries, &daemon);
    daemon.jit_entries = n;
  }
  free(daemon.jit_seen);
  free(daemon.cache_dir);
  close(listen_fd);
  (void)unlink(socket_path);
  return 0;
}

int tj_module_cache_daemon(const char *socket_path, uint64_t max_bytes) {
  return tj_module_cache_daemon_ex(socket_path, max_bytes, NULL, 1u);
}

static char *cache_resolve_request_path(const char *path, const char *cwd) {
  const char *candidate = path;
  char *joined = NULL;
  if (path[0] != '/') {
    if (!cwd || !*cwd) {
      return NULL;
    }
    size_t cl = strlen(cwd);
    size_t pl = strlen(path);
    joined = malloc(cl + pl + 2u);
    if (!joined) {
      return NULL;
    }
    memcpy(joined, cwd, cl);
    joined[cl] = '/';
    memcpy(joined + cl + 1u, path, pl + 1u);
    candidate = joined;
  }
  char *canon = realpath(candidate, NULL);
  if (canon) {
    free(joined);
    return canon;
  }
  if (candidate[0] == '/') {
    if (joined) {
      return joined;
    }
    size_t n = strlen(candidate);
    char *copy = malloc(n + 1u);
    if (copy) {
      memcpy(copy, candidate, n + 1u);
    }
    return copy;
  }
  free(joined);
  return NULL;
}

bool tj_module_cache_fetch_ex(const char *socket_path, const char *path,
                              const char *cwd, const char *tj_path,
                              bool verify_hash, Program **out_program,
                              char *err, size_t errcap) {
  if (out_program) {
    *out_program = NULL;
  }
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!socket_path || !path || !out_program) {
    failf(err, errcap, "invalid cache fetch arguments");
    return false;
  }
  char cwdbuf[PATH_MAX];
  char *cwd_abs = NULL;
  const char *use_cwd = cwd;
  if (!use_cwd || !*use_cwd) {
    if (getcwd(cwdbuf, sizeof(cwdbuf))) {
      use_cwd = cwdbuf;
    }
  }
  if (use_cwd && *use_cwd) {
    cwd_abs = realpath(use_cwd, NULL);
    if (cwd_abs) {
      use_cwd = cwd_abs;
    }
  }
  char *use_path_owned = cache_resolve_request_path(path, use_cwd);
  if (!use_path_owned) {
    free(cwd_abs);
    failf(err, errcap, "cannot canonicalize cache path");
    return false;
  }
  const char *use_path = use_path_owned;
  bool result = false;
  int stale_retry = 0;
  unsigned wait_count = 0;
  for (;;) {
    int fd = cache_connect(socket_path);
    if (fd < 0) {
      if (err && errcap) {
        snprintf(err, errcap, "cache connect '%s': %s", socket_path,
                 strerror(errno));
      }
      goto done;
    }
    if (!cache_send_request(fd, TJ_CACHE_OP_GET, use_path, use_cwd,
                            tj_path)) {
      close(fd);
      failf(err, errcap, "cache request write failed");
      goto done;
    }
    uint8_t hdr[CACHE_RESP_SIZE];
    int art_fd = -1;
    uint8_t *payload = NULL;
    uint32_t payload_len = 0;
    char *rerr = NULL;
    bool ok = cache_recv_response(fd, hdr, &art_fd, &payload, &payload_len,
                                  &rerr);
    close(fd);
    if (!ok) {
      if (art_fd >= 0) close(art_fd);
      free(payload);
      free(rerr);
      failf(err, errcap, "cache response read failed");
      goto done;
    }
    free(payload);
    uint32_t status = get32(hdr + 8);
    uint64_t art_size = get64(hdr + 16);
    uint64_t art_hash = get64(hdr + 24);
    if (status == TJ_CACHE_STATUS_WAIT) {
      free(rerr);
      if (art_fd >= 0) {
        close(art_fd);
      }
      if (++wait_count > 5000u) {
        failf(err, errcap, "cache daemon compile wait timeout");
        goto done;
      }
      struct timespec ts;
      ts.tv_sec = 0;
      ts.tv_nsec = 1000000L;
      nanosleep(&ts, NULL);
      continue;
    }
    if (status != 0) {
      if (err && errcap) {
        snprintf(err, errcap, "%s", rerr ? rerr : "cache daemon error");
      }
      free(rerr);
      if (art_fd >= 0) close(art_fd);
      goto done;
    }
    free(rerr);
    if (art_fd < 0 || art_size == 0 || art_size > SIZE_MAX) {
      if (art_fd >= 0) close(art_fd);
      failf(err, errcap, "cache daemon returned no artifact");
      goto done;
    }
    struct stat st;
    if (fstat(art_fd, &st) != 0 || (uint64_t)st.st_size != art_size) {
      close(art_fd);
      failf(err, errcap, "cache artifact size mismatch");
      goto done;
    }
    void *map = mmap(NULL, (size_t)art_size, PROT_READ, MAP_SHARED, art_fd,
                     0);
    close(art_fd);
    if (map == MAP_FAILED) {
      failf(err, errcap, "cache artifact mmap failed");
      goto done;
    }
    TjArtifactHeader art_hdr;
    bool header_ok =
        verify_hash
            ? tj_module_artifact_validate((const uint8_t *)map,
                                          (size_t)art_size, art_hash,
                                          &art_hdr)
            : (tj_module_artifact_parse_header((const uint8_t *)map,
                                               (size_t)art_size, &art_hdr) &&
               art_hdr.hash64 == art_hash);
    if (!header_ok ||
        !tj_module_artifact_deps_fresh_validated(
            (const uint8_t *)map, (size_t)art_size, &art_hdr)) {
      munmap(map, (size_t)art_size);
      if (stale_retry++ == 0) {
        continue;
      }
      failf(err, errcap, "cache artifact is stale");
      goto done;
    }
    Program *p = tj_module_artifact_open_validated(
        map, (size_t)art_size, &art_hdr, err, errcap);
    if (!p) {
      munmap(map, (size_t)art_size);
      goto done;
    }
    *out_program = p;
    result = true;
    goto done;
  }
done:
  free(use_path_owned);
  free(cwd_abs);
  return result;
}

bool tj_module_cache_fetch(const char *socket_path, const char *path,
                           const char *cwd, const char *tj_path,
                           Program **out_program, char *err, size_t errcap) {
  return tj_module_cache_fetch_ex(socket_path, path, cwd, tj_path, true,
                                  out_program, err, errcap);
}

bool tj_module_cache_query_stats(const char *socket_path,
                                 TjCacheDaemonStats *out, char *err,
                                 size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!socket_path || !out) {
    failf(err, errcap, "invalid cache stats arguments");
    return false;
  }
  int fd = cache_connect(socket_path);
  if (fd < 0) {
    if (err && errcap) {
      snprintf(err, errcap, "cache connect '%s': %s", socket_path,
               strerror(errno));
    }
    return false;
  }
  if (!cache_send_request(fd, TJ_CACHE_OP_STATS, "", "", "")) {
    close(fd);
    failf(err, errcap, "cache stats request failed");
    return false;
  }
  uint8_t hdr[CACHE_RESP_SIZE];
  uint8_t *payload = NULL;
  uint32_t plen = 0;
  char *rerr = NULL;
  bool ok = cache_recv_response(fd, hdr, NULL, &payload, &plen, &rerr);
  close(fd);
  if (!ok) {
    free(payload);
    free(rerr);
    failf(err, errcap, "cache stats response failed");
    return false;
  }
  if (get32(hdr + 8) != 0 || !cache_decode_stats(payload, plen, out)) {
    if (err && errcap) {
      snprintf(err, errcap, "%s", rerr ? rerr : "cache stats error");
    }
    free(payload);
    free(rerr);
    return false;
  }
  free(payload);
  free(rerr);
  return true;
}

int tj_jit_cache_fetch(const char *socket_path, const TjJitCacheKey *key,
                       uint8_t **map_out, size_t *map_size_out,
                       const TjJitCodeBlob **hdr_out, char *err,
                       size_t errcap) {
  if (map_out) {
    *map_out = NULL;
  }
  if (map_size_out) {
    *map_size_out = 0;
  }
  if (hdr_out) {
    *hdr_out = NULL;
  }
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!socket_path || !key) {
    failf(err, errcap, "invalid JIT cache fetch arguments");
    return -1;
  }
  char key_str[TJ_JIT_KEY_HEX_MAX];
  if (!jit_cache_key_string(key, key_str, sizeof(key_str))) {
    failf(err, errcap, "invalid JIT cache key");
    return -1;
  }
  uint8_t hdr[CACHE_RESP_SIZE];
  int blob_fd = -1;
  char *rerr = NULL;
  bool ok = false;
  int transport_fail = 0;
  unsigned wait_count = 0;
  for (;;) {
    ok = false;
    if (blob_fd >= 0) {
      close(blob_fd);
      blob_fd = -1;
    }
    free(rerr);
    rerr = NULL;
    int fd = cache_jit_conn_get(socket_path);
    if (fd < 0) {
      failf(err, errcap, "JIT cache connect failed");
      return -1;
    }
    if (!cache_send_request(fd, TJ_CACHE_OP_JIT_GET, key_str, "", "")) {
      cache_jit_conn_close();
      if (++transport_fail >= 2) {
        break;
      }
      continue;
    }
    uint8_t *payload = NULL;
    uint32_t payload_len = 0;
    ok = cache_recv_response(fd, hdr, &blob_fd, &payload, &payload_len,
                             &rerr);
    free(payload);
    if (!ok) {
      cache_jit_conn_close();
      if (++transport_fail >= 2) {
        break;
      }
      continue;
    }
    if (get32(hdr + 8) == TJ_CACHE_STATUS_WAIT) {
      free(rerr);
      rerr = NULL;
      if (blob_fd >= 0) {
        close(blob_fd);
        blob_fd = -1;
      }
      if (++wait_count > 500u) {
        /* The first compiler is too slow; fall back to a local compile. */
        return 0;
      }
      struct timespec ts;
      ts.tv_sec = 0;
      ts.tv_nsec = 1000000L; /* 1 ms */
      nanosleep(&ts, NULL);
      continue;
    }
    break;
  }
  if (!ok) {
    free(rerr);
    failf(err, errcap, "JIT cache response read failed");
    return -1;
  }
  uint32_t status = get32(hdr + 8);
  if (status == TJ_CACHE_STATUS_MISS) {
    free(rerr);
    if (blob_fd >= 0) {
      close(blob_fd);
    }
    return 0;
  }
  if (status != 0) {
    if (err && errcap) {
      snprintf(err, errcap, "%s",
               rerr ? rerr : "cache daemon error");
    }
    free(rerr);
    if (blob_fd >= 0) {
      close(blob_fd);
    }
    return -1;
  }
  free(rerr);
  uint64_t blob_size = get64(hdr + 16);
  uint64_t blob_hash = get64(hdr + 24);
  if (blob_fd < 0 || blob_size == 0 || blob_size > TJ_JIT_MAX_BLOB_SIZE ||
      blob_size > SIZE_MAX) {
    if (blob_fd >= 0) {
      close(blob_fd);
    }
    failf(err, errcap, "cache daemon returned no JIT blob");
    return -1;
  }
  struct stat st;
  if (fstat(blob_fd, &st) != 0 || (uint64_t)st.st_size != blob_size) {
    close(blob_fd);
    failf(err, errcap, "JIT cache blob size mismatch");
    return -1;
  }
  void *map = mmap(NULL, (size_t)blob_size, PROT_READ, MAP_SHARED, blob_fd,
                   0);
  close(blob_fd);
  if (map == MAP_FAILED) {
    failf(err, errcap, "JIT cache mmap failed");
    return -1;
  }
  TjJitCodeBlob mapped_hdr;
  if (!jit_blob_validate_impl((const uint8_t *)map, (size_t)blob_size, key,
                              &mapped_hdr, err, errcap) ||
      mapped_hdr.blob_hash != blob_hash) {
    munmap(map, (size_t)blob_size);
    if (!(err && errcap && err[0])) {
      failf(err, errcap, "JIT cache blob is invalid");
    }
    return -1;
  }
  if (map_out) {
    *map_out = (uint8_t *)map;
  } else {
    munmap(map, (size_t)blob_size);
    failf(err, errcap, "missing JIT cache map output");
    return -1;
  }
  if (map_size_out) {
    *map_size_out = (size_t)blob_size;
  }
  if (hdr_out) {
    *hdr_out = (const TjJitCodeBlob *)map;
  }
  return 1;
}

bool tj_jit_cache_store(const char *socket_path, const uint8_t *blob,
                        size_t size, char *err, size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!socket_path || !blob || size == 0 || size > TJ_JIT_MAX_BLOB_SIZE) {
    failf(err, errcap, "invalid JIT cache store arguments");
    return false;
  }
  TjJitCodeBlob h;
  if (!jit_blob_validate_impl(blob, size, NULL, &h, err, errcap)) {
    return false;
  }
  char key_str[TJ_JIT_KEY_HEX_MAX];
  if (!jit_key_from_fields(h.version, h.arch, h.compiler_version, h.fid,
                           h.osr_bc, h.code_len, h.reserved, h.abi_sig,
                           h.program_hash, h.feedback_hash, key_str,
                           sizeof(key_str))) {
    failf(err, errcap, "invalid JIT cache key");
    return false;
  }
  uint8_t len_buf[4];
  put32(len_buf, (uint32_t)size);
  uint8_t hdr[CACHE_RESP_SIZE];
  char *rerr = NULL;
  bool ok = false;
  for (int attempt = 0; attempt < 2; attempt++) {
    free(rerr);
    rerr = NULL;
    int fd = cache_jit_conn_get(socket_path);
    if (fd < 0) {
      failf(err, errcap, "JIT cache connect failed");
      return false;
    }
    bool sent =
        cache_send_request(fd, TJ_CACHE_OP_JIT_PUT, key_str, "", "") &&
        sock_write_all(fd, len_buf, sizeof(len_buf)) &&
        sock_write_all(fd, blob, size);
    if (!sent) {
      cache_jit_conn_close();
      continue;
    }
    uint8_t *payload = NULL;
    uint32_t payload_len = 0;
    ok = cache_recv_response(fd, hdr, NULL, &payload, &payload_len, &rerr);
    free(payload);
    if (!ok) {
      cache_jit_conn_close();
      continue;
    }
    break;
  }
  if (!ok) {
    free(rerr);
    failf(err, errcap, "JIT cache store response read failed");
    return false;
  }
  uint32_t status = get32(hdr + 8);
  if (status == TJ_CACHE_STATUS_SKIPPED) {
    free(rerr);
    if (err && errcap) {
      err[0] = '\0';
    }
    return false;
  }
  if (status != 0) {
    if (err && errcap) {
      snprintf(err, errcap, "%s",
               rerr ? rerr : "cache daemon rejected JIT blob");
    }
    free(rerr);
    return false;
  }
  free(rerr);
  return true;
}
