#include "runtime.h"
#include "imports.h"
#include "module_cache.h"
#include "zygote.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TJ_VERSION "0.1.0"

static void usage(FILE *out) {
  fputs(
      "TinyJIT " TJ_VERSION
      " - a tiny interpreted language with an ARM64 JIT and packed runtime\n"
      "\n"
      "Usage:\n"
      "  tj [options] file.tj\n"
      "  tj [options] -            read source from stdin\n"
      "  tj --zygote SOCKET file.tj  start a prewarmed fork-per-task server\n"
      "  tj --zygote-call SOCKET FN  submit one task (uses --arg/--str-arg)\n"
      "  tj --cache-daemon SOCKET    start the module artifact cache daemon\n"
      "  tj --cache-stats SOCKET     print cache daemon metrics as JSON\n"
      "\n"
      "Options:\n"
      "  --no-jit               run only the compact bytecode interpreter\n"
      "  --jit-threshold N      compile after N calls/loop backedges (default 64)\n"
      "  --jit-warmup           precompile all eligible functions before entry\n"
      "  --arg N                pass an integer available as arg()/arg(i)\n"
      "  --str-arg S            pass a string available as str_arg()\n"
      "  --stats                print a runtime memory report to stderr\n"
      "  --json                 print the memory report as JSON to stderr\n"
      "  --gc-end               force a compacting GC before the final report\n"
      "  --dump-bytecode        print bytecode to stdout\n"
      "  --dump-jit             list compiled functions and code sizes on stderr\n"
      "  --dump-ir              print transient SSA IR while JIT-compiling\n"
      "  --check                type-check and compile only; do not execute\n"
      "  --zygote SOCKET        prewarm VM/modules, fork child per request\n"
      "  --zygote-call SOCKET FN  call FN in a running zygote server\n"
      "  --cache-daemon SOCKET  serve immutable module artifacts over IPC\n"
      "  --cache-socket SOCKET  share module artifacts + JIT native code via daemon\n"
      "  --cache-stats SOCKET   query module cache daemon metrics\n"
      "  --cache-max-bytes N    max cached artifact bytes (default 64 MiB)\n"
      "  --cache-dir DIR        persistent artifact cache dir for the daemon\n"
      "  --cache-compile-jobs N max concurrent daemon compile jobs (default 1)\n"
      "  --cache-verify         force full artifact hash verification on clients\n"
      "  --compile-artifact OUT compile a source package to an artifact file\n"
      "  --artifact FILE        execute a precompiled artifact file\n"
      "  --no-module-cache      disable the in-process Phase 1 cache\n"
      "  --help                 show this help\n"
      "  --version              show version\n"
      "\n"
      "Language files use the .tj extension. See README.md for the language\n"
      "and memory-layout documentation.\n",
      out);
}

static char *read_stream(FILE *f, size_t *out_len) {
  size_t cap = 4096;
  size_t len = 0;
  char *buf = malloc(cap + 1);
  if (!buf) {
    return NULL;
  }
  for (;;) {
    if (len == cap) {
      if (cap > (size_t)-1 / 2 - 1) {
        free(buf);
        return NULL;
      }
      cap *= 2;
      char *nb = realloc(buf, cap + 1);
      if (!nb) {
        free(buf);
        return NULL;
      }
      buf = nb;
    }
    size_t got = fread(buf + len, 1, cap - len, f);
    len += got;
    if (got == 0) {
      if (ferror(f)) {
        free(buf);
        return NULL;
      }
      break;
    }
  }
  buf[len] = '\0';
  *out_len = len;
  return buf;
}

#if 0
static char *read_source_file(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    return NULL;
  }
  char *buf = read_stream(f, out_len);
  fclose(f);
  return buf;
}

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} StrBuf;

