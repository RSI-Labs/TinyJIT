#define _DEFAULT_SOURCE 1

#include "runtime.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x1000
#endif

/*
 * Small buffers live on the malloc heap; large buffers (>= 256 KiB) use
 * anonymous mmap so growth/shrink releases pages back to the OS immediately
 * instead of accumulating in allocator caches.
 */
#define TJ_MMAP_THRESHOLD (256u * 1024u)
#define TJ_MAX_FREE_BLOCKS 2048u
/* Memory-first nursery budget: 8192 cells = 32 KiB. */
#define TJ_YOUNG_BUDGET_WORDS 8192u

static void heap_update_young_limit(VM *vm) {
  uint32_t budget =
      vm->gc_young_budget ? vm->gc_young_budget : TJ_YOUNG_BUDGET_WORDS;
  uint64_t span = budget;
  /*
   * When the old generation is already much larger than the nursery,
   * scanning it on every tiny minor collection costs more than it saves.
   * In that regime the nursery shares the remaining heap capacity (classic
   * cheap bump allocation) and full sweeps handle reclamation; small heaps
   * keep the bounded young generation and minor collections.
   */
  if ((uint64_t)vm->gc_young_start > (uint64_t)budget * 16u) {
    span = vm->heap_cap > vm->gc_young_start
               ? (uint64_t)(vm->heap_cap - vm->gc_young_start)
               : 0u;
  }
  uint64_t lim = (uint64_t)vm->gc_young_start + span;
  if (lim > vm->heap_cap) {
    lim = vm->heap_cap;
  }
  if (lim < vm->gc_young_start) {
    lim = vm->gc_young_start;
  }
  vm->gc_young_limit = (uint32_t)lim;
}

static void *buf_resize(void *ptr, size_t old_bytes, size_t new_bytes,
                        bool *is_mmap) {
  if (new_bytes == 0) {
    new_bytes = sizeof(uint32_t);
  }
  bool old_m = *is_mmap;
  bool new_m = new_bytes >= TJ_MMAP_THRESHOLD;
  if (old_m && new_m) {
    void *np = mmap(NULL, new_bytes, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (np == MAP_FAILED) {
      return NULL;
    }
    if (ptr) {
      size_t copy = old_bytes < new_bytes ? old_bytes : new_bytes;
      memcpy(np, ptr, copy);
      munmap(ptr, old_bytes);
    }
    *is_mmap = true;
    return np;
  }
  if (!old_m && new_m) {
    void *np = mmap(NULL, new_bytes, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (np == MAP_FAILED) {
      return NULL;
    }
    if (ptr) {
      memcpy(np, ptr, old_bytes);
      free(ptr);
    }
    *is_mmap = true;
    return np;
  }
  if (old_m && !new_m) {
    void *np = malloc(new_bytes);
    if (!np) {
      return NULL;
    }
    if (ptr) {
      memcpy(np, ptr, new_bytes);
      munmap(ptr, old_bytes);
    }
    *is_mmap = false;
    return np;
  }
  void *np = realloc(ptr, new_bytes);
  if (np) {
    *is_mmap = false;
  }
  return np;
}

static void buf_free(void *ptr, size_t bytes, bool is_mmap) {
  if (!ptr) {
    return;
  }
  if (is_mmap) {
    munmap(ptr, bytes);
  } else {
    free(ptr);
  }
}

static size_t heap_page_size(void) {
  long p = sysconf(_SC_PAGESIZE);
  return p > 0 ? (size_t)p : 4096u;
}

static uint32_t heap_page_words(void) {
  size_t words = heap_page_size() / sizeof(uint32_t);
  if (words == 0 || words > UINT32_MAX) {
    return 1024u;
  }
  return (uint32_t)words;
}

static bool heap_grow_reserved(VM *vm, uint32_t need_cap) {
  size_t page = heap_page_size();
  uint32_t page_words = heap_page_words();
  uint64_t want_words =
      ((uint64_t)need_cap + page_words - 1u) / page_words * page_words;
  if (!vm->heap_reserved) {
    uint64_t max_bytes64 =
        ((uint64_t)HJ_DATA_MASK * sizeof(uint32_t) + page - 1u) / page * page;
    if (max_bytes64 > SIZE_MAX) {
      return false;
    }
    size_t max_bytes = (size_t)max_bytes64;
    uint32_t max_words = (uint32_t)(max_bytes / sizeof(uint32_t));
    if (want_words > max_words) {
      want_words = max_words;
    }
    void *base = mmap(NULL, max_bytes, PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
      return false;
    }
    size_t commit_bytes = (size_t)want_words * sizeof(uint32_t);
    if (mprotect(base, commit_bytes, PROT_READ | PROT_WRITE) != 0) {
      munmap(base, max_bytes);
      return false;
    }
    if (vm->heap && vm->heap_used) {
      memcpy(base, vm->heap, (size_t)vm->heap_used * sizeof(uint32_t));
    }
    if (vm->heap) {
      buf_free(vm->heap, (size_t)vm->heap_cap * sizeof(uint32_t),
               vm->heap_mmap);
    }
    vm->heap = (uint32_t *)base;
    vm->heap_mmap = true;
    vm->heap_reserved = true;
    vm->heap_reserved_words = max_words;
    vm->heap_cap = (uint32_t)want_words;
    if (vm->heap_cap > vm->heap_peak_cap) {
      vm->heap_peak_cap = vm->heap_cap;
    }
    heap_update_young_limit(vm);
    return true;
  }
  if (want_words > vm->heap_reserved_words) {
    return false;
  }
  if (want_words > vm->heap_cap) {
    size_t old_bytes = (size_t)vm->heap_cap * sizeof(uint32_t);
    size_t new_bytes = (size_t)want_words * sizeof(uint32_t);
    if (mprotect((uint8_t *)vm->heap + old_bytes, new_bytes - old_bytes,
                 PROT_READ | PROT_WRITE) != 0) {
      return false;
    }
    vm->heap_cap = (uint32_t)want_words;
    if (vm->heap_cap > vm->heap_peak_cap) {
      vm->heap_peak_cap = vm->heap_cap;
    }
    heap_update_young_limit(vm);
  }
  return true;
}

/* ========================================================================= */
/* Packed layout helpers                                                     */
/* ========================================================================= */

static uint8_t *cell_bytes(VM *vm, uint32_t cell) {
  return (uint8_t *)(vm->heap + cell);
}

static uint32_t header_for(uint32_t kind, uint32_t count) {
  return (kind << HJ_KIND_SHIFT) | (count & HJ_DATA_MASK);
}

static uint32_t object_word_count(VM *vm, uint32_t header, uint32_t off,
                                  uint32_t limit) {
  uint32_t kind = hj_kind(header);
  uint32_t count = hj_count(header);
  uint32_t words;
  if (kind == HJ_STRING) {
    words = hj_string_words(count);
  } else if (kind == HJ_ARRAY) {
    words = hj_array_words(count);
  } else if (kind == HJ_OBJECT) {
    words = hj_object_compact(header) ? 1u + hj_object_field_count(header)
                                      : hj_object_words(count);
  } else if (kind == HJ_MAP) {
    /* Mutable map: header + backing array ref + pair count. */
    words = 3u;
  } else if (kind == HJ_CLOSURE) {
    uint64_t closure_words = 2u + (uint64_t)count;
    if (closure_words > HJ_DATA_MASK) {
      vm_fail(vm, "closure environment is too large");
    }
    words = (uint32_t)closure_words;
  } else if (kind == HJ_REGEX) {
    words = hj_regex_words(count);
  } else if (kind == HJ_FIBER) {
    words = hj_fiber_words();
  } else if (kind == HJ_TYPED_ARRAY) {
    if (limit - off < 2u) {
      vm_fail(vm, "heap typed array is corrupt (truncated header)");
    }
    uint32_t elem_kind = vm->heap[off + 1u];
    if (hj_is_raw_marker(elem_kind)) {
      if (limit - off < 4u) {
        vm_fail(vm, "heap raw pointer/slice is corrupt (truncated)");
      }
      words = 4u;
    } else {
    if (hj_typed_elem_size(elem_kind) == 0) {
      vm_fail(vm, "heap typed array has invalid element kind");
    }
    uint64_t tw = hj_typed_array_words64(elem_kind, count);
    if (tw > HJ_DATA_MASK || tw > limit - off) {
      vm_fail(vm, "heap typed array is corrupt (bad size)");
    }
    words = (uint32_t)tw;
    }
  } else if (kind == HJ_CSTRUCT) {
    if (count >= vm->prog->nffi_structs) {
      vm_fail(vm, "heap C struct has an invalid type id");
    }
    uint32_t size = vm->prog->ffi_structs[count].size;
    words = 1u + (size + 3u) / 4u;
  } else if (hj_is_number_kind(kind)) {
    words = hj_number_words(kind);
  } else {
    vm_fail(vm, "heap object is corrupt (bad header kind)");
  }
  if (words == 0 || words > limit - off) {
    vm_fail(vm, "heap object is corrupt (bad size)");
  }
  return words;
}

static uint32_t block_word_count(VM *vm, uint32_t header, uint32_t off,
                                 uint32_t limit) {
  if (hj_kind(header) == HJ_FREE) {
    uint32_t words = hj_count(header);
    if (words == 0 || words > limit - off) {
      vm_fail(vm, "heap free block is corrupt");
    }
    return words;
  }
  return object_word_count(vm, header, off, limit);
}

/* ========================================================================= */
/* Marking, free-list sweep and fallback compaction                          */
/* ========================================================================= */

typedef struct {
  VM *vm;
  uint32_t work_len;
  uint32_t old_used;
  bool minor;
  uint32_t young_start;
} GcCtx;

static void gc_push(GcCtx *gc, uint32_t cell) {
  VM *vm = gc->vm;
  if (gc->work_len == vm->gc_worklist_cap) {
    uint32_t nc = vm->gc_worklist_cap ? vm->gc_worklist_cap * 2u : 64u;
    uint32_t *nd = buf_resize(
        vm->gc_worklist, (size_t)vm->gc_worklist_cap * sizeof(uint32_t),
        (size_t)nc * sizeof(uint32_t), &vm->gc_worklist_mmap);
    if (!nd) {
      vm_fail(vm, "out of memory during garbage collection");
    }
    vm->gc_worklist = nd;
    vm->gc_worklist_cap = nc;
  }
  vm->gc_worklist[gc->work_len++] = cell;
}

static void gc_mark(GcCtx *gc, TjValue value) {
  if (!tj_is_heap(value)) {
    return;
  }
  uint32_t cell = tj_heap_cell(value);
  if (cell >= gc->old_used) {
    vm_fail(gc->vm, "dangling heap reference");
  }
  if (gc->minor && cell < gc->young_start) {
    return;
  }
  uint32_t hdr = gc->vm->heap[cell];
  if (hdr & HJ_MARK) {
    return;
  }
  uint32_t kind = hj_kind(hdr);
  if (kind < HJ_STRING || kind > HJ_CSTRUCT) {
    vm_fail(gc->vm,
            "invalid heap header during GC (cell=%u header=0x%08x kind=%u)",
            cell, hdr, kind);
  }
  gc->vm->heap[cell] = hdr | HJ_MARK;
  gc_push(gc, cell);
}

static void gc_mark_fiber(GcCtx *gc, TjFiber *f) {
  if (!f || f->state == TJ_FIBER_DEAD || f->gc_mark) {
    return;
  }
  VM *vm = gc->vm;
  f->gc_mark = true;
  TjValue *stack = (f == vm->current) ? vm->stack : f->stack;
  uint32_t sp = (f == vm->current) ? vm->sp : f->sp;
  if (stack) {
    for (uint32_t i = 0; i < sp; i++) {
      gc_mark(gc, stack[i]);
    }
  }
  gc_mark(gc, f->start_env);
  gc_mark(gc, f->result);
  gc_mark(gc, f->yielded);
  gc_mark(gc, f->sent);
  gc_mark(gc, f->thrown_value);
  gc_mark(gc, f->error_value);
  gc_mark(gc, f->uncaught_value);
  if (f->caller) {
    gc_mark_fiber(gc, f->caller);
  }
}

static void gc_scan_object(GcCtx *gc, uint32_t cell) {
  VM *vm = gc->vm;
  uint32_t hdr = vm->heap[cell];
  uint32_t kind = hj_kind(hdr);
  uint32_t count = hj_count(hdr);
  if (kind == HJ_ARRAY) {
    for (uint32_t i = 0; i < count; i++) {
      gc_mark(gc, vm->heap[cell + 1u + i]);
    }
  } else if (kind == HJ_OBJECT) {
    count = hj_object_field_count(hdr);
    TjValue *vals = vm->heap + cell + hj_object_value_offset(hdr);
    for (uint32_t i = 0; i < count; i++) {
      gc_mark(gc, vals[i]);
    }
  } else if (kind == HJ_MAP) {
    gc_mark(gc, vm->heap[cell + 1u]);
    gc_mark(gc, vm->heap[cell + 2u]);
  } else if (kind == HJ_CLOSURE) {
    for (uint32_t i = 0; i < count; i++) {
      gc_mark(gc, vm->heap[cell + 2u + i]);
    }
  } else if (kind == HJ_FIBER) {
    uint32_t idx = vm->heap[cell + 1u];
    if (idx < vm->nfibers) {
      gc_mark_fiber(gc, vm->fibers[idx]);
    }
  }
}

static void gc_mark_roots(GcCtx *gc) {
  VM *vm = gc->vm;
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    if (vm->fibers[i]) {
      vm->fibers[i]->gc_mark = false;
    }
  }
  for (uint32_t i = 0; i < vm->sp; i++) {
    gc_mark(gc, vm->stack[i]);
  }
  if (vm->const_vals) {
    for (uint32_t i = 0; i < vm->prog->nconsts; i++) {
      gc_mark(gc, vm->const_vals[i]);
    }
  }
  if (vm->globals) {
    for (uint32_t i = 0; i < vm->globals_cap; i++) {
      gc_mark(gc, vm->globals[i]);
    }
  }
  if (vm->thrown_value != TJ_NIL) {
    gc_mark(gc, vm->thrown_value);
  }
  if (vm->current) {
    gc_mark_fiber(gc, vm->current);
  }
  if (vm->gc_temp_fiber) {
    gc_mark_fiber(gc, vm->gc_temp_fiber);
  }
  if (vm->async_ready && vm->async_ready_cap) {
    for (uint32_t i = 0; i < vm->async_ready_count; i++) {
      uint32_t idx =
          vm->async_ready[(vm->async_ready_head + i) %
                          vm->async_ready_cap];
      if (idx < vm->nfibers) {
        gc_mark_fiber(gc, vm->fibers[idx]);
      }
    }
  }
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->is_main) {
      continue;
    }
    if (f->state == TJ_FIBER_WAIT_TASK ||
        f->state == TJ_FIBER_WAIT_TIMER ||
        f->state == TJ_FIBER_WAIT_FD) {
      gc_mark_fiber(gc, f);
    }
    for (uint32_t j = 0; j < f->wait_ntargets; j++) {
      uint32_t ti = f->wait_targets[j];
      if (ti < vm->nfibers) {
        gc_mark_fiber(gc, vm->fibers[ti]);
      }
    }
  }
}

