#define _POSIX_C_SOURCE 200809L
#if defined(__linux__)
#define _DEFAULT_SOURCE 1
#endif
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "../src/imports.h"
#include "../src/module_cache.h"
#include "../src/tj.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static int g_failures = 0;

#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL: " __VA_ARGS__);                                 \
      fputc('\n', stderr);                                                   \
      g_failures++;                                                          \
    }                                                                        \
  } while (0)

static bool write_text(const char *path, const char *text) {
  FILE *f = fopen(path, "wb");
  if (!f) {
    return false;
  }
  size_t n = strlen(text);
  bool ok = fwrite(text, 1, n, f) == n;
  ok = fclose(f) == 0 && ok;
  return ok;
}

static char *slurp_text(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    return NULL;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return NULL;
  }
  long n = ftell(f);
  if (n < 0 || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return NULL;
  }
  char *buf = malloc((size_t)n + 1u);
  if (!buf) {
    fclose(f);
    return NULL;
  }
  size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  if (got != (size_t)n) {
    free(buf);
    return NULL;
  }
  buf[got] = '\0';
  if (out_len) {
    *out_len = got;
  }
  return buf;
}

static void tiny_sleep_ms(long ms) {
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
}

static bool path_join(char *out, size_t cap, const char *dir,
                      const char *name) {
  int n = snprintf(out, cap, "%s/%s", dir, name);
  return n > 0 && (size_t)n < cap;
}