static bool sb_append(StrBuf *b, const char *s, size_t n) {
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

static char *resolve_import_path(const char *current_path, const char *rel) {
  if (rel[0] == '/' || !current_path || strcmp(current_path, "-") == 0) {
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

static bool preprocess_imports(const char *src, size_t len,
                               const char *current_path, int depth,
                               StrBuf *out, char *err, size_t errcap) {
  if (depth > 32) {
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
      if (!sb_append(out, src + start, i - start)) {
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
      if (!sb_append(out, src + start, i - start)) {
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
      if (i + 1 < len) {
        i += 2;
      } else {
        i = len;
      }
      if (!sb_append(out, src + start, i - start)) {
        return false;
      }
      continue;
    }
    bool is_import = at_start && i + 6 <= len &&
                     memcmp(src + i, "import", 6) == 0 &&
                     (i + 6 == len || !ident_char(src[i + 6]));
    if (is_import) {
      size_t j = i + 6;
      while (j < len && (src[j] == ' ' || src[j] == '\t' ||
                         src[j] == '\r' || src[j] == '\n')) {
        j++;
      }
      char rel[512];
      char modname[128];
      rel[0] = '\0';
      modname[0] = '\0';
      bool wrap = false;
      if (j < len && src[j] == '"') {
        j++;
        size_t rl = 0;
        while (j < len && src[j] != '"') {
          if (src[j] == '\n' || rl + 1 >= sizeof(rel)) {
            snprintf(err, errcap, "invalid import path");
            return false;
          }
          if (src[j] == '\\' && j + 1 < len) {
            j++;
          }
          rel[rl++] = src[j++];
        }
        if (j >= len) {
          snprintf(err, errcap, "unterminated import path");
          return false;
        }
        rel[rl] = '\0';
        j++;
        while (j < len && (src[j] == ' ' || src[j] == '\t')) {
          j++;
        }
        if (j + 2 <= len && memcmp(src + j, "as", 2) == 0 &&
            (j + 2 == len || !ident_char(src[j + 2]))) {
          j += 2;
          while (j < len && (src[j] == ' ' || src[j] == '\t')) {
            j++;
          }
          size_t ml = 0;
          while (j < len && ident_char(src[j]) && ml + 1 < sizeof(modname)) {
            modname[ml++] = src[j++];
          }
          if (ml == 0) {
            snprintf(err, errcap, "expected module name after 'as'");
            return false;
          }
          modname[ml] = '\0';
          wrap = true;
        }
      } else if (j < len && ident_char(src[j]) && !(src[j] >= '0' && src[j] <= '9')) {
        size_t ml = 0;
        while (j < len && ident_char(src[j]) && ml + 1 < sizeof(modname)) {
          modname[ml++] = src[j++];
        }
        modname[ml] = '\0';
        while (j < len && (src[j] == ' ' || src[j] == '\t')) {
          j++;
        }
        if (j + 4 > len || memcmp(src + j, "from", 4) != 0 ||
            (j + 4 < len && ident_char(src[j + 4]))) {
          snprintf(err, errcap, "expected 'from' in import statement");
          return false;
        }
        j += 4;
        while (j < len && (src[j] == ' ' || src[j] == '\t')) {
          j++;
        }
        if (j >= len || src[j] != '"') {
          snprintf(err, errcap, "expected quoted path in import");
          return false;
        }
        j++;
        size_t rl = 0;
        while (j < len && src[j] != '"') {
          if (src[j] == '\n' || rl + 1 >= sizeof(rel)) {
            snprintf(err, errcap, "invalid import path");
            return false;
          }
          if (src[j] == '\\' && j + 1 < len) {
            j++;
          }
          rel[rl++] = src[j++];
        }
        if (j >= len) {
          snprintf(err, errcap, "unterminated import path");
          return false;
        }
        rel[rl] = '\0';
        j++;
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
      size_t ilen = 0;
      char *isrc = read_source_file(full, &ilen);
      if (!isrc) {
        snprintf(err, errcap, "cannot import '%s': %s", rel,
                 strerror(errno));
        free(full);
        return false;
      }
      if (wrap) {
        char header[192];
        int hn = snprintf(header, sizeof(header), "\nmodule %s {\n", modname);
        if (hn < 0 || !sb_append(out, header, (size_t)hn)) {
          free(isrc);
          free(full);
          snprintf(err, errcap, "out of memory expanding import");
          return false;
        }
      }
      if (!preprocess_imports(isrc, ilen, full, depth + 1, out, err, errcap)) {
        free(isrc);
        free(full);
        return false;
      }
      free(isrc);
      free(full);
      if (wrap && !sb_append(out, "\n}\n", 3)) {
        snprintf(err, errcap, "out of memory expanding import");
        return false;
      }
      i = j;
      at_start = true;
      continue;
    }
    if (!sb_append(out, &c, 1u)) {
      snprintf(err, errcap, "out of memory expanding source");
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

#endif

static void print_report(FILE *out, const TjStats *s, const TjConfig *cfg,
                         bool jit_available) {
  uint64_t jit_mapped = s->jit_mapped_bytes;
  uint64_t jit_meta = s->jit_chunk_meta_bytes;
  uint64_t stack_alloc = (uint64_t)s->stack_cap * sizeof(TjValue);
  uint64_t stack_peak = (uint64_t)s->stack_peak_slots * sizeof(TjValue);
  uint64_t heap_alloc = (uint64_t)s->heap_cap_words * sizeof(uint32_t);
  uint64_t heap_used = (uint64_t)s->heap_used_words * sizeof(uint32_t);
  uint64_t heap_peak = (uint64_t)s->heap_peak_cap_words * sizeof(uint32_t);
  uint64_t jit_align = s->jit_arena_used_bytes >= s->jit_code_bytes
                           ? s->jit_arena_used_bytes - s->jit_code_bytes
                           : 0;
  uint64_t jit_page_tail = jit_mapped >= s->jit_arena_used_bytes
                               ? jit_mapped - s->jit_arena_used_bytes
                               : 0;
  uint64_t total_alloc = s->program_capacity_bytes + jit_mapped + jit_meta +
                         stack_alloc + heap_alloc + s->vm_struct_bytes +
                         s->fiber_cstack_bytes + s->fiber_value_stack_bytes +
                         s->feedback_bytes + s->jit_shared_bytes;
  uint64_t total_used = s->program_used_bytes + s->jit_code_bytes +
                        stack_peak + heap_used + s->vm_struct_bytes +
                        s->fiber_cstack_bytes + s->fiber_value_stack_bytes;
  uint64_t native_frames = (uint64_t)s->jit_depth_peak * 32u;

  fputs("\nTinyJIT runtime memory report\n", out);
  fprintf(out, "  execution              : %s",
          (cfg->enable_jit && jit_available) ? "JIT + interpreter" :
                                               "interpreter only");
  if (cfg->enable_jit && jit_available) {
    fprintf(out, " (threshold %u)", cfg->jit_threshold);
  }
  fputc('\n', out);

  fputs("  program (immutable)\n", out);
  fprintf(out, "    bytecode             : %" PRIu64 " B\n",
          s->bytecode_bytes);
  fprintf(out, "    constants            : %" PRIu64
               " B descriptors + %" PRIu64 " B runtime slots + %" PRIu64
               " B string blob\n",
          s->const_desc_bytes, s->const_slots_bytes,
          s->string_literal_bytes);
  fprintf(out, "    names/keys/functions : %" PRIu64 " B names + %" PRIu64
               " B key table + %" PRIu64 " B function metadata\n",
          s->name_blob_bytes, s->key_table_bytes, s->function_meta_bytes);
  fprintf(out, "    used / allocated     : %" PRIu64 " B / %" PRIu64 " B\n",
          s->program_used_bytes, s->program_capacity_bytes);

  fputs("  JIT VM\n", out);
  fprintf(out, "    native code emitted  : %" PRIu64 " B in %u/%u functions\n",
          s->jit_code_bytes, s->funcs_jit, s->funcs_total);
  fprintf(out, "    executable mapping   : %" PRIu64 " B (%u chunk%s, %u B alignment, %" PRIu64
               " B page tail)\n",
          jit_mapped, s->jit_chunks, s->jit_chunks == 1 ? "" : "s",
          (unsigned)jit_align, jit_page_tail);
  fprintf(out, "    shared code mapping  : %" PRIu64 " B (MAP_SHARED RX)\n",
          s->jit_shared_bytes);
  fprintf(out, "    shared code cache    : %" PRIu64
               " hits, %" PRIu64 " misses, %" PRIu64 " puts\n",
          s->jit_cache_hits, s->jit_cache_misses, s->jit_cache_puts);
  fprintf(out, "    chunk metadata       : %" PRIu64 " B\n", jit_meta);
  fprintf(out, "    calls                : %" PRIu64
               " JIT, %" PRIu64 " interpreter, %" PRIu64 " builtin\n",
          s->jit_calls, s->interp_calls, s->builtin_calls);
  fprintf(out, "    type feedback        : %" PRIu64
               " B in %u functions, %" PRIu64 " loop specializations, %" PRIu64
               " deopts\n",
          s->feedback_bytes, s->feedback_funcs, s->loop_specs,
          s->jit_deopts);
  fprintf(out, "    SSA IR / regalloc    : %" PRIu64
               " functions, %" PRIu64 " SSA values, %" PRIu64
               " fast recursive, %u scalarized objects\n",
          s->jit_ir_funcs, s->jit_ir_values, s->jit_fast_funcs,
          s->scalarized_objects);

  fputs("  value stack (4 B per slot)\n", out);
  fprintf(out, "    capacity             : %" PRIu64 " B (%u slots)\n",
          stack_alloc, s->stack_cap);
  fprintf(out, "    peak used            : %" PRIu64 " B (%u slots), depth peak %u\n",
          stack_peak, s->stack_peak_slots, s->depth_peak);
  fprintf(out, "    JIT saved-reg frames : %" PRIu64
               " B (%u frames x 32 B, generated frame only)\n",
          native_frames, s->jit_depth_peak);

  fputs("  cooperative fibers\n", out);
  fprintf(out, "    live fibers          : %u\n", s->fibers_live);
  fprintf(out, "    native C stacks      : %" PRIu64 " B\n",
          s->fiber_cstack_bytes);
  fprintf(out, "    fiber value stacks   : %" PRIu64 " B\n",
          s->fiber_value_stack_bytes);

  fputs("  packed heap\n", out);
  fprintf(out, "    capacity             : %" PRIu64 " B (%u cells), peak %" PRIu64
               " B\n",
          heap_alloc, s->heap_cap_words, heap_peak);
  fprintf(out, "    used now             : %" PRIu64 " B (%u cells)\n",
          heap_used, s->heap_used_words);
  fprintf(out, "    live at last GC      : %" PRIu64 " B (%u cells)\n",
          (uint64_t)s->heap_live_words * 4u, s->heap_live_words);
  fprintf(out, "    objects / allocations: %u objects in heap, %u allocations\n",
          s->heap_objects, s->heap_allocs);
  fprintf(out, "    collector            : %u GCs (%u young), %u B transient auxiliary peak\n",
          s->gc_count, s->gc_minor_count, s->gc_aux_peak_bytes);

  fputs("  totals\n", out);
  fprintf(out, "    used payload + code  : %" PRIu64 " B\n", total_used);
  fprintf(out, "    tracked allocation   : %" PRIu64 " B (program buffers, JIT pages, stack, heap, VM)\n",
          total_alloc);
  fprintf(out, "    VM control structure : %" PRIu64 " B\n",
          s->vm_struct_bytes);
  fputc('\n', out);
}

static void print_json(FILE *out, const TjStats *s, const TjConfig *cfg) {
  TjModuleCacheStats cs;
  tj_module_cache_get_stats(&cs);
  fprintf(out,
          "{\"execution\":{\"jit_enabled\":%s,\"jit_available\":%s,"
          "\"jit_threshold\":%u},"
          "\"program\":{\"used_bytes\":%" PRIu64 ",\"capacity_bytes\":%" PRIu64
          ",\"bytecode_bytes\":%" PRIu64 ",\"const_desc_bytes\":%" PRIu64
          ",\"const_slots_bytes\":%" PRIu64 ",\"string_blob_bytes\":%" PRIu64
          ",\"name_blob_bytes\":%" PRIu64 ",\"key_table_bytes\":%" PRIu64
          ",\"function_meta_bytes\":%" PRIu64 ",\"scalarized_objects\":%u},"
          "\"jit\":{\"code_bytes\":%" PRIu64 ",\"arena_used_bytes\":%" PRIu64
          ",\"mapped_bytes\":%" PRIu64 ",\"chunk_meta_bytes\":%" PRIu64
          ",\"chunks\":%u,\"funcs_jit\":%u,\"funcs_total\":%u,"
          "\"calls\":%" PRIu64 ",\"interp_calls\":%" PRIu64
          ",\"builtin_calls\":%" PRIu64 ",\"feedback_bytes\":%" PRIu64
          ",\"feedback_funcs\":%u,\"loop_specs\":%" PRIu64
          ",\"deopts\":%" PRIu64 ",\"ir_funcs\":%" PRIu64
          ",\"ir_values\":%" PRIu64 ",\"fast_funcs\":%" PRIu64
          ",\"shared_bytes\":%" PRIu64 ",\"cache_hits\":%" PRIu64
          ",\"cache_misses\":%" PRIu64 ",\"cache_puts\":%" PRIu64 "},"
          "\"stack\":{\"capacity_bytes\":%" PRIu64 ",\"capacity_slots\":%u,"
          "\"peak_bytes\":%" PRIu64 ",\"peak_slots\":%u,\"depth_peak\":%u,"
          "\"jit_depth_peak\":%u,\"jit_saved_frame_bytes\":%" PRIu64 "},"
          "\"fibers\":{\"live\":%u,\"native_stack_bytes\":%" PRIu64
          ",\"value_stack_bytes\":%" PRIu64 "},"
          "\"heap\":{\"capacity_bytes\":%" PRIu64 ",\"capacity_words\":%u,"
          "\"used_bytes\":%" PRIu64 ",\"used_words\":%u,"
          "\"peak_capacity_bytes\":%" PRIu64 ",\"peak_used_bytes\":%" PRIu64
          ",\"live_words\":%u,\"objects\":%u,\"allocations\":%u,"
          "\"gc_count\":%u,\"gc_minor_count\":%u,"
          "\"gc_aux_peak_bytes\":%u},"
          "\"totals\":{\"tracked_allocation_bytes\":%" PRIu64
          ",\"vm_struct_bytes\":%" PRIu64 "},"
          "\"module_cache\":{\"enabled\":%s,\"hits\":%" PRIu64
          ",\"misses\":%" PRIu64 ",\"raw_hits\":%" PRIu64
          ",\"raw_misses\":%" PRIu64 ",\"expanded_hits\":%" PRIu64
          ",\"path_hits\":%" PRIu64 ",\"evictions\":%" PRIu64
          ",\"entries\":%" PRIu64 ",\"bytes\":%" PRIu64
          ",\"max_bytes\":%" PRIu64 "}}\n",
          cfg->enable_jit ? "true" : "false",
          s->jit_available ? "true" : "false", cfg->jit_threshold,
          s->program_used_bytes, s->program_capacity_bytes, s->bytecode_bytes,
          s->const_desc_bytes, s->const_slots_bytes, s->string_literal_bytes,
          s->name_blob_bytes, s->key_table_bytes, s->function_meta_bytes,
          s->scalarized_objects,
          s->jit_code_bytes, s->jit_arena_used_bytes, s->jit_mapped_bytes,
          s->jit_chunk_meta_bytes, s->jit_chunks, s->funcs_jit, s->funcs_total,
          s->jit_calls, s->interp_calls, s->builtin_calls,
          s->feedback_bytes, s->feedback_funcs, s->loop_specs,
          s->jit_deopts, s->jit_ir_funcs, s->jit_ir_values,
          s->jit_fast_funcs,
          s->jit_shared_bytes, s->jit_cache_hits, s->jit_cache_misses,
          s->jit_cache_puts,
          (uint64_t)s->stack_cap * 4u, s->stack_cap,
          (uint64_t)s->stack_peak_slots * 4u, s->stack_peak_slots,
          s->depth_peak, s->jit_depth_peak,
          (uint64_t)s->jit_depth_peak * 32u,
          s->fibers_live, s->fiber_cstack_bytes, s->fiber_value_stack_bytes,
          (uint64_t)s->heap_cap_words * 4u, s->heap_cap_words,
          (uint64_t)s->heap_used_words * 4u, s->heap_used_words,
          (uint64_t)s->heap_peak_cap_words * 4u,
          (uint64_t)s->heap_peak_used_words * 4u, s->heap_live_words,
          s->heap_objects, s->heap_allocs, s->gc_count,
          s->gc_minor_count, s->gc_aux_peak_bytes,
          s->program_capacity_bytes + s->jit_mapped_bytes +
              s->jit_chunk_meta_bytes + (uint64_t)s->stack_cap * 4u +
              (uint64_t)s->heap_cap_words * 4u + s->vm_struct_bytes +
              s->fiber_cstack_bytes + s->fiber_value_stack_bytes +
              s->feedback_bytes + s->jit_shared_bytes,
          s->vm_struct_bytes,
          cs.enabled ? "true" : "false", cs.hits, cs.misses, cs.raw_hits,
          cs.raw_misses, cs.expanded_hits, cs.path_hits, cs.evictions,
          cs.entries, cs.bytes, cs.max_bytes);
}

static void dump_jit(const Program *p, const VM *vm, FILE *out) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < p->nfuncs; i++) {
    const TjFuncRuntime *rt = vm_func_rt_const(vm, i);
    if (rt && (rt->flags & F_COMPILED)) {
      n++;
    }
  }
  fprintf(out, "== JIT: %u compiled function%s ==\n",
          n, n == 1 ? "" : "s");
  for (uint32_t i = 0; i < p->nfuncs; i++) {
    const TjFunc *f = &p->funcs[i];
    const TjFuncRuntime *rt = vm_func_rt_const(vm, i);
    if (rt && (rt->flags & F_COMPILED)) {
      fprintf(out, "  %.*s: %u B native code%s, %u B bytecode\n",
              (int)f->name_len, p->names + f->name_off, rt->jit_size,
              rt->osr_off ? " (+ OSR entry)" : "",
              f->code_len);
    } else if (f->flags & F_HAS_LOOP) {
      fprintf(out, "  %.*s: NOT compiled (loop function)\n",
              (int)f->name_len, p->names + f->name_off);
    }
  }
}

int main(int argc, char **argv) {
  bool no_jit = false;
  bool stats = false;
  bool json = false;
  bool gc_end = false;
  bool dump_bytecode = false;
  bool dump_jit_flag = false;
  bool dump_ir_flag = false;
  bool jit_warmup = false;
  bool check_only = false;
  int32_t arg_values[TJ_MAX_ARGS];
  uint32_t nargs = 0;
  bool has_str_arg = false;
  const char *str_arg = NULL;
  uint32_t threshold = 64;
  const char *path = NULL;
  const char *zygote_socket = NULL;
  const char *zygote_call_fn = NULL;
  bool zygote_server_mode = false;
  const char *cache_daemon_socket = NULL;
  const char *cache_socket = NULL;
  const char *cache_stats_socket = NULL;
  const char *cache_dir = NULL;
  uint32_t cache_compile_jobs = 1u;
  bool cache_verify = false;
  const char *compile_artifact_out = NULL;
  const char *artifact_path = NULL;
  uint64_t cache_max_bytes = 0;
  bool no_module_cache = false;

  for (int i = 1; i < argc; i++) {
    const char *arg = argv[i];
    if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
      usage(stdout);
      return 0;
    } else if (strcmp(arg, "--version") == 0) {
      printf("tinyjit %s\n", TJ_VERSION);
      return 0;
    } else if (strcmp(arg, "--no-jit") == 0) {
      no_jit = true;
    } else if (strcmp(arg, "--stats") == 0) {
      stats = true;
    } else if (strcmp(arg, "--json") == 0) {
      stats = true;
      json = true;
    } else if (strcmp(arg, "--gc-end") == 0) {
      gc_end = true;
    } else if (strcmp(arg, "--dump-bytecode") == 0) {
      dump_bytecode = true;
    } else if (strcmp(arg, "--dump-jit") == 0) {
      dump_jit_flag = true;
    } else if (strcmp(arg, "--dump-ir") == 0) {
      dump_ir_flag = true;
    } else if (strcmp(arg, "--jit-warmup") == 0) {
      jit_warmup = true;
    } else if (strcmp(arg, "--check") == 0) {
      check_only = true;
    } else if (strcmp(arg, "--zygote") == 0 ||
               strcmp(arg, "--zygote-socket") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --zygote needs a socket path\n");
        return 2;
      }
      if (zygote_call_fn) {
        fprintf(stderr,
                "tinyjit: --zygote and --zygote-call cannot be combined\n");
        return 2;
      }
      zygote_socket = argv[++i];
      zygote_server_mode = true;
    } else if (strcmp(arg, "--zygote-call") == 0) {
      if (i + 2 >= argc) {
        fprintf(stderr,
                "tinyjit: --zygote-call needs SOCKET and FUNCTION\n");
        return 2;
      }
      if (zygote_server_mode) {
        fprintf(stderr,
                "tinyjit: --zygote and --zygote-call cannot be combined\n");
        return 2;
      }
      zygote_socket = argv[++i];
      zygote_call_fn = argv[++i];
    } else if (strcmp(arg, "--cache-daemon") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --cache-daemon needs a socket path\n");
        return 2;
      }
      cache_daemon_socket = argv[++i];
    } else if (strcmp(arg, "--cache-socket") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --cache-socket needs a socket path\n");
        return 2;
      }
      cache_socket = argv[++i];
    } else if (strcmp(arg, "--cache-stats") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --cache-stats needs a socket path\n");
        return 2;
      }
      cache_stats_socket = argv[++i];
    } else if (strcmp(arg, "--cache-max-bytes") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --cache-max-bytes needs a value\n");
        return 2;
      }
      char *end = NULL;
      errno = 0;
      unsigned long long v = strtoull(argv[++i], &end, 10);
      if (errno || !end || *end || v == 0) {
        fprintf(stderr, "tinyjit: invalid --cache-max-bytes value\n");
        return 2;
      }
      cache_max_bytes = (uint64_t)v;
    } else if (strcmp(arg, "--cache-dir") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --cache-dir needs a directory\n");
        return 2;
      }
      cache_dir = argv[++i];
    } else if (strcmp(arg, "--cache-compile-jobs") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --cache-compile-jobs needs a value\n");
        return 2;
      }
      char *end = NULL;
      errno = 0;
      unsigned long v = strtoul(argv[++i], &end, 10);
      if (errno || !end || *end || v < 1 || v > 16) {
        fprintf(stderr, "tinyjit: invalid --cache-compile-jobs value\n");
        return 2;
      }
      cache_compile_jobs = (uint32_t)v;
    } else if (strcmp(arg, "--compile-artifact") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --compile-artifact needs an output path\n");
        return 2;
      }
      compile_artifact_out = argv[++i];
    } else if (strcmp(arg, "--artifact") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --artifact needs a file path\n");
        return 2;
      }
      artifact_path = argv[++i];
    } else if (strcmp(arg, "--cache-verify") == 0) {
      cache_verify = true;
    } else if (strcmp(arg, "--no-module-cache") == 0) {
      no_module_cache = true;
    } else if (strcmp(arg, "--jit-threshold") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --jit-threshold needs a value\n");
        return 2;
      }
      char *end = NULL;
      errno = 0;
      unsigned long v = strtoul(argv[++i], &end, 10);
      if (errno || !end || *end || v < 1 || v > 65535) {
        fprintf(stderr, "tinyjit: invalid --jit-threshold value\n");
        return 2;
      }
      threshold = (uint32_t)v;
    } else if (strcmp(arg, "--arg") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --arg needs a value\n");
        return 2;
      }
      char *end = NULL;
      errno = 0;
      long v = strtol(argv[++i], &end, 10);
      if (errno || !end || *end || v < TJ_INT_MIN || v > TJ_INT_MAX) {
        fprintf(stderr, "tinyjit: invalid --arg value\n");
        return 2;
      }
      if (nargs >= TJ_MAX_ARGS) {
        fprintf(stderr, "tinyjit: too many --arg values (max %u)\n",
                TJ_MAX_ARGS);
        return 2;
      }
      arg_values[nargs++] = (int32_t)v;
    } else if (strcmp(arg, "--str-arg") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "tinyjit: --str-arg needs a value\n");
        return 2;
      }
      has_str_arg = true;
      str_arg = argv[++i];
    } else if (strcmp(arg, "--") == 0) {
      if (i + 1 < argc && !path) {
        path = argv[++i];
      }
      break;
    } else if (arg[0] == '-' && arg[1] != '\0') {
      fprintf(stderr, "tinyjit: unknown option '%s' (try --help)\n", arg);
      return 2;
    } else if (!path) {
      path = arg;
    } else {
      fprintf(stderr, "tinyjit: only one source file is supported\n");
      return 2;
    }
  }
  uint64_t source_cache_max =
      cache_max_bytes ? cache_max_bytes : (16u * 1024u * 1024u);
  tj_module_cache_configure(!no_module_cache, source_cache_max);

  if (cache_daemon_socket) {
    if (path || cache_socket || cache_stats_socket || compile_artifact_out ||
        artifact_path) {
      fprintf(stderr,
              "tinyjit: --cache-daemon cannot be combined with a source file "
              "or another cache mode\n");
      return 2;
    }
    return tj_module_cache_daemon_ex(
        cache_daemon_socket,
        cache_max_bytes ? cache_max_bytes : (64u * 1024u * 1024u), cache_dir,
        cache_compile_jobs);
  }
  if (cache_dir || cache_compile_jobs != 1u) {
    fprintf(stderr,
            "tinyjit: --cache-dir and --cache-compile-jobs require "
            "--cache-daemon\n");
    return 2;
  }
  if (cache_stats_socket) {
    if (path || cache_socket) {
      fprintf(stderr,
              "tinyjit: --cache-stats cannot be combined with a source file "
              "or --cache-socket\n");
      return 2;
    }
    TjCacheDaemonStats ds;
    char cerr[512];
    cerr[0] = '\0';
    if (!tj_module_cache_query_stats(cache_stats_socket, &ds, cerr,
                                     sizeof(cerr))) {
      fprintf(stderr, "tinyjit: cache stats: %s\n",
              cerr[0] ? cerr : "request failed");
      return 2;
    }
    printf("{\"version\":%u,\"hits\":%" PRIu64 ",\"misses\":%" PRIu64
           ",\"compiles\":%" PRIu64 ",\"invalidations\":%" PRIu64
           ",\"evictions\":%" PRIu64 ",\"bytes\":%" PRIu64
           ",\"entries\":%" PRIu64 ",\"max_bytes\":%" PRIu64
           ",\"jit_hits\":%" PRIu64 ",\"jit_misses\":%" PRIu64
           ",\"jit_puts\":%" PRIu64 ",\"jit_evictions\":%" PRIu64
           ",\"jit_bytes\":%" PRIu64 ",\"jit_entries\":%" PRIu64
           ",\"jit_max_bytes\":%" PRIu64 "}\n",
           ds.version, ds.hits, ds.misses, ds.compiles, ds.invalidations,
           ds.evictions, ds.bytes, ds.entries, ds.max_bytes, ds.jit_hits,
           ds.jit_misses, ds.jit_puts, ds.jit_evictions, ds.jit_bytes,
           ds.jit_entries, ds.jit_max_bytes);
    return 0;
  }

  if (compile_artifact_out) {
    if (!path || strcmp(path, "-") == 0 || artifact_path) {
      fprintf(stderr,
              "tinyjit: --compile-artifact needs one source file\n");
      return 2;
    }
    char aerr[512];
    aerr[0] = '\0';
    if (!tj_compile_file_to_artifact(path, compile_artifact_out, aerr,
                                     sizeof(aerr))) {
      fprintf(stderr, "tinyjit: compile-artifact: %s\n",
              aerr[0] ? aerr : "failed");
      return 1;
    }
    return 0;
  }

  if (!path && !artifact_path) {
    if (zygote_call_fn && zygote_socket) {
      return tj_zygote_call(zygote_socket, zygote_call_fn, arg_values,
                            nargs, str_arg, has_str_arg);
    }
    usage(stderr);
    return 2;
  }
  if (zygote_call_fn) {
    fprintf(stderr, "tinyjit: --zygote-call does not take a source file\n");
    return 2;
  }

  Program *program = NULL;
  char compile_error[512];
  compile_error[0] = '\0';
  if (artifact_path) {
    char aerr[512];
    aerr[0] = '\0';
    program = tj_module_artifact_open_path(artifact_path, false, aerr,
                                           sizeof(aerr));
    if (!program) {
      fprintf(stderr, "tinyjit: cannot open artifact '%s': %s\n",
              artifact_path, aerr[0] ? aerr : "invalid artifact");
      return 1;
    }
  } else if (cache_socket && strcmp(path, "-") != 0) {
    char cwd_buf[4096];
    const char *cwd = getcwd(cwd_buf, sizeof(cwd_buf));
    char cache_err[512];
    cache_err[0] = '\0';
    if (tj_module_cache_fetch_ex(cache_socket, path, cwd, getenv("TJ_PATH"),
                                 cache_verify, &program, cache_err,
                                 sizeof(cache_err))) {
      /* Artifact-backed Program opened directly from the shared mmap. */
    }
  }

  if (!program) {
    char *source = NULL;
    size_t source_len = 0;
    if (strcmp(path, "-") == 0) {
      source = read_stream(stdin, &source_len);
      if (!source) {
        fprintf(stderr, "tinyjit: failed to read source\n");
        return 2;
      }
    } else {
      char read_err[256];
      read_err[0] = '\0';
      source = tj_module_cache_read_file(path, &source_len, NULL, read_err,
                                         sizeof(read_err));
      if (!source) {
        fprintf(stderr, "tinyjit: cannot open '%s': %s\n", path,
                read_err[0] ? read_err : strerror(errno));
        return 2;
      }
    }
    program = tj_compile_ex(source ? source : "", source_len,
                            strcmp(path, "-") == 0 ? NULL : path,
                            compile_error, sizeof(compile_error));
    free(source);
    tj_release_allocator_pages();
    if (!program) {
      fprintf(stderr, "%s: error: %s\n", path, compile_error);
      return 1;
    }
  }

  if (dump_bytecode) {
    tj_print_bytecode(program);
  }
  if (check_only) {
    tj_program_free(program);
    return 0;
  }

  TjConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.enable_jit = !no_jit;
  cfg.jit_warmup = jit_warmup;
  cfg.jit_threshold = threshold;
  cfg.nargs = nargs;
  for (uint32_t i = 0; i < nargs; i++) {
    cfg.args[i] = arg_values[i];
  }
  cfg.has_str_arg = has_str_arg;
  cfg.str_arg = str_arg;
  cfg.dump_ir = dump_ir_flag;
  cfg.jit_cache_socket = cache_socket;
  VM *vm = tj_vm_new(program, cfg, stdout);
  if (!vm) {
    fprintf(stderr, "tinyjit: out of memory creating VM\n");
    tj_program_free(program);
    return 2;
  }
  const char *display_path = artifact_path ? artifact_path : path;

  if (zygote_socket) {
    /*
     * Preload the top-level program once in the parent (materializes
     * constants/modules/globals and any top-level JIT warmup), then serve
     * isolated forked tasks from this quiescent VM snapshot.
     */
    bool preload_ok = tj_vm_run(vm);
    if (!preload_ok) {
      fprintf(stderr, "%s: zygote preload failed: %s\n", display_path,
              tj_vm_error(vm));
      tj_vm_free(vm);
      tj_program_free(program);
      return 1;
    }
    if (dump_jit_flag) {
      dump_jit(program, vm, stderr);
    }
    int zstatus = tj_zygote_serve(zygote_socket, vm);
    if (stats) {
      if (gc_end) {
        tj_vm_collect(vm);
      }
      TjStats st;
      tj_vm_get_stats(vm, &st);
      if (json) {
        print_json(stderr, &st, &cfg);
      } else {
        print_report(stderr, &st, &cfg, st.jit_available);
      }
    }
    tj_vm_free(vm);
    tj_program_free(program);
    return zstatus;
  }

  bool ok = tj_vm_run(vm);
  int status = ok ? 0 : 1;
  if (!ok) {
    fprintf(stderr, "%s: %s\n", display_path, tj_vm_error(vm));
  }
  if (dump_jit_flag) {
    dump_jit(program, vm, stderr);
  }
  if (stats) {
    if (ok && gc_end) {
      tj_vm_collect(vm);
    }
    TjStats st;
    tj_vm_get_stats(vm, &st);
    if (json) {
      print_json(stderr, &st, &cfg);
    } else {
      print_report(stderr, &st, &cfg, st.jit_available);
    }
  }

  tj_vm_free(vm);
  tj_program_free(program);
  return status;
}