static void gc_mark_all(VM *vm, uint32_t old_used) {
  GcCtx gc;
  memset(&gc, 0, sizeof(gc));
  gc.vm = vm;
  gc.old_used = old_used;
  gc_mark_roots(&gc);
  while (gc.work_len) {
    uint32_t cell = vm->gc_worklist[--gc.work_len];
    gc_scan_object(&gc, cell);
  }
}

/*
 * Scan old-generation objects (and old fiber cells) for references into the
 * young generation.  Old objects are never moved by a minor collection, but
 * their TjValue fields must keep young targets alive and be rewritten when
 * the young generation is compacted.
 */
static uint32_t gc_scan_old_for_young(GcCtx *gc) {
  VM *vm = gc->vm;
  uint32_t limit = gc->young_start;
  uint32_t live_words = 0;
  uint32_t off = 0;
  while (off < limit) {
    uint32_t hdr = vm->heap[off];
    uint32_t kind = hj_kind(hdr);
    if (kind == HJ_FREE) {
      uint32_t words = block_word_count(vm, hdr, off, limit);
      off += words;
      continue;
    }
    uint32_t words = object_word_count(vm, hdr, off, limit);
    live_words += words;
    uint32_t count = hj_object_field_count(hdr);
    if (kind == HJ_ARRAY) {
      for (uint32_t i = 0; i < count; i++) {
        gc_mark(gc, vm->heap[off + 1u + i]);
      }
    } else if (kind == HJ_OBJECT) {
      TjValue *vals = vm->heap + off + hj_object_value_offset(hdr);
      for (uint32_t i = 0; i < count; i++) {
        gc_mark(gc, vals[i]);
      }
    } else if (kind == HJ_MAP) {
      gc_mark(gc, vm->heap[off + 1u]);
      gc_mark(gc, vm->heap[off + 2u]);
    } else if (kind == HJ_CLOSURE) {
      for (uint32_t i = 0; i < count; i++) {
        gc_mark(gc, vm->heap[off + 2u + i]);
      }
    } else if (kind == HJ_FIBER) {
      uint32_t idx = vm->heap[off + 1u];
      if (idx < vm->nfibers) {
        gc_mark_fiber(gc, vm->fibers[idx]);
      }
    }
    off += words;
  }
  return live_words;
}

static void gc_sweep_fibers(VM *vm) {
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f) {
      continue;
    }
    if (f->is_main || f->gc_mark) {
      continue;
    }
    if (f == vm->current) {
      continue;
    }
    if (f->ctx) {
      tj_ctx_destroy(f->ctx);
      f->ctx = NULL;
    }
    if (f->cleanup_fn) {
      TjAsyncCleanupFn fn = f->cleanup_fn;
      void *data = f->cleanup_data;
      f->cleanup_fn = NULL;
      f->cleanup_data = NULL;
      fn(vm, data);
    }
    free(f->cstack);
    free(f->stack);
    free(f->exc_handlers);
    free(f->wait_targets);
    free(f->wait_evlist);
    free(f);
    vm->fibers[i] = NULL;
    for (uint32_t j = 0; j < vm->nfibers; j++) {
      TjFiber *child = vm->fibers[j];
      if (child && child->parent_index == i) {
        child->parent_index = UINT32_MAX;
      }
    }
  }
}

static TjValue gc_relocate(GcCtx *gc, const uint32_t *fwd, TjValue value) {
  if (!tj_is_heap(value)) {
    return value;
  }
  uint32_t old = tj_heap_cell(value);
  if (old >= gc->old_used) {
    vm_fail(gc->vm, "dangling heap reference after GC");
  }
  return tj_make_heap_ref(fwd[old]);
}

static void free_list_clear(VM *vm) {
  vm->nfree = 0;
  vm->free_cells = 0;
  vm->small_free2 = UINT32_MAX;
  vm->small_free3 = UINT32_MAX;
  vm->small_free4 = UINT32_MAX;
}

static void small_free_push(VM *vm, uint32_t cell, uint32_t words) {
  uint32_t *head = words == 2u   ? &vm->small_free2
                   : words == 4u ? &vm->small_free4
                                 : &vm->small_free3;
  vm->heap[cell] = header_for(HJ_FREE, words);
  vm->heap[cell + 1u] = *head;
  *head = cell;
}

static bool small_free_pop(VM *vm, uint32_t words, uint32_t *out) {
  uint32_t *head = words == 2u   ? &vm->small_free2
                   : words == 4u ? &vm->small_free4
                                 : &vm->small_free3;
  uint32_t cell = *head;
  if (cell == UINT32_MAX) {
    return false;
  }
  *head = vm->heap[cell + 1u];
  vm->free_cells -= words;
  *out = cell;
  return true;
}

static void free_list_reserve(VM *vm, uint32_t need) {
  if (need <= vm->free_cap) {
    return;
  }
  uint32_t nc = vm->free_cap ? vm->free_cap * 2u : 16u;
  while (nc < need) {
    nc *= 2u;
  }
  TjFreeBlock *nb = buf_resize(
      vm->free_blocks, (size_t)vm->free_cap * sizeof(TjFreeBlock),
      (size_t)nc * sizeof(TjFreeBlock), &vm->free_blocks_mmap);
  if (!nb) {
    vm_fail(vm, "out of memory growing GC free list");
  }
  vm->free_blocks = nb;
  vm->free_cap = nc;
}

static void free_list_add(VM *vm, uint32_t off, uint32_t words) {
  free_list_reserve(vm, vm->nfree + 1u);
  vm->free_blocks[vm->nfree].off = off;
  vm->free_blocks[vm->nfree].words = words;
  vm->nfree++;
  vm->free_cells += words;
}