static void test_phase1_source_cache(const char *root) {
  char a_path[PATH_MAX];
  char lib_path[PATH_MAX];
  char dyn_path[PATH_MAX];
  char pkg_a[PATH_MAX];
  char pkg_b[PATH_MAX];
  char mod_a[PATH_MAX];
  char mod_b[PATH_MAX];
  char pkg_root[PATH_MAX];
  CHECK(path_join(a_path, sizeof(a_path), root, "a.tj"), "join a.tj");
  CHECK(path_join(lib_path, sizeof(lib_path), root, "lib.tj"), "join lib.tj");
  CHECK(path_join(dyn_path, sizeof(dyn_path), root, "dyn.tj"), "join dyn.tj");
  CHECK(path_join(pkg_a, sizeof(pkg_a), root, "pkgA"), "join pkgA");
  CHECK(path_join(pkg_b, sizeof(pkg_b), root, "pkgB"), "join pkgB");
  CHECK(path_join(mod_a, sizeof(mod_a), pkg_a, "mod.tj"), "join modA");
  CHECK(path_join(mod_b, sizeof(mod_b), pkg_b, "mod.tj"), "join modB");
  CHECK(path_join(pkg_root, sizeof(pkg_root), root, "pkgroot.tj"),
        "join pkgroot.tj");
  CHECK(mkdir(pkg_a, 0700) == 0, "mkdir pkgA");
  CHECK(mkdir(pkg_b, 0700) == 0, "mkdir pkgB");
  CHECK(write_text(a_path, "let x = 1;\n"), "write a.tj");
  CHECK(write_text(lib_path, "export fn value() { return 7; }\n"),
        "write lib.tj");
  CHECK(write_text(dyn_path,
                   "let m = import(\"lib.tj\");\nprint(m.value());\n"),
        "write dyn.tj");
  CHECK(write_text(mod_a, "export fn val() { return 11; }\n"), "write modA");
  CHECK(write_text(mod_b, "export fn val() { return 22; }\n"), "write modB");
  CHECK(write_text(pkg_root, "import \"mod\" as M;\nprint(M.val());\n"),
        "write pkgroot");

  tj_module_cache_configure(true, 1024u * 1024u);
  tj_module_cache_clear();

  char err[512];
  size_t len = 0;
  TjModuleFileInfo info;
  memset(&info, 0, sizeof(info));
  char *s1 = tj_module_cache_read_file(a_path, &len, &info, err,
                                       sizeof(err));
  CHECK(s1 && strcmp(s1, "let x = 1;\n") == 0, "phase1 raw read: %s", err);
  CHECK(info.path && info.path[0] == '/', "canonical cached path");
  free(info.path);
  free(s1);

  TjModuleCacheStats st1;
  tj_module_cache_get_stats(&st1);
  CHECK(st1.raw_misses == 1, "first raw read should miss once");
  s1 = tj_module_cache_read_file(a_path, &len, NULL, err, sizeof(err));
  CHECK(s1 && strcmp(s1, "let x = 1;\n") == 0, "phase1 cached read");
  free(s1);
  TjModuleCacheStats st2;
  tj_module_cache_get_stats(&st2);
  CHECK(st2.raw_hits == st1.raw_hits + 1, "second raw read should hit");
  CHECK(st2.entries >= 1, "cache should retain entry");

  tiny_sleep_ms(2);
  CHECK(write_text(a_path, "let x = 2;\n"), "rewrite same-size a.tj");
  s1 = tj_module_cache_read_file(a_path, &len, NULL, err, sizeof(err));
  CHECK(s1 && strcmp(s1, "let x = 2;\n") == 0,
        "stat change must invalidate raw source");
  free(s1);
  TjModuleCacheStats st3;
  tj_module_cache_get_stats(&st3);
  CHECK(st3.raw_misses == st2.raw_misses + 1,
        "changed file should miss again");

  size_t dyn_len = 0;
  char *dyn_src = slurp_text(dyn_path, &dyn_len);
  CHECK(dyn_src != NULL, "slurp dyn.tj");
  size_t out1_len = 0;
  TjImportDeps d1;
  tj_import_deps_init(&d1);
  char *exp1 = tj_expand_imports_ex(dyn_src, dyn_len, dyn_path, &out1_len,
                                    &d1, err, sizeof(err));
  CHECK(exp1 != NULL, "first dynamic import expansion: %s", err);
  CHECK(d1.nfiles >= 2 && d1.graph_hash != 0,
        "expanded deps graph fingerprint");
  TjModuleCacheStats before_rep;
  tj_module_cache_get_stats(&before_rep);
  size_t out2_len = 0;
  TjImportDeps d2;
  tj_import_deps_init(&d2);
  char *exp2 = tj_expand_imports_ex(dyn_src, dyn_len, dyn_path, &out2_len,
                                    &d2, err, sizeof(err));
  CHECK(exp2 && out1_len == out2_len &&
            memcmp(exp1, exp2, out1_len) == 0,
        "repeat expansion identical");
  TjModuleCacheStats after_rep;
  tj_module_cache_get_stats(&after_rep);
  CHECK(after_rep.path_hits > before_rep.path_hits,
        "path resolution cache should hit");
  CHECK(after_rep.expanded_hits > before_rep.expanded_hits,
        "expanded source cache should hit");

  tiny_sleep_ms(2);
  CHECK(write_text(lib_path, "export fn value() { return 8; }\n"),
        "modify lib.tj");
  size_t out3_len = 0;
  TjImportDeps d3;
  tj_import_deps_init(&d3);
  char *exp3 = tj_expand_imports_ex(dyn_src, dyn_len, dyn_path, &out3_len,
                                    &d3, err, sizeof(err));
  CHECK(exp3 && strstr(exp3, "return 8") != NULL,
        "modified dependency must cascade invalidate expansion");
  CHECK(d3.graph_hash != d1.graph_hash,
        "dependency graph fingerprint must change");
  free(dyn_src);
  free(exp1);
  free(exp2);
  free(exp3);
  tj_import_deps_free(&d1);
  tj_import_deps_free(&d2);
  tj_import_deps_free(&d3);

  size_t pkg_len = 0;
  char *pkg_src = slurp_text(pkg_root, &pkg_len);
  CHECK(pkg_src != NULL, "slurp pkgroot.tj");
  setenv("TJ_PATH", pkg_a, 1);
  size_t pa_len = 0;
  TjImportDeps da;
  tj_import_deps_init(&da);
  char *pa = tj_expand_imports_ex(pkg_src, pkg_len, pkg_root, &pa_len, &da,
                                  err, sizeof(err));
  CHECK(pa && strstr(pa, "return 11") != NULL, "pkgA expansion");
  setenv("TJ_PATH", pkg_b, 1);
  size_t pb_len = 0;
  TjImportDeps db;
  tj_import_deps_init(&db);
  char *pb = tj_expand_imports_ex(pkg_src, pkg_len, pkg_root, &pb_len, &db,
                                  err, sizeof(err));
  CHECK(pb && strstr(pb, "return 22") != NULL,
        "TJ_PATH change must not reuse stale expanded cache");
  unsetenv("TJ_PATH");
  free(pkg_src);
  free(pa);
  free(pb);
  tj_import_deps_free(&da);
  tj_import_deps_free(&db);

  TjModuleCacheStats before_evict;
  tj_module_cache_get_stats(&before_evict);
  tj_module_cache_configure(true, 64);
  TjModuleCacheStats after_evict;
  tj_module_cache_get_stats(&after_evict);
  CHECK(after_evict.bytes <= 64, "LRU cache bytes bounded by max_bytes");
  CHECK(after_evict.evictions > before_evict.evictions,
        "small source cache should evict entries");
  tj_module_cache_configure(true, 1024u * 1024u);
  tj_module_cache_clear();
}

