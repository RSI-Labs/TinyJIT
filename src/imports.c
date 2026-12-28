#define _DEFAULT_SOURCE 1

#include "imports.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} ImpBuf;

static bool ib_append(ImpBuf *b, const char *s, size_t n) {
  if (b->len + n + 1u > b->cap) {
    size_t nc = b->cap ? b->cap : 1024u;
    while (nc < b->len + n + 1u) {
      nc *= 2u;
    }
    char *nd = realloc(b->data, nc);
    if (!nd) {
      return false;
    }
    b->data = nd;
    b->cap = nc;
  }
  if (n) {
    memcpy(b->data + b->len, s, n);
    b->len += n;
  }
  b->data[b->len] = '\0';
  return true;
}

static bool ib_puts(ImpBuf *b, const char *s) {
  return ib_append(b, s, strlen(s));
}

static bool ident_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

static char *dup_cstr(const char *s) {
  size_t n = strlen(s);
  char *p = malloc(n + 1u);
  if (p) {
    memcpy(p, s, n + 1u);
  }
  return p;
}

static char *join_path(const char *dir, const char *name) {
  size_t dl = strlen(dir);
  size_t nl = strlen(name);
  bool slash = dl > 0 && dir[dl - 1u] == '/';
  char *p = malloc(dl + nl + 3u);
  if (!p) {
    return NULL;
  }
  memcpy(p, dir, dl);
  size_t o = dl;
  if (!slash) {
    p[o++] = '/';
  }
  memcpy(p + o, name, nl + 1u);
  return p;
}

static char *read_source_file(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    return NULL;
  }
  size_t cap = 4096;
  size_t len = 0;
  char *buf = malloc(cap + 1u);
  if (!buf) {
    fclose(f);
    return NULL;
  }
  for (;;) {
    if (len == cap) {
      if (cap > (size_t)-1 / 2u - 1u) {
        free(buf);
        fclose(f);
        return NULL;
      }
      cap *= 2u;
      char *nb = realloc(buf, cap + 1u);
      if (!nb) {
        free(buf);
        fclose(f);
        return NULL;
      }
      buf = nb;
    }
    size_t got = fread(buf + len, 1, cap - len, f);
    len += got;
    if (got == 0) {
      if (ferror(f)) {
        free(buf);
        fclose(f);
        return NULL;
      }
      break;
    }
  }
  fclose(f);
  buf[len] = '\0';
  *out_len = len;
  return buf;
}

static bool file_readable(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
    return false;
  }
  return access(path, R_OK) == 0;
}

/* ========================================================================= */
/* Phase 1: stat-validated source / expanded-source cache                    */
/* ========================================================================= */