static bool free_list_alloc(VM *vm, uint32_t words, uint32_t *out) {
  for (uint32_t i = 0; i < vm->nfree; i++) {
    TjFreeBlock *b = &vm->free_blocks[i];
    if (b->words < words) {
      continue;
    }
    uint32_t off = b->off;
    if (b->words == words) {
      vm->free_blocks[i] = vm->free_blocks[--vm->nfree];
    } else {
      b->off += words;
      b->words -= words;
      if (b->words == 2u || b->words == 3u || b->words == 4u) {
        uint32_t rem_off = b->off;
        uint32_t rem_words = b->words;
        vm->free_blocks[i] = vm->free_blocks[--vm->nfree];
        small_free_push(vm, rem_off, rem_words);
      } else {
        vm->heap[b->off] = header_for(HJ_FREE, b->words);
      }
    }
    vm->free_cells -= words;
    *out = off;
    return true;
  }
  return false;
}

static void gc_note_aux(VM *vm) {
  uint64_t aux_words = (uint64_t)vm->gc_fwd_cap + vm->gc_worklist_cap +
                       (uint64_t)vm->free_cap *
                           (sizeof(TjFreeBlock) / sizeof(uint32_t));
  if (aux_words * 4u > UINT32_MAX) {
    vm->gc_aux_peak_words = UINT32_MAX;
  } else if ((uint32_t)aux_words > vm->gc_aux_peak_words) {
    vm->gc_aux_peak_words = (uint32_t)aux_words;
  }
}

static void heap_maybe_shrink(VM *vm) {
  uint32_t used = vm->heap_used;
  uint64_t target = (uint64_t)used + used / 2u + 32u;
  if (target < 64u) {
    target = 64u;
  }
  if ((uint64_t)vm->heap_cap > (uint64_t)used * 2u + 256u &&
      target >= used && target < vm->heap_cap) {
    if (vm->heap_reserved) {
      uint32_t page_words = heap_page_words();
      uint64_t aligned =
          (target + page_words - 1u) / page_words * page_words;
      if (aligned < page_words) {
        aligned = page_words;
      }
      if (aligned >= used && aligned < vm->heap_cap) {
        size_t old_bytes = (size_t)vm->heap_cap * sizeof(uint32_t);
        size_t new_bytes = (size_t)aligned * sizeof(uint32_t);
        void *tail = (uint8_t *)vm->heap + new_bytes;
        size_t tail_len = old_bytes - new_bytes;
#if defined(__APPLE__) && defined(MADV_FREE)
        (void)madvise(tail, tail_len, MADV_FREE);
#elif defined(MADV_DONTNEED)
        (void)madvise(tail, tail_len, MADV_DONTNEED);
#endif
        vm->heap_cap = (uint32_t)aligned;
        heap_update_young_limit(vm);
      }
      return;
    }
    uint32_t *shrunk = buf_resize(
        vm->heap, (size_t)vm->heap_cap * sizeof(uint32_t),
        (size_t)target * sizeof(uint32_t), &vm->heap_mmap);
    if (shrunk) {
      vm->heap = shrunk;
      vm->heap_cap = (uint32_t)target;
      heap_update_young_limit(vm);
    }
  }
}

/*
 * Default collector: non-moving mark-sweep. Dead runs are coalesced into
 * free blocks; live objects keep their cell offsets, so no forwarding table,
 * no memmove and no root/property pointer rewriting are needed. Tail free
 * space is trimmed from heap_used immediately.
 */
static void heap_sweep_gc(VM *vm) {
  uint32_t old_used = vm->heap_used;
  if (old_used == 0) {
    vm->gc_young_start = 0;
    vm->gc_minor_since_major = 0;
    heap_update_young_limit(vm);
    return;
  }
  gc_mark_all(vm, old_used);
  free_list_clear(vm);

  uint32_t off = 0;
  uint32_t live_cells = 0;
  while (off < old_used) {
    uint32_t hdr = vm->heap[off];
    if (hj_kind(hdr) != HJ_FREE && (hdr & HJ_MARK)) {
      vm->heap[off] = hdr & ~HJ_MARK;
      uint32_t words = object_word_count(vm, hdr, off, old_used);
      live_cells += words;
      off += words;
      continue;
    }

    uint32_t run_start = off;
    uint32_t run_words = 0;
    while (off < old_used) {
      uint32_t h = vm->heap[off];
      uint32_t kind = hj_kind(h);
      uint32_t words;
      if (kind == HJ_FREE) {
        words = block_word_count(vm, h, off, old_used);
      } else if (h & HJ_MARK) {
        break;
      } else {
        words = object_word_count(vm, h, off, old_used);
      }
      run_words += words;
      off += words;
    }
    if (off == old_used) {
      /* Free tail: shrink the bump region instead of tracking a block. */
      vm->heap_used = run_start;
    } else {
      vm->heap[run_start] = header_for(HJ_FREE, run_words);
      if (run_words == 2u || run_words == 3u || run_words == 4u) {
        small_free_push(vm, run_start, run_words);
        vm->free_cells += run_words;
      } else {
        free_list_add(vm, run_start, run_words);
      }
    }
  }

  vm->gc_count++;
  vm->gc_last_live = live_cells;
  vm->gc_young_start = vm->heap_used;
  vm->gc_minor_since_major = 0;
  heap_update_young_limit(vm);
  gc_note_aux(vm);
  heap_maybe_shrink(vm);
  gc_sweep_fibers(vm);
}

typedef struct {
  VM *vm;
  uint32_t young_start;
  uint32_t old_used;
  uint32_t *chk;
  uint32_t nchk;
} MinorReloc;

static uint32_t minor_lookup(MinorReloc *mr, uint32_t cell) {
  VM *vm = mr->vm;
  uint32_t lo = 0;
  uint32_t hi = mr->nchk;
  while (lo + 1u < hi) {
    uint32_t mid = (lo + hi) / 2u;
    if (mr->chk[mid * 2u] <= cell) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  uint32_t off = mr->chk[lo * 2u];
  uint32_t dst = mr->chk[lo * 2u + 1u];
  while (off < cell) {
    uint32_t hdr = vm->heap[off];
    uint32_t kind = hj_kind(hdr);
    uint32_t words;
    if (kind == HJ_FREE) {
      words = block_word_count(vm, hdr, off, mr->old_used);
    } else {
      words = object_word_count(vm, hdr, off, mr->old_used);
      if (hdr & HJ_MARK) {
        dst += words;
      }
    }
    off += words;
  }
  if (cell >= mr->old_used || !(vm->heap[cell] & HJ_MARK)) {
    vm_fail(vm, "minor GC relocation of unmarked young cell %u", cell);
  }
  return dst;
}

static TjValue minor_reloc_value(MinorReloc *mr, TjValue v) {
  if (!tj_is_heap(v)) {
    return v;
  }
  uint32_t cell = tj_heap_cell(v);
  if (cell >= mr->young_start && cell < mr->old_used) {
    return tj_make_heap_ref(minor_lookup(mr, cell));
  }
  return v;
}

/*
 * Copying young-generation collection.  The young generation is the
 * contiguous object region [gc_young_start, heap_used) at the top of the
 * packed heap.  Reachable young objects are marked, displaced downward in
 * place (no semispace), and references from roots and the old generation are
 * rewritten.  A compact checkpoint table (one pair every >=64 cells) avoids a
 * full forwarding table, keeping transient GC memory tiny.
 */
static bool heap_minor_gc(VM *vm) {
  uint32_t old_used = vm->heap_used;
  uint32_t ys = vm->gc_young_start;
  if (ys >= old_used) {
    return false;
  }
  uint32_t young_len = old_used - ys;

  GcCtx gc;
  memset(&gc, 0, sizeof(gc));
  gc.vm = vm;
  gc.old_used = old_used;
  gc.minor = true;
  gc.young_start = ys;
  gc_mark_roots(&gc);
  uint32_t old_live = gc_scan_old_for_young(&gc);
  while (gc.work_len) {
    uint32_t cell = vm->gc_worklist[--gc.work_len];
    gc_scan_object(&gc, cell);
  }

  /* Build compact checkpoints while computing new positions. */
  uint32_t need_words = (young_len / 64u + 4u) * 2u;
  if (need_words > vm->gc_fwd_cap) {
    uint32_t *nf = buf_resize(
        vm->gc_fwd, (size_t)vm->gc_fwd_cap * sizeof(uint32_t),
        (size_t)need_words * sizeof(uint32_t), &vm->gc_fwd_mmap);
    if (!nf) {
      vm_fail(vm, "out of memory growing young GC checkpoint table");
    }
    vm->gc_fwd = nf;
    vm->gc_fwd_cap = need_words;
  }
  uint32_t *chk = vm->gc_fwd;
  uint32_t nchk = 0;
  uint32_t off = ys;
  uint32_t new_off = ys;
  uint32_t last_chk = ys;
  chk[0] = ys;
  chk[1] = ys;
  nchk = 1;
  while (off < old_used) {
    uint32_t hdr = vm->heap[off];
    uint32_t kind = hj_kind(hdr);
    if (kind == HJ_FREE) {
      uint32_t words = block_word_count(vm, hdr, off, old_used);
      off += words;
      continue;
    }
    uint32_t words = object_word_count(vm, hdr, off, old_used);
    if (hdr & HJ_MARK) {
      if (off - last_chk >= 64u) {
        if ((nchk + 1u) * 2u > need_words) {
          vm_fail(vm, "minor GC checkpoint table overflow");
        }
        chk[nchk * 2u] = off;
        chk[nchk * 2u + 1u] = new_off;
        nchk++;
        last_chk = off;
      }
      new_off += words;
    }
    off += words;
  }

  MinorReloc mr;
  memset(&mr, 0, sizeof(mr));
  mr.vm = vm;
  mr.young_start = ys;
  mr.old_used = old_used;
  mr.chk = chk;
  mr.nchk = nchk;

  /* Relocate roots. */
  for (uint32_t i = 0; i < vm->sp; i++) {
    vm->stack[i] = minor_reloc_value(&mr, vm->stack[i]);
  }
  if (vm->const_vals) {
    for (uint32_t i = 0; i < vm->prog->nconsts; i++) {
      vm->const_vals[i] = minor_reloc_value(&mr, vm->const_vals[i]);
    }
  }
  if (vm->globals) {
    for (uint32_t i = 0; i < vm->globals_cap; i++) {
      vm->globals[i] = minor_reloc_value(&mr, vm->globals[i]);
    }
  }
  if (vm->thrown_value != TJ_NIL) {
    vm->thrown_value = minor_reloc_value(&mr, vm->thrown_value);
  }
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->state == TJ_FIBER_DEAD || !f->gc_mark) {
      continue;
    }
    if (f != vm->current && f->stack) {
      for (uint32_t j = 0; j < f->sp; j++) {
        f->stack[j] = minor_reloc_value(&mr, f->stack[j]);
      }
    }
    f->start_env = minor_reloc_value(&mr, f->start_env);
    f->result = minor_reloc_value(&mr, f->result);
    f->yielded = minor_reloc_value(&mr, f->yielded);
    f->sent = minor_reloc_value(&mr, f->sent);
    f->thrown_value = minor_reloc_value(&mr, f->thrown_value);
    f->error_value = minor_reloc_value(&mr, f->error_value);
    f->uncaught_value = minor_reloc_value(&mr, f->uncaught_value);
  }

  /* Relocate pointers stored in old objects. */
  off = 0;
  while (off < ys) {
    uint32_t hdr = vm->heap[off];
    uint32_t kind = hj_kind(hdr);
    if (kind == HJ_FREE) {
      off += block_word_count(vm, hdr, off, ys);
      continue;
    }
    uint32_t words = object_word_count(vm, hdr, off, ys);
    uint32_t count = hj_object_field_count(hdr);
    if (kind == HJ_ARRAY) {
      for (uint32_t i = 0; i < count; i++) {
        vm->heap[off + 1u + i] =
            minor_reloc_value(&mr, vm->heap[off + 1u + i]);
      }
    } else if (kind == HJ_OBJECT) {
      TjValue *vals = vm->heap + off + hj_object_value_offset(hdr);
      for (uint32_t i = 0; i < count; i++) {
        vals[i] = minor_reloc_value(&mr, vals[i]);
      }
    } else if (kind == HJ_MAP) {
      vm->heap[off + 1u] =
          minor_reloc_value(&mr, vm->heap[off + 1u]);
      vm->heap[off + 2u] =
          minor_reloc_value(&mr, vm->heap[off + 2u]);
    } else if (kind == HJ_CLOSURE) {
      for (uint32_t i = 0; i < count; i++) {
        vm->heap[off + 2u + i] =
            minor_reloc_value(&mr, vm->heap[off + 2u + i]);
      }
    }
    off += words;
  }

  /* Relocate fields inside live young objects before moving them. */
  off = ys;
  while (off < old_used) {
    uint32_t hdr = vm->heap[off];
    uint32_t kind = hj_kind(hdr);
    if (kind == HJ_FREE) {
      off += block_word_count(vm, hdr, off, old_used);
      continue;
    }
    uint32_t words = object_word_count(vm, hdr, off, old_used);
    if (hdr & HJ_MARK) {
      uint32_t count = hj_object_field_count(hdr);
      if (kind == HJ_ARRAY) {
        for (uint32_t i = 0; i < count; i++) {
          vm->heap[off + 1u + i] =
              minor_reloc_value(&mr, vm->heap[off + 1u + i]);
        }
      } else if (kind == HJ_OBJECT) {
        TjValue *vals = vm->heap + off + hj_object_value_offset(hdr);
        for (uint32_t i = 0; i < count; i++) {
          vals[i] = minor_reloc_value(&mr, vals[i]);
        }
      } else if (kind == HJ_MAP) {
        vm->heap[off + 1u] =
            minor_reloc_value(&mr, vm->heap[off + 1u]);
        vm->heap[off + 2u] =
            minor_reloc_value(&mr, vm->heap[off + 2u]);
      } else if (kind == HJ_CLOSURE) {
        for (uint32_t i = 0; i < count; i++) {
          vm->heap[off + 2u + i] =
              minor_reloc_value(&mr, vm->heap[off + 2u + i]);
        }
      }
    }
    off += words;
  }

  /* Compact marked young objects downward in place. */
  uint32_t dst = ys;
  off = ys;
  while (off < old_used) {
    uint32_t hdr = vm->heap[off];
    uint32_t kind = hj_kind(hdr);
    if (kind == HJ_FREE) {
      off += block_word_count(vm, hdr, off, old_used);
      continue;
    }
    uint32_t words = object_word_count(vm, hdr, off, old_used);
    if (hdr & HJ_MARK) {
      if (dst != off) {
        memmove(vm->heap + dst, vm->heap + off,
                (size_t)words * sizeof(uint32_t));
      }
      vm->heap[dst] = hdr & ~HJ_MARK;
      dst += words;
    }
    off += words;
  }
  vm->heap_used = dst;
  vm->gc_count++;
  vm->gc_minor_count++;
  vm->gc_minor_since_major++;
  vm->gc_last_live = old_live + (dst - ys);
  gc_note_aux(vm);

  uint32_t budget =
      vm->gc_young_budget ? vm->gc_young_budget : TJ_YOUNG_BUDGET_WORDS;
  if (dst - ys > budget / 2u || vm->gc_minor_since_major >= 8u) {
    heap_sweep_gc(vm);
    return true;
  } else {
    heap_update_young_limit(vm);
    heap_maybe_shrink(vm);
    gc_sweep_fibers(vm);
    return false;
  }
}