static void compare_funcs(const Program *a, const Program *b) {
  CHECK(a->nfuncs == b->nfuncs, "artifact nfuncs");
  for (uint32_t i = 0; i < a->nfuncs && i < b->nfuncs; i++) {
    const TjFunc *fa = &a->funcs[i];
    const TjFunc *fb = &b->funcs[i];
    CHECK(fa->code_off == fb->code_off && fa->code_len == fb->code_len &&
              fa->name_off == fb->name_off && fa->name_len == fb->name_len &&
              fa->arity == fb->arity && fa->min_arity == fb->min_arity &&
              fa->variadic == fb->variadic && fa->nregs == fb->nregs &&
              fa->flags == fb->flags && fa->reserved == fb->reserved &&
              fa->reserved2 == fb->reserved2,
          "artifact func %u metadata mismatch", i);
  }
  CHECK(sizeof(TjFunc) == 24u, "TjFunc compact read-only metadata size");
}

static void put64_le(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; i++) {
    p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
  }
}

static TjJitCacheKey make_test_jit_key(uint32_t fid) {
  TjJitCacheKey k;
  memset(&k, 0, sizeof(k));
  k.version = TJ_JIT_CACHE_VERSION;
  k.arch = TJ_JIT_ARCH_ARM64;
  k.compiler_version = TJ_JIT_COMPILER_VERSION;
  k.fid = fid;
  k.osr_bc = -1;
  k.code_len = 42;
  k.flags = 0x16u;
  k.abi_sig = 0x1122334455667788ULL;
  k.program_hash = 0xA1B2C3D4E5F60718ULL;
  k.feedback_hash = 0x1020304050607080ULL;
  return k;
}

