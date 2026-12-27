#ifndef TINYJIT_MODULE_CACHE_H
#define TINYJIT_MODULE_CACHE_H

#include "tj.h"
#include "imports.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TJ_CACHE_DAEMON_MAGIC 0x544A4351u /* TJCQ */
#define TJ_CACHE_RESP_MAGIC 0x544A4352u   /* TJCR */
#define TJ_CACHE_PROTO_VERSION 1u
#define TJ_ARTIFACT_MAGIC 0x414D4A54u     /* TJMA */
#define TJ_ARTIFACT_VERSION 4u

#define TJ_CACHE_OP_GET 1u
#define TJ_CACHE_OP_STATS 2u
#define TJ_CACHE_OP_JIT_GET 3u
#define TJ_CACHE_OP_JIT_PUT 4u
#define TJ_CACHE_STATUS_MISS 2u
#define TJ_CACHE_STATUS_SKIPPED 3u
#define TJ_CACHE_STATUS_WAIT 4u

#define TJ_JIT_BLOB_MAGIC 0x4A495442u /* JITB */
#define TJ_JIT_CACHE_VERSION 1u
#define TJ_JIT_COMPILER_VERSION 0x00010002u /* 0.1.2: sparse runtime + artifact v4 */
#define TJ_JIT_ARCH_ARM64 0xAA64u
#define TJ_JIT_RELOC_HELPER_TABLE 1u
#define TJ_JIT_RELOC_COLD_STUB 2u
#define TJ_JIT_RELOC_NUMERIC_STUB 3u
#define TJ_JIT_RELOC_NUMERIC_NEG 4u
#define TJ_JIT_RELOC_NUMERIC_SQRT 5u
#define TJ_JIT_BLOB_FLAG_FAST_NATIVE (1u << 0)
#define TJ_JIT_HELPER_SLOTS 23u
#define TJ_JIT_COLD_STUB_SLOTS 19u
#define TJ_JIT_DEOPT_ABI 1u
#define TJ_JIT_GC_ROOT_ABI 1u
#define TJ_JIT_KEY_HEX_MAX 256u
#define TJ_JIT_MAX_BLOB_SIZE (16u * 1024u * 1024u)

typedef struct {
  uint32_t version;
  uint32_t arch;
  uint32_t compiler_version;
  uint32_t fid;
  int32_t osr_bc;
  uint32_t code_len;
  uint32_t flags;
  uint64_t abi_sig;
  uint64_t program_hash;
  uint64_t feedback_hash;
} TjJitCacheKey;

typedef struct {
  uint32_t magic;
  uint32_t version;
  uint32_t header_size;
  uint32_t flags;
  uint32_t arch;
  uint32_t compiler_version;
  uint32_t fid;
  int32_t osr_bc;
  uint32_t code_len;
  uint32_t code_size;
  uint32_t code_off;
  uint32_t osr_off;
  uint32_t nregs;
  uint32_t frame_bytes;
  uint32_t save_mask;
  uint32_t hoist_kind;
  uint32_t hoist_param;
  uint32_t deopt_abi;
  uint32_t gc_root_abi;
  uint32_t reloc_count;
  uint32_t reloc_off;
  uint32_t total_size;
  uint32_t reserved;
  uint64_t abi_sig;
  uint64_t program_hash;
  uint64_t feedback_hash;
  uint64_t blob_hash;
} TjJitCodeBlob;

typedef struct {
  uint32_t offset;
  uint32_t kind;
  uint32_t helper;
  uint32_t reserved;
} TjJitReloc;

typedef struct {
  uint32_t magic;
  uint32_t version;
  uint32_t header_size;
  uint32_t flags;
  uint64_t total_size;
  uint64_t hash64;
  uint64_t graph_hash;
  uint32_t code_len;
  uint32_t nconsts;
  uint32_t strings_len;
  uint32_t names_len;
  uint32_t nkeys;
  uint32_t asm_len;
  uint32_t nasm;
  uint32_t nfuncs;
  uint32_t entry_fn;
  uint32_t scalarized_objects;
  uint32_t nexterns;
  uint32_t nffi_structs;
  uint32_t nffi_fields;
  uint32_t dep_count;
  uint64_t jit_program_hash;
  uint64_t off_code;
  uint64_t off_consts;
  uint64_t off_strings;
  uint64_t off_names;
  uint64_t off_keys;
  uint64_t off_asm_words;
  uint64_t off_asm_snips;
  uint64_t off_funcs;
  uint64_t off_externs;
  uint64_t off_ffi_structs;
  uint64_t off_ffi_fields;
  uint64_t off_dep_records;
  uint64_t off_dep_paths;
  uint64_t dep_paths_len;
} TjArtifactHeader;