/*
 * Fallback compactor: used only when the free list cannot satisfy an
 * allocation despite enough total free cells (fragmentation) or when the
 * free-list metadata grows too large. It restores a single packed region.
 */
static void heap_compact(VM *vm) {
  uint32_t old_used = vm->heap_used;
  if (old_used == 0) {
    free_list_clear(vm);
    return;
  }
  gc_mark_all(vm, old_used);

  if (old_used > vm->gc_fwd_cap) {
    uint32_t *nfwd = buf_resize(
        vm->gc_fwd, (size_t)vm->gc_fwd_cap * sizeof(uint32_t),
        (size_t)old_used * sizeof(uint32_t), &vm->gc_fwd_mmap);
    if (!nfwd) {
      vm_fail(vm, "out of memory growing GC forwarding table");
    }
    vm->gc_fwd = nfwd;
    vm->gc_fwd_cap = old_used;
  }
  uint32_t *fwd = vm->gc_fwd;

  uint32_t old = 0;
  uint32_t new_used = 0;
  while (old < old_used) {
    uint32_t hdr = vm->heap[old];
    uint32_t words = block_word_count(vm, hdr, old, old_used);
    if (hj_kind(hdr) != HJ_FREE && (hdr & HJ_MARK)) {
      fwd[old] = new_used;
      new_used += words;
    }
    old += words;
  }

  old = 0;
  while (old < old_used) {
    uint32_t hdr = vm->heap[old];
    uint32_t words = block_word_count(vm, hdr, old, old_used);
    if (hj_kind(hdr) != HJ_FREE && (hdr & HJ_MARK)) {
      uint32_t dst = fwd[old];
      if (dst != old) {
        memmove(vm->heap + dst, vm->heap + old,
                (size_t)words * sizeof(uint32_t));
      }
      vm->heap[dst] = hdr & ~HJ_MARK;
    }
    old += words;
  }

  GcCtx gc;
  memset(&gc, 0, sizeof(gc));
  gc.vm = vm;
  gc.old_used = old_used;
  for (uint32_t i = 0; i < vm->sp; i++) {
    vm->stack[i] = gc_relocate(&gc, fwd, vm->stack[i]);
  }
  if (vm->const_vals) {
    for (uint32_t i = 0; i < vm->prog->nconsts; i++) {
      vm->const_vals[i] = gc_relocate(&gc, fwd, vm->const_vals[i]);
    }
  }
  if (vm->globals) {
    for (uint32_t i = 0; i < vm->globals_cap; i++) {
      vm->globals[i] = gc_relocate(&gc, fwd, vm->globals[i]);
    }
  }
  if (vm->thrown_value != TJ_NIL) {
    vm->thrown_value = gc_relocate(&gc, fwd, vm->thrown_value);
  }
  for (uint32_t i = 0; i < vm->nfibers; i++) {
    TjFiber *f = vm->fibers[i];
    if (!f || f->state == TJ_FIBER_DEAD || !f->gc_mark) {
      continue;
    }
    if (f != vm->current && f->stack) {
      for (uint32_t j = 0; j < f->sp; j++) {
        f->stack[j] = gc_relocate(&gc, fwd, f->stack[j]);
      }
    }
    f->start_env = gc_relocate(&gc, fwd, f->start_env);
    f->result = gc_relocate(&gc, fwd, f->result);
    f->yielded = gc_relocate(&gc, fwd, f->yielded);
    f->sent = gc_relocate(&gc, fwd, f->sent);
    f->thrown_value = gc_relocate(&gc, fwd, f->thrown_value);
    f->error_value = gc_relocate(&gc, fwd, f->error_value);
    f->uncaught_value = gc_relocate(&gc, fwd, f->uncaught_value);
  }

  uint32_t cell = 0;
  while (cell < new_used) {
    uint32_t hdr = vm->heap[cell];
    uint32_t kind = hj_kind(hdr);
    uint32_t count = hj_object_field_count(hdr);
    if (kind == HJ_ARRAY) {
      for (uint32_t i = 0; i < count; i++) {
        vm->heap[cell + 1u + i] =
            gc_relocate(&gc, fwd, vm->heap[cell + 1u + i]);
      }
    } else if (kind == HJ_OBJECT) {
      TjValue *vals = vm->heap + cell + hj_object_value_offset(hdr);
      for (uint32_t i = 0; i < count; i++) {
        vals[i] = gc_relocate(&gc, fwd, vals[i]);
      }
    } else if (kind == HJ_MAP) {
      vm->heap[cell + 1u] =
          gc_relocate(&gc, fwd, vm->heap[cell + 1u]);
      vm->heap[cell + 2u] =
          gc_relocate(&gc, fwd, vm->heap[cell + 2u]);
    } else if (kind == HJ_CLOSURE) {
      for (uint32_t i = 0; i < count; i++) {
        vm->heap[cell + 2u + i] =
            gc_relocate(&gc, fwd, vm->heap[cell + 2u + i]);
      }
    }
    cell += object_word_count(vm, hdr, cell, new_used);
  }

  free_list_clear(vm);
  vm->heap_used = new_used;
  vm->gc_count++;
  vm->gc_last_live = new_used;
  vm->gc_young_start = new_used;
  vm->gc_minor_since_major = 0;
  heap_update_young_limit(vm);
  gc_note_aux(vm);
  heap_maybe_shrink(vm);
  gc_sweep_fibers(vm);
}

void heap_gc(VM *vm) {
  heap_sweep_gc(vm);
}

/* ========================================================================= */
/* Allocation                                                                */
/* ========================================================================= */