static void test_jit_blob(void) {
  TjJitCacheKey key = make_test_jit_key(7);
  const uint32_t code[2] = {0xD65F03C0u, 0xD503201Fu}; /* ret; nop */
  const TjJitReloc relocs[3] = {
      {0, TJ_JIT_RELOC_HELPER_TABLE, 3, 0},
      {4, TJ_JIT_RELOC_COLD_STUB, 1, 0},
      {4, TJ_JIT_RELOC_NUMERIC_STUB, OP_ADD, 0},
  };
  char err[512];
  err[0] = '\0';
  size_t size = 0;
  uint8_t *blob = tj_jit_blob_build(
      &key, TJ_JIT_BLOB_FLAG_FAST_NATIVE, 0, 8, 48, 0x03, 0x10, 1,
      code, (uint32_t)sizeof(code), relocs, 3, &size, err, sizeof(err));
  CHECK(blob != NULL && size > sizeof(TjJitCodeBlob),
        "build JIT blob: %s", err);
  if (!blob) {
    return;
  }
  CHECK(size == 184, "JIT blob size expected 184, got %zu", size);
  CHECK(tj_jit_blob_hash(blob, size) != 0, "JIT blob hash is nonzero");
  CHECK(tj_jit_blob_validate(blob, size, &key, err, sizeof(err)),
        "validate JIT blob: %s", err);
  const TjJitCodeBlob *h = (const TjJitCodeBlob *)blob;
  CHECK(h->magic == TJ_JIT_BLOB_MAGIC &&
            h->version == TJ_JIT_CACHE_VERSION &&
            h->arch == TJ_JIT_ARCH_ARM64 &&
            h->compiler_version == TJ_JIT_COMPILER_VERSION &&
            h->fid == key.fid && h->osr_bc == key.osr_bc &&
            h->code_len == key.code_len &&
            h->code_size == sizeof(code) &&
            h->flags == TJ_JIT_BLOB_FLAG_FAST_NATIVE &&
            h->reserved == key.flags &&
            h->program_hash == key.program_hash &&
            h->feedback_hash == key.feedback_hash &&
            h->reloc_count == 3 && h->reloc_off == 136,
        "JIT blob header fields");
  CHECK(h->blob_hash == tj_jit_blob_hash(blob, size),
        "JIT blob stored hash matches");
  CHECK(memcmp(blob + h->code_off, code, sizeof(code)) == 0,
        "JIT blob code bytes");

  TjJitCacheKey wrong = key;
  wrong.program_hash ^= 1u;
  CHECK(!tj_jit_blob_validate(blob, size, &wrong, err, sizeof(err)),
        "JIT blob rejects wrong program hash");
  wrong = key;
  wrong.feedback_hash ^= 1u;
  CHECK(!tj_jit_blob_validate(blob, size, &wrong, err, sizeof(err)),
        "JIT blob rejects wrong feedback hash");
  wrong = key;
  wrong.fid++;
  CHECK(!tj_jit_blob_validate(blob, size, &wrong, err, sizeof(err)),
        "JIT blob rejects wrong function id");
  wrong = key;
  wrong.flags ^= 1u;
  CHECK(!tj_jit_blob_validate(blob, size, &wrong, err, sizeof(err)),
        "JIT blob rejects wrong key flags");

  uint8_t *bad = malloc(size);
  CHECK(bad != NULL, "allocate tampered JIT blob");
  if (bad) {
    memcpy(bad, blob, size);
    bad[h->code_off] ^= 0x01u;
    CHECK(!tj_jit_blob_validate(bad, size, &key, err, sizeof(err)),
          "JIT blob rejects code tamper");

    memcpy(bad, blob, size);
    for (int i = 0; i < 4; i++) {
      bad[h->reloc_off + 8 + i] = 0xFFu;
    }
    uint64_t fixed = tj_jit_blob_hash(bad, size);
    put64_le(bad + offsetof(TjJitCodeBlob, blob_hash), fixed);
    CHECK(!tj_jit_blob_validate(bad, size, &key, err, sizeof(err)),
          "JIT blob rejects out-of-range reloc helper");

    memcpy(bad, blob, size);
    bad[0] ^= 0xFFu;
    CHECK(!tj_jit_blob_validate(bad, size, &key, err, sizeof(err)),
          "JIT blob rejects bad magic");
    free(bad);
  }

  size_t bad_size = 0;
  CHECK(tj_jit_blob_build(&key, 0, 0, 8, 48, 0, 0, 0, NULL, 8, NULL, 0,
                          &bad_size, err, sizeof(err)) == NULL,
        "JIT blob build rejects null code");
  CHECK(tj_jit_blob_build(&key, 0, 0, 8, 48, 0, 0, 0, code, 0, relocs, 3,
                          &bad_size, err, sizeof(err)) == NULL,
        "JIT blob build rejects empty code");
  CHECK(tj_jit_blob_build(&key, 0, 0, 8, 48, 0, 0, 0, code,
                          (uint32_t)sizeof(code), NULL, 1, &bad_size, err,
                          sizeof(err)) == NULL,
        "JIT blob build rejects missing relocs");
  free(blob);
}