uint64_t tj_hash64_update(uint64_t h, const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

uint64_t tj_hash64_bytes(const void *data, size_t len) {
  uint64_t h = 1469598103934665603ULL;
  return tj_hash64_update(h, data, len);
}

static char *canonical_path(const char *path) {
  if (!path || !*path || strcmp(path, "-") == 0) {
    return path ? dup_cstr(path) : NULL;
  }
  char buf[PATH_MAX];
  if (realpath(path, buf)) {
    return dup_cstr(buf);
  }
  return dup_cstr(path);
}

static bool fill_stat_info(const char *canonical, const struct stat *st,
                           TjModuleFileInfo *out) {
  memset(out, 0, sizeof(*out));
  out->path = dup_cstr(canonical);
  if (!out->path) {
    return false;
  }
  out->dev = (uint64_t)st->st_dev;
  out->ino = (uint64_t)st->st_ino;
  out->size = (uint64_t)st->st_size;
#if defined(__APPLE__)
  out->mtime_sec = (int64_t)st->st_mtimespec.tv_sec;
  out->mtime_nsec = (int64_t)st->st_mtimespec.tv_nsec;
  out->ctime_sec = (int64_t)st->st_ctimespec.tv_sec;
  out->ctime_nsec = (int64_t)st->st_ctimespec.tv_nsec;
#else
  out->mtime_sec = (int64_t)st->st_mtim.tv_sec;
  out->mtime_nsec = (int64_t)st->st_mtim.tv_nsec;
  out->ctime_sec = (int64_t)st->st_ctim.tv_sec;
  out->ctime_nsec = (int64_t)st->st_ctim.tv_nsec;
#endif
  return true;
}

bool tj_module_file_stat(const char *path, TjModuleFileInfo *out) {
  if (!path || !out) {
    return false;
  }
  char *canon = canonical_path(path);
  if (!canon) {
    return false;
  }
  struct stat st;
  if (stat(canon, &st) != 0) {
    free(canon);
    return false;
  }
  bool ok = fill_stat_info(canon, &st, out);
  free(canon);
  return ok;
}

bool tj_module_file_info_matches(const TjModuleFileInfo *cached,
                                 const char *path) {
  if (!cached || !path) {
    return false;
  }
  TjModuleFileInfo now;
  if (!tj_module_file_stat(path, &now)) {
    return false;
  }
  bool same = strcmp(cached->path, now.path) == 0 &&
              cached->dev == now.dev && cached->ino == now.ino &&
              cached->size == now.size &&
              cached->mtime_sec == now.mtime_sec &&
              cached->mtime_nsec == now.mtime_nsec &&
              cached->ctime_sec == now.ctime_sec &&
              cached->ctime_nsec == now.ctime_nsec;
  free(now.path);
  return same;
}

void tj_import_deps_init(TjImportDeps *d) {
  if (d) {
    memset(d, 0, sizeof(*d));
  }
}

void tj_import_deps_free(TjImportDeps *d) {
  if (!d) {
    return;
  }
  for (uint32_t i = 0; i < d->nfiles; i++) {
    free(d->files[i].path);
  }
  free(d->files);
  memset(d, 0, sizeof(*d));
}

bool tj_import_deps_add(TjImportDeps *d, const TjModuleFileInfo *info) {
  if (!d || !info || !info->path) {
    return false;
  }
  for (uint32_t i = 0; i < d->nfiles; i++) {
    if (strcmp(d->files[i].path, info->path) == 0) {
      return true;
    }
  }
  if (d->nfiles == d->cap) {
    uint32_t nc = d->cap ? d->cap * 2u : 8u;
    TjModuleFileInfo *nf =
        realloc(d->files, (size_t)nc * sizeof(TjModuleFileInfo));
    if (!nf) {
      return false;
    }
    d->files = nf;
    d->cap = nc;
  }
  TjModuleFileInfo *dst = &d->files[d->nfiles++];
  memset(dst, 0, sizeof(*dst));
  dst->path = dup_cstr(info->path);
  if (!dst->path) {
    d->nfiles--;
    return false;
  }
  dst->dev = info->dev;
  dst->ino = info->ino;
  dst->size = info->size;
  dst->mtime_sec = info->mtime_sec;
  dst->mtime_nsec = info->mtime_nsec;
  dst->ctime_sec = info->ctime_sec;
  dst->ctime_nsec = info->ctime_nsec;
  dst->hash = info->hash;
  return true;
}

bool tj_import_deps_copy(TjImportDeps *dst, const TjImportDeps *src) {
  if (!dst || !src) {
    return false;
  }
  memset(dst, 0, sizeof(*dst));
  for (uint32_t i = 0; i < src->nfiles; i++) {
    if (!tj_import_deps_add(dst, &src->files[i])) {
      tj_import_deps_free(dst);
      return false;
    }
  }
  dst->graph_hash = src->graph_hash;
  return true;
}

static bool deps_merge(TjImportDeps *dst, const TjImportDeps *src) {
  for (uint32_t i = 0; i < src->nfiles; i++) {
    if (!tj_import_deps_add(dst, &src->files[i])) {
      return false;
    }
  }
  return true;
}

static int dep_path_cmp(const void *a, const void *b) {
  const TjModuleFileInfo *fa = (const TjModuleFileInfo *)a;
  const TjModuleFileInfo *fb = (const TjModuleFileInfo *)b;
  return strcmp(fa->path, fb->path);
}

static void deps_finalize(TjImportDeps *deps) {
  if (!deps) {
    return;
  }
  if (deps->nfiles > 1u) {
    qsort(deps->files, deps->nfiles, sizeof(TjModuleFileInfo),
          dep_path_cmp);
  }
  uint64_t h = 1469598103934665603ULL;
  for (uint32_t i = 0; i < deps->nfiles; i++) {
    TjModuleFileInfo *f = &deps->files[i];
    h = tj_hash64_update(h, f->path, strlen(f->path));
    h = tj_hash64_update(h, &f->dev, sizeof(f->dev));
    h = tj_hash64_update(h, &f->ino, sizeof(f->ino));
    h = tj_hash64_update(h, &f->size, sizeof(f->size));
    h = tj_hash64_update(h, &f->mtime_sec, sizeof(f->mtime_sec));
    h = tj_hash64_update(h, &f->mtime_nsec, sizeof(f->mtime_nsec));
    h = tj_hash64_update(h, &f->ctime_sec, sizeof(f->ctime_sec));
    h = tj_hash64_update(h, &f->ctime_nsec, sizeof(f->ctime_nsec));
    h = tj_hash64_update(h, &f->hash, sizeof(f->hash));
  }
  deps->graph_hash = h;
}

typedef struct TjCacheEntry {
  TjModuleFileInfo info;
  char *raw;
  size_t raw_len;
  char *exp_body;
  size_t exp_body_len;
  char *exp_prefix;
  size_t exp_prefix_len;
  char *exp_ctx;
  bool has_expanded;
  bool expanded_ctx_free;
  TjImportDeps deps;
  uint64_t bytes;
  uint64_t lru;
  struct TjCacheEntry *next;
} TjCacheEntry;

typedef struct TjResolveEntry {
  char *ctx;
  char *env_ctx;
  char *rel;
  char *resolved;
  uint64_t lru;
  struct TjResolveEntry *next;
} TjResolveEntry;

static pthread_mutex_t g_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_cache_enabled = true;
static uint64_t g_cache_max_bytes = 16u * 1024u * 1024u;
static uint64_t g_cache_bytes = 0;
static uint64_t g_cache_lru = 0;
static uint64_t g_cache_hits = 0;
static uint64_t g_cache_misses = 0;
static uint64_t g_cache_raw_hits = 0;
static uint64_t g_cache_raw_misses = 0;
static uint64_t g_cache_expanded_hits = 0;
static uint64_t g_cache_path_hits = 0;
static uint64_t g_cache_evictions = 0;
static TjCacheEntry *g_cache_entries = NULL;
static TjResolveEntry *g_resolve_entries = NULL;
static uint32_t g_resolve_count = 0;

/*
 * Expanded imports and path lookup depend on the current working directory
 * (for relative package directories / stdlib fallback) and TJ_PATH.  The
 * cache daemon changes both per request, so expanded/resolve cache entries
 * carry this environment context alongside the file stat fingerprint.
 */
static char *cache_context_key(void) {
  char cwd[PATH_MAX];
  const char *cw = getcwd(cwd, sizeof(cwd));
  if (!cw) {
    cw = "";
  }
  const char *tp = getenv("TJ_PATH");
  if (!tp) {
    tp = "";
  }
  size_t n = strlen(cw) + strlen(tp) + 2u;
  char *out = malloc(n);
  if (out) {
    snprintf(out, n, "%s\n%s", cw, tp);
  }
  return out;
}

static uint64_t cache_entry_bytes(const TjCacheEntry *e) {
  uint64_t n = e->raw_len + e->exp_body_len + e->exp_prefix_len;
  n += e->info.path ? strlen(e->info.path) : 0;
  n += e->exp_ctx ? strlen(e->exp_ctx) : 0;
  n += (uint64_t)e->deps.nfiles * sizeof(TjModuleFileInfo);
  for (uint32_t i = 0; i < e->deps.nfiles; i++) {
    if (e->deps.files[i].path) {
      n += strlen(e->deps.files[i].path);
    }
  }
  return n;
}

static void cache_entry_free(TjCacheEntry *e) {
  if (!e) {
    return;
  }
  free(e->info.path);
  free(e->raw);
  free(e->exp_body);
  free(e->exp_prefix);
  free(e->exp_ctx);
  tj_import_deps_free(&e->deps);
  free(e);
}

static void cache_evict_locked(void) {
  while (g_cache_bytes > g_cache_max_bytes && g_cache_entries) {
    TjCacheEntry **bestp = &g_cache_entries;
    uint64_t best = g_cache_entries->lru;
    for (TjCacheEntry **pp = &g_cache_entries; *pp;
         pp = &(*pp)->next) {
      if ((*pp)->lru < best) {
        best = (*pp)->lru;
        bestp = pp;
      }
    }
    TjCacheEntry *victim = *bestp;
    *bestp = victim->next;
    if (g_cache_bytes >= victim->bytes) {
      g_cache_bytes -= victim->bytes;
    } else {
      g_cache_bytes = 0;
    }
    g_cache_evictions++;
    cache_entry_free(victim);
  }
}

static TjCacheEntry *cache_find_locked(const TjModuleFileInfo *info) {
  for (TjCacheEntry *e = g_cache_entries; e; e = e->next) {
    if (e->info.dev == info->dev && e->info.ino == info->ino &&
        e->info.size == info->size &&
        e->info.mtime_sec == info->mtime_sec &&
        e->info.mtime_nsec == info->mtime_nsec &&
        e->info.ctime_sec == info->ctime_sec &&
        e->info.ctime_nsec == info->ctime_nsec &&
        e->info.path && strcmp(e->info.path, info->path) == 0) {
      e->lru = ++g_cache_lru;
      return e;
    }
  }
  return NULL;
}

static TjCacheEntry *cache_entry_for_locked(const TjModuleFileInfo *info) {
  TjCacheEntry *e = cache_find_locked(info);
  if (e) {
    return e;
  }
  e = calloc(1, sizeof(*e));
  if (!e) {
    return NULL;
  }
  e->info.path = dup_cstr(info->path);
  if (!e->info.path) {
    free(e);
    return NULL;
  }
  e->info.dev = info->dev;
  e->info.ino = info->ino;
  e->info.size = info->size;
  e->info.mtime_sec = info->mtime_sec;
  e->info.mtime_nsec = info->mtime_nsec;
  e->info.ctime_sec = info->ctime_sec;
  e->info.ctime_nsec = info->ctime_nsec;
  e->info.hash = info->hash;
  e->lru = ++g_cache_lru;
  e->next = g_cache_entries;
  g_cache_entries = e;
  return e;
}

static void cache_adjust_bytes_locked(TjCacheEntry *e, uint64_t old_bytes) {
  uint64_t nb = cache_entry_bytes(e);
  if (nb >= old_bytes) {
    g_cache_bytes += nb - old_bytes;
  } else if (g_cache_bytes >= old_bytes - nb) {
    g_cache_bytes -= old_bytes - nb;
  } else {
    g_cache_bytes = 0;
  }
  e->bytes = nb;
  cache_evict_locked();
}

static bool cache_entry_deps_fresh_locked(const TjCacheEntry *e) {
  for (uint32_t i = 0; i < e->deps.nfiles; i++) {
    if (!tj_module_file_info_matches(&e->deps.files[i],
                                     e->deps.files[i].path)) {
      return false;
    }
  }
  return true;
}

static void resolve_cache_evict_locked(void) {
  while (g_resolve_count > 512u) {
    TjResolveEntry **bestp = &g_resolve_entries;
    uint64_t best = g_resolve_entries->lru;
    for (TjResolveEntry **pp = &g_resolve_entries; *pp;
         pp = &(*pp)->next) {
      if ((*pp)->lru < best) {
        best = (*pp)->lru;
        bestp = pp;
      }
    }
    TjResolveEntry *victim = *bestp;
    *bestp = victim->next;
    free(victim->ctx);
    free(victim->env_ctx);
    free(victim->rel);
    free(victim->resolved);
    free(victim);
    g_resolve_count--;
  }
}

static char *resolve_cache_get(const char *current_path, const char *rel) {
  if (!g_cache_enabled) {
    return NULL;
  }
  const char *ctx = current_path ? current_path : "";
  char *env_ctx = cache_context_key();
  if (!env_ctx) {
    return NULL;
  }
  pthread_mutex_lock(&g_cache_lock);
  for (TjResolveEntry *r = g_resolve_entries; r; r = r->next) {
    if (strcmp(r->ctx, ctx) == 0 && strcmp(r->env_ctx, env_ctx) == 0 &&
        strcmp(r->rel, rel) == 0) {
      r->lru = ++g_cache_lru;
      char *out = dup_cstr(r->resolved);
      if (out && file_readable(out)) {
        g_cache_path_hits++;
        g_cache_hits++;
        pthread_mutex_unlock(&g_cache_lock);
        free(env_ctx);
        return out;
      }
      free(out);
      pthread_mutex_unlock(&g_cache_lock);
      free(env_ctx);
      return NULL;
    }
  }
  pthread_mutex_unlock(&g_cache_lock);
  free(env_ctx);
  return NULL;
}

static void resolve_cache_put(const char *current_path, const char *rel,
                              const char *resolved) {
  if (!g_cache_enabled || !resolved || !file_readable(resolved)) {
    return;
  }
  const char *ctx = current_path ? current_path : "";
  char *env_ctx = cache_context_key();
  if (!env_ctx) {
    return;
  }
  pthread_mutex_lock(&g_cache_lock);
  TjResolveEntry *r = calloc(1, sizeof(*r));
  if (r) {
    r->ctx = dup_cstr(ctx);
    r->env_ctx = dup_cstr(env_ctx);
    r->rel = dup_cstr(rel);
    r->resolved = dup_cstr(resolved);
    if (r->ctx && r->env_ctx && r->rel && r->resolved) {
      r->lru = ++g_cache_lru;
      r->next = g_resolve_entries;
      g_resolve_entries = r;
      g_resolve_count++;
      resolve_cache_evict_locked();
    } else {
      free(r->ctx);
      free(r->env_ctx);
      free(r->rel);
      free(r->resolved);
      free(r);
    }
  }
  pthread_mutex_unlock(&g_cache_lock);
  free(env_ctx);
}

void tj_module_cache_configure(bool enabled, uint64_t max_bytes) {
  pthread_mutex_lock(&g_cache_lock);
  g_cache_enabled = enabled;
  if (max_bytes) {
    g_cache_max_bytes = max_bytes;
  }
  if (!enabled) {
    while (g_cache_entries) {
      TjCacheEntry *n = g_cache_entries->next;
      cache_entry_free(g_cache_entries);
      g_cache_entries = n;
    }
    g_cache_bytes = 0;
    while (g_resolve_entries) {
      TjResolveEntry *n = g_resolve_entries->next;
      free(g_resolve_entries->ctx);
      free(g_resolve_entries->env_ctx);
      free(g_resolve_entries->rel);
      free(g_resolve_entries->resolved);
      free(g_resolve_entries);
      g_resolve_entries = n;
    }
    g_resolve_count = 0;
    goto unlock;
  }
  cache_evict_locked();
unlock:
  pthread_mutex_unlock(&g_cache_lock);
}

void tj_module_cache_clear(void) {
  pthread_mutex_lock(&g_cache_lock);
  while (g_cache_entries) {
    TjCacheEntry *n = g_cache_entries->next;
    cache_entry_free(g_cache_entries);
    g_cache_entries = n;
  }
  g_cache_bytes = 0;
  while (g_resolve_entries) {
    TjResolveEntry *n = g_resolve_entries->next;
    free(g_resolve_entries->ctx);
    free(g_resolve_entries->env_ctx);
    free(g_resolve_entries->rel);
    free(g_resolve_entries->resolved);
    free(g_resolve_entries);
    g_resolve_entries = n;
  }
  g_resolve_count = 0;
  pthread_mutex_unlock(&g_cache_lock);
}

void tj_module_cache_get_stats(TjModuleCacheStats *out) {
  if (!out) {
    return;
  }
  pthread_mutex_lock(&g_cache_lock);
  memset(out, 0, sizeof(*out));
  out->enabled = g_cache_enabled;
  out->max_bytes = g_cache_max_bytes;
  out->bytes = g_cache_bytes;
  out->entries = 0;
  for (TjCacheEntry *e = g_cache_entries; e; e = e->next) {
    out->entries++;
  }
  out->hits = g_cache_hits;
  out->misses = g_cache_misses;
  out->raw_hits = g_cache_raw_hits;
  out->raw_misses = g_cache_raw_misses;
  out->expanded_hits = g_cache_expanded_hits;
  out->path_hits = g_cache_path_hits;
  out->evictions = g_cache_evictions;
  pthread_mutex_unlock(&g_cache_lock);
}

char *tj_module_cache_read_file(const char *path, size_t *out_len,
                                TjModuleFileInfo *info_out, char *err,
                                size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  if (!path || !*path) {
    snprintf(err, errcap, "empty path");
    return NULL;
  }
  char *canon = canonical_path(path);
  if (!canon) {
    snprintf(err, errcap, "out of memory");
    return NULL;
  }
  struct stat st;
  TjModuleFileInfo info;
  memset(&info, 0, sizeof(info));
  bool have_stat = stat(canon, &st) == 0 &&
                   fill_stat_info(canon, &st, &info);
  if (g_cache_enabled && have_stat) {
    pthread_mutex_lock(&g_cache_lock);
    TjCacheEntry *e = cache_find_locked(&info);
    if (e && e->raw) {
      char *out = malloc(e->raw_len + 1u);
      if (out) {
        memcpy(out, e->raw, e->raw_len);
        out[e->raw_len] = '\0';
        *out_len = e->raw_len;
        if (info_out) {
          memset(info_out, 0, sizeof(*info_out));
          info_out->path = dup_cstr(e->info.path);
          info_out->dev = e->info.dev;
          info_out->ino = e->info.ino;
          info_out->size = e->info.size;
          info_out->mtime_sec = e->info.mtime_sec;
          info_out->mtime_nsec = e->info.mtime_nsec;
          info_out->ctime_sec = e->info.ctime_sec;
          info_out->ctime_nsec = e->info.ctime_nsec;
          info_out->hash = e->info.hash;
        }
        g_cache_raw_hits++;
        g_cache_hits++;
        pthread_mutex_unlock(&g_cache_lock);
        free(info.path);
        free(canon);
        return out;
      }
    }
    pthread_mutex_unlock(&g_cache_lock);
  }
  size_t len = 0;
  char *src = read_source_file(canon, &len);
  if (!src) {
    int saved = errno;
    free(info.path);
    free(canon);
    snprintf(err, errcap, "%s", strerror(saved));
    return NULL;
  }
  if (have_stat) {
    info.hash = tj_hash64_bytes(src, len);
    if (g_cache_enabled) {
      pthread_mutex_lock(&g_cache_lock);
      TjCacheEntry *e = cache_entry_for_locked(&info);
      if (e) {
        uint64_t old = e->bytes;
        if (e->raw) {
          free(e->raw);
          e->raw = NULL;
        }
        e->raw = malloc(len + 1u);
        if (e->raw) {
          memcpy(e->raw, src, len);
          e->raw[len] = '\0';
          e->raw_len = len;
        }
        free(e->exp_body);
        e->exp_body = NULL;
        e->exp_body_len = 0;
        free(e->exp_prefix);
        e->exp_prefix = NULL;
        e->exp_prefix_len = 0;
        free(e->exp_ctx);
        e->exp_ctx = NULL;
        e->has_expanded = false;
        tj_import_deps_free(&e->deps);
        e->info.hash = info.hash;
        cache_adjust_bytes_locked(e, old);
      }
      g_cache_raw_misses++;
      g_cache_misses++;
      pthread_mutex_unlock(&g_cache_lock);
    }
  }
  if (info_out) {
    *info_out = info;
  } else {
    free(info.path);
  }
  free(canon);
  *out_len = len;
  return src;
}

static bool ends_with(const char *s, const char *suffix) {
  size_t n = strlen(s);
  size_t m = strlen(suffix);
  return n >= m && memcmp(s + n - m, suffix, m) == 0;
}

static char *exe_stdlib_dir(void) {
  char exe[4096];
  size_t n = 0;
#if defined(__APPLE__)
  uint32_t sz = (uint32_t)sizeof(exe);
  if (_NSGetExecutablePath(exe, &sz) != 0) {
    return NULL;
  }
  n = strlen(exe);
#elif defined(__linux__)
  ssize_t r = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
  if (r <= 0) {
    return NULL;
  }
  exe[r] = '\0';
  n = (size_t)r;
#else
  (void)exe;
  return NULL;
#endif
  while (n > 0 && exe[n - 1u] != '/') {
    n--;
  }
  if (n == 0) {
    return NULL;
  }
  exe[n] = '\0';
  char *p = malloc(n + 16u);
  if (!p) {
    return NULL;
  }
  snprintf(p, n + 16u, "%sstdlib", exe);
  return p;
}

static char *try_package_name(const char *dir, const char *name) {
  char with_ext[512];
  const char *cand = name;
  if (!ends_with(name, ".tj")) {
    if (strlen(name) + 4u >= sizeof(with_ext)) {
      return NULL;
    }
    snprintf(with_ext, sizeof(with_ext), "%s.tj", name);
    cand = with_ext;
  }
  char *p = join_path(dir, cand);
  if (p && file_readable(p)) {
    return p;
  }
  free(p);
  return NULL;
}

static char *try_package_in_dir(const char *dir, const char *rel) {
  if (!dir || !*dir) {
    return NULL;
  }
  char *found = try_package_name(dir, rel);
  if (found) {
    return found;
  }
  if (strncmp(rel, "std/", 4) == 0) {
    return try_package_name(dir, rel + 4);
  }
  return NULL;
}

static char *search_package_dirs(const char *rel) {
  const char *tp = getenv("TJ_PATH");
  if (tp) {
    const char *p = tp;
    while (*p) {
      const char *e = strchr(p, ':');
      size_t n = e ? (size_t)(e - p) : strlen(p);
      if (n > 0) {
        char *dir = malloc(n + 1u);
        if (dir) {
          memcpy(dir, p, n);
          dir[n] = '\0';
          char *found = try_package_in_dir(dir, rel);
          free(dir);
          if (found) {
            return found;
          }
        }
      }
      if (!e) {
        break;
      }
      p = e + 1;
    }
  }
  char *found = try_package_in_dir("stdlib", rel);
  if (found) {
    return found;
  }
  char *exe_stdlib = exe_stdlib_dir();
  if (exe_stdlib) {
    found = try_package_in_dir(exe_stdlib, rel);
    free(exe_stdlib);
    if (found) {
      return found;
    }
  }
  return NULL;
}

static char *resolve_relative_path(const char *current_path, const char *rel) {
  if (!current_path || strcmp(current_path, "-") == 0) {
    return dup_cstr(rel);
  }
  const char *slash = strrchr(current_path, '/');
  if (!slash) {
    return dup_cstr(rel);
  }
  size_t dlen = (size_t)(slash - current_path + 1);
  size_t rlen = strlen(rel);
  char *p = malloc(dlen + rlen + 1u);
  if (!p) {
    return NULL;
  }
  memcpy(p, current_path, dlen);
  memcpy(p + dlen, rel, rlen + 1u);
  return p;
}

static char *resolve_import_path_uncached(const char *current_path,
                                          const char *rel) {
  if (rel[0] == '/') {
    return dup_cstr(rel);
  }
  bool dot_relative = rel[0] == '.';
  bool explicit_tj = ends_with(rel, ".tj");
  if (!dot_relative && !explicit_tj) {
    /* Package names (including scoped names containing '/') win when found
       in TJ_PATH or the bundled stdlib tree. */
    char *found = search_package_dirs(rel);
    if (found) {
      return found;
    }
  }
  char *relative = resolve_relative_path(current_path, rel);
  if (relative && file_readable(relative)) {
    return relative;
  }
  if (!explicit_tj) {
    size_t rl = strlen(rel);
    char *with_ext = malloc(rl + 4u);
    if (with_ext) {
      memcpy(with_ext, rel, rl);
      memcpy(with_ext + rl, ".tj", 4u);
      char *rel2 = resolve_relative_path(current_path, with_ext);
      free(with_ext);
      if (rel2 && file_readable(rel2)) {
        free(relative);
        return rel2;
      }
      free(rel2);
    }
  }
  if (!dot_relative && explicit_tj) {
    char *found = search_package_dirs(rel);
    if (found) {
      free(relative);
      return found;
    }
  }
  return relative;
}

static char *resolve_import_path(const char *current_path, const char *rel) {
  char *hit = resolve_cache_get(current_path, rel);
  if (hit) {
    return hit;
  }
  char *resolved = resolve_import_path_uncached(current_path, rel);
  if (resolved && file_readable(resolved)) {
    resolve_cache_put(current_path, rel, resolved);
  }
  return resolved;
}

typedef struct {
  int depth;
  uint32_t dyn_id;
} ImpCtx;

static void skip_ws(const char *src, size_t len, size_t *pos) {
  while (*pos < len &&
         (src[*pos] == ' ' || src[*pos] == '\t' || src[*pos] == '\r' ||
          src[*pos] == '\n')) {
    (*pos)++;
  }
}

static bool parse_quoted_path(const char *src, size_t len, size_t *pos,
                              char *out, size_t cap, char *err,
                              size_t errcap, const char *what) {
  size_t j = *pos;
  if (j >= len || src[j] != '"') {
    snprintf(err, errcap, "expected quoted path in %s", what);
    return false;
  }
  j++;
  size_t rl = 0;
  while (j < len && src[j] != '"') {
    if (src[j] == '\n' || rl + 1u >= cap) {
      snprintf(err, errcap, "invalid path in %s", what);
      return false;
    }
    if (src[j] == '\\' && j + 1u < len) {
      j++;
    }
    out[rl++] = src[j++];
  }
  if (j >= len) {
    snprintf(err, errcap, "unterminated path in %s", what);
    return false;
  }
  out[rl] = '\0';
  *pos = j + 1u;
  return true;
}

static bool read_import_ident(const char *src, size_t len, size_t *pos,
                              char *out, size_t cap, char *err,
                              size_t errcap, const char *what) {
  size_t j = *pos;
  size_t n = 0;
  while (j < len && ident_char(src[j]) && n + 1u < cap) {
    out[n++] = src[j++];
  }
  if (n == 0 || (src[*pos] >= '0' && src[*pos] <= '9')) {
    snprintf(err, errcap, "%s", what);
    return false;
  }
  out[n] = '\0';
  *pos = j;
  return true;
}

static bool expect_keyword(const char *src, size_t len, size_t *pos,
                           const char *kw, char *err, size_t errcap,
                           const char *msg) {
  skip_ws(src, len, pos);
  size_t n = strlen(kw);
  if (*pos + n > len || memcmp(src + *pos, kw, n) != 0 ||
      (*pos + n < len && ident_char(src[*pos + n]))) {
    snprintf(err, errcap, "%s", msg);
    return false;
  }
  *pos += n;
  return true;
}

static void cache_store_expanded_info(const TjModuleFileInfo *info,
                                      const char *body, size_t body_len,
                                      const char *prefix, size_t prefix_len,
                                      const TjImportDeps *deps) {
  if (!g_cache_enabled || !info || !info->path) {
    return;
  }
  char *env_ctx = cache_context_key();
  if (!env_ctx) {
    return;
  }
  pthread_mutex_lock(&g_cache_lock);
  TjCacheEntry *e = cache_entry_for_locked(info);
  if (e) {
    uint64_t old = e->bytes;
    free(e->exp_body);
    e->exp_body = NULL;
    e->exp_body_len = 0;
    free(e->exp_prefix);
    e->exp_prefix = NULL;
    e->exp_prefix_len = 0;
    free(e->exp_ctx);
    e->exp_ctx = NULL;
    e->has_expanded = false;
    tj_import_deps_free(&e->deps);
    char *nb = malloc(body_len + 1u);
    char *np = malloc(prefix_len + 1u);
    TjImportDeps nd;
    tj_import_deps_init(&nd);
    bool ok = nb && np &&
              (body_len == 0 || (memcpy(nb, body, body_len), 1)) &&
              (prefix_len == 0 || (memcpy(np, prefix, prefix_len), 1)) &&
              tj_import_deps_copy(&nd, deps);
    if (ok) {
      nb[body_len] = '\0';
      np[prefix_len] = '\0';
      e->exp_body = nb;
      e->exp_body_len = body_len;
      e->exp_prefix = np;
      e->exp_prefix_len = prefix_len;
      e->exp_ctx = env_ctx;
      env_ctx = NULL;
      e->has_expanded = true;
      e->expanded_ctx_free = true;
      e->deps = nd;
      e->info.hash = info->hash;
    } else {
      free(nb);
      free(np);
      tj_import_deps_free(&nd);
    }
    cache_adjust_bytes_locked(e, old);
  }
  pthread_mutex_unlock(&g_cache_lock);
  free(env_ctx);
}

static bool preprocess_rec(ImpCtx *ctx, const char *src, size_t len,
                           const char *current_path, ImpBuf *body,
                           ImpBuf *prefix, TjImportDeps *deps, char *err,
                           size_t errcap);

/*
 * Load an imported file through the Phase 1 cache:
 *   - raw source keyed by canonical path + (dev, ino, size, mtime_ns, ctime_ns)
 *   - context-free expanded body/prefix keyed by the same fingerprint plus
 *     the stat fingerprints of all transitive dependencies.
 */
static bool expand_file_import(ImpCtx *ctx, const char *full, ImpBuf *body,
                               ImpBuf *prefix, TjImportDeps *deps, char *err,
                               size_t errcap) {
  if (ctx->depth > 32) {
    snprintf(err, errcap, "import nesting is too deep (cycle?)");
    return false;
  }
  char *canon = canonical_path(full);
  if (!canon) {
    snprintf(err, errcap, "out of memory resolving import");
    return false;
  }
  struct stat st;
  TjModuleFileInfo info;
  memset(&info, 0, sizeof(info));
  if (stat(canon, &st) != 0 || !fill_stat_info(canon, &st, &info)) {
    snprintf(err, errcap, "cannot import '%s': %s", full, strerror(errno));
    free(canon);
    return false;
  }
  char *raw = NULL;
  size_t raw_len = 0;
  char *env_ctx = g_cache_enabled ? cache_context_key() : NULL;
  if (g_cache_enabled) {
    pthread_mutex_lock(&g_cache_lock);
    TjCacheEntry *e = cache_find_locked(&info);
    if (e && e->has_expanded && e->expanded_ctx_free &&
        e->exp_ctx && env_ctx && strcmp(e->exp_ctx, env_ctx) == 0 &&
        cache_entry_deps_fresh_locked(e)) {
      bool ok = ib_append(body, e->exp_body, e->exp_body_len) &&
                ib_append(prefix, e->exp_prefix, e->exp_prefix_len) &&
                deps_merge(deps, &e->deps);
      if (ok) {
        g_cache_expanded_hits++;
        g_cache_hits++;
      }
      pthread_mutex_unlock(&g_cache_lock);
      free(env_ctx);
      free(info.path);
      free(canon);
      if (!ok) {
        snprintf(err, errcap, "out of memory expanding import");
      }
      return ok;
    }
    if (e && e->raw) {
      raw = malloc(e->raw_len + 1u);
      if (raw) {
        memcpy(raw, e->raw, e->raw_len);
        raw[e->raw_len] = '\0';
        raw_len = e->raw_len;
        info.hash = e->info.hash;
        g_cache_raw_hits++;
        g_cache_hits++;
      }
    }
    pthread_mutex_unlock(&g_cache_lock);
  }
  if (!raw) {
    raw = read_source_file(canon, &raw_len);
    if (!raw) {
      int saved = errno;
      snprintf(err, errcap, "cannot import '%s': %s", full,
               strerror(saved));
      free(env_ctx);
      free(info.path);
      free(canon);
      return false;
    }
    info.hash = tj_hash64_bytes(raw, raw_len);
    if (g_cache_enabled) {
      pthread_mutex_lock(&g_cache_lock);
      TjCacheEntry *e = cache_entry_for_locked(&info);
      if (e) {
        uint64_t old = e->bytes;
        free(e->raw);
        e->raw = malloc(raw_len + 1u);
        if (e->raw) {
          memcpy(e->raw, raw, raw_len);
          e->raw[raw_len] = '\0';
          e->raw_len = raw_len;
        }
        free(e->exp_body);
        e->exp_body = NULL;
        e->exp_body_len = 0;
        free(e->exp_prefix);
        e->exp_prefix = NULL;
        e->exp_prefix_len = 0;
        free(e->exp_ctx);
        e->exp_ctx = NULL;
        e->has_expanded = false;
        tj_import_deps_free(&e->deps);
        e->info.hash = info.hash;
        cache_adjust_bytes_locked(e, old);
      }
      g_cache_raw_misses++;
      g_cache_misses++;
      pthread_mutex_unlock(&g_cache_lock);
    }
  }
  ImpBuf inner_body = {0};
  ImpBuf inner_prefix = {0};
  TjImportDeps file_deps;
  tj_import_deps_init(&file_deps);
  bool ok = tj_import_deps_add(&file_deps, &info);
  uint32_t dyn0 = ctx->dyn_id;
  if (ok) {
    ctx->depth++;
    ok = preprocess_rec(ctx, raw, raw_len, canon, &inner_body,
                        &inner_prefix, &file_deps, err, errcap);
    ctx->depth--;
  }
  if (ok) {
    ok = ib_append(body, inner_body.data ? inner_body.data : "",
                   inner_body.len) &&
         ib_append(prefix, inner_prefix.data ? inner_prefix.data : "",
                   inner_prefix.len) &&
         deps_merge(deps, &file_deps);
    if (!ok) {
      snprintf(err, errcap, "out of memory expanding import");
    }
  }
  if (ok && g_cache_enabled && ctx->dyn_id == dyn0) {
    deps_finalize(&file_deps);
    cache_store_expanded_info(&info, inner_body.data ? inner_body.data : "",
                              inner_body.len,
                              inner_prefix.data ? inner_prefix.data : "",
                              inner_prefix.len, &file_deps);
  }
  free(inner_body.data);
  free(inner_prefix.data);
  tj_import_deps_free(&file_deps);
  free(raw);
  free(env_ctx);
  free(info.path);
  free(canon);
  return ok;
}

static bool preprocess_rec(ImpCtx *ctx, const char *src, size_t len,
                           const char *current_path, ImpBuf *body,
                           ImpBuf *prefix, TjImportDeps *deps, char *err,
                           size_t errcap) {
  if (ctx->depth > 32) {
    snprintf(err, errcap, "import nesting is too deep (cycle?)");
    return false;
  }
  size_t i = 0;
  bool at_start = true;
  while (i < len) {
    char c = src[i];
    if (c == '"') {
      size_t start = i++;
      while (i < len) {
        if (src[i] == '\\' && i + 1 < len) {
          i += 2;
          continue;
        }
        if (src[i] == '"') {
          i++;
          break;
        }
        i++;
      }
      if (!ib_append(body, src + start, i - start)) {
        snprintf(err, errcap, "out of memory expanding imports");
        return false;
      }
      at_start = false;
      continue;
    }
    if (c == '/' && i + 1 < len && src[i + 1] == '/') {
      size_t start = i;
      i += 2;
      while (i < len && src[i] != '\n') {
        i++;
      }
      if (!ib_append(body, src + start, i - start)) {
        snprintf(err, errcap, "out of memory expanding imports");
        return false;
      }
      continue;
    }
    if (c == '/' && i + 1 < len && src[i + 1] == '*') {
      size_t start = i;
      i += 2;
      while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/')) {
        i++;
      }
      i = (i + 1 < len) ? i + 2 : len;
      if (!ib_append(body, src + start, i - start)) {
        snprintf(err, errcap, "out of memory expanding imports");
        return false;
      }
      continue;
    }
    bool boundary =
        i == 0 || (!ident_char(src[i - 1]) && src[i - 1] != '.');
    bool is_import = boundary && i + 6 <= len &&
                     memcmp(src + i, "import", 6) == 0 &&
                     (i + 6 == len || !ident_char(src[i + 6]));
    if (is_import) {
      size_t kw_end = i + 6u;
      size_t j = kw_end;
      while (j < len && (src[j] == ' ' || src[j] == '\t' ||
                         src[j] == '\r' || src[j] == '\n')) {
        j++;
      }
      if (at_start && is_import && (j >= len || src[j] != '(')) {
        char rel[512];
        char modname[128];
        rel[0] = '\0';
        modname[0] = '\0';
        bool wrap = false;
        bool bind_named = false;
        char bind_orig[32][64];
        char bind_local[32][64];
        uint32_t nbind = 0;
        skip_ws(src, len, &j);
        if (j < len && src[j] == '"') {
          if (!parse_quoted_path(src, len, &j, rel, sizeof(rel), err,
                                 errcap, "import")) {
            return false;
          }
          skip_ws(src, len, &j);
          if (j + 2 <= len && memcmp(src + j, "as", 2) == 0 &&
              (j + 2 == len || !ident_char(src[j + 2]))) {
            j += 2;
            skip_ws(src, len, &j);
            if (!read_import_ident(src, len, &j, modname, sizeof(modname),
                                   err, errcap,
                                   "expected module name after 'as'")) {
              return false;
            }
            wrap = true;
          }
        } else if (j < len && src[j] == '{') {
          j++;
          for (;;) {
            skip_ws(src, len, &j);
            if (j < len && src[j] == '}') {
              j++;
              break;
            }
            if (nbind >= 32u) {
              snprintf(err, errcap, "too many names in import statement");
              return false;
            }
            if (!read_import_ident(src, len, &j, bind_orig[nbind],
                                   sizeof(bind_orig[nbind]), err, errcap,
                                   "expected imported name")) {
              return false;
            }
            memcpy(bind_local[nbind], bind_orig[nbind],
                   sizeof(bind_local[nbind]));
            skip_ws(src, len, &j);
            if (j + 2 <= len && memcmp(src + j, "as", 2) == 0 &&
                (j + 2 == len || !ident_char(src[j + 2]))) {
              j += 2;
              skip_ws(src, len, &j);
              if (!read_import_ident(src, len, &j, bind_local[nbind],
                                     sizeof(bind_local[nbind]), err, errcap,
                                     "expected local name after 'as'")) {
                return false;
              }
              skip_ws(src, len, &j);
            }
            nbind++;
            if (j < len && src[j] == ',') {
              j++;
              continue;
            }
            if (j < len && src[j] == '}') {
              j++;
              break;
            }
            snprintf(err, errcap, "expected ',' or '}' in import list");
            return false;
          }
          if (!expect_keyword(src, len, &j, "from", err, errcap,
                              "expected 'from' after import list")) {
            return false;
          }
          skip_ws(src, len, &j);
          if (!parse_quoted_path(src, len, &j, rel, sizeof(rel), err,
                                 errcap, "import")) {
            return false;
          }
          uint32_t id = ctx->dyn_id++;
          snprintf(modname, sizeof(modname), "__tj_imp_%u", id);
          wrap = true;
          bind_named = true;
        } else if (j < len && src[j] == '*') {
          j++;
          if (!expect_keyword(src, len, &j, "as", err, errcap,
                              "expected 'as' after '*' in import")) {
            return false;
          }
          skip_ws(src, len, &j);
          if (!read_import_ident(src, len, &j, modname, sizeof(modname),
                                 err, errcap,
                                 "expected namespace name after 'as'")) {
            return false;
          }
          if (!expect_keyword(src, len, &j, "from", err, errcap,
                              "expected 'from' in import statement")) {
            return false;
          }
          skip_ws(src, len, &j);
          if (!parse_quoted_path(src, len, &j, rel, sizeof(rel), err,
                                 errcap, "import")) {
            return false;
          }
          wrap = true;
        } else if (j < len && ident_char(src[j]) &&
                   !(src[j] >= '0' && src[j] <= '9')) {
          if (!read_import_ident(src, len, &j, modname, sizeof(modname),
                                 err, errcap, "expected module name")) {
            return false;
          }
          if (!expect_keyword(src, len, &j, "from", err, errcap,
                              "expected 'from' in import statement")) {
            return false;
          }
          skip_ws(src, len, &j);
          if (!parse_quoted_path(src, len, &j, rel, sizeof(rel), err,
                                 errcap, "import")) {
            return false;
          }
          wrap = true;
        } else {
          snprintf(err, errcap, "malformed import statement");
          return false;
        }
        while (j < len && (src[j] == ' ' || src[j] == '\t' ||
                           src[j] == '\r' || src[j] == '\n')) {
          j++;
        }
        if (j >= len || src[j] != ';') {
          snprintf(err, errcap, "expected ';' after import");
          return false;
        }
        j++;
        char *full = resolve_import_path(current_path, rel);
        if (!full) {
          snprintf(err, errcap, "out of memory resolving import");
          return false;
        }
        if (wrap) {
          char header[192];
          int hn = snprintf(header, sizeof(header), "\nmodule %s {\n", modname);
          if (hn < 0 || !ib_append(body, header, (size_t)hn)) {
            free(full);
            snprintf(err, errcap, "out of memory expanding import");
            return false;
          }
        }
        ImpBuf inner_body = {0};
        ImpBuf inner_prefix = {0};
        TjImportDeps fdeps;
        tj_import_deps_init(&fdeps);
        bool ok = expand_file_import(ctx, full, &inner_body, &inner_prefix,
                                     &fdeps, err, errcap);
        if (ok) {
          ok = ib_append(body, inner_body.data ? inner_body.data : "",
                         inner_body.len) &&
               ib_append(prefix, inner_prefix.data ? inner_prefix.data : "",
                         inner_prefix.len) &&
               deps_merge(deps, &fdeps);
          if (!ok) {
            snprintf(err, errcap, "out of memory expanding import");
          }
        }
        free(inner_body.data);
        free(inner_prefix.data);
        tj_import_deps_free(&fdeps);
        free(full);
        if (!ok) {
          return false;
        }
        if (wrap && !ib_puts(body, "\n}\n")) {
          snprintf(err, errcap, "out of memory expanding import");
          return false;
        }
        if (bind_named) {
          for (uint32_t bi = 0; bi < nbind; bi++) {
            char line[256];
            int ln = snprintf(line, sizeof(line), "let %s = %s.%s;\n",
                              bind_local[bi], modname, bind_orig[bi]);
            if (ln < 0 || !ib_append(body, line, (size_t)ln)) {
              snprintf(err, errcap, "out of memory expanding import");
              return false;
            }
          }
        }
        i = j;
        at_start = true;
        continue;
      }
      if (j < len && src[j] == '(') {
        size_t k = j + 1;
        while (k < len && (src[k] == ' ' || src[k] == '\t' ||
                           src[k] == '\r' || src[k] == '\n')) {
          k++;
        }
        if (k < len && src[k] == '"') {
          size_t p = k + 1;
          char rel[512];
          size_t rl = 0;
          bool okpath = true;
          while (p < len && src[p] != '"') {
            if (src[p] == '\n' || rl + 1 >= sizeof(rel)) {
              okpath = false;
              break;
            }
            if (src[p] == '\\' && p + 1 < len) {
              p++;
            }
            rel[rl++] = src[p++];
          }
          if (!okpath || p >= len) {
            snprintf(err, errcap, "unterminated dynamic import path");
            return false;
          }
          rel[rl] = '\0';
          p++;
          while (p < len && (src[p] == ' ' || src[p] == '\t' ||
                             src[p] == '\r' || src[p] == '\n')) {
            p++;
          }
          if (p >= len || src[p] != ')') {
            snprintf(err, errcap, "expected ')' after dynamic import path");
            return false;
          }
          p++;
          char *full = resolve_import_path(current_path, rel);
          if (!full) {
            snprintf(err, errcap, "out of memory resolving import");
            return false;
          }
          uint32_t id = ctx->dyn_id++;
          char modname[64];
          snprintf(modname, sizeof(modname), "__tj_dyn_%u", id);
          ImpBuf inner = {0};
          ImpBuf inner_prefix = {0};
          TjImportDeps fdeps;
          tj_import_deps_init(&fdeps);
          bool ok = expand_file_import(ctx, full, &inner, &inner_prefix,
                                       &fdeps, err, errcap);
          free(full);
          if (!ok) {
            free(inner.data);
            free(inner_prefix.data);
            tj_import_deps_free(&fdeps);
            return false;
          }
          if ((inner_prefix.data &&
               !ib_append(prefix, inner_prefix.data, inner_prefix.len)) ||
              !deps_merge(deps, &fdeps)) {
            free(inner.data);
            free(inner_prefix.data);
            tj_import_deps_free(&fdeps);
            snprintf(err, errcap, "out of memory expanding import");
            return false;
          }
          free(inner_prefix.data);
          tj_import_deps_free(&fdeps);
          char hdr[128];
          int hn = snprintf(hdr, sizeof(hdr), "\nmodule %s {\n", modname);
          if (hn < 0 || !ib_append(prefix, hdr, (size_t)hn)) {
            free(inner.data);
            snprintf(err, errcap, "out of memory expanding import");
            return false;
          }
          if (inner.data && !ib_append(prefix, inner.data, inner.len)) {
            free(inner.data);
            snprintf(err, errcap, "out of memory expanding import");
            return false;
          }
          free(inner.data);
          if (!ib_puts(prefix, "\n}\n")) {
            snprintf(err, errcap, "out of memory expanding import");
            return false;
          }
          if (!ib_puts(body, modname)) {
            snprintf(err, errcap, "out of memory expanding import");
            return false;
          }
          i = p;
          at_start = false;
          continue;
        }
        snprintf(err, errcap,
                 "import() needs a string-literal module path so it can be "
                 "resolved at compile time");
        return false;
      }
    }
    if (!ib_append(body, &c, 1u)) {
      snprintf(err, errcap, "out of memory expanding imports");
      return false;
    }
    i++;
    if (c == ';' || c == '{' || c == '}' || c == '\n') {
      at_start = true;
    } else if (c != ' ' && c != '\t' && c != '\r') {
      at_start = false;
    }
  }
  return true;
}