void heap_init(VM *vm) {
  vm->heap = NULL;
  vm->heap_used = 0;
  vm->heap_cap = 0;
  vm->heap_mmap = false;
  vm->heap_reserved = false;
  vm->heap_reserved_words = 0;
  vm->heap_peak_used = 0;
  vm->heap_peak_cap = 0;
  vm->heap_allocs = 0;
  vm->free_blocks = NULL;
  vm->nfree = 0;
  vm->free_cap = 0;
  vm->free_blocks_mmap = false;
  vm->free_cells = 0;
  vm->small_free2 = UINT32_MAX;
  vm->small_free3 = UINT32_MAX;
  vm->small_free4 = UINT32_MAX;
  vm->gc_count = 0;
  vm->gc_minor_count = 0;
  vm->gc_young_start = 0;
  vm->gc_young_limit = 0;
  vm->gc_young_budget = TJ_YOUNG_BUDGET_WORDS;
  vm->gc_minor_since_major = 0;
  vm->gc_last_live = 0;
  vm->gc_aux_peak_words = 0;
  vm->gc_fwd = NULL;
  vm->gc_fwd_cap = 0;
  vm->gc_fwd_mmap = false;
  vm->gc_worklist = NULL;
  vm->gc_worklist_cap = 0;
  vm->gc_worklist_mmap = false;
}

void heap_destroy(VM *vm) {
  if (vm->heap_reserved) {
    munmap(vm->heap, (size_t)vm->heap_reserved_words * sizeof(uint32_t));
  } else {
    buf_free(vm->heap, (size_t)vm->heap_cap * sizeof(uint32_t),
             vm->heap_mmap);
  }
  buf_free(vm->gc_fwd, (size_t)vm->gc_fwd_cap * sizeof(uint32_t),
           vm->gc_fwd_mmap);
  buf_free(vm->gc_worklist,
           (size_t)vm->gc_worklist_cap * sizeof(uint32_t),
           vm->gc_worklist_mmap);
  buf_free(vm->free_blocks, (size_t)vm->free_cap * sizeof(TjFreeBlock),
           vm->free_blocks_mmap);
  vm->heap = NULL;
  vm->gc_fwd = NULL;
  vm->gc_fwd_cap = 0;
  vm->gc_fwd_mmap = false;
  vm->gc_worklist = NULL;
  vm->gc_worklist_cap = 0;
  vm->gc_worklist_mmap = false;
  vm->free_blocks = NULL;
  vm->nfree = 0;
  vm->free_cap = 0;
  vm->free_blocks_mmap = false;
  vm->free_cells = 0;
  vm->small_free2 = UINT32_MAX;
  vm->small_free3 = UINT32_MAX;
  vm->small_free4 = UINT32_MAX;
  vm->heap_cap = 0;
  vm->heap_mmap = false;
  vm->heap_reserved = false;
  vm->heap_reserved_words = 0;
  vm->heap_used = 0;
}

static void heap_grow(VM *vm, uint32_t need) {
  if (need > HJ_DATA_MASK) {
    vm_fail(vm, "heap limit exceeded (27-bit heap metadata)");
  }
  uint64_t nc = vm->heap_cap ? (uint64_t)vm->heap_cap +
                                  (uint64_t)vm->heap_cap / 2u
                            : 64u;
  if (nc < need) {
    nc = need;
  }
  if (nc > HJ_DATA_MASK) {
    nc = need;
  }
  uint32_t new_cap = (uint32_t)nc;
  if (vm->heap_reserved ||
      (uint64_t)new_cap * sizeof(uint32_t) >= TJ_MMAP_THRESHOLD) {
    if (heap_grow_reserved(vm, new_cap)) {
      return;
    }
    if (vm->heap_reserved) {
      vm_fail(vm, "out of memory growing heap to %u cells", new_cap);
    }
  }
  uint32_t *nh = buf_resize(
      vm->heap, (size_t)vm->heap_cap * sizeof(uint32_t),
      (size_t)new_cap * sizeof(uint32_t), &vm->heap_mmap);
  if (!nh) {
    vm_fail(vm, "out of memory growing heap to %u cells", new_cap);
  }
  vm->heap = nh;
  vm->heap_cap = new_cap;
  if (vm->heap_cap > vm->heap_peak_cap) {
    vm->heap_peak_cap = vm->heap_cap;
  }
  heap_update_young_limit(vm);
}

static uint32_t heap_bump(VM *vm, uint32_t words, bool zero) {
  uint32_t cell = vm->heap_used;
  vm->heap_used += words;
  if (vm->heap_used > vm->heap_peak_used) {
    vm->heap_peak_used = vm->heap_used;
  }
  vm->heap_allocs++;
  if (zero) {
    memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
  }
  return cell;
}

static uint32_t heap_alloc_words_impl(VM *vm, uint32_t words, bool zero) {
  if (words == 0) {
    words = 1;
  }
  uint32_t cell;
  uint32_t budget = vm->gc_young_budget
                        ? vm->gc_young_budget
                        : TJ_YOUNG_BUDGET_WORDS;

  /* 1. Reuse an exact small block, then a general old-gen free block. */
  if ((words == 4u && vm->small_free4 == UINT32_MAX) ||
      (words == 3u && vm->small_free3 == UINT32_MAX)) {
    for (uint32_t k = 0; k < 32u; k++) {
      uint32_t fc = 0;
      if (!free_list_alloc(vm, words, &fc)) {
        break;
      }
      small_free_push(vm, fc, words);
      vm->free_cells += words;
    }
  }
  if ((words == 2u || words == 3u || words == 4u) &&
      small_free_pop(vm, words, &cell)) {
    vm->heap_allocs++;
    if (zero) {
      memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
    }
    return cell;
  }
  if (free_list_alloc(vm, words, &cell)) {
    vm->heap_allocs++;
    if (zero) {
      memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
    }
    return cell;
  }
  if (free_list_alloc(vm, words, &cell)) {
    vm->heap_allocs++;
    if (zero) {
      memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
    }
    return cell;
  }

  /* 2. Bump a fresh object into the bounded young-generation region. */
  if ((uint64_t)vm->heap_used + words <= vm->gc_young_limit) {
    return heap_bump(vm, words, zero);
  }

  /* 3. Young generation full: compact young survivors in place. */
  bool did_major = false;
  if (vm->gc_young_start < vm->heap_used) {
    if ((uint64_t)vm->gc_young_start <= (uint64_t)budget * 16u) {
      did_major = heap_minor_gc(vm);
    } else {
      heap_sweep_gc(vm);
      did_major = true;
    }
    if ((words == 2u || words == 3u || words == 4u) &&
        small_free_pop(vm, words, &cell)) {
      vm->heap_allocs++;
      if (zero) {
        memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
      }
      return cell;
    }
    if (free_list_alloc(vm, words, &cell)) {
      vm->heap_allocs++;
      if (zero) {
        memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
      }
      return cell;
    }
    if ((uint64_t)vm->heap_used + words <= vm->gc_young_limit) {
      return heap_bump(vm, words, zero);
    }
  }

  /* 4. Promote/purge the old generation with a full sweep. */
  if (!did_major) {
    heap_sweep_gc(vm);
  }
  if ((words == 2u || words == 3u || words == 4u) &&
      small_free_pop(vm, words, &cell)) {
    vm->heap_allocs++;
    if (zero) {
      memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
    }
    return cell;
  }
  if (vm->nfree > TJ_MAX_FREE_BLOCKS) {
    heap_compact(vm);
  }
  if (free_list_alloc(vm, words, &cell)) {
    vm->heap_allocs++;
    if (zero) {
      memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
    }
    return cell;
  }
  if ((uint64_t)vm->free_cells >= words) {
    heap_compact(vm);
    if (free_list_alloc(vm, words, &cell)) {
      vm->heap_allocs++;
      if (zero) {
        memset(vm->heap + cell, 0, (size_t)words * sizeof(uint32_t));
      }
      return cell;
    }
  }
  if ((uint64_t)vm->heap_used + words > vm->heap_cap) {
    heap_grow(vm, vm->heap_used + words);
  }
  cell = heap_bump(vm, words, zero);
  if (words > budget) {
    /* Oversized objects go straight to the old generation. */
    vm->gc_young_start = vm->heap_used;
  }
  heap_update_young_limit(vm);
  return cell;
}

uint32_t heap_alloc_words(VM *vm, uint32_t words) {
  return heap_alloc_words_impl(vm, words, true);
}

TjValue heap_make_string(VM *vm, const uint8_t *bytes, uint32_t len) {
  if (len > HJ_DATA_MASK - 4u) {
    vm_fail(vm, "string is too long");
  }
  uint32_t words = hj_string_words(len);
  uint32_t cell = heap_alloc_words(vm, words);
  vm->heap[cell] = header_for(HJ_STRING, len);
  if (len) {
    memcpy(cell_bytes(vm, cell + 1u), bytes, len);
  }
  return tj_make_heap_ref(cell);
}

TjValue heap_make_string_uninit(VM *vm, uint32_t len) {
  if (len > HJ_DATA_MASK - 4u) {
    vm_fail(vm, "string is too long");
  }
  uint32_t words = hj_string_words(len);
  uint32_t cell = heap_alloc_words(vm, words);
  vm->heap[cell] = header_for(HJ_STRING, len);
  return tj_make_heap_ref(cell);
}

static TjValue heap_make_number(VM *vm, uint32_t kind, uint32_t lo,
                                uint32_t hi, bool wide) {
  uint32_t words = hj_number_words(kind);
  uint32_t cell = heap_alloc_words_impl(vm, words, false);
  vm->heap[cell] = header_for(kind, 0);
  vm->heap[cell + 1u] = lo;
  if (wide) {
    vm->heap[cell + 2u] = hi;
  }
  return tj_make_heap_ref(cell);
}

TjValue heap_make_number_raw(VM *vm, uint32_t kind, uint64_t bits) {
  if (!hj_is_number_kind(kind)) {
    vm_fail(vm, "internal error: invalid numeric object kind %u", kind);
  }
  bool wide = hj_number_words(kind) == 3u;
  return heap_make_number(vm, kind, (uint32_t)bits, (uint32_t)(bits >> 32),
                          wide);
}

TjValue heap_make_i32(VM *vm, int32_t value) {
  return heap_make_number(vm, HJ_I32, (uint32_t)value, 0, false);
}

TjValue heap_make_u32(VM *vm, uint32_t value) {
  return heap_make_number(vm, HJ_U32, value, 0, false);
}

TjValue heap_make_i64(VM *vm, int64_t value) {
  uint64_t bits = (uint64_t)value;
  return heap_make_number(vm, HJ_I64, (uint32_t)bits, (uint32_t)(bits >> 32),
                          true);
}

TjValue heap_make_u64(VM *vm, uint64_t value) {
  return heap_make_number(vm, HJ_U64, (uint32_t)value,
                          (uint32_t)(value >> 32), true);
}