typedef struct {
  uint32_t version;
  uint64_t hits;
  uint64_t misses;
  uint64_t compiles;
  uint64_t invalidations;
  uint64_t evictions;
  uint64_t bytes;
  uint64_t entries;
  uint64_t max_bytes;
  uint64_t jit_hits;
  uint64_t jit_misses;
  uint64_t jit_puts;
  uint64_t jit_evictions;
  uint64_t jit_bytes;
  uint64_t jit_entries;
  uint64_t jit_max_bytes;
} TjCacheDaemonStats;

uint64_t tj_module_artifact_hash(const uint8_t *data, size_t size);
uint64_t tj_program_jit_hash(const Program *p);
uint8_t *tj_module_artifact_serialize(const Program *p,
                                      const TjImportDeps *deps,
                                      size_t *out_size, char *err,
                                      size_t errcap);
bool tj_module_artifact_deps_fresh(const uint8_t *data, size_t size);
bool tj_module_artifact_validate(const uint8_t *data, size_t size,
                                 uint64_t expected_hash,
                                 TjArtifactHeader *out);
bool tj_module_artifact_parse_header(const uint8_t *data, size_t size,
                                     TjArtifactHeader *out);
bool tj_module_artifact_deps_fresh_validated(const uint8_t *data,
                                             size_t size,
                                             const TjArtifactHeader *h);
Program *tj_module_artifact_open(void *map, size_t size, char *err,
                                 size_t errcap);
Program *tj_module_artifact_open_validated(void *map, size_t size,
                                           const TjArtifactHeader *h,
                                           char *err, size_t errcap);
bool tj_module_artifact_store_file(const char *path, const uint8_t *data,
                                   size_t size, char *err, size_t errcap);
Program *tj_module_artifact_open_path(const char *path, bool check_deps,
                                      char *err, size_t errcap);
bool tj_compile_file_to_artifact(const char *input_path,
                                 const char *output_path, char *err,
                                 size_t errcap);

int tj_module_cache_daemon(const char *socket_path, uint64_t max_bytes);
int tj_module_cache_daemon_ex(const char *socket_path, uint64_t max_bytes,
                              const char *cache_dir,
                              uint32_t compile_jobs);
bool tj_module_cache_fetch(const char *socket_path, const char *path,
                           const char *cwd, const char *tj_path,
                           Program **out_program, char *err, size_t errcap);
bool tj_module_cache_fetch_ex(const char *socket_path, const char *path,
                              const char *cwd, const char *tj_path,
                              bool verify_hash, Program **out_program,
                              char *err, size_t errcap);
bool tj_module_cache_query_stats(const char *socket_path,
                                 TjCacheDaemonStats *out, char *err,
                                 size_t errcap);

uint64_t tj_jit_blob_hash(const uint8_t *data, size_t size);
uint8_t *tj_jit_blob_build(const TjJitCacheKey *key, uint32_t flags,
                           uint32_t osr_off, uint32_t nregs,
                           uint32_t frame_bytes, uint32_t save_mask,
                           uint32_t hoist_kind, uint32_t hoist_param,
                           const uint32_t *code_words, uint32_t code_size,
                           const TjJitReloc *relocs, uint32_t nrelocs,
                           size_t *out_size, char *err, size_t errcap);
bool tj_jit_blob_validate(const uint8_t *data, size_t size,
                          const TjJitCacheKey *key, char *err,
                          size_t errcap);
/*
 * Returns 1 on a validated cache hit (map_out is a read-only MAP_SHARED
 * mapping owned by the caller), 0 on a clean miss, and -1 on an IPC or
 * validation error.
 */
int tj_jit_cache_fetch(const char *socket_path, const TjJitCacheKey *key,
                       uint8_t **map_out, size_t *map_size_out,
                       const TjJitCodeBlob **hdr_out, char *err,
                       size_t errcap);
bool tj_jit_cache_store(const char *socket_path, const uint8_t *blob,
                        size_t size, char *err, size_t errcap);

#endif /* TINYJIT_MODULE_CACHE_H */