char *tj_expand_imports_ex(const char *src, size_t len,
                           const char *current_path, size_t *out_len,
                           TjImportDeps *deps_out, char *err,
                           size_t errcap) {
  if (err && errcap) {
    err[0] = '\0';
  }
  TjModuleFileInfo root_info;
  memset(&root_info, 0, sizeof(root_info));
  bool have_root = false;
  if (current_path && strcmp(current_path, "-") != 0) {
    char *canon = canonical_path(current_path);
    struct stat st;
    if (canon && stat(canon, &st) == 0 &&
        fill_stat_info(canon, &st, &root_info)) {
      root_info.hash = tj_hash64_bytes(src, len);
      have_root = true;
    } else {
      free(root_info.path);
      root_info.path = NULL;
    }
    free(canon);
  }
  if (g_cache_enabled && have_root) {
    char *env_ctx = cache_context_key();
    pthread_mutex_lock(&g_cache_lock);
    TjCacheEntry *e = cache_find_locked(&root_info);
    if (e && e->has_expanded && e->expanded_ctx_free &&
        e->exp_ctx && env_ctx && strcmp(e->exp_ctx, env_ctx) == 0 &&
        e->info.hash == root_info.hash &&
        cache_entry_deps_fresh_locked(e)) {
      ImpBuf all = {0};
      bool ok = (!e->exp_prefix_len ||
                 ib_append(&all, e->exp_prefix, e->exp_prefix_len)) &&
                (!e->exp_body_len ||
                 ib_append(&all, e->exp_body, e->exp_body_len));
      if (!all.data) {
        ok = ib_append(&all, "", 0);
      }
      g_cache_expanded_hits++;
      g_cache_hits++;
      TjImportDeps copied;
      tj_import_deps_init(&copied);
      if (ok && deps_out) {
        ok = tj_import_deps_copy(&copied, &e->deps);
      }
      pthread_mutex_unlock(&g_cache_lock);
      free(env_ctx);
      free(root_info.path);
      if (ok) {
        *out_len = all.len;
        if (deps_out) {
          *deps_out = copied;
        }
        return all.data;
      }
      free(all.data);
      tj_import_deps_free(&copied);
      snprintf(err, errcap, "out of memory expanding imports");
      return NULL;
    }
    pthread_mutex_unlock(&g_cache_lock);
    free(env_ctx);
  }
  ImpBuf body = {0};
  ImpBuf prefix = {0};
  TjImportDeps deps;
  tj_import_deps_init(&deps);
  if (have_root) {
    if (!tj_import_deps_add(&deps, &root_info)) {
      free(body.data);
      free(prefix.data);
      tj_import_deps_free(&deps);
      free(root_info.path);
      snprintf(err, errcap, "out of memory expanding imports");
      return NULL;
    }
  }
  ImpCtx ctx;
  ctx.depth = 0;
  ctx.dyn_id = 0;
  if (!preprocess_rec(&ctx, src, len, current_path, &body, &prefix, &deps,
                      err, errcap)) {
    free(body.data);
    free(prefix.data);
    tj_import_deps_free(&deps);
    free(root_info.path);
    return NULL;
  }
  deps_finalize(&deps);
  if (g_cache_enabled && have_root && ctx.dyn_id == 0) {
    cache_store_expanded_info(&root_info, body.data ? body.data : "",
                              body.len, prefix.data ? prefix.data : "",
                              prefix.len, &deps);
  }
  if (!body.data) {
    if (!ib_append(&body, "", 0)) {
      free(prefix.data);
      tj_import_deps_free(&deps);
      free(root_info.path);
      return NULL;
    }
  }
  if (deps_out) {
    *deps_out = deps;
  } else {
    tj_import_deps_free(&deps);
  }
  free(root_info.path);
  if (!prefix.data) {
    *out_len = body.len;
    return body.data;
  }
  ImpBuf all = {0};
  if (!ib_append(&all, prefix.data, prefix.len) ||
      !ib_append(&all, body.data, body.len)) {
    free(prefix.data);
    free(body.data);
    free(all.data);
    if (deps_out) {
      tj_import_deps_free(deps_out);
    }
    snprintf(err, errcap, "out of memory expanding imports");
    return NULL;
  }
  free(prefix.data);
  free(body.data);
  *out_len = all.len;
  return all.data;
}

char *tj_expand_imports(const char *src, size_t len, const char *current_path,
                        size_t *out_len, char *err, size_t errcap) {
  return tj_expand_imports_ex(src, len, current_path, out_len, NULL, err,
                              errcap);
}