TjValue heap_make_f32(VM *vm, float value) {
  uint32_t bits = 0;
  memcpy(&bits, &value, sizeof(bits));
  return heap_make_number(vm, HJ_F32, bits, 0, false);
}

TjValue heap_make_f64(VM *vm, double value) {
  uint64_t bits = 0;
  memcpy(&bits, &value, sizeof(bits));
  return heap_make_number(vm, HJ_F64, (uint32_t)bits, (uint32_t)(bits >> 32),
                          true);
}

int heap_kind_of(VM *vm, TjValue value) {
  if (!tj_is_heap(value)) {
    return -1;
  }
  uint32_t cell = tj_heap_cell(value);
  if (cell >= vm->heap_used) {
    return -1;
  }
  return (int)hj_kind(vm->heap[cell]);
}

bool heap_string_view(VM *vm, TjValue value, const uint8_t **bytes,
                      uint32_t *len) {
  if (heap_kind_of(vm, value) != HJ_STRING) {
    return false;
  }
  uint32_t cell = tj_heap_cell(value);
  uint32_t hdr = vm->heap[cell];
  if (bytes) {
    *bytes = cell_bytes(vm, cell + 1u);
  }
  if (len) {
    *len = hj_count(hdr);
  }
  return true;
}

uint32_t heap_array_len(VM *vm, TjValue value) {
  if (heap_kind_of(vm, value) != HJ_ARRAY) {
    vm_fail(vm, "type error: expected array");
  }
  return hj_count(vm->heap[tj_heap_cell(value)]);
}

TjValue *heap_array_data(VM *vm, TjValue value) {
  if (heap_kind_of(vm, value) != HJ_ARRAY) {
    vm_fail(vm, "type error: expected array");
  }
  return vm->heap + tj_heap_cell(value) + 1u;
}

uint32_t heap_object_len(VM *vm, TjValue value) {
  if (heap_kind_of(vm, value) != HJ_OBJECT) {
    vm_fail(vm, "type error: expected object");
  }
  return hj_object_field_count(vm->heap[tj_heap_cell(value)]);
}

uint32_t heap_object_key_at(VM *vm, TjValue object, uint32_t index) {
  if (heap_kind_of(vm, object) != HJ_OBJECT) {
    vm_fail(vm, "type error: expected object");
  }
  uint32_t cell = tj_heap_cell(object);
  uint32_t hdr = vm->heap[cell];
  uint32_t count = hj_object_field_count(hdr);
  if (index >= count) {
    vm_fail(vm, "object field index out of range");
  }
  if (hj_object_compact(hdr)) {
    if (index == 0u) {
      return (hdr >> HJ_OBJECT_COMPACT_KEY_BITS) & 0xFFFu;
    }
    return hdr & 0xFFFu;
  }
  uint8_t *keys = cell_bytes(vm, cell + 1u);
  return (uint32_t)((uint16_t)keys[index * 2u] |
                    ((uint16_t)keys[index * 2u + 1u] << 8));
}

TjValue *heap_object_values(VM *vm, TjValue object, uint32_t *count) {
  if (heap_kind_of(vm, object) != HJ_OBJECT) {
    vm_fail(vm, "type error: expected object");
  }
  uint32_t cell = tj_heap_cell(object);
  uint32_t hdr = vm->heap[cell];
  if (count) {
    *count = hj_object_field_count(hdr);
  }
  return vm->heap + cell + hj_object_value_offset(hdr);
}

bool heap_object_get(VM *vm, TjValue object, uint32_t key, TjValue *out) {
  if (heap_kind_of(vm, object) != HJ_OBJECT) {
    vm_fail(vm, "type error: expected object");
  }
  uint32_t cell = tj_heap_cell(object);
  uint32_t hdr = vm->heap[cell];
  uint32_t count = hj_object_field_count(hdr);
  if (hj_object_compact(hdr)) {
    uint32_t k0 = (hdr >> HJ_OBJECT_COMPACT_KEY_BITS) & 0xFFFu;
    uint32_t k1 = hdr & 0xFFFu;
    if (count >= 1u && k0 == key) {
      if (out) *out = vm->heap[cell + 1u];
      return true;
    }
    if (count >= 2u && k1 == key) {
      if (out) *out = vm->heap[cell + 2u];
      return true;
    }
    return false;
  }
  uint8_t *keys = cell_bytes(vm, cell + 1u);
  uint32_t key_cells = (count + 1u) / 2u;
  TjValue *vals = vm->heap + cell + 1u + key_cells;
  for (uint32_t i = 0; i < count; i++) {
    uint16_t k = (uint16_t)((uint16_t)keys[i * 2u] |
                            ((uint16_t)keys[i * 2u + 1u] << 8));
    if (k == (uint16_t)key) {
      if (out) {
        *out = vals[i];
      }
      return true;
    }
  }
  return false;
}

bool heap_object_set(VM *vm, TjValue object, uint32_t key, TjValue value) {
  if (heap_kind_of(vm, object) != HJ_OBJECT) {
    vm_fail(vm, "type error: expected object");
  }
  uint32_t cell = tj_heap_cell(object);
  uint32_t hdr = vm->heap[cell];
  uint32_t count = hj_object_field_count(hdr);
  if (hj_object_compact(hdr)) {
    uint32_t k0 = (hdr >> HJ_OBJECT_COMPACT_KEY_BITS) & 0xFFFu;
    uint32_t k1 = hdr & 0xFFFu;
    if (count >= 1u && k0 == key) {
      vm->heap[cell + 1u] = value;
      return true;
    }
    if (count >= 2u && k1 == key) {
      vm->heap[cell + 2u] = value;
      return true;
    }
    return false;
  }
  uint8_t *keys = cell_bytes(vm, cell + 1u);
  uint32_t key_cells = (count + 1u) / 2u;
  TjValue *vals = vm->heap + cell + 1u + key_cells;
  for (uint32_t i = 0; i < count; i++) {
    uint16_t k = (uint16_t)((uint16_t)keys[i * 2u] |
                            ((uint16_t)keys[i * 2u + 1u] << 8));
    if (k == (uint16_t)key) {
      vals[i] = value;
      return true;
    }
  }
  return false;
}

bool heap_map_view(VM *vm, TjValue value, uint32_t *pairs, TjValue **data) {
  if (heap_kind_of(vm, value) != HJ_MAP) {
    return false;
  }
  uint32_t cell = tj_heap_cell(value);
  TjValue arr = vm->heap[cell + 1u];
  TjValue lenv = vm->heap[cell + 2u];
  if (!tj_is_heap(arr) || heap_kind_of(vm, arr) != HJ_ARRAY ||
      !tj_is_int(lenv)) {
    vm_fail(vm, "heap map is corrupt (bad backing store)");
  }
  uint32_t acell = tj_heap_cell(arr);
  uint32_t cap = hj_count(vm->heap[acell]) / 2u;
  int32_t n = tj_as_int(lenv);
  if (n < 0 || (uint32_t)n > cap) {
    vm_fail(vm, "heap map is corrupt (bad pair count)");
  }
  if (pairs) {
    *pairs = (uint32_t)n;
  }
  if (data) {
    *data = vm->heap + acell + 1u;
  }
  return true;
}

static bool map_key_eq(VM *vm, TjValue a, TjValue b) {
  if (a == b) {
    return true;
  }
  bool fa = false, fb = false;
  __int128 ia = 0, ib = 0;
  double da = 0.0, db = 0.0;
  bool na = false, nb = false;
  if (tj_is_int(a)) {
    ia = tj_as_int(a);
    da = (double)ia;
    na = true;
  } else if (tj_is_small_int(a)) {
    ia = tj_small_as_int(a);
    da = (double)ia;
    na = true;
  } else if (tj_is_heap(a)) {
    int kind = heap_kind_of(vm, a);
    if (hj_is_number_kind((uint32_t)kind)) {
      uint32_t cell = tj_heap_cell(a);
      uint32_t lo = vm->heap[cell + 1u];
      uint32_t hi = (kind == HJ_I64 || kind == HJ_U64 || kind == HJ_F64)
                        ? vm->heap[cell + 2u]
                        : 0u;
      uint64_t bits = (uint64_t)lo | ((uint64_t)hi << 32);
      na = true;
      switch (kind) {
        case HJ_I32: {
          int32_t x = 0;
          memcpy(&x, &lo, sizeof(x));
          ia = x;
          da = (double)x;
          break;
        }
        case HJ_U32:
          ia = (__int128)(uint64_t)lo;
          da = (double)lo;
          break;
        case HJ_I64: {
          int64_t x = 0;
          memcpy(&x, &bits, sizeof(x));
          ia = x;
          da = (double)x;
          break;
        }
        case HJ_U64:
          ia = (__int128)bits;
          da = (double)bits;
          break;
        case HJ_F32: {
          float x = 0.0f;
          memcpy(&x, &lo, sizeof(x));
          fa = true;
          da = (double)x;
          break;
        }
        case HJ_F64: {
          memcpy(&da, &bits, sizeof(da));
          fa = true;
          break;
        }
        default:
          break;
      }
    }
  }
  if (na) {
    if (tj_is_int(b)) {
      ib = tj_as_int(b);
      db = (double)ib;
      nb = true;
    } else if (tj_is_small_int(b)) {
      ib = tj_small_as_int(b);
      db = (double)ib;
      nb = true;
    } else if (tj_is_heap(b) &&
               hj_is_number_kind((uint32_t)heap_kind_of(vm, b))) {
      int kind = heap_kind_of(vm, b);
      uint32_t cell = tj_heap_cell(b);
      uint32_t lo = vm->heap[cell + 1u];
      uint32_t hi = (kind == HJ_I64 || kind == HJ_U64 || kind == HJ_F64)
                        ? vm->heap[cell + 2u]
                        : 0u;
      uint64_t bits = (uint64_t)lo | ((uint64_t)hi << 32);
      nb = true;
      switch (kind) {
        case HJ_I32: {
          int32_t x = 0;
          memcpy(&x, &lo, sizeof(x));
          ib = x;
          db = (double)x;
          break;
        }
        case HJ_U32:
          ib = (__int128)(uint64_t)lo;
          db = (double)lo;
          break;
        case HJ_I64: {
          int64_t x = 0;
          memcpy(&x, &bits, sizeof(x));
          ib = x;
          db = (double)x;
          break;
        }
        case HJ_U64:
          ib = (__int128)bits;
          db = (double)bits;
          break;
        case HJ_F32: {
          float x = 0.0f;
          memcpy(&x, &lo, sizeof(x));
          fb = true;
          db = (double)x;
          break;
        }
        case HJ_F64:
          memcpy(&db, &bits, sizeof(db));
          fb = true;
          break;
        default:
          break;
      }
    }
  }
  if (na && nb) {
    if (fa || fb) {
      return da == db;
    }
    return ia == ib;
  }
  if (tj_is_heap(a) && tj_is_heap(b)) {
    const uint8_t *sa = NULL;
    const uint8_t *sb = NULL;
    uint32_t la = 0;
    uint32_t lb = 0;
    if (heap_string_view(vm, a, &sa, &la) &&
        heap_string_view(vm, b, &sb, &lb)) {
      return la == lb && (la == 0 || memcmp(sa, sb, la) == 0);
    }
  }
  return false;
}