static void test_artifact(const char *root) {
  char lib_path[PATH_MAX];
  char root_path[PATH_MAX];
  CHECK(path_join(lib_path, sizeof(lib_path), root, "art_lib.tj"),
        "join art_lib.tj");
  CHECK(path_join(root_path, sizeof(root_path), root, "art_root.tj"),
        "join art_root.tj");
  CHECK(write_text(lib_path, "export fn f(x) { return x * 3 + 1; }\n"),
        "write art_lib");
  CHECK(write_text(root_path,
                   "import \"art_lib.tj\" as L;\n"
                   "struct Point { x: int; y: int; }\n"
                   "let p = Point(2, 4);\n"
                   "let s = \"artifact-test\";\n"
                   "print(L.f(p.x), s);\n"),
        "write art_root");
  size_t src_len = 0;
  char *src = slurp_text(root_path, &src_len);
  CHECK(src != NULL, "slurp art_root");
  char err[512];
  TjImportDeps deps;
  tj_import_deps_init(&deps);
  Program *p = tj_compile_ex_deps(src, src_len, root_path, err, sizeof(err),
                                  &deps);
  CHECK(p != NULL, "compile art_root: %s", err);
  free(src);
  if (!p) {
    tj_import_deps_free(&deps);
    return;
  }
  CHECK(deps.nfiles >= 2, "artifact deps include root + import");
  size_t blob_size = 0;
  uint8_t *blob = tj_module_artifact_serialize(p, &deps, &blob_size, err,
                                               sizeof(err));
  CHECK(blob != NULL && blob_size > 0, "serialize artifact: %s", err);
  if (!blob) {
    tj_program_free(p);
    tj_import_deps_free(&deps);
    return;
  }
  CHECK(tj_module_artifact_deps_fresh(blob, blob_size),
        "serialized artifact deps should be fresh (err=%s)", err);

  void *map = mmap(NULL, blob_size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(map != MAP_FAILED, "mmap artifact copy");
  if (map != MAP_FAILED) {
    memcpy(map, blob, blob_size);
    (void)mprotect(map, blob_size, PROT_READ);
    Program *opened = tj_module_artifact_open(map, blob_size, err,
                                              sizeof(err));
    CHECK(opened != NULL, "open artifact: %s", err);
    if (opened) {
      CHECK(opened->code_len == p->code_len &&
                memcmp(opened->code, p->code, p->code_len) == 0,
            "artifact bytecode");
      CHECK(opened->nconsts == p->nconsts &&
                memcmp(opened->consts, p->consts, p->nconsts * 8u) == 0,
            "artifact constants");
      CHECK(opened->strings_len == p->strings_len &&
                memcmp(opened->strings, p->strings, p->strings_len) == 0,
            "artifact strings");
      CHECK(opened->names_len == p->names_len &&
                memcmp(opened->names, p->names, p->names_len) == 0,
            "artifact names");
      CHECK(opened->nkeys == p->nkeys &&
                memcmp(opened->keys, p->keys, p->nkeys * sizeof(TjKey)) == 0,
            "artifact keys");
      CHECK(opened->asm_len == p->asm_len && opened->nasm == p->nasm,
            "artifact asm sizes");
      CHECK(opened->entry_fn == p->entry_fn &&
                opened->scalarized_objects == p->scalarized_objects,
            "artifact entry/scalarized fields");
      compare_funcs(p, opened);
      CHECK(opened->artifact_map == map && opened->artifact_views,
            "artifact mmap ownership");
      tj_program_free(opened);
    } else {
      munmap(map, blob_size);
    }
  }

  uint8_t *tampered = malloc(blob_size);
  CHECK(tampered != NULL, "tamper buffer");
  if (tampered) {
    memcpy(tampered, blob, blob_size);
    tampered[4] ^= 1u; /* artifact version byte */
    CHECK(!tj_module_artifact_deps_fresh(tampered, blob_size),
          "bad artifact version rejected");
    CHECK(tj_module_artifact_open(tampered, blob_size, err, sizeof(err)) ==
              NULL,
          "open rejects bad artifact version");
    memcpy(tampered, blob, blob_size);
    tampered[blob_size - 1u] ^= 0x5Au;
    CHECK(!tj_module_artifact_deps_fresh(tampered, blob_size),
          "artifact hash mismatch rejected");
    free(tampered);
  }

  tiny_sleep_ms(2);
  CHECK(write_text(lib_path, "export fn f(x) { return x * 3 + 2; }\n"),
        "modify artifact dep");
  CHECK(!tj_module_artifact_deps_fresh(blob, blob_size),
        "modified dependency invalidates artifact freshness");

  free(blob);
  tj_program_free(p);
  tj_import_deps_free(&deps);
}

static void test_daemon_fetch(const char *root) {
  char lib_path[PATH_MAX];
  char main_path[PATH_MAX];
  char sock_path[PATH_MAX];
  CHECK(path_join(lib_path, sizeof(lib_path), root, "dc_lib.tj"),
        "join dc_lib.tj");
  CHECK(path_join(main_path, sizeof(main_path), root, "dc_main.tj"),
        "join dc_main.tj");
  CHECK(path_join(sock_path, sizeof(sock_path), root, "cache.sock"),
        "join cache.sock");
  CHECK(write_text(lib_path, "export fn val() { return 31; }\n"),
        "write dc_lib");
  CHECK(write_text(main_path,
                   "import \"dc_lib.tj\" as L;\nprint(L.val());\n"),
        "write dc_main");

  pid_t pid = fork();
  CHECK(pid >= 0, "fork cache daemon");
  if (pid == 0) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      (void)dup2(devnull, 2);
      close(devnull);
    }
    int rc = tj_module_cache_daemon(sock_path, 1024u * 1024u);
    _exit(rc);
  }
  if (pid <= 0) {
    return;
  }
  bool ready = false;
  for (int i = 0; i < 100; i++) {
    struct stat st;
    if (stat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
      ready = true;
      break;
    }
    tiny_sleep_ms(20);
  }
  CHECK(ready, "cache daemon socket ready");
  if (ready) {
    char err[512];
    Program *p1 = NULL;
    bool ok1 = tj_module_cache_fetch(sock_path, "dc_main.tj", root, NULL,
                                     &p1, err, sizeof(err));
    CHECK(ok1 && p1 != NULL, "daemon fetch relative path: %s", err);
    if (p1) {
      CHECK(p1->artifact_map != NULL, "fetched program is artifact-backed");
      tj_program_free(p1);
    }
    Program *p2 = NULL;
    bool ok2 = tj_module_cache_fetch(sock_path, main_path, root, NULL, &p2,
                                     err, sizeof(err));
    CHECK(ok2 && p2 != NULL, "daemon second fetch: %s", err);
    if (p2) {
      tj_program_free(p2);
    }
    TjCacheDaemonStats ds;
    CHECK(tj_module_cache_query_stats(sock_path, &ds, err, sizeof(err)),
          "daemon stats query: %s", err);
    CHECK(ds.version == TJ_CACHE_PROTO_VERSION, "daemon protocol version");
    CHECK(ds.hits >= 1 && ds.misses >= 1 && ds.compiles >= 1,
          "daemon hit/miss metrics (h=%llu m=%llu c=%llu)",
          (unsigned long long)ds.hits, (unsigned long long)ds.misses,
          (unsigned long long)ds.compiles);
    CHECK(ds.bytes > 0 && ds.entries >= 1 && ds.max_bytes == 1024u * 1024u,
          "daemon bytes/entries metrics");

    tiny_sleep_ms(2);
    CHECK(write_text(lib_path, "export fn val() { return 32; }\n"),
          "modify dc_lib");
    Program *p3 = NULL;
    bool ok3 = tj_module_cache_fetch(sock_path, main_path, root, NULL, &p3,
                                     err, sizeof(err));
    CHECK(ok3 && p3 != NULL, "daemon refetch after dependency change: %s",
          err);
    if (p3) {
      tj_program_free(p3);
    }
    TjCacheDaemonStats ds2;
    CHECK(tj_module_cache_query_stats(sock_path, &ds2, err, sizeof(err)),
          "daemon stats after invalidation");
    CHECK(ds2.invalidations >= 1 && ds2.compiles >= 2 && ds2.misses >= 2,
          "cascading invalidation metrics (inv=%llu c=%llu m=%llu)",
          (unsigned long long)ds2.invalidations,
          (unsigned long long)ds2.compiles,
          (unsigned long long)ds2.misses);

    TjJitCacheKey jk = make_test_jit_key(11);
    const uint32_t jcode[4] = {0xD65F03C0u, 0xD503201Fu, 0xD63F0000u,
                               0xD503201Fu};
    const TjJitReloc jrel[1] = {
        {0, TJ_JIT_RELOC_HELPER_TABLE, 0, 0},
    };
    size_t jsize = 0;
    uint8_t *jblob = tj_jit_blob_build(
        &jk, 0, 0, 6, 48, 0x01, 0, 0, jcode, (uint32_t)sizeof(jcode),
        jrel, 1, &jsize, err, sizeof(err));
    CHECK(jblob != NULL, "build daemon JIT blob: %s", err);
    if (jblob) {
      uint8_t *jmap = NULL;
      size_t jmap_size = 0;
      const TjJitCodeBlob *jmap_hdr = NULL;
      int jr = tj_jit_cache_fetch(sock_path, &jk, &jmap, &jmap_size,
                                  &jmap_hdr, err, sizeof(err));
      CHECK(jr == 0, "JIT cache initial fetch is a miss (r=%d err=%s)", jr,
            err);
      CHECK(tj_jit_cache_store(sock_path, jblob, jsize, err, sizeof(err)),
            "JIT cache store: %s", err);
      jr = tj_jit_cache_fetch(sock_path, &jk, &jmap, &jmap_size, &jmap_hdr,
                              err, sizeof(err));
      CHECK(jr == 1 && jmap && jmap_size == jsize && jmap_hdr,
            "JIT cache fetch hit (r=%d err=%s)", jr, err);
      if (jr == 1 && jmap) {
        CHECK(jmap_hdr->fid == jk.fid &&
                  jmap_hdr->code_size == sizeof(jcode) &&
                  jmap_hdr->blob_hash == tj_jit_blob_hash(jmap, jmap_size) &&
                  memcmp(jmap + jmap_hdr->code_off, jcode, sizeof(jcode)) ==
                      0,
              "JIT cache mapped blob header/code");
        CHECK(tj_jit_blob_validate(jmap, jmap_size, &jk, err, sizeof(err)),
              "JIT cache mapped blob validates: %s", err);
        CHECK(munmap(jmap, jmap_size) == 0, "munmap JIT cache hit");
      }
      TjJitCacheKey jk_miss = make_test_jit_key(12);
      jmap = NULL;
      jmap_size = 0;
      jmap_hdr = NULL;
      jr = tj_jit_cache_fetch(sock_path, &jk_miss, &jmap, &jmap_size,
                              &jmap_hdr, err, sizeof(err));
      CHECK(jr == 0 && !jmap, "JIT cache miss for unknown key");

      uint8_t *bad = malloc(jsize);
      CHECK(bad != NULL, "allocate bad JIT store blob");
      if (bad) {
        memcpy(bad, jblob, jsize);
        bad[sizeof(TjJitCodeBlob)] ^= 0x40u;
        CHECK(!tj_jit_cache_store(sock_path, bad, jsize, err, sizeof(err)),
              "JIT cache store rejects corrupt blob");
        free(bad);
      }
      TjCacheDaemonStats ds3;
      CHECK(tj_module_cache_query_stats(sock_path, &ds3, err, sizeof(err)),
            "daemon stats after JIT cache: %s", err);
      CHECK(ds3.jit_puts >= 1 && ds3.jit_hits >= 1 &&
                ds3.jit_misses >= 2 && ds3.jit_entries >= 1 &&
                ds3.jit_bytes > 0 &&
                ds3.jit_max_bytes == 1024u * 1024u,
            "daemon JIT cache metrics (puts=%llu hits=%llu misses=%llu "
            "entries=%llu bytes=%llu)",
            (unsigned long long)ds3.jit_puts,
            (unsigned long long)ds3.jit_hits,
            (unsigned long long)ds3.jit_misses,
            (unsigned long long)ds3.jit_entries,
            (unsigned long long)ds3.jit_bytes);
      free(jblob);
    }
  }
  kill(pid, SIGTERM);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
}

