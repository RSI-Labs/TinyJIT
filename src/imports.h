#ifndef TINYJIT_IMPORTS_H
#define TINYJIT_IMPORTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tj.h"

/*
 * Expand static `import` statements and literal `import("...")` /
 * literal `import("...")` expressions.  Package names resolve through TJ_PATH and
 * the bundled `stdlib/` directory; relative paths resolve against
 * `current_path`.
 */
char *tj_expand_imports(const char *src, size_t len, const char *current_path,
                        size_t *out_len, char *err, size_t errcap);

typedef struct {
  char *path;          /* canonical absolute path, owned */
  uint64_t dev;
  uint64_t ino;
  uint64_t size;
  int64_t mtime_sec;
  int64_t mtime_nsec;
  int64_t ctime_sec;
  int64_t ctime_nsec;
  uint64_t hash;       /* FNV-1a 64-bit content hash */
} TjModuleFileInfo;

typedef struct {
  TjModuleFileInfo *files;
  uint32_t nfiles;
  uint32_t cap;
  uint64_t graph_hash;
} TjImportDeps;

typedef struct {
  bool enabled;
  uint64_t max_bytes;
  uint64_t bytes;
  uint64_t entries;
  uint64_t hits;
  uint64_t misses;
  uint64_t raw_hits;
  uint64_t raw_misses;
  uint64_t expanded_hits;
  uint64_t path_hits;
  uint64_t evictions;
} TjModuleCacheStats;

uint64_t tj_hash64_bytes(const void *data, size_t len);
uint64_t tj_hash64_update(uint64_t h, const void *data, size_t len);
bool tj_module_file_info_matches(const TjModuleFileInfo *cached,
                                 const char *path);
bool tj_module_file_stat(const char *path, TjModuleFileInfo *out);

void tj_import_deps_init(TjImportDeps *d);
void tj_import_deps_free(TjImportDeps *d);
bool tj_import_deps_copy(TjImportDeps *dst, const TjImportDeps *src);
bool tj_import_deps_add(TjImportDeps *d, const TjModuleFileInfo *info);

void tj_module_cache_configure(bool enabled, uint64_t max_bytes);
void tj_module_cache_clear(void);
void tj_module_cache_get_stats(TjModuleCacheStats *out);
char *tj_module_cache_read_file(const char *path, size_t *out_len,
                                TjModuleFileInfo *info_out, char *err,
                                size_t errcap);

char *tj_expand_imports_ex(const char *src, size_t len,
                           const char *current_path, size_t *out_len,
                           TjImportDeps *deps_out, char *err,
                           size_t errcap);
Program *tj_compile_ex_deps(const char *source, size_t length,
                            const char *path, char *error, size_t error_cap,
                            TjImportDeps *deps_out);

#endif