bool heap_map_get(VM *vm, TjValue map, TjValue key, TjValue *out) {
  uint32_t pairs = 0;
  TjValue *data = NULL;
  if (!heap_map_view(vm, map, &pairs, &data)) {
    return false;
  }
  for (uint32_t i = 0; i < pairs; i++) {
    if (map_key_eq(vm, data[i * 2u], key)) {
      if (out) {
        *out = data[i * 2u + 1u];
      }
      return true;
    }
  }
  return false;
}

bool heap_map_set(VM *vm, TjValue map, TjValue key, TjValue value) {
  if (heap_kind_of(vm, map) != HJ_MAP) {
    return false;
  }
  uint32_t pairs = 0;
  TjValue *data = NULL;
  heap_map_view(vm, map, &pairs, &data);
  for (uint32_t i = 0; i < pairs; i++) {
    if (map_key_eq(vm, data[i * 2u], key)) {
      data[i * 2u + 1u] = value;
      return true;
    }
  }
  uint32_t mcell = tj_heap_cell(map);
  TjValue arrv = vm->heap[mcell + 1u];
  uint32_t acell = tj_heap_cell(arrv);
  uint32_t cap = hj_count(vm->heap[acell]) / 2u;
  if (pairs < cap) {
    data[pairs * 2u] = key;
    data[pairs * 2u + 1u] = value;
    vm->heap[mcell + 2u] = tj_make_int((int32_t)(pairs + 1u));
    return true;
  }
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 3u);
  vm->stack[save] = map;
  vm->stack[save + 1u] = key;
  vm->stack[save + 2u] = value;
  vm->sp = save + 3u;
  uint32_t newcap = cap ? cap * 2u : 4u;
  uint32_t ncell = heap_alloc_words(vm, 1u + 2u * newcap);
  map = vm->stack[save];
  key = vm->stack[save + 1u];
  value = vm->stack[save + 2u];
  mcell = tj_heap_cell(map);
  arrv = vm->heap[mcell + 1u];
  acell = tj_heap_cell(arrv);
  TjValue *old_data = vm->heap + acell + 1u;
  vm->heap[ncell] = header_for(HJ_ARRAY, 2u * newcap);
  TjValue *new_data = vm->heap + ncell + 1u;
  for (uint32_t i = 0; i < 2u * newcap; i++) {
    new_data[i] = TJ_NIL;
  }
  for (uint32_t i = 0; i < pairs * 2u; i++) {
    new_data[i] = old_data[i];
  }
  new_data[pairs * 2u] = key;
  new_data[pairs * 2u + 1u] = value;
  vm->heap[mcell + 1u] = tj_make_heap_ref(ncell);
  vm->heap[mcell + 2u] = tj_make_int((int32_t)(pairs + 1u));
  vm->sp = save;
  return true;
}

bool heap_map_delete(VM *vm, TjValue map, TjValue key) {
  uint32_t pairs = 0;
  TjValue *data = NULL;
  if (!heap_map_view(vm, map, &pairs, &data)) {
    return false;
  }
  for (uint32_t i = 0; i < pairs; i++) {
    if (map_key_eq(vm, data[i * 2u], key)) {
      for (uint32_t j = i; j + 1u < pairs; j++) {
        data[j * 2u] = data[(j + 1u) * 2u];
        data[j * 2u + 1u] = data[(j + 1u) * 2u + 1u];
      }
      data[(pairs - 1u) * 2u] = TJ_NIL;
      data[(pairs - 1u) * 2u + 1u] = TJ_NIL;
      uint32_t mcell = tj_heap_cell(map);
      vm->heap[mcell + 2u] = tj_make_int((int32_t)(pairs - 1u));
      return true;
    }
  }
  return false;
}

TjValue heap_make_map(VM *vm, uint32_t capacity_pairs) {
  uint32_t cap = capacity_pairs ? capacity_pairs : 0u;
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 1u);
  uint32_t acell = heap_alloc_words(vm, 1u + cap * 2u);
  vm->heap[acell] = header_for(HJ_ARRAY, cap * 2u);
  for (uint32_t i = 0; i < cap * 2u; i++) {
    vm->heap[acell + 1u + i] = TJ_NIL;
  }
  vm->stack[save] = tj_make_heap_ref(acell);
  vm->sp = save + 1u;
  uint32_t mcell = heap_alloc_words(vm, 3u);
  TjValue arrv = vm->stack[save];
  vm->sp = save;
  vm->heap[mcell] = header_for(HJ_MAP, 0);
  vm->heap[mcell + 1u] = arrv;
  vm->heap[mcell + 2u] = tj_make_int(0);
  return tj_make_heap_ref(mcell);
}

TjValue heap_make_array_from_stack(VM *vm, uint32_t base, uint32_t count) {
  if (count > HJ_DATA_MASK - 1u) {
    vm_fail(vm, "array is too large");
  }
  uint32_t words = hj_array_words(count);
  uint32_t cell = heap_alloc_words(vm, words);
  vm->heap[cell] = header_for(HJ_ARRAY, count);
  if (count) {
    memcpy(vm->heap + cell + 1u, vm->stack + base,
           (size_t)count * sizeof(TjValue));
  }
  return tj_make_heap_ref(cell);
}

TjValue heap_make_object_from_stack(VM *vm, uint32_t pair_base,
                                    uint32_t pairs) {
  if (pairs > 0xFFFFu) {
    vm_fail(vm, "object has too many fields");
  }
  uint32_t compact_keys[2] = {0u, 0u};
  bool compact =
      pairs <= 2u && vm->prog->nkeys <= HJ_OBJECT_COMPACT_MAX_KEYS;
  if (compact) {
    for (uint32_t i = 0; i < pairs; i++) {
      TjValue key_val = vm->stack[pair_base + i * 2u];
      if (!tj_is_int(key_val)) {
        vm_fail(vm, "internal error: object key is not an integer");
      }
      int32_t key = tj_as_int(key_val);
      if (key < 0 || (uint32_t)key >= vm->prog->nkeys ||
          (uint32_t)key >= HJ_OBJECT_COMPACT_MAX_KEYS) {
        vm_fail(vm, "internal error: invalid object key id");
      }
      compact_keys[i] = (uint32_t)key;
    }
    uint32_t words = 1u + pairs;
    uint32_t cell = heap_alloc_words(vm, words);
    uint32_t hdr = ((uint32_t)HJ_OBJECT << HJ_KIND_SHIFT) |
                   HJ_OBJECT_COMPACT | (pairs << 24) |
                   (compact_keys[0] << HJ_OBJECT_COMPACT_KEY_BITS) |
                   compact_keys[1];
    vm->heap[cell] = hdr;
    for (uint32_t i = 0; i < pairs; i++) {
      vm->heap[cell + 1u + i] = vm->stack[pair_base + i * 2u + 1u];
    }
    return tj_make_heap_ref(cell);
  }
  uint32_t words = hj_object_words(pairs);
  uint32_t cell = heap_alloc_words(vm, words);
  vm->heap[cell] = header_for(HJ_OBJECT, pairs);
  uint8_t *keys = cell_bytes(vm, cell + 1u);
  uint32_t key_cells = (pairs + 1u) / 2u;
  TjValue *vals = vm->heap + cell + 1u + key_cells;
  for (uint32_t i = 0; i < pairs; i++) {
    TjValue key_val = vm->stack[pair_base + i * 2u];
    if (!tj_is_int(key_val)) {
      vm_fail(vm, "internal error: object key is not an integer");
    }
    int32_t key = tj_as_int(key_val);
    if (key < 0 || (uint32_t)key >= vm->prog->nkeys) {
      vm_fail(vm, "internal error: invalid object key id");
    }
    TjValue val = vm->stack[pair_base + i * 2u + 1u];
    keys[i * 2u] = (uint8_t)key;
    keys[i * 2u + 1u] = (uint8_t)((uint16_t)key >> 8);
    vals[i] = val;
  }
  return tj_make_heap_ref(cell);
}

TjValue heap_make_map_from_stack(VM *vm, uint32_t pair_base, uint32_t pairs) {
  if (pairs > (HJ_DATA_MASK - 1u) / 2u) {
    vm_fail(vm, "map has too many fields");
  }
  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 1u);
  TjValue arr = heap_make_array_from_stack(vm, pair_base, pairs * 2u);
  vm->stack[save] = arr;
  vm->sp = save + 1u;
  uint32_t cell = heap_alloc_words(vm, 3u);
  arr = vm->stack[save];
  vm->sp = save;
  vm->heap[cell] = header_for(HJ_MAP, 0);
  vm->heap[cell + 1u] = arr;
  vm->heap[cell + 2u] = tj_make_int((int32_t)pairs);
  return tj_make_heap_ref(cell);
}

TjValue heap_make_closure_from_stack(VM *vm, uint32_t fid,
                                     uint32_t env_base, uint32_t env_count) {
  uint64_t words64 = 2u + (uint64_t)env_count;
  if (words64 > HJ_DATA_MASK) {
    vm_fail(vm, "closure environment is too large");
  }
  uint32_t cell = heap_alloc_words(vm, (uint32_t)words64);
  vm->heap[cell] = header_for(HJ_CLOSURE, env_count);
  vm->heap[cell + 1u] = fid;
  if (env_count) {
    memcpy(vm->heap + cell + 2u, vm->stack + env_base,
           (size_t)env_count * sizeof(TjValue));
  }
  return tj_make_heap_ref(cell);
}

TjValue heap_make_regex(VM *vm, const uint8_t *pattern, uint32_t len,
                        uint32_t flags) {
  if (len > HJ_DATA_MASK - 4u) {
    vm_fail(vm, "regex pattern is too long");
  }
  uint32_t words = hj_regex_words(len);
  uint32_t cell = heap_alloc_words(vm, words);
  vm->heap[cell] = header_for(HJ_REGEX, len);
  vm->heap[cell + 1u] = flags;
  uint8_t *dst = (uint8_t *)(vm->heap + cell + 2u);
  if (len) {
    memcpy(dst, pattern, len);
  }
  return tj_make_heap_ref(cell);
}