static void test_jit_daemon_lru(const char *root) {
  char sock_path[PATH_MAX];
  CHECK(path_join(sock_path, sizeof(sock_path), root, "jit_lru.sock"),
        "join jit_lru.sock");
  pid_t pid = fork();
  CHECK(pid >= 0, "fork JIT LRU cache daemon");
  if (pid == 0) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      (void)dup2(devnull, 2);
      close(devnull);
    }
    int rc = tj_module_cache_daemon(sock_path, 1800u);
    _exit(rc);
  }
  if (pid <= 0) {
    return;
  }
  bool ready = false;
  for (int i = 0; i < 100; i++) {
    struct stat st;
    if (stat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
      ready = true;
      break;
    }
    tiny_sleep_ms(20);
  }
  CHECK(ready, "JIT LRU cache daemon socket ready");
  if (ready) {
    char err[512];
    uint32_t words[300];
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
      words[i] = 0xD503201Fu;
    }
    words[sizeof(words) / sizeof(words[0]) - 1u] = 0xD65F03C0u;
    TjJitCacheKey k1 = make_test_jit_key(21);
    TjJitCacheKey k2 = make_test_jit_key(22);
    size_t s1 = 0, s2 = 0;
    uint8_t *b1 = tj_jit_blob_build(
        &k1, 0, 0, 8, 48, 0, 0, 0, words, (uint32_t)sizeof(words), NULL,
        0, &s1, err, sizeof(err));
    uint8_t *b2 = tj_jit_blob_build(
        &k2, 0, 0, 8, 48, 0, 0, 0, words, (uint32_t)sizeof(words), NULL,
        0, &s2, err, sizeof(err));
    CHECK(b1 != NULL && b2 != NULL, "build LRU JIT blobs: %s", err);
    if (b1 && b2) {
      CHECK(s1 == s2 && s1 > 1800u / 2u,
            "LRU JIT blob sizes (%zu, %zu)", s1, s2);
      CHECK(tj_jit_cache_store(sock_path, b1, s1, err, sizeof(err)),
            "JIT LRU store first: %s", err);
      CHECK(tj_jit_cache_store(sock_path, b2, s2, err, sizeof(err)),
            "JIT LRU store second: %s", err);
      TjCacheDaemonStats ds;
      CHECK(tj_module_cache_query_stats(sock_path, &ds, err, sizeof(err)),
            "JIT LRU stats: %s", err);
      CHECK(ds.jit_puts == 2 && ds.jit_entries == 1 &&
                ds.jit_bytes == s2 && ds.jit_evictions >= 1,
            "JIT LRU eviction metrics (puts=%llu entries=%llu bytes=%llu "
            "ev=%llu)",
            (unsigned long long)ds.jit_puts,
            (unsigned long long)ds.jit_entries,
            (unsigned long long)ds.jit_bytes,
            (unsigned long long)ds.jit_evictions);
      uint8_t *map = NULL;
      size_t map_size = 0;
      const TjJitCodeBlob *hdr = NULL;
      int r1 = tj_jit_cache_fetch(sock_path, &k1, &map, &map_size, &hdr,
                                  err, sizeof(err));
      CHECK(r1 == 0 && !map, "evicted JIT blob misses (r=%d)", r1);
      int r2 = tj_jit_cache_fetch(sock_path, &k2, &map, &map_size, &hdr,
                                  err, sizeof(err));
      CHECK(r2 == 1 && map && hdr &&
                memcmp(map + hdr->code_off, words, sizeof(words)) == 0,
            "retained JIT blob hits (r=%d err=%s)", r2, err);
      if (r2 == 1 && map) {
        CHECK(munmap(map, map_size) == 0, "munmap LRU JIT hit");
      }
      CHECK(tj_module_cache_query_stats(sock_path, &ds, err, sizeof(err)),
            "JIT LRU stats after misses");
      CHECK(ds.jit_misses >= 1 && ds.jit_hits >= 1,
            "JIT LRU miss/hit counters");
    }
    free(b1);
    free(b2);
  }
  kill(pid, SIGTERM);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
}