bool heap_regex_view(VM *vm, TjValue value, const uint8_t **pattern,
                     uint32_t *len, uint32_t *flags) {
  if (heap_kind_of(vm, value) != HJ_REGEX) {
    return false;
  }
  uint32_t cell = tj_heap_cell(value);
  if (pattern) {
    *pattern = (const uint8_t *)(vm->heap + cell + 2u);
  }
  if (len) {
    *len = hj_count(vm->heap[cell]);
  }
  if (flags) {
    *flags = vm->heap[cell + 1u];
  }
  return true;
}

TjValue heap_make_fiber(VM *vm, uint32_t index) {
  uint32_t cell = heap_alloc_words(vm, hj_fiber_words());
  vm->heap[cell] = header_for(HJ_FIBER, 0);
  vm->heap[cell + 1u] = index;
  return tj_make_heap_ref(cell);
}

bool heap_fiber_view(VM *vm, TjValue value, uint32_t *index) {
  if (heap_kind_of(vm, value) != HJ_FIBER) {
    return false;
  }
  uint32_t cell = tj_heap_cell(value);
  if (index) {
    *index = vm->heap[cell + 1u];
  }
  return true;
}

TjValue heap_make_typed_array(VM *vm, TjNumKind elem_kind, uint32_t count) {
  if ((int)elem_kind < (int)NUM_INT29 || (int)elem_kind > (int)NUM_F64 ||
      hj_typed_elem_size((uint32_t)elem_kind) == 0) {
    vm_fail(vm, "internal error: invalid typed array element kind");
  }
  if (count > HJ_DATA_MASK) {
    vm_fail(vm, "typed array is too large");
  }
  uint64_t words64 = hj_typed_array_words64((uint32_t)elem_kind, count);
  if (words64 > HJ_DATA_MASK) {
    vm_fail(vm, "typed array is too large");
  }
  uint32_t cell = heap_alloc_words(vm, (uint32_t)words64);
  vm->heap[cell] = header_for(HJ_TYPED_ARRAY, count);
  vm->heap[cell + 1u] = (uint32_t)elem_kind;
  return tj_make_heap_ref(cell);
}

bool heap_typed_array_view(VM *vm, TjValue value, TjNumKind *elem_kind,
                           uint32_t *count, uint8_t **data) {
  if (heap_kind_of(vm, value) != HJ_TYPED_ARRAY) {
    return false;
  }
  uint32_t cell = tj_heap_cell(value);
  uint32_t ek = vm->heap[cell + 1u];
  if (hj_is_raw_marker(ek)) {
    return false;
  }
  if (hj_typed_elem_size(ek) == 0) {
    vm_fail(vm, "heap typed array has invalid element kind");
  }
  if (elem_kind) {
    *elem_kind = (TjNumKind)ek;
  }
  if (count) {
    *count = hj_count(vm->heap[cell]);
  }
  if (data) {
    *data = (uint8_t *)(vm->heap + cell + 2u);
  }
  return true;
}

static bool raw_ptr_view_impl(VM *vm, TjValue value, bool want_slice,
                              TjNumKind *elem_kind, uintptr_t *addr,
                              uint32_t *count) {
  if (heap_kind_of(vm, value) != HJ_TYPED_ARRAY) {
    return false;
  }
  uint32_t cell = tj_heap_cell(value);
  uint32_t marker = vm->heap[cell + 1u];
  bool is_slice = hj_is_raw_slice_marker(marker);
  bool is_ptr = hj_is_raw_ptr_marker(marker);
  if (want_slice ? !is_slice : !is_ptr) {
    return false;
  }
  uint32_t base = is_slice ? HJ_RAW_SLICE_MARK : HJ_RAW_PTR_MARK;
  TjNumKind ek = (TjNumKind)(marker - base);
  if (ek < NUM_INT29 || ek > NUM_F64) {
    return false;
  }
  uint64_t a = (uint64_t)vm->heap[cell + 2u] |
               ((uint64_t)vm->heap[cell + 3u] << 32);
  if (elem_kind) {
    *elem_kind = ek;
  }
  if (addr) {
    *addr = (uintptr_t)a;
  }
  if (count) {
    *count = is_slice ? hj_count(vm->heap[cell]) : 0u;
  }
  return true;
}

TjValue heap_make_raw_ptr(VM *vm, TjNumKind elem_kind, uintptr_t addr) {
  if ((int)elem_kind < (int)NUM_INT29 || (int)elem_kind > (int)NUM_F64) {
    vm_fail(vm, "internal error: invalid raw_ptr element kind");
  }
  /*
   * Raw wrappers live in the exact-size small_free4 pool once sweep has
   * reclaimed dead wrappers, and every word below is initialized.  Avoid a
   * redundant zero-fill on both the pooled and bump paths.
   */
  uint32_t cell = heap_alloc_words_impl(vm, 4u, false);
  vm->heap[cell] = header_for(HJ_TYPED_ARRAY, 0);
  vm->heap[cell + 1u] = HJ_RAW_PTR_MARK + (uint32_t)elem_kind;
  uint64_t bits = (uint64_t)addr;
  vm->heap[cell + 2u] = (uint32_t)bits;
  vm->heap[cell + 3u] = (uint32_t)(bits >> 32);
  return tj_make_heap_ref(cell);
}

TjValue heap_make_raw_slice(VM *vm, TjNumKind elem_kind, uintptr_t addr,
                            uint32_t count) {
  if ((int)elem_kind < (int)NUM_INT29 || (int)elem_kind > (int)NUM_F64) {
    vm_fail(vm, "internal error: invalid raw_slice element kind");
  }
  if (count > HJ_DATA_MASK) {
    vm_fail(vm, "raw_slice is too large");
  }
  uint32_t cell = heap_alloc_words_impl(vm, 4u, false);
  vm->heap[cell] = header_for(HJ_TYPED_ARRAY, count);
  vm->heap[cell + 1u] = HJ_RAW_SLICE_MARK + (uint32_t)elem_kind;
  uint64_t bits = (uint64_t)addr;
  vm->heap[cell + 2u] = (uint32_t)bits;
  vm->heap[cell + 3u] = (uint32_t)(bits >> 32);
  return tj_make_heap_ref(cell);
}

bool heap_raw_ptr_view(VM *vm, TjValue value, TjNumKind *elem_kind,
                       uintptr_t *addr) {
  return raw_ptr_view_impl(vm, value, false, elem_kind, addr, NULL);
}

bool heap_raw_slice_view(VM *vm, TjValue value, TjNumKind *elem_kind,
                         uintptr_t *addr, uint32_t *count) {
  return raw_ptr_view_impl(vm, value, true, elem_kind, addr, count);
}

bool heap_is_raw_value(VM *vm, TjValue value) {
  return heap_raw_ptr_view(vm, value, NULL, NULL) ||
         heap_raw_slice_view(vm, value, NULL, NULL, NULL);
}

bool heap_closure_view(VM *vm, TjValue value, uint32_t *fid,
                       uint32_t *env_count, TjValue **env) {
  if (heap_kind_of(vm, value) != HJ_CLOSURE) {
    return false;
  }
  uint32_t cell = tj_heap_cell(value);
  uint32_t count = hj_count(vm->heap[cell]);
  if (fid) {
    *fid = vm->heap[cell + 1u];
  }
  if (env_count) {
    *env_count = count;
  }
  if (env) {
    *env = vm->heap + cell + 2u;
  }
  return true;
}

TjValue heap_make_cstruct(VM *vm, uint32_t sid) {
  if (sid >= vm->prog->nffi_structs) {
    vm_fail(vm, "internal error: invalid C struct type id %u", sid);
  }
  uint32_t size = vm->prog->ffi_structs[sid].size;
  uint32_t words = 1u + (size + 3u) / 4u;
  uint32_t cell = heap_alloc_words(vm, words);
  vm->heap[cell] = header_for(HJ_CSTRUCT, sid);
  if (words > 1u) {
    memset(vm->heap + cell + 1u, 0, (size_t)(words - 1u) * sizeof(uint32_t));
  }
  return tj_make_heap_ref(cell);
}

uint32_t *heap_cstruct_data(VM *vm, TjValue value, uint32_t *sid) {
  if (heap_kind_of(vm, value) != HJ_CSTRUCT) {
    return NULL;
  }
  uint32_t cell = tj_heap_cell(value);
  uint32_t id = hj_count(vm->heap[cell]);
  if (id >= vm->prog->nffi_structs) {
    return NULL;
  }
  if (sid) {
    *sid = id;
  }
  return vm->heap + cell + 1u;
}

TjValue heap_concat_strings(VM *vm, TjValue a, TjValue b) {
  uint32_t la = 0;
  uint32_t lb = 0;
  if (!heap_string_view(vm, a, NULL, &la) ||
      !heap_string_view(vm, b, NULL, &lb)) {
    vm_fail(vm, "internal error: string concatenation on non-strings");
  }
  uint64_t total64 = (uint64_t)la + lb;
  if (total64 > HJ_DATA_MASK - 4u) {
    vm_fail(vm, "concatenated string is too long");
  }
  uint32_t total = (uint32_t)total64;
  uint32_t words = hj_string_words(total);

  uint32_t save = vm->sp;
  vm_ensure_stack(vm, save + 2u);
  vm->stack[save] = a;
  vm->stack[save + 1u] = b;
  vm->sp = save + 2u;

  uint32_t cell = heap_alloc_words(vm, words);
  a = vm->stack[save];
  b = vm->stack[save + 1u];
  vm->sp = save;

  const uint8_t *sa = NULL;
  const uint8_t *sb = NULL;
  if (!heap_string_view(vm, a, &sa, &la) ||
      !heap_string_view(vm, b, &sb, &lb)) {
    vm_fail(vm, "internal error: string moved during concat");
  }
  vm->heap[cell] = header_for(HJ_STRING, total);
  uint8_t *dst = cell_bytes(vm, cell + 1u);
  if (la) {
    memcpy(dst, sa, la);
  }
  if (lb) {
    memcpy(dst + la, sb, lb);
  }
  return tj_make_heap_ref(cell);
}

uint32_t heap_object_count(VM *vm) {
  uint32_t count = 0;
  uint32_t cell = 0;
  while (cell < vm->heap_used) {
    uint32_t hdr = vm->heap[cell];
    uint32_t words = block_word_count(vm, hdr, cell, vm->heap_used);
    if (hj_kind(hdr) != HJ_FREE) {
      count++;
    }
    cell += words;
  }
  return count;
}