static void cleanup_temp(const char *root) {
  static const char *files[] = {
      "a.tj",       "lib.tj",      "dyn.tj",      "pkgA/mod.tj",
      "pkgB/mod.tj", "pkgroot.tj", "art_lib.tj",  "art_root.tj",
      "dc_lib.tj",  "dc_main.tj",  "cache.sock",  "jit_lru.sock",
  };
  char path[PATH_MAX];
  for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
    if (path_join(path, sizeof(path), root, files[i])) {
      (void)unlink(path);
    }
  }
  char dir[PATH_MAX];
  if (path_join(dir, sizeof(dir), root, "pkgA")) {
    (void)rmdir(dir);
  }
  if (path_join(dir, sizeof(dir), root, "pkgB")) {
    (void)rmdir(dir);
  }
  (void)rmdir(root);
}

int main(void) {
  char pattern[PATH_MAX];
  const char *base = getenv("TMPDIR");
  if (!base || !*base) {
    base = "/tmp";
  }
  int pn = snprintf(pattern, sizeof(pattern), "%s/tj-mc-unit-XXXXXX", base);
  if (pn <= 0 || (size_t)pn >= sizeof(pattern)) {
    fprintf(stderr, "FAIL: cannot build temp path\n");
    return 1;
  }
  char *root = mkdtemp(pattern);
  if (!root) {
    fprintf(stderr, "FAIL: mkdtemp: %s\n", strerror(errno));
    return 1;
  }
  test_phase1_source_cache(root);
  test_artifact(root);
  test_jit_blob();
  test_daemon_fetch(root);
  test_jit_daemon_lru(root);
  cleanup_temp(root);
  if (g_failures != 0) {
    fprintf(stderr, "FAILED: %d module cache unit check(s)\n", g_failures);
    return 1;
  }
  printf("ok   module_cache_unit\n");
  return 0;
}
