#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "os.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO 2
#endif

#if defined(__linux__)
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
static int os_pidfd_open(pid_t pid) {
  return (int)syscall(SYS_pidfd_open, pid, 0);
}
#endif

/* ------------------------------------------------------------------------- */
/* Small allocation / byte helpers                                           */
/* ------------------------------------------------------------------------- */

static void *os_xmalloc(size_t n) {
  void *p = malloc(n ? n : 1u);
  if (!p) {
    fprintf(stderr, "tinyjit: fatal: out of memory\n");
    exit(2);
  }
  return p;
}

static void *os_xrealloc(void *p, size_t n) {
  void *q = realloc(p, n ? n : 1u);
  if (!q) {
    fprintf(stderr, "tinyjit: fatal: out of memory\n");
    exit(2);
  }
  return q;
}

static char *os_memdup0(const uint8_t *p, uint32_t len) {
  char *s = os_xmalloc((size_t)len + 1u);
  if (len) {
    memcpy(s, p, len);
  }
  s[len] = '\0';
  return s;
}

typedef struct {
  uint8_t *data;
  size_t len;
  size_t cap;
} ByteBuf;

static void bb_reserve(ByteBuf *b, size_t extra) {
  if (b->len + extra <= b->cap) {
    return;
  }
  size_t nc = b->cap ? b->cap : 256u;
  while (nc < b->len + extra) {
    nc *= 2u;
  }
  b->data = os_xrealloc(b->data, nc);
  b->cap = nc;
}

static void bb_append(ByteBuf *b, const void *p, size_t n) {
  if (n == 0) {
    return;
  }
  bb_reserve(b, n);
  memcpy(b->data + b->len, p, n);
  b->len += n;
}

static void bb_append_byte(ByteBuf *b, uint8_t c) {
  bb_reserve(b, 1u);
  b->data[b->len++] = c;
}

static uint8_t *value_bytes(VM *vm, TjValue v, uint32_t *len) {
  const uint8_t *bytes = NULL;
  uint32_t n = 0;
  if (heap_string_view(vm, v, &bytes, &n)) {
    *len = n;
    return (uint8_t *)bytes;
  }
  uint8_t *data = NULL;
  if (heap_typed_array_view(vm, v, NULL, &n, &data)) {
    *len = n;
    return data;
  }
  return NULL;
}

static char *arg_cstr(VM *vm, uint32_t arg_base, uint32_t index,
                      const char *what, uint32_t *out_len) {
  if (arg_base + index >= vm->sp) {
    vm_fail(vm, "%s missing argument %u", what, index + 1u);
  }
  const uint8_t *b = NULL;
  uint32_t l = 0;
  if (!heap_string_view(vm, vm->stack[arg_base + index], &b, &l)) {
    vm_fail(vm, "%s expects a string", what);
  }
  if (out_len) {
    *out_len = l;
  }
  return os_memdup0(b, l);
}

static int64_t value_to_i64(VM *vm, TjValue v, const char *what) {
  switch (tj_tag(v)) {
    case TJ_TAG_INT:
      return tj_as_int(v);
    case TJ_TAG_SMALL_INT:
      return tj_small_as_int(v);
    case TJ_TAG_HEAP: {
      int kind = heap_kind_of(vm, v);
      uint32_t cell = tj_heap_cell(v);
      uint64_t bits = vm->heap[cell + 1u];
      if (kind == HJ_I32) {
        int32_t x = 0;
        uint32_t b = (uint32_t)bits;
        memcpy(&x, &b, sizeof(x));
        return x;
      }
      if (kind == HJ_U32) {
        return (uint32_t)bits;
      }
      if (kind == HJ_I64 || kind == HJ_U64) {
        bits |= (uint64_t)vm->heap[cell + 2u] << 32;
        if (kind == HJ_I64) {
          int64_t x = 0;
          memcpy(&x, &bits, sizeof(x));
          return x;
        }
        return (int64_t)bits;
      }
      break;
    }
    default:
      break;
  }
  vm_fail(vm, "%s expects an integer", what);
}

static int32_t value_to_i32(VM *vm, TjValue v, const char *what) {
  int64_t x = value_to_i64(vm, v, what);
  if (x < INT32_MIN || x > INT32_MAX) {
    vm_fail(vm, "%s integer is out of range", what);
  }
  return (int32_t)x;
}

static TjValue make_i64(VM *vm, int64_t x) {
  if (x >= TJ_INT_MIN && x <= TJ_INT_MAX) {
    return tj_make_int((int32_t)x);
  }
  return heap_make_i64(vm, x);
}

static TjValue make_string(VM *vm, const void *p, size_t n) {
  if (n > UINT32_MAX) {
    vm_fail(vm, "string is too large");
  }
  return heap_make_string(vm, (const uint8_t *)p, (uint32_t)n);
}

/*
 * Reserve a stack-root region.  Existing slots up to `vm->sp` stay valid and
 * every new slot starts as NIL so a collection sees only valid TjValues.
 */
static uint32_t roots_begin(VM *vm, uint32_t count) {
  uint32_t base = vm->sp;
  vm_ensure_stack(vm, base + count);
  for (uint32_t i = 0; i < count; i++) {
    vm->stack[base + i] = TJ_NIL;
  }
  vm->sp = base + count;
  return base;
}

/* Fetch a key from a map without allocating a temporary key string. */
static bool map_get_cstr(VM *vm, TjValue map, const char *key, TjValue *out) {
  uint32_t pairs = 0;
  TjValue *data = NULL;
  if (!heap_map_view(vm, map, &pairs, &data)) {
    return false;
  }
  size_t klen = strlen(key);
  for (uint32_t i = 0; i < pairs; i++) {
    const uint8_t *kb = NULL;
    uint32_t kl = 0;
    if (heap_string_view(vm, data[i * 2u], &kb, &kl) && kl == klen &&
        (klen == 0 || memcmp(kb, key, klen) == 0)) {
      *out = data[i * 2u + 1u];
      return true;
    }
  }
  return false;
}

static bool object_get_cstr(VM *vm, TjValue obj, const char *key,
                            TjValue *out) {
  if (heap_kind_of(vm, obj) != HJ_OBJECT) {
    return false;
  }
  uint32_t count = heap_object_len(vm, obj);
  TjValue *vals = heap_object_values(vm, obj, NULL);
  size_t klen = strlen(key);
  for (uint32_t i = 0; i < count; i++) {
    uint32_t kid = heap_object_key_at(vm, obj, i);
    if (kid >= vm->prog->nkeys) {
      continue;
    }
    TjKey *tk = &vm->prog->keys[kid];
    if (tk->len == klen &&
        (klen == 0 || memcmp(vm->prog->names + tk->off, key, klen) == 0)) {
      *out = vals[i];
      return true;
    }
  }
  return false;
}

static bool options_get_cstr(VM *vm, TjValue opts, const char *key,
                             TjValue *out) {
  int kind = heap_kind_of(vm, opts);
  if (kind == HJ_MAP) {
    return map_get_cstr(vm, opts, key, out);
  }
  if (kind == HJ_OBJECT) {
    return object_get_cstr(vm, opts, key, out);
  }
  return false;
}

static bool options_like(VM *vm, TjValue v) {
  int kind = heap_kind_of(vm, v);
  return kind == HJ_MAP || kind == HJ_OBJECT;
}

static bool map_set_cstr(VM *vm, TjValue map, const char *key,
                         TjValue value) {
  uint32_t save = vm->sp;
  uint32_t base = roots_begin(vm, 3u);
  vm->stack[base] = map;
  vm->stack[base + 1u] = make_string(vm, key, strlen(key));
  vm->stack[base + 2u] = value;
  bool ok = heap_map_set(vm, vm->stack[base], vm->stack[base + 1u],
                         vm->stack[base + 2u]);
  vm->sp = save;
  return ok;
}

/* ------------------------------------------------------------------------- */
/* Process / pipes / environment                                             */
/* ------------------------------------------------------------------------- */

typedef struct {
  char **items;
  size_t count;
  size_t cap;
} StrList;

static void sl_push(StrList *l, char *s) {
  if (l->count + 1u >= l->cap) {
    size_t nc = l->cap ? l->cap * 2u : 8u;
    l->items = os_xrealloc(l->items, nc * sizeof(char *));
    l->cap = nc;
  }
  l->items[l->count++] = s;
  l->items[l->count] = NULL;
}

static void sl_free(StrList *l) {
  if (!l->items) {
    return;
  }
  for (size_t i = 0; i < l->count; i++) {
    free(l->items[i]);
  }
  free(l->items);
  l->items = NULL;
  l->count = 0;
  l->cap = 0;
}

typedef struct {
  char *program;       /* for shell: command text, direct: executable */
  StrList argv;
  bool use_shell;
  char *cwd;
  StrList env_keys;
  StrList env_vals;
  uint8_t *input;
  size_t input_len;
  int timeout_ms;
} SpawnSpec;

static void spawn_spec_free(SpawnSpec *s) {
  free(s->program);
  sl_free(&s->argv);
  free(s->cwd);
  sl_free(&s->env_keys);
  sl_free(&s->env_vals);
  free(s->input);
  memset(s, 0, sizeof(*s));
}

static void parse_env_map(VM *vm, TjValue envv, SpawnSpec *spec,
                          const char *what) {
  int kind = heap_kind_of(vm, envv);
  if (kind == HJ_MAP) {
    uint32_t pairs = 0;
    TjValue *data = NULL;
    heap_map_view(vm, envv, &pairs, &data);
    for (uint32_t i = 0; i < pairs; i++) {
      const uint8_t *kb = NULL;
      const uint8_t *vb = NULL;
      uint32_t kl = 0;
      uint32_t vl = 0;
      if (!heap_string_view(vm, data[i * 2u], &kb, &kl)) {
        vm_fail(vm, "%s env keys must be strings", what);
      }
      if (!heap_string_view(vm, data[i * 2u + 1u], &vb, &vl)) {
        vm_fail(vm, "%s env values must be strings", what);
      }
      /* Copy both before any GC can move the backing map. */
      sl_push(&spec->env_keys, os_memdup0(kb, kl));
      sl_push(&spec->env_vals, os_memdup0(vb, vl));
    }
    return;
  }
  if (kind != HJ_OBJECT) {
    vm_fail(vm, "%s env option expects a map or object", what);
  }
  uint32_t count = heap_object_len(vm, envv);
  TjValue *vals = heap_object_values(vm, envv, NULL);
  for (uint32_t i = 0; i < count; i++) {
    uint32_t kid = heap_object_key_at(vm, envv, i);
    if (kid >= vm->prog->nkeys) {
      vm_fail(vm, "%s env object has an invalid key", what);
    }
    TjKey *tk = &vm->prog->keys[kid];
    const uint8_t *vb = NULL;
    uint32_t vl = 0;
    if (!heap_string_view(vm, vals[i], &vb, &vl)) {
      vm_fail(vm, "%s env values must be strings", what);
    }
    sl_push(&spec->env_keys,
            os_memdup0((const uint8_t *)(vm->prog->names + tk->off), tk->len));
    sl_push(&spec->env_vals, os_memdup0(vb, vl));
  }
}

static void parse_spawn_args(VM *vm, uint32_t arg_base, uint32_t argc,
                             const char *what, SpawnSpec *spec) {
  memset(spec, 0, sizeof(*spec));
  uint32_t dummy = 0;
  spec->program = arg_cstr(vm, arg_base, 0, what, &dummy);
  spec->timeout_ms = 30000;
  if (argc >= 2u) {
    TjValue a1 = vm->stack[arg_base + 1u];
    int k1 = heap_kind_of(vm, a1);
    if (k1 == HJ_ARRAY) {
      spec->use_shell = false;
      uint32_t n = heap_array_len(vm, a1);
      TjValue *items = heap_array_data(vm, a1);
      for (uint32_t i = 0; i < n; i++) {
        const uint8_t *b = NULL;
        uint32_t l = 0;
        if (!heap_string_view(vm, items[i], &b, &l)) {
          vm_fail(vm, "%s argument array must contain strings", what);
        }
        sl_push(&spec->argv, os_memdup0(b, l));
      }
    } else if (options_like(vm, a1)) {
      spec->use_shell = true;
      /* options map in position 1 */
    } else if (heap_kind_of(vm, a1) == HJ_STRING) {
      spec->use_shell = false;
      const uint8_t *b = NULL;
      uint32_t l = 0;
      heap_string_view(vm, a1, &b, &l);
      sl_push(&spec->argv, os_memdup0(b, l));
      /* Additional string positional args in slot 2 are handled below. */
    } else {
      spec->use_shell = true;
      spec->timeout_ms = value_to_i32(vm, a1, what);
    }
  } else {
    spec->use_shell = true;
  }

  TjValue opts = TJ_NIL;
  if (argc >= 2u && options_like(vm, vm->stack[arg_base + 1u])) {
    opts = vm->stack[arg_base + 1u];
  }
  if (argc >= 3u) {
    TjValue a2 = vm->stack[arg_base + 2u];
    if (options_like(vm, a2)) {
      opts = a2;
    } else {
      spec->timeout_ms = value_to_i32(vm, a2, what);
    }
  }
  if (argc >= 3u && options_like(vm, vm->stack[arg_base + 2u]) &&
      argc >= 4u) {
    spec->timeout_ms = value_to_i32(vm, vm->stack[arg_base + 3u], what);
  }
  if (opts != TJ_NIL) {
    TjValue v = TJ_NIL;
    if (options_get_cstr(vm, opts, "timeout_ms", &v) ||
        options_get_cstr(vm, opts, "timeout", &v)) {
      spec->timeout_ms = value_to_i32(vm, v, what);
    }
    if (options_get_cstr(vm, opts, "cwd", &v)) {
      const uint8_t *b = NULL;
      uint32_t l = 0;
      if (!heap_string_view(vm, v, &b, &l)) {
        vm_fail(vm, "%s cwd must be a string", what);
      }
      spec->cwd = os_memdup0(b, l);
    }
    if (options_get_cstr(vm, opts, "env", &v)) {
      parse_env_map(vm, v, spec, what);
    }
    if (options_get_cstr(vm, opts, "stdin", &v)) {
      uint32_t l = 0;
      uint8_t *b = value_bytes(vm, v, &l);
      if (!b && !heap_string_view(vm, v, &(const uint8_t *){NULL}, &l)) {
        vm_fail(vm, "%s stdin must be a string or byte array", what);
      }
      const uint8_t *sb = NULL;
      uint32_t sl = 0;
      if (heap_string_view(vm, v, &sb, &sl)) {
        spec->input = os_xmalloc(sl ? sl : 1u);
        if (sl) memcpy(spec->input, sb, sl);
        spec->input_len = sl;
      } else {
        uint8_t *tb = value_bytes(vm, v, &sl);
        spec->input = os_xmalloc(sl ? sl : 1u);
        if (sl) memcpy(spec->input, tb, sl);
        spec->input_len = sl;
      }
    }
    if (options_get_cstr(vm, opts, "args", &v)) {
      uint32_t n = heap_array_len(vm, v);
      TjValue *items = heap_array_data(vm, v);
      sl_free(&spec->argv);
      spec->use_shell = false;
      for (uint32_t i = 0; i < n; i++) {
        const uint8_t *b = NULL;
        uint32_t l = 0;
        if (!heap_string_view(vm, items[i], &b, &l)) {
          vm_fail(vm, "%s args must contain strings", what);
        }
        sl_push(&spec->argv, os_memdup0(b, l));
      }
    }
  }
  if (spec->timeout_ms < 0) {
    spec->timeout_ms = 0;
  }
}

static void close_fd_quiet(int fd) {
  if (fd >= 0) {
    (void)close(fd);
  }
}

static void set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) {
    (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  }
}

static int write_all_fd(int fd, const uint8_t *p, size_t n,
                        int timeout_ms) {
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(fd, p + off, n - off);
    if (w > 0) {
      off += (size_t)w;
      continue;
    }
    if (w < 0 && errno == EINTR) {
      continue;
    }
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      struct pollfd pfd;
      pfd.fd = fd;
      pfd.events = POLLOUT;
      pfd.revents = 0;
      int pr = poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : -1);
      if (pr <= 0) {
        return -1;
      }
      continue;
    }
    return -1;
  }
  return (int)(off > INT_MAX ? INT_MAX : off);
}

typedef struct {
  pid_t pid;
  int fd_in;
  int fd_out;
  int fd_err;
  bool use_shell;
} Spawned;

static bool spawn_process(VM *vm, SpawnSpec *spec, const char *what,
                          Spawned *out) {
  memset(out, 0, sizeof(*out));
  out->fd_in = out->fd_out = out->fd_err = -1;
  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
    vm_fail(vm, "%s cannot create pipes: %s", what, strerror(errno));
  }
  fflush(NULL);
  pid_t pid = fork();
  if (pid < 0) {
    close_fd_quiet(in_pipe[0]); close_fd_quiet(in_pipe[1]);
    close_fd_quiet(out_pipe[0]); close_fd_quiet(out_pipe[1]);
    close_fd_quiet(err_pipe[0]); close_fd_quiet(err_pipe[1]);
    vm_fail(vm, "%s fork failed: %s", what, strerror(errno));
  }
  if (pid == 0) {
    (void)dup2(in_pipe[0], STDIN_FILENO);
    (void)dup2(out_pipe[1], STDOUT_FILENO);
    (void)dup2(err_pipe[1], STDERR_FILENO);
    close_fd_quiet(in_pipe[0]); close_fd_quiet(in_pipe[1]);
    close_fd_quiet(out_pipe[0]); close_fd_quiet(out_pipe[1]);
    close_fd_quiet(err_pipe[0]); close_fd_quiet(err_pipe[1]);
    if (spec->cwd && chdir(spec->cwd) != 0) {
      _exit(126);
    }
    for (size_t i = 0; i < spec->env_keys.count; i++) {
      if (setenv(spec->env_keys.items[i], spec->env_vals.items[i], 1) != 0) {
        _exit(126);
      }
    }
    if (!spec->use_shell) {
      StrList av;
      memset(&av, 0, sizeof(av));
      char *orig = os_xmalloc(strlen(spec->program) + 1u);
      memcpy(orig, spec->program, strlen(spec->program) + 1u);
      sl_push(&av, orig);
      for (size_t i = 0; i < spec->argv.count; i++) {
        char *copy = os_xmalloc(strlen(spec->argv.items[i]) + 1u);
        memcpy(copy, spec->argv.items[i], strlen(spec->argv.items[i]) + 1u);
        sl_push(&av, copy);
      }
      if (strchr(spec->program, '/') != NULL) {
        execv(spec->program, av.items);
      } else {
        execvp(spec->program, av.items);
      }
    } else {
      const char *sh = "/bin/sh";
      char *av0 = os_xmalloc(5u);
      memcpy(av0, "sh", 3u);
      char *av1 = os_xmalloc(3u);
      memcpy(av1, "-c", 3u);
      StrList av;
      memset(&av, 0, sizeof(av));
      sl_push(&av, av0);
      sl_push(&av, av1);
      sl_push(&av, spec->program);
      for (size_t i = 0; i < spec->argv.count; i++) {
        sl_push(&av, spec->argv.items[i]);
      }
      execv(sh, av.items);
    }
    _exit(127);
  }
  close_fd_quiet(in_pipe[0]);
  close_fd_quiet(out_pipe[1]);
  close_fd_quiet(err_pipe[1]);
  out->pid = pid;
  out->fd_in = in_pipe[1];
  out->fd_out = out_pipe[0];
  out->fd_err = err_pipe[0];
  out->use_shell = spec->use_shell;
  set_nonblock(out->fd_in);
  return true;
}

static int proc_exit_code(int status) {
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return 255;
}

static void poll_capture(pid_t pid, int fd_in, const uint8_t *input,
                         size_t input_len, int fd_out, int fd_err,
                         int timeout_ms, ByteBuf *outbuf, ByteBuf *errbuf,
                         int *code_out, bool *timed_out) {
  struct timespec start;
  clock_gettime(CLOCK_MONOTONIC, &start);
  bool out_open = fd_out >= 0;
  bool err_open = fd_err >= 0;
  bool in_open = fd_in >= 0;
  size_t in_off = 0;
  if (in_open) {
    set_nonblock(fd_in);
    if (!input || input_len == 0) {
      close_fd_quiet(fd_in);
      fd_in = -1;
      in_open = false;
    }
  }
  bool exited = false;
  int status = 0;
  bool timed = false;
  for (;;) {
    struct pollfd pfds[3];
    int nf = 0;
    int ii = -1, io = -1, ie = -1;
    if (in_open) {
      ii = nf;
      pfds[nf].fd = fd_in;
      pfds[nf].events = POLLOUT;
      pfds[nf].revents = 0;
      nf++;
    }
    if (out_open) {
      io = nf;
      pfds[nf].fd = fd_out;
      pfds[nf].events = POLLIN;
      pfds[nf].revents = 0;
      nf++;
    }
    if (err_open) {
      ie = nf;
      pfds[nf].fd = fd_err;
      pfds[nf].events = POLLIN;
      pfds[nf].revents = 0;
      nf++;
    }
    if (nf > 0) {
      int wait_ms = 50;
      if (timeout_ms > 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
                          (now.tv_nsec - start.tv_nsec) / 1000000;
        int64_t rem = (int64_t)timeout_ms - elapsed;
        if (rem <= 0) {
          timed = true;
          break;
        }
        if (rem < wait_ms) {
          wait_ms = (int)rem;
        }
      }
      int pr = poll(pfds, (nfds_t)nf, wait_ms);
      if (pr > 0) {
        if (ii >= 0 && pfds[ii].revents) {
          if (pfds[ii].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            close_fd_quiet(fd_in);
            fd_in = -1;
            in_open = false;
          } else {
            ssize_t w = write(fd_in, input + in_off, input_len - in_off);
            if (w > 0) {
              in_off += (size_t)w;
              if (in_off >= input_len) {
                close_fd_quiet(fd_in);
                fd_in = -1;
                in_open = false;
              }
            } else if (w < 0 && errno != EINTR && errno != EAGAIN &&
                       errno != EWOULDBLOCK) {
              close_fd_quiet(fd_in);
              fd_in = -1;
              in_open = false;
            }
          }
        }
        if (io >= 0 && pfds[io].revents) {
          uint8_t tmp[4096];
          ssize_t r = read(fd_out, tmp, sizeof(tmp));
          if (r > 0) {
            bb_append(outbuf, tmp, (size_t)r);
          } else if (r == 0 || (r < 0 && errno != EINTR &&
                                errno != EAGAIN && errno != EWOULDBLOCK)) {
            out_open = false;
          }
        }
        if (ie >= 0 && pfds[ie].revents) {
          uint8_t tmp[4096];
          ssize_t r = read(fd_err, tmp, sizeof(tmp));
          if (r > 0) {
            bb_append(errbuf, tmp, (size_t)r);
          } else if (r == 0 || (r < 0 && errno != EINTR &&
                                errno != EAGAIN && errno != EWOULDBLOCK)) {
            err_open = false;
          }
        }
      }
    } else {
      struct timespec ts = {0, 1000000};
      nanosleep(&ts, NULL);
    }
    if (!exited) {
      pid_t r = waitpid(pid, &status, WNOHANG);
      if (r == pid) {
        exited = true;
      } else if (r < 0 && errno != EINTR) {
        exited = true;
        status = 0;
      }
    }
    if (exited && !out_open && !err_open && !in_open) {
      break;
    }
    if (timeout_ms > 0) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
                        (now.tv_nsec - start.tv_nsec) / 1000000;
      if (elapsed >= timeout_ms) {
        if (!exited) {
          timed = true;
        }
        break;
      }
    }
  }
  if (timed) {
    (void)kill(pid, SIGKILL);
  }
  if (in_open) {
    close_fd_quiet(fd_in);
  }
  if (!exited) {
    for (;;) {
      pid_t r = waitpid(pid, &status, 0);
      if (r >= 0 || errno != EINTR) {
        exited = r == pid;
        break;
      }
    }
  }
  /* Drain whatever remains after exit / kill. */
  if (out_open) {
    uint8_t tmp[4096];
    for (;;) {
      ssize_t r = read(fd_out, tmp, sizeof(tmp));
      if (r > 0) {
        bb_append(outbuf, tmp, (size_t)r);
      } else if (r < 0 && errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
  }
  if (err_open) {
    uint8_t tmp[4096];
    for (;;) {
      ssize_t r = read(fd_err, tmp, sizeof(tmp));
      if (r > 0) {
        bb_append(errbuf, tmp, (size_t)r);
      } else if (r < 0 && errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
  }
  *code_out = timed ? 137 : proc_exit_code(status);
  *timed_out = timed;
}

typedef struct {
  pid_t pid;
  int fd_in;
  int fd_out;
  int fd_err;
  int pidfd;
  bool in_open;
  bool out_open;
  bool err_open;
  bool exited;
  bool timed;
  int status;
  int timeout_ms;
  uint64_t start_ns;
  ByteBuf *outbuf;
  ByteBuf *errbuf;
  uint8_t *input;
  size_t input_len;
  size_t in_off;
} AsyncCapture;

static uint64_t os_monotonic_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void async_capture_destroy_fds(AsyncCapture *st) {
  if (st->fd_in >= 0) {
    close_fd_quiet(st->fd_in);
    st->fd_in = -1;
  }
  if (st->fd_out >= 0) {
    close_fd_quiet(st->fd_out);
    st->fd_out = -1;
  }
  if (st->fd_err >= 0) {
    close_fd_quiet(st->fd_err);
    st->fd_err = -1;
  }
  if (st->pidfd >= 0) {
    close_fd_quiet(st->pidfd);
    st->pidfd = -1;
  }
}

static void async_capture_cleanup(VM *vm, void *data) {
  (void)vm;
  AsyncCapture *st = (AsyncCapture *)data;
  if (!st) {
    return;
  }
  async_capture_destroy_fds(st);
  if (!st->exited && st->pid > 0) {
    (void)kill(st->pid, SIGKILL);
    int status = 0;
    for (;;) {
      pid_t r = waitpid(st->pid, &status, 0);
      if (r >= 0 || errno != EINTR) {
        break;
      }
    }
  }
  if (st->outbuf) {
    free(st->outbuf->data);
    st->outbuf->data = NULL;
    st->outbuf->len = 0;
    st->outbuf->cap = 0;
  }
  if (st->errbuf) {
    free(st->errbuf->data);
    st->errbuf->data = NULL;
    st->errbuf->len = 0;
    st->errbuf->cap = 0;
  }
  free(st->input);
  free(st);
}

static AsyncCapture *async_capture_new(VM *vm, pid_t pid, int fd_in,
                                       const uint8_t *input,
                                       size_t input_len, int fd_out,
                                       int fd_err, int timeout_ms,
                                       ByteBuf *outbuf, ByteBuf *errbuf) {
  AsyncCapture *st = calloc(1, sizeof(*st));
  if (!st) {
    vm_fail(vm, "out of memory creating async capture state");
  }
  st->pid = pid;
  st->fd_in = fd_in;
  st->fd_out = fd_out;
  st->fd_err = fd_err;
  st->pidfd = -1;
  st->in_open = fd_in >= 0;
  st->out_open = fd_out >= 0;
  st->err_open = fd_err >= 0;
  st->timeout_ms = timeout_ms;
  st->outbuf = outbuf;
  st->errbuf = errbuf;
  if (input && input_len) {
    st->input = os_xmalloc(input_len);
    memcpy(st->input, input, input_len);
    st->input_len = input_len;
  }
  if (st->in_open) {
    set_nonblock(st->fd_in);
    if (!st->input || st->input_len == 0) {
      close_fd_quiet(st->fd_in);
      st->fd_in = -1;
      st->in_open = false;
    }
  }
  if (st->out_open) {
    set_nonblock(st->fd_out);
  }
  if (st->err_open) {
    set_nonblock(st->fd_err);
  }
  tj_vm_async_set_cleanup(vm, async_capture_cleanup, st);
  return st;
}

static int async_capture_remaining_ms(const AsyncCapture *st) {
  if (st->timeout_ms <= 0) {
    return -1;
  }
  uint64_t now = os_monotonic_ns();
  uint64_t elapsed_ns =
      now >= st->start_ns ? now - st->start_ns : 0;
  uint64_t limit_ns = (uint64_t)st->timeout_ms * 1000000ull;
  if (elapsed_ns >= limit_ns) {
    return 0;
  }
  uint64_t rem = limit_ns - elapsed_ns;
  uint64_t ms = (rem + 999999ull) / 1000000ull;
  return ms > (uint64_t)INT32_MAX ? INT32_MAX : (int)ms;
}

static void async_capture_run(VM *vm, AsyncCapture *st, int *code_out,
                              bool *timed_out) {
  st->start_ns = os_monotonic_ns();
  bool timeout_active = st->timeout_ms > 0;
  for (;;) {
    if (st->in_open) {
      while (st->in_off < st->input_len) {
        ssize_t w = write(st->fd_in, st->input + st->in_off,
                          st->input_len - st->in_off);
        if (w > 0) {
          st->in_off += (size_t)w;
          if (st->in_off >= st->input_len) {
            close_fd_quiet(st->fd_in);
            st->fd_in = -1;
            st->in_open = false;
            break;
          }
          continue;
        }
        if (w < 0 && errno == EINTR) {
          continue;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          break;
        }
        close_fd_quiet(st->fd_in);
        st->fd_in = -1;
        st->in_open = false;
        break;
      }
      if (st->in_open && st->in_off >= st->input_len) {
        close_fd_quiet(st->fd_in);
        st->fd_in = -1;
        st->in_open = false;
      }
    }
    if (st->out_open) {
      for (;;) {
        uint8_t tmp[8192];
        ssize_t r = read(st->fd_out, tmp, sizeof(tmp));
        if (r > 0) {
          bb_append(st->outbuf, tmp, (size_t)r);
        } else if (r == 0) {
          close_fd_quiet(st->fd_out);
          st->fd_out = -1;
          st->out_open = false;
          break;
        } else if (errno == EINTR) {
          continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        } else {
          close_fd_quiet(st->fd_out);
          st->fd_out = -1;
          st->out_open = false;
          break;
        }
      }
    }
    if (st->err_open) {
      for (;;) {
        uint8_t tmp[8192];
        ssize_t r = read(st->fd_err, tmp, sizeof(tmp));
        if (r > 0) {
          bb_append(st->errbuf, tmp, (size_t)r);
        } else if (r == 0) {
          close_fd_quiet(st->fd_err);
          st->fd_err = -1;
          st->err_open = false;
          break;
        } else if (errno == EINTR) {
          continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        } else {
          close_fd_quiet(st->fd_err);
          st->fd_err = -1;
          st->err_open = false;
          break;
        }
      }
    }
    if (!st->exited) {
      pid_t r = waitpid(st->pid, &st->status, WNOHANG);
      if (r == st->pid) {
        st->exited = true;
      } else if (r < 0 && errno != EINTR) {
        st->exited = true;
        st->status = 0;
      }
      if (st->exited && st->pidfd >= 0) {
        close_fd_quiet(st->pidfd);
        st->pidfd = -1;
      }
    }
    if (st->exited && !st->out_open && !st->err_open && !st->in_open) {
      break;
    }
    int remaining_ms = timeout_active ? async_capture_remaining_ms(st) : -1;
    if (timeout_active && remaining_ms == 0) {
      timeout_active = false;
      if (!st->exited) {
        st->timed = true;
        (void)kill(st->pid, SIGKILL);
      }
      continue;
    }
    TjAsyncEvent evs[4];
    uint32_t ne = 0;
    if (st->in_open) {
      evs[ne].fd = st->fd_in;
      evs[ne].events = 2u;
      evs[ne].revents = 0;
      ne++;
    }
    if (st->out_open) {
      evs[ne].fd = st->fd_out;
      evs[ne].events = 1u;
      evs[ne].revents = 0;
      ne++;
    }
    if (st->err_open) {
      evs[ne].fd = st->fd_err;
      evs[ne].events = 1u;
      evs[ne].revents = 0;
      ne++;
    }
    int wait_pid = 0;
    if (!st->exited) {
#if defined(__linux__)
      if (st->pidfd < 0) {
        st->pidfd = os_pidfd_open(st->pid);
      }
      if (st->pidfd >= 0) {
        evs[ne].fd = st->pidfd;
        evs[ne].events = 1u;
        evs[ne].revents = 0;
        ne++;
      }
#elif defined(__APPLE__)
      wait_pid = (int)st->pid;
#endif
    }
    bool waited = false;
    if (ne > 0 || wait_pid > 0) {
      bool timed_out = false;
      waited = tj_vm_async_wait_events(
          vm, evs, ne, wait_pid, timeout_active,
          timeout_active && remaining_ms > 0 ? (uint64_t)remaining_ms : 0,
          &timed_out);
      if (timed_out) {
        timeout_active = false;
        if (!st->exited) {
          st->timed = true;
          (void)kill(st->pid, SIGKILL);
        }
        continue;
      }
    }
    if (!waited) {
      uint64_t step_ms = 5u;
      if (timeout_active && remaining_ms > 0 &&
          (uint64_t)remaining_ms < step_ms) {
        step_ms = (uint64_t)remaining_ms;
      }
      if (!tj_vm_async_sleep_task(vm, step_ms)) {
        vm_fail(vm, "async process capture lost its scheduler");
      }
    }
  }
  async_capture_destroy_fds(st);
  int code = st->timed ? 137 : proc_exit_code(st->status);
  bool timed = st->timed;
  tj_vm_async_set_cleanup(vm, NULL, NULL);
  free(st->input);
  free(st);
  *code_out = code;
  *timed_out = timed;
}

typedef struct {
  int fd;
} AsyncCloseFd;

static void async_close_fd_cleanup(VM *vm, void *data) {
  (void)vm;
  AsyncCloseFd *st = (AsyncCloseFd *)data;
  if (!st) {
    return;
  }
  if (st->fd >= 0) {
    close_fd_quiet(st->fd);
  }
  free(st);
}

static int write_all_fd_async(VM *vm, int fd, const uint8_t *data,
                              size_t len, int timeout_ms) {
  if (!tj_vm_async_context(vm)) {
    return write_all_fd(fd, data, len, timeout_ms);
  }
  set_nonblock(fd);
  AsyncCloseFd *st = malloc(sizeof(*st));
  if (!st) {
    vm_fail(vm, "out of memory creating async write state");
  }
  st->fd = fd;
  tj_vm_async_set_cleanup(vm, async_close_fd_cleanup, st);
  uint64_t start = os_monotonic_ns();
  size_t off = 0;
  int result = 0;
  bool ok = true;
  while (off < len) {
    while (off < len) {
      ssize_t w = write(fd, data + off, len - off);
      if (w > 0) {
        off += (size_t)w;
        continue;
      }
      if (w < 0 && errno == EINTR) {
        continue;
      }
      if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        break;
      }
      ok = false;
      break;
    }
    if (!ok || off >= len) {
      break;
    }
    TjAsyncEvent ev = {fd, 2u, 0};
    bool has_timeout = timeout_ms > 0;
    uint64_t wait_ms = 0;
    if (has_timeout) {
      uint64_t now = os_monotonic_ns();
      uint64_t limit = (uint64_t)timeout_ms * 1000000ull;
      uint64_t elapsed = now >= start ? now - start : 0;
      if (elapsed >= limit) {
        ok = false;
        break;
      }
      wait_ms = ((limit - elapsed) + 999999ull) / 1000000ull;
    }
    bool timed_out = false;
    bool waited = tj_vm_async_wait_events(vm, &ev, 1u, 0, has_timeout,
                                          wait_ms, &timed_out);
    if (!waited || timed_out) {
      ok = false;
      break;
    }
  }
  result = ok ? (int)(off > (size_t)INT_MAX ? (size_t)INT_MAX : off) : -1;
  tj_vm_async_set_cleanup(vm, NULL, NULL);
  free(st);
  return result;
}

#if defined(__linux__)
typedef struct {
  int fd;
} AsyncPidFd;

static void async_pidfd_cleanup(VM *vm, void *data) {
  (void)vm;
  AsyncPidFd *st = (AsyncPidFd *)data;
  if (!st) {
    return;
  }
  if (st->fd >= 0) {
    close_fd_quiet(st->fd);
  }
  free(st);
}
#endif

bool tj_os_async_wait_pid(VM *vm, int pid, uint64_t timeout_ms,
                          bool has_timeout, bool *timed_out) {
  if (timed_out) {
    *timed_out = false;
  }
  if (!vm || pid <= 0 || !tj_vm_async_context(vm)) {
    return false;
  }
#if defined(__APPLE__)
  return tj_vm_async_wait_events(vm, NULL, 0u, pid, has_timeout,
                                 timeout_ms, timed_out);
#elif defined(__linux__)
  int pfd = os_pidfd_open((pid_t)pid);
  if (pfd < 0) {
    return false;
  }
  AsyncPidFd *st = malloc(sizeof(*st));
  if (!st) {
    close_fd_quiet(pfd);
    vm_fail(vm, "out of memory creating async pid wait state");
  }
  st->fd = pfd;
  tj_vm_async_set_cleanup(vm, async_pidfd_cleanup, st);
  TjAsyncEvent ev = {pfd, 1u, 0};
  bool did = tj_vm_async_wait_events(vm, &ev, 1u, 0, has_timeout,
                                     timeout_ms, timed_out);
  tj_vm_async_set_cleanup(vm, NULL, NULL);
  close_fd_quiet(pfd);
  free(st);
  return did;
#else
  (void)timeout_ms;
  (void)has_timeout;
  return false;
#endif
}

static TjValue builtin_proc_run(VM *vm, uint32_t arg_base, uint32_t argc) {
  SpawnSpec spec;
  parse_spawn_args(vm, arg_base, argc, "proc_run", &spec);
  (void)signal(SIGPIPE, SIG_IGN);
  Spawned sp;
  spawn_process(vm, &spec, "proc_run", &sp);
  int timeout = spec.timeout_ms;
  uint8_t *input_copy = NULL;
  size_t input_len = spec.input_len;
  if (input_len) {
    input_copy = os_xmalloc(input_len);
    memcpy(input_copy, spec.input, input_len);
  }
  spawn_spec_free(&spec);
  ByteBuf ob = {0};
  ByteBuf eb = {0};
  int code = -1;
  bool timed = false;
  if (tj_vm_async_context(vm)) {
    AsyncCapture *st =
        async_capture_new(vm, sp.pid, sp.fd_in, input_copy, input_len,
                          sp.fd_out, sp.fd_err, timeout, &ob, &eb);
    async_capture_run(vm, st, &code, &timed);
  } else {
    poll_capture(sp.pid, sp.fd_in, input_copy, input_len, sp.fd_out,
                 sp.fd_err, timeout, &ob, &eb,
                 &code, &timed);
    sp.fd_in = -1;
    close_fd_quiet(sp.fd_out);
    close_fd_quiet(sp.fd_err);
  }
  free(input_copy);
  uint32_t save = vm->sp;
  uint32_t base = roots_begin(vm, 8u);
  vm->stack[base] = make_string(vm, "code", 4u);
  vm->stack[base + 1u] = make_i64(vm, code);
  vm->stack[base + 2u] = make_string(vm, "stdout", 6u);
  vm->stack[base + 3u] = make_string(vm, ob.data, ob.len);
  vm->stack[base + 4u] = make_string(vm, "stderr", 6u);
  vm->stack[base + 5u] = make_string(vm, eb.data, eb.len);
  vm->stack[base + 6u] = make_string(vm, "timed_out", 9u);
  vm->stack[base + 7u] = timed ? TJ_TRUE : TJ_FALSE;
  vm->sp = base + 8u;
  TjValue out = heap_make_map_from_stack(vm, base, 4u);
  vm->sp = save;
  free(ob.data);
  free(eb.data);
  return out;
}

static TjValue builtin_proc_start(VM *vm, uint32_t arg_base, uint32_t argc) {
  SpawnSpec spec;
  parse_spawn_args(vm, arg_base, argc, "proc_start", &spec);
  (void)signal(SIGPIPE, SIG_IGN);
  Spawned sp;
  spawn_process(vm, &spec, "proc_start", &sp);
  int timeout = spec.timeout_ms;
  size_t input_len = spec.input_len;
  if (input_len) {
    if (tj_vm_async_context(vm)) {
      (void)write_all_fd_async(vm, sp.fd_in, spec.input, input_len,
                               timeout);
    } else {
      (void)write_all_fd(sp.fd_in, spec.input, input_len, timeout);
    }
    close_fd_quiet(sp.fd_in);
    sp.fd_in = -1;
  }
  spawn_spec_free(&spec);
  uint32_t save = vm->sp;
  uint32_t base = roots_begin(vm, 18u);
  vm->stack[base] = make_string(vm, "pid", 3u);
  vm->stack[base + 1u] = make_i64(vm, sp.pid);
  vm->stack[base + 2u] = make_string(vm, "in", 2u);
  vm->stack[base + 3u] = tj_make_int(sp.fd_in);
  vm->stack[base + 4u] = make_string(vm, "out", 3u);
  vm->stack[base + 5u] = tj_make_int(sp.fd_out);
  vm->stack[base + 6u] = make_string(vm, "err", 3u);
  vm->stack[base + 7u] = tj_make_int(sp.fd_err);
  vm->stack[base + 8u] = make_string(vm, "timeout_ms", 10u);
  vm->stack[base + 9u] = make_i64(vm, timeout);
  vm->stack[base + 10u] = make_string(vm, "timed_out", 9u);
  vm->stack[base + 11u] = TJ_FALSE;
  vm->stack[base + 12u] = make_string(vm, "code", 4u);
  vm->stack[base + 13u] = TJ_NIL;
  vm->stack[base + 14u] = make_string(vm, "in_closed", 9u);
  vm->stack[base + 15u] = TJ_FALSE;
  vm->stack[base + 16u] = make_string(vm, "stdin", 5u);
  vm->stack[base + 17u] = tj_make_int(sp.fd_in);
  vm->sp = base + 18u;
  TjValue out = heap_make_map_from_stack(vm, base, 9u);
  vm->sp = save;
  return out;
}

static TjValue handle_wait(VM *vm, uint32_t arg_base, uint32_t argc,
                           const char *what) {
  TjValue handle = vm->stack[arg_base];
  if (heap_kind_of(vm, handle) != HJ_MAP) {
    vm_fail(vm, "%s expects a process handle map", what);
  }
  TjValue v_pid = TJ_NIL, v_out = TJ_NIL, v_err = TJ_NIL;
  TjValue v_timeout = TJ_NIL;
  TjValue v_in = TJ_NIL;
  if (!map_get_cstr(vm, handle, "pid", &v_pid) ||
      !map_get_cstr(vm, handle, "out", &v_out) ||
      !map_get_cstr(vm, handle, "err", &v_err)) {
    vm_fail(vm, "%s has an invalid process handle", what);
  }
  int timeout_ms = 30000;
  if (map_get_cstr(vm, handle, "timeout_ms", &v_timeout)) {
    timeout_ms = value_to_i32(vm, v_timeout, what);
  }
  if (argc >= 2u) {
    timeout_ms = value_to_i32(vm, vm->stack[arg_base + 1u], what);
  }
  int fd_out = value_to_i32(vm, v_out, what);
  int fd_err = value_to_i32(vm, v_err, what);
  pid_t pid = (pid_t)value_to_i64(vm, v_pid, what);
  bool has_in = map_get_cstr(vm, handle, "stdin", &v_in);
  if (!has_in) {
    has_in = map_get_cstr(vm, handle, "in", &v_in);
  }
  if (has_in) {
    int fd_in = value_to_i32(vm, v_in, what);
    if (fd_in >= 0) {
      close(fd_in);
      map_set_cstr(vm, handle, "stdin", tj_make_int(-1));
      map_set_cstr(vm, handle, "in", tj_make_int(-1));
    }
  }
  ByteBuf ob = {0}, eb = {0};
  int code = -1;
  bool timed = false;
  if (tj_vm_async_context(vm)) {
    AsyncCapture *st =
        async_capture_new(vm, pid, -1, NULL, 0, fd_out, fd_err,
                          timeout_ms, &ob, &eb);
    async_capture_run(vm, st, &code, &timed);
  } else {
    poll_capture(pid, -1, NULL, 0, fd_out, fd_err, timeout_ms, &ob, &eb,
                 &code, &timed);
    close_fd_quiet(fd_out);
    close_fd_quiet(fd_err);
  }

  uint32_t save = vm->sp;
  uint32_t base = roots_begin(vm, 6u);
  vm->stack[base] = vm->stack[arg_base]; /* handle rooted */
  vm->stack[base + 1u] = make_string(vm, "stdout", 6u);
  vm->stack[base + 2u] = make_string(vm, ob.data, ob.len);
  vm->stack[base + 3u] = make_string(vm, "stderr", 6u);
  vm->stack[base + 4u] = make_string(vm, eb.data, eb.len);
  vm->stack[base + 5u] = TJ_NIL;
  heap_map_set(vm, vm->stack[base], vm->stack[base + 1u],
               vm->stack[base + 2u]);
  heap_map_set(vm, vm->stack[base], vm->stack[base + 3u],
               vm->stack[base + 4u]);
  vm->stack[base + 5u] = tj_make_int(code);
  map_set_cstr(vm, vm->stack[base], "code", vm->stack[base + 5u]);
  map_set_cstr(vm, vm->stack[base], "timed_out",
               timed ? TJ_TRUE : TJ_FALSE);
  map_set_cstr(vm, vm->stack[base], "out", tj_make_int(-1));
  map_set_cstr(vm, vm->stack[base], "err", tj_make_int(-1));
  map_set_cstr(vm, vm->stack[base], "stdin", tj_make_int(-1));
  map_set_cstr(vm, vm->stack[base], "in_closed", TJ_TRUE);
  TjValue result = tj_make_int(code);
  vm->sp = save;
  free(ob.data);
  free(eb.data);
  return result;
}

static TjValue builtin_proc_kill_handle(VM *vm, uint32_t arg_base,
                                        uint32_t argc) {
  TjValue handle = vm->stack[arg_base];
  TjValue v_pid = TJ_NIL;
  if (heap_kind_of(vm, handle) != HJ_MAP ||
      !map_get_cstr(vm, handle, "pid", &v_pid)) {
    vm_fail(vm, "proc_kill_handle expects a process handle map");
  }
  int64_t pid = value_to_i64(vm, v_pid, "proc_kill_handle");
  int sig = SIGTERM;
  if (argc >= 2u) {
    sig = value_to_i32(vm, vm->stack[arg_base + 1u], "proc_kill_handle");
  }
  if (pid <= 0 || sig < 0) {
    return tj_make_int(-1);
  }
  return kill((pid_t)pid, sig) == 0 ? tj_make_int(0) : tj_make_int(-1);
}

static TjValue builtin_fd_read(VM *vm, uint32_t arg_base, uint32_t argc) {
  int fd = value_to_i32(vm, vm->stack[arg_base], "fd_read");
  int32_t max_bytes = 4096;
  if (argc >= 2u) {
    max_bytes = value_to_i32(vm, vm->stack[arg_base + 1u], "fd_read");
  }
  if (fd < 0) {
    return TJ_NIL;
  }
  if (max_bytes <= 0) {
    max_bytes = 4096;
  }
  if (max_bytes > 16 * 1024 * 1024) {
    max_bytes = 16 * 1024 * 1024;
  }
  uint8_t *buf = os_xmalloc((size_t)max_bytes);
  bool async = tj_vm_async_context(vm);
  int flags = -1;
  if (async) {
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
      (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
      tj_vm_async_note_fd_restore(vm, fd, flags);
    }
  }
  ssize_t r;
  for (;;) {
    r = read(fd, buf, (size_t)max_bytes);
    if (r >= 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (async && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      tj_vm_async_wait_fd(vm, fd, 1u);
      continue;
    }
    break;
  }
  if (async) {
    tj_vm_async_restore_fd(vm);
  }
  if (r < 0) {
    free(buf);
    return TJ_NIL;
  }
  TjValue out = make_string(vm, buf, (size_t)r);
  free(buf);
  return out;
}

static TjValue builtin_fd_write(VM *vm, uint32_t arg_base) {
  int fd = value_to_i32(vm, vm->stack[arg_base], "fd_write");
  uint32_t len = 0;
  uint8_t *data = value_bytes(vm, vm->stack[arg_base + 1u], &len);
  if (!data && !heap_string_view(vm, vm->stack[arg_base + 1u],
                                 &(const uint8_t *){NULL}, &len)) {
    vm_fail(vm, "fd_write expects a string or byte array");
  }
  const uint8_t *b = NULL;
  uint32_t l = 0;
  if (heap_string_view(vm, vm->stack[arg_base + 1u], &b, &l)) {
    data = (uint8_t *)b;
    len = l;
  } else {
    uint8_t *tb = value_bytes(vm, vm->stack[arg_base + 1u], &l);
    data = tb;
    len = l;
  }
  if (fd < 0) {
    return tj_make_int(-1);
  }
  (void)signal(SIGPIPE, SIG_IGN);
  if (tj_vm_async_context(vm)) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
      (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
      tj_vm_async_note_fd_restore(vm, fd, flags);
    }
    size_t off = 0;
    int64_t result = 0;
    while (off < len) {
      ssize_t w = write(fd, data + off, len - off);
      if (w > 0) {
        off += (size_t)w;
        continue;
      }
      if (w < 0 && errno == EINTR) {
        continue;
      }
      if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        tj_vm_async_wait_fd(vm, fd, 2u);
        continue;
      }
      result = -1;
      break;
    }
    if (result == 0) {
      result = off > (size_t)INT_MAX ? (int64_t)INT_MAX : (int64_t)off;
    }
    tj_vm_async_restore_fd(vm);
    return make_i64(vm, result);
  }
  int r = write_all_fd(fd, data, len, 30000);
  return make_i64(vm, r);
}

static TjValue builtin_fd_close(VM *vm, uint32_t arg_base) {
  int fd = value_to_i32(vm, vm->stack[arg_base], "fd_close");
  if (fd < 0) {
    return tj_make_int(-1);
  }
  tj_vm_async_fd_closed(vm, fd);
  return close(fd) == 0 ? tj_make_int(0) : tj_make_int(-1);
}

/* ------------------------------------------------------------------------- */
/* Environment, cwd, platform                                                */
/* ------------------------------------------------------------------------- */

static TjValue builtin_env_get(VM *vm, uint32_t arg_base) {
  char *name = arg_cstr(vm, arg_base, 0, "env_get", NULL);
  const char *v = getenv(name);
  free(name);
  if (!v) {
    return TJ_NIL;
  }
  return make_string(vm, v, strlen(v));
}

static TjValue builtin_env_set(VM *vm, uint32_t arg_base) {
  char *name = arg_cstr(vm, arg_base, 0, "env_set", NULL);
  char *value = arg_cstr(vm, arg_base, 1, "env_set", NULL);
  int r = setenv(name, value, 1);
  free(name);
  free(value);
  return tj_make_int(r == 0 ? 0 : -1);
}

static TjValue builtin_env_all(VM *vm) {
  extern char **environ;
  uint32_t n = 0;
  while (environ && environ[n]) {
    n++;
  }
  if (n > (HJ_DATA_MASK - 1u) / 2u) {
    vm_fail(vm, "environment is too large");
  }
  uint32_t save = vm->sp;
  uint32_t base = roots_begin(vm, n * 2u);
  for (uint32_t i = 0; i < n; i++) {
    const char *eq = strchr(environ[i], '=');
    size_t kl = eq ? (size_t)(eq - environ[i]) : strlen(environ[i]);
    const char *val = eq ? eq + 1 : "";
    vm->stack[base + i * 2u] = make_string(vm, environ[i], kl);
    vm->stack[base + i * 2u + 1u] = make_string(vm, val, strlen(val));
  }
  TjValue out = heap_make_map_from_stack(vm, base, n);
  vm->sp = save;
  return out;
}

static TjValue builtin_getcwd(VM *vm) {
  size_t cap = 256;
  char *buf = os_xmalloc(cap);
  for (;;) {
    if (getcwd(buf, cap)) {
      TjValue out = make_string(vm, buf, strlen(buf));
      free(buf);
      return out;
    }
    if (errno != ERANGE || cap > 1024u * 1024u) {
      free(buf);
      return TJ_NIL;
    }
    cap *= 2u;
    buf = os_xrealloc(buf, cap);
  }
}

static TjValue builtin_chdir(VM *vm, uint32_t arg_base) {
  char *path = arg_cstr(vm, arg_base, 0, "chdir", NULL);
  int r = chdir(path);
  free(path);
  return tj_make_int(r == 0 ? 0 : -1);
}

static TjValue builtin_platform(VM *vm) {
  const char *osname = "unknown";
#if defined(__APPLE__)
  osname = "macos";
#elif defined(__linux__)
  osname = "linux";
#elif defined(_WIN32)
  osname = "windows";
#endif
  const char *arch = "unknown";
#if defined(__aarch64__) || defined(__arm64__)
  arch = "arm64";
#elif defined(__x86_64__)
  arch = "x86_64";
#endif
  char buf[64];
  int n = snprintf(buf, sizeof(buf), "%s-%s", osname, arch);
  if (n < 0) n = 0;
  return make_string(vm, buf, (size_t)n);
}

/* ------------------------------------------------------------------------- */
/* Time                                                                      */
/* ------------------------------------------------------------------------- */

static int64_t realtime_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int64_t monotonic_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static TjValue builtin_sleep_ms(VM *vm, uint32_t arg_base) {
  int64_t ms = value_to_i64(vm, vm->stack[arg_base], "sleep_ms");
  if (ms < 0) {
    ms = 0;
  }
  if (tj_vm_async_sleep_task(vm, (uint64_t)ms)) {
    return TJ_NIL;
  }
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000);
  ts.tv_nsec = (long)((ms % 1000) * 1000000);
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
  return TJ_NIL;
}

/* ------------------------------------------------------------------------- */
/* Filesystem                                                                */
/* ------------------------------------------------------------------------- */

static TjValue write_file_common(VM *vm, uint32_t arg_base, bool append,
                                 const char *what) {
  char *path = arg_cstr(vm, arg_base, 0, what, NULL);
  uint32_t len = 0;
  uint8_t *data = value_bytes(vm, vm->stack[arg_base + 1u], &len);
  const uint8_t *sb = NULL;
  uint32_t sl = 0;
  if (!data && !heap_string_view(vm, vm->stack[arg_base + 1u], &sb, &sl)) {
    free(path);
    vm_fail(vm, "%s expects string or byte-array data", what);
  }
  if (!data) {
    data = (uint8_t *)sb;
    len = sl;
  }
  FILE *f = fopen(path, append ? "ab" : "wb");
  free(path);
  if (!f) {
    return tj_make_int(-1);
  }
  size_t wrote = len ? fwrite(data, 1, len, f) : 0;
  int close_err = fclose(f);
  if (close_err != 0 || wrote != len) {
    return tj_make_int(-1);
  }
  return make_i64(vm, (int64_t)wrote);
}

static TjValue builtin_file_stat(VM *vm, uint32_t arg_base) {
  char *path = arg_cstr(vm, arg_base, 0, "file_stat", NULL);
  struct stat st;
  int r = stat(path, &st);
  free(path);
  if (r != 0) {
    return TJ_NIL;
  }
  uint32_t save = vm->sp;
  uint32_t base = roots_begin(vm, 12u);
  vm->stack[base] = make_string(vm, "size", 4u);
  vm->stack[base + 1u] = make_i64(vm, (int64_t)st.st_size);
  vm->stack[base + 2u] = make_string(vm, "mode", 4u);
  vm->stack[base + 3u] = make_i64(vm, (int64_t)st.st_mode);
  vm->stack[base + 4u] = make_string(vm, "mtime", 5u);
  vm->stack[base + 5u] = make_i64(vm, (int64_t)st.st_mtime);
  vm->stack[base + 6u] = make_string(vm, "is_dir", 6u);
  vm->stack[base + 7u] = S_ISDIR(st.st_mode) ? TJ_TRUE : TJ_FALSE;
  vm->stack[base + 8u] = make_string(vm, "is_file", 7u);
  vm->stack[base + 9u] = S_ISREG(st.st_mode) ? TJ_TRUE : TJ_FALSE;
  vm->stack[base + 10u] = make_string(vm, "uid", 3u);
  vm->stack[base + 11u] = make_i64(vm, (int64_t)st.st_uid);
  vm->sp = base + 12u;
  TjValue out = heap_make_map_from_stack(vm, base, 6u);
  vm->sp = save;
  return out;
}

static int str_cmp_qsort(const void *a, const void *b) {
  const char *const *sa = (const char *const *)a;
  const char *const *sb = (const char *const *)b;
  return strcmp(*sa, *sb);
}

static TjValue builtin_list_dir(VM *vm, uint32_t arg_base) {
  char *path = arg_cstr(vm, arg_base, 0, "list_dir", NULL);
  DIR *d = opendir(path);
  free(path);
  if (!d) {
    return TJ_NIL;
  }
  StrList names;
  memset(&names, 0, sizeof(names));
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
      continue;
    }
    size_t n = strlen(de->d_name);
    char *copy = os_xmalloc(n + 1u);
    memcpy(copy, de->d_name, n + 1u);
    sl_push(&names, copy);
  }
  closedir(d);
  if (names.count > 1u) {
    qsort(names.items, names.count, sizeof(char *), str_cmp_qsort);
  }
  if (names.count > HJ_DATA_MASK) {
    sl_free(&names);
    vm_fail(vm, "directory has too many entries");
  }
  uint32_t save = vm->sp;
  uint32_t base = roots_begin(vm, (uint32_t)names.count);
  for (size_t i = 0; i < names.count; i++) {
    vm->stack[base + (uint32_t)i] =
        make_string(vm, names.items[i], strlen(names.items[i]));
  }
  TjValue out = heap_make_array_from_stack(vm, base, (uint32_t)names.count);
  vm->sp = save;
  sl_free(&names);
  return out;
}

static TjValue builtin_path_exists(VM *vm, uint32_t arg_base) {
  char *path = arg_cstr(vm, arg_base, 0, "path_exists", NULL);
  struct stat st;
  int r = stat(path, &st);
  free(path);
  return r == 0 ? TJ_TRUE : TJ_FALSE;
}

static TjValue builtin_unary_path_op(VM *vm, uint32_t arg_base,
                                     const char *what,
                                     int (*fn)(const char *)) {
  char *path = arg_cstr(vm, arg_base, 0, what, NULL);
  int r = fn(path);
  free(path);
  return tj_make_int(r == 0 ? 0 : -1);
}

static int mkdir_helper(const char *p) { return mkdir(p, 0777); }

static TjValue builtin_rename_file(VM *vm, uint32_t arg_base) {
  char *a = arg_cstr(vm, arg_base, 0, "rename_file", NULL);
  char *b = arg_cstr(vm, arg_base, 1, "rename_file", NULL);
  int r = rename(a, b);
  free(a);
  free(b);
  return tj_make_int(r == 0 ? 0 : -1);
}

/* ------------------------------------------------------------------------- */
/* Path operations                                                           */
/* ------------------------------------------------------------------------- */

static char *path_normalize_cstr(const char *path) {
  size_t n = strlen(path);
  bool abs = n > 0 && path[0] == '/';
  char *out = os_xmalloc(n + 3u);
  size_t olen = 0;
  typedef struct { size_t start; size_t len; } Part;
  Part *parts = os_xmalloc((n + 1u) * sizeof(Part));
  size_t np = 0;
  size_t i = 0;
  while (i < n) {
    while (i < n && path[i] == '/') i++;
    size_t s = i;
    while (i < n && path[i] != '/') i++;
    size_t l = i - s;
    if (l == 0 || (l == 1u && path[s] == '.')) {
      continue;
    }
    if (l == 2u && path[s] == '.' && path[s + 1u] == '.') {
      if (np > 0 && !(parts[np - 1u].len == 2u &&
                      path[parts[np - 1u].start] == '.' &&
                      path[parts[np - 1u].start + 1u] == '.')) {
        np--;
      } else if (!abs) {
        parts[np].start = s;
        parts[np].len = l;
        np++;
      }
      continue;
    }
    parts[np].start = s;
    parts[np].len = l;
    np++;
  }
  if (abs) {
    out[olen++] = '/';
  }
  for (size_t p = 0; p < np; p++) {
    if (p > 0) {
      out[olen++] = '/';
    }
    memcpy(out + olen, path + parts[p].start, parts[p].len);
    olen += parts[p].len;
  }
  if (olen == 0) {
    out[olen++] = '.';
  }
  out[olen] = '\0';
  free(parts);
  return out;
}

static TjValue builtin_path_join(VM *vm, uint32_t arg_base, uint32_t argc) {
  ByteBuf b = {0};
  for (uint32_t i = 0; i < argc; i++) {
    uint32_t len = 0;
    char *s = arg_cstr(vm, arg_base, i, "path_join", &len);
    if (len == 0) {
      free(s);
      continue;
    }
    if (b.len > 0 && b.data[b.len - 1u] != '/') {
      bb_append_byte(&b, '/');
    }
    bb_append(&b, s, len);
    free(s);
  }
  bb_append_byte(&b, 0);
  char *norm = path_normalize_cstr((const char *)b.data);
  TjValue out = make_string(vm, norm, strlen(norm));
  free(norm);
  free(b.data);
  return out;
}

static TjValue builtin_path_dirname(VM *vm, uint32_t arg_base) {
  char *path = arg_cstr(vm, arg_base, 0, "path_dirname", NULL);
  size_t n = strlen(path);
  while (n > 1u && path[n - 1u] == '/') n--;
  if (n == 1u && path[0] == '/') {
    free(path);
    return make_string(vm, "/", 1u);
  }
  size_t end = n;
  while (end > 0 && path[end - 1u] != '/') end--;
  if (end == 0) {
    free(path);
    return make_string(vm, ".", 1u);
  }
  while (end > 1u && path[end - 1u] == '/') end--;
  TjValue out = make_string(vm, path, end ? end : 1u);
  free(path);
  return out;
}

static TjValue builtin_path_basename(VM *vm, uint32_t arg_base) {
  char *path = arg_cstr(vm, arg_base, 0, "path_basename", NULL);
  size_t n = strlen(path);
  while (n > 1u && path[n - 1u] == '/') n--;
  size_t start = n;
  while (start > 0 && path[start - 1u] != '/') start--;
  if (n == 1u && path[0] == '/') {
    start = 1u;
  }
  TjValue out = make_string(vm, path + start, n - start);
  free(path);
  return out;
}

static TjValue builtin_path_extname(VM *vm, uint32_t arg_base) {
  char *path = arg_cstr(vm, arg_base, 0, "path_extname", NULL);
  size_t n = strlen(path);
  while (n > 1u && path[n - 1u] == '/') n--;
  size_t base = n;
  while (base > 0 && path[base - 1u] != '/') base--;
  size_t dot = n;
  while (dot > base) {
    dot--;
    if (path[dot] == '.') {
      break;
    }
  }
  TjValue out;
  if (dot <= base || dot + 1u == n || dot == base) {
    out = make_string(vm, "", 0u);
  } else {
    out = make_string(vm, path + dot, n - dot);
  }
  free(path);
  return out;
}

static TjValue builtin_path_normalize(VM *vm, uint32_t arg_base) {
  char *path = arg_cstr(vm, arg_base, 0, "path_normalize", NULL);
  char *norm = path_normalize_cstr(path);
  TjValue out = make_string(vm, norm, strlen(norm));
  free(norm);
  free(path);
  return out;
}

/* ------------------------------------------------------------------------- */
/* SHA-256                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint32_t h[8];
  uint64_t bits;
  uint8_t buf[64];
  size_t used;
} Sha256;

static uint32_t sha_rotr(uint32_t x, uint32_t n) {
  return (x >> n) | (x << (32u - n));
}

static void sha256_block(Sha256 *s, const uint8_t *p) {
  static const uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
      0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
      0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
      0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
      0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
      0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
      0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  uint32_t w[64];
  for (int i = 0; i < 16; i++) {
    w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
           ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
  }
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = sha_rotr(w[i - 15], 7) ^ sha_rotr(w[i - 15], 18) ^
                  (w[i - 15] >> 3);
    uint32_t s1 = sha_rotr(w[i - 2], 17) ^ sha_rotr(w[i - 2], 19) ^
                  (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
  uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t s1 = sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = h + s1 + ch + k[i] + w[i];
    uint32_t s0 = sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = s0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
  s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha256_init(Sha256 *s) {
  static const uint32_t init[8] = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  memcpy(s->h, init, sizeof(init));
  s->bits = 0;
  s->used = 0;
}

static void sha256_update(Sha256 *s, const uint8_t *p, size_t n) {
  s->bits += (uint64_t)n * 8u;
  while (n > 0) {
    size_t take = 64u - s->used;
    if (take > n) take = n;
    memcpy(s->buf + s->used, p, take);
    s->used += take;
    p += take;
    n -= take;
    if (s->used == 64u) {
      sha256_block(s, s->buf);
      s->used = 0;
    }
  }
}

static void sha256_final(Sha256 *s, uint8_t out[32]) {
  uint8_t pad[128];
  size_t padlen = 0;
  pad[padlen++] = 0x80u;
  size_t rem = (s->used + 1u) % 64u;
  size_t zeros = rem <= 56u ? 56u - rem : 120u - rem;
  memset(pad + padlen, 0, zeros);
  padlen += zeros;
  for (int i = 7; i >= 0; i--) {
    pad[padlen++] = (uint8_t)(s->bits >> (i * 8));
  }
  sha256_update(s, pad, padlen);
  for (int i = 0; i < 8; i++) {
    out[i * 4] = (uint8_t)(s->h[i] >> 24);
    out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
    out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
    out[i * 4 + 3] = (uint8_t)s->h[i];
  }
}

static TjValue builtin_sha256_hex(VM *vm, uint32_t arg_base) {
  uint32_t len = 0;
  uint8_t *data = value_bytes(vm, vm->stack[arg_base], &len);
  const uint8_t *sb = NULL;
  uint32_t sl = 0;
  if (!data && !heap_string_view(vm, vm->stack[arg_base], &sb, &sl)) {
    vm_fail(vm, "sha256_hex expects a string or byte array");
  }
  if (!data) {
    data = (uint8_t *)sb;
    len = sl;
  }
  Sha256 sha;
  sha256_init(&sha);
  sha256_update(&sha, data, len);
  uint8_t digest[32];
  sha256_final(&sha, digest);
  char hex[65];
  static const char *digits = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    hex[i * 2] = digits[digest[i] >> 4];
    hex[i * 2 + 1] = digits[digest[i] & 15u];
  }
  return make_string(vm, hex, 64u);
}

/* ------------------------------------------------------------------------- */
/* Base64 / URL encoding                                                     */
/* ------------------------------------------------------------------------- */

static TjValue builtin_base64_encode(VM *vm, uint32_t arg_base) {
  uint32_t len = 0;
  uint8_t *data = value_bytes(vm, vm->stack[arg_base], &len);
  const uint8_t *sb = NULL;
  uint32_t sl = 0;
  if (!data && !heap_string_view(vm, vm->stack[arg_base], &sb, &sl)) {
    vm_fail(vm, "base64_encode expects a string or byte array");
  }
  if (!data) {
    data = (uint8_t *)sb;
    len = sl;
  }
  static const char *tbl =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t olen = ((size_t)len + 2u) / 3u * 4u;
  uint8_t *out = os_xmalloc(olen ? olen : 1u);
  size_t o = 0;
  for (uint32_t i = 0; i < len; i += 3u) {
    uint32_t v = (uint32_t)data[i] << 16;
    if (i + 1u < len) v |= (uint32_t)data[i + 1u] << 8;
    if (i + 2u < len) v |= data[i + 2u];
    out[o++] = (uint8_t)tbl[(v >> 18) & 63u];
    out[o++] = (uint8_t)tbl[(v >> 12) & 63u];
    out[o++] = i + 1u < len ? (uint8_t)tbl[(v >> 6) & 63u] : '=';
    out[o++] = i + 2u < len ? (uint8_t)tbl[v & 63u] : '=';
  }
  TjValue r = make_string(vm, out, o);
  free(out);
  return r;
}

static int b64_val(uint8_t c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static TjValue builtin_base64_decode(VM *vm, uint32_t arg_base) {
  uint32_t len = 0;
  char *s = arg_cstr(vm, arg_base, 0, "base64_decode", &len);
  uint8_t *out = os_xmalloc((size_t)len / 4u * 3u + 4u);
  size_t o = 0;
  int vals[4];
  int nv = 0;
  bool bad = false;
  for (uint32_t i = 0; i < len; i++) {
    uint8_t c = (uint8_t)s[i];
    if (isspace(c)) {
      continue;
    }
    if (c == '=') {
      vals[nv++] = -2;
    } else {
      int v = b64_val(c);
      if (v < 0) {
        bad = true;
        break;
      }
      vals[nv++] = v;
    }
    if (nv == 4) {
      int pad = (vals[2] == -2) + (vals[3] == -2);
      if (vals[0] < 0 || vals[1] < 0 || pad > 2) {
        bad = true;
        break;
      }
      uint32_t x = (uint32_t)vals[0] << 18 | (uint32_t)vals[1] << 12 |
                   (uint32_t)(vals[2] < 0 ? 0 : vals[2]) << 6 |
                   (uint32_t)(vals[3] < 0 ? 0 : vals[3]);
      out[o++] = (uint8_t)(x >> 16);
      if (pad < 2) out[o++] = (uint8_t)(x >> 8);
      if (pad < 1) out[o++] = (uint8_t)x;
      nv = 0;
    }
  }
  free(s);
  if (bad || nv != 0) {
    free(out);
    vm_fail(vm, "base64_decode received invalid base64");
  }
  TjValue r = make_string(vm, out, o);
  free(out);
  return r;
}

static bool url_unreserved(uint8_t c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
         c == '~';
}

static int hex_val(uint8_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static TjValue builtin_url_encode(VM *vm, uint32_t arg_base) {
  uint32_t len = 0;
  uint8_t *data = value_bytes(vm, vm->stack[arg_base], &len);
  const uint8_t *sb = NULL;
  uint32_t sl = 0;
  if (!data && !heap_string_view(vm, vm->stack[arg_base], &sb, &sl)) {
    vm_fail(vm, "url_encode expects a string or byte array");
  }
  if (!data) {
    data = (uint8_t *)sb;
    len = sl;
  }
  static const char *hex = "0123456789ABCDEF";
  uint8_t *out = os_xmalloc((size_t)len * 3u + 1u);
  size_t o = 0;
  for (uint32_t i = 0; i < len; i++) {
    uint8_t c = data[i];
    if (url_unreserved(c)) {
      out[o++] = c;
    } else {
      out[o++] = '%';
      out[o++] = (uint8_t)hex[c >> 4];
      out[o++] = (uint8_t)hex[c & 15u];
    }
  }
  TjValue r = make_string(vm, out, o);
  free(out);
  return r;
}

static TjValue builtin_url_decode(VM *vm, uint32_t arg_base) {
  uint32_t len = 0;
  char *s = arg_cstr(vm, arg_base, 0, "url_decode", &len);
  uint8_t *out = os_xmalloc((size_t)len + 1u);
  size_t o = 0;
  for (uint32_t i = 0; i < len; i++) {
    if (s[i] == '%' && i + 2u < len) {
      int a = hex_val((uint8_t)s[i + 1u]);
      int b = hex_val((uint8_t)s[i + 2u]);
      if (a >= 0 && b >= 0) {
        out[o++] = (uint8_t)(a * 16 + b);
        i += 2u;
        continue;
      }
    }
    out[o++] = (uint8_t)s[i];
  }
  TjValue r = make_string(vm, out, o);
  free(out);
  free(s);
  return r;
}

static TjValue builtin_random_bytes(VM *vm, uint32_t arg_base) {
  int32_t n = value_to_i32(vm, vm->stack[arg_base], "random_bytes");
  if (n < 0 || n > 16 * 1024 * 1024) {
    vm_fail(vm, "random_bytes size must be between 0 and 16777216");
  }
  uint8_t *buf = os_xmalloc((size_t)n ? (size_t)n : 1u);
  size_t off = 0;
  int fd = open("/dev/urandom", O_RDONLY);
  if (fd >= 0) {
    while (off < (size_t)n) {
      ssize_t r = read(fd, buf + off, (size_t)n - off);
      if (r > 0) {
        off += (size_t)r;
      } else if (r < 0 && errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
    close(fd);
  }
  if (off < (size_t)n) {
    for (size_t i = off; i < (size_t)n; i++) {
      buf[i] = (uint8_t)(rand() & 0xFF);
    }
  }
  TjValue r = make_string(vm, buf, (size_t)n);
  free(buf);
  return r;
}

/* ------------------------------------------------------------------------- */
/* Minimal HTTP/1.1 client                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
  char *host;
  char *port;
  char *path;
  bool tls;
} ParsedUrl;

static void parsed_url_free(ParsedUrl *u) {
  free(u->host);
  free(u->port);
  free(u->path);
  memset(u, 0, sizeof(*u));
}

static bool parse_http_url(VM *vm, const char *url, const char *what,
                           ParsedUrl *out) {
  memset(out, 0, sizeof(*out));
  const char *p = url;
  if (strncmp(p, "http://", 7u) == 0) {
    out->tls = false;
    p += 7u;
  } else if (strncmp(p, "https://", 8u) == 0) {
    out->tls = true;
    p += 8u;
  } else {
    vm_fail(vm, "%s only supports http:// and https:// URLs", what);
  }
  const char *slash = strchr(p, '/');
  const char *q = strchr(p, '?');
  const char *endpath = slash;
  if (!endpath || (q && q < endpath)) {
    endpath = q;
  }
  size_t auth_len = endpath ? (size_t)(endpath - p) : strlen(p);
  if (auth_len == 0) {
    vm_fail(vm, "%s URL is missing a host", what);
  }
  const char *at = memchr(p, '@', auth_len);
  if (at) {
    auth_len -= (size_t)(at + 1 - p);
    p = at + 1;
  }
  const char *colon = NULL;
  if (p[0] == '[') {
    const char *rb = memchr(p, ']', auth_len);
    if (!rb) {
      vm_fail(vm, "%s URL has an invalid IPv6 host", what);
    }
    colon = (rb + 1 < p + auth_len && rb[1] == ':') ? rb + 1 : NULL;
  } else {
    colon = memchr(p, ':', auth_len);
  }
  if (colon) {
    size_t hl = (size_t)(colon - p);
    size_t pl = auth_len - hl - 1u;
    out->host = os_memdup0((const uint8_t *)p, (uint32_t)hl);
    out->port = os_memdup0((const uint8_t *)(colon + 1), (uint32_t)pl);
  } else {
    out->host = os_memdup0((const uint8_t *)p, (uint32_t)auth_len);
    out->port = os_xmalloc(4u);
    snprintf(out->port, 4u, "%s", out->tls ? "443" : "80");
  }
  if (out->host[0] == '[') {
    size_t hl = strlen(out->host);
    if (hl >= 2u && out->host[hl - 1u] == ']') {
      memmove(out->host, out->host + 1u, hl - 2u);
      out->host[hl - 2u] = '\0';
    }
  }
  if (endpath) {
    if (endpath[0] == '?') {
      size_t plen = strlen(endpath);
      out->path = os_xmalloc(plen + 2u);
      out->path[0] = '/';
      memcpy(out->path + 1u, endpath, plen + 1u);
    } else {
      out->path = os_memdup0((const uint8_t *)endpath,
                             (uint32_t)strlen(endpath));
    }
  } else {
    out->path = os_xmalloc(2u);
    snprintf(out->path, 2u, "/");
  }
  return true;
}

static int connect_tcp(const char *host, const char *port, int timeout_ms,
                       const char *what, VM *vm) {
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = NULL;
  int gr = getaddrinfo(host, port, &hints, &res);
  if (gr != 0) {
    vm_fail(vm, "%s cannot resolve %s: %s", what, host,
            gai_strerror(gr));
  }
  int fd = -1;
  int last_err = 0;
  for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) {
      last_err = errno;
      continue;
    }
    set_nonblock(fd);
    int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (r == 0) {
      break;
    }
    if (errno == EINPROGRESS) {
      if (tj_vm_async_context(vm)) {
        bool timed_out = false;
        if (timeout_ms > 0) {
          (void)tj_vm_async_wait_fd_timeout(vm, fd, 2u,
                                            (uint64_t)timeout_ms,
                                            &timed_out);
        } else {
          tj_vm_async_wait_fd(vm, fd, 2u);
        }
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (!timed_out &&
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 &&
            soerr == 0) {
          break;
        }
        last_err = timed_out ? ETIMEDOUT
                             : (soerr ? soerr : ECONNREFUSED);
      } else {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : -1);
        if (pr > 0) {
          int soerr = 0;
          socklen_t sl = sizeof(soerr);
          if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 &&
              soerr == 0) {
            break;
          }
          last_err = soerr ? soerr : ECONNREFUSED;
        } else {
          last_err = ETIMEDOUT;
        }
      }
    } else {
      last_err = errno;
    }
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  if (fd < 0) {
    vm_fail(vm, "%s connection to %s:%s failed: %s", what, host, port,
            strerror(last_err ? last_err : ECONNREFUSED));
  }
  return fd;
}

static bool send_all_socket(VM *vm, int fd, const uint8_t *p, size_t n,
                            int timeout_ms) {
  size_t off = 0;
  while (off < n) {
    ssize_t w = send(fd, p + off, n - off, 0);
    if (w > 0) {
      off += (size_t)w;
    } else if (w < 0 && errno == EINTR) {
      continue;
    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (tj_vm_async_context(vm)) {
        if (timeout_ms > 0) {
          bool timed_out = false;
          (void)tj_vm_async_wait_fd_timeout(vm, fd, 2u,
                                            (uint64_t)timeout_ms,
                                            &timed_out);
          if (timed_out) {
            return false;
          }
        } else {
          tj_vm_async_wait_fd(vm, fd, 2u);
        }
        continue;
      }
      struct pollfd pfd;
      pfd.fd = fd;
      pfd.events = POLLOUT;
      pfd.revents = 0;
      if (poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : -1) <= 0) {
        return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

#define HTTP_POOL_MAX 4u

typedef struct {
  char *host;
  char *port;
  int fd;
  uint64_t stamp;
} HttpPoolConn;

typedef struct {
  HttpPoolConn conns[HTTP_POOL_MAX];
  uint32_t count;
  uint64_t stamp;
} HttpPool;

static char *http_dup_str(const char *s) {
  size_t n = strlen(s);
  char *p = os_xmalloc(n + 1u);
  memcpy(p, s, n + 1u);
  return p;
}

static HttpPool *http_pool_get_state(VM *vm, bool create) {
  HttpPool *p = (HttpPool *)vm->http_state;
  if (!p && create) {
    p = calloc(1, sizeof(*p));
    if (!p) {
      vm_fail(vm, "out of memory creating HTTP pool");
    }
    vm->http_state = p;
  }
  return p;
}

static int http_pool_take(VM *vm, const char *host, const char *port) {
  HttpPool *p = http_pool_get_state(vm, false);
  if (!p) {
    return -1;
  }
  for (uint32_t i = 0; i < p->count; i++) {
    HttpPoolConn *c = &p->conns[i];
    if (strcmp(c->host, host) == 0 && strcmp(c->port, port) == 0) {
      int fd = c->fd;
      free(c->host);
      free(c->port);
      p->conns[i] = p->conns[p->count - 1u];
      p->count--;
      return fd;
    }
  }
  return -1;
}

static void http_pool_put(VM *vm, const char *host, const char *port,
                          int fd) {
  HttpPool *p = http_pool_get_state(vm, true);
  for (uint32_t i = 0; i < p->count; i++) {
    if (strcmp(p->conns[i].host, host) == 0 &&
        strcmp(p->conns[i].port, port) == 0) {
      close_fd_quiet(p->conns[i].fd);
      p->conns[i].fd = fd;
      p->conns[i].stamp = ++p->stamp;
      return;
    }
  }
  if (p->count == HTTP_POOL_MAX) {
    uint32_t victim = 0;
    for (uint32_t i = 1; i < p->count; i++) {
      if (p->conns[i].stamp < p->conns[victim].stamp) {
        victim = i;
      }
    }
    close_fd_quiet(p->conns[victim].fd);
    free(p->conns[victim].host);
    free(p->conns[victim].port);
    p->conns[victim] = p->conns[p->count - 1u];
    p->count--;
  }
  HttpPoolConn *c = &p->conns[p->count];
  c->host = http_dup_str(host);
  c->port = http_dup_str(port);
  c->fd = fd;
  c->stamp = ++p->stamp;
  p->count++;
}

void os_vm_destroy(VM *vm) {
  if (!vm || !vm->http_state) {
    return;
  }
  HttpPool *p = (HttpPool *)vm->http_state;
  for (uint32_t i = 0; i < p->count; i++) {
    close_fd_quiet(p->conns[i].fd);
    free(p->conns[i].host);
    free(p->conns[i].port);
  }
  free(p);
  vm->http_state = NULL;
}

/* 1 = complete terminal chunk, 0 = incomplete, -1 = malformed. */
static int chunked_complete(const uint8_t *s, size_t len) {
  size_t i = 0;
  for (;;) {
    size_t line = i;
    while (i + 1u < len && !(s[i] == '\r' && s[i + 1u] == '\n')) {
      i++;
    }
    if (i + 1u >= len) {
      return 0;
    }
    size_t sz = 0;
    bool any = false;
    for (size_t j = line; j < i; j++) {
      uint8_t c = s[j];
      if (c == ';' || c == ' ' || c == '\t') {
        break;
      }
      int h = hex_val(c);
      if (h < 0) {
        return -1;
      }
      any = true;
      if (sz > (SIZE_MAX - (size_t)h) / 16u) {
        return -1;
      }
      sz = sz * 16u + (size_t)h;
    }
    if (!any) {
      return -1;
    }
    i += 2u;
    if (sz == 0) {
      if (i + 2u <= len && s[i] == '\r' && s[i + 1u] == '\n') {
        return 1;
      }
      if (i + 2u > len) {
        return 0;
      }
      /* Optional trailer headers, ending with an empty line. */
      for (;;) {
        size_t t0 = i;
        while (i + 1u < len && !(s[i] == '\r' && s[i + 1u] == '\n')) {
          i++;
        }
        if (i + 1u >= len) {
          return 0;
        }
        if (i == t0) {
          return 1;
        }
        i += 2u;
      }
    }
    if (sz > SIZE_MAX - i - 4u || i + sz + 2u > len) {
      return 0;
    }
    i += sz;
    if (!(s[i] == '\r' && s[i + 1u] == '\n')) {
      return -1;
    }
    i += 2u;
  }
}

/*
 * Detect whether a buffered HTTP response is complete and whether the
 * connection can be reused.  This enables keep-alive without waiting for the
 * server to close the TCP connection on every request.
 */
static bool http_response_complete(const ByteBuf *raw, bool *keep_alive) {
  *keep_alive = false;
  size_t off = 0;
  size_t split = SIZE_MAX;
  int status = 0;
  bool http11 = false;
  bool chunked = false;
  bool conn_close = false;
  bool conn_keep = false;
  size_t content_length = SIZE_MAX;
  for (;;) {
    split = SIZE_MAX;
    for (size_t i = off; i + 3u < raw->len; i++) {
      if (raw->data[i] == '\r' && raw->data[i + 1u] == '\n' &&
          raw->data[i + 2u] == '\r' && raw->data[i + 3u] == '\n') {
        split = i;
        break;
      }
    }
    if (split == SIZE_MAX) {
      return false;
    }
    const uint8_t *p = raw->data + off;
    size_t hlen = split - off;
    http11 = hlen >= 8u && memcmp(p, "HTTP/1.1", 8u) == 0;
    status = 0;
    size_t pos = 0;
    while (pos < hlen && p[pos] != ' ' && p[pos] != '\r') pos++;
    while (pos < hlen && p[pos] == ' ') pos++;
    while (pos < hlen && p[pos] >= '0' && p[pos] <= '9') {
      status = status * 10 + (p[pos] - '0');
      pos++;
    }
    if (status == 100) {
      off = split + 4u;
      continue;
    }
    /* Parse header lines between the status line and the empty line. */
    size_t ls = pos;
    while (ls < hlen && p[ls] != '\n') ls++;
    if (ls < hlen) ls++;
    while (ls < hlen) {
      size_t le = ls;
      while (le < hlen && p[le] != '\n') le++;
      size_t llen = le - ls;
      if (llen > 0 && p[ls + llen - 1u] == '\r') llen--;
      if (llen == 0) break;
      const uint8_t *line = p + ls;
      const uint8_t *colon = memchr(line, ':', llen);
      if (colon) {
        size_t kl = (size_t)(colon - line);
        const uint8_t *val = colon + 1;
        size_t vl = llen - kl - 1u;
        while (vl > 0 && (*val == ' ' || *val == '\t')) { val++; vl--; }
        while (vl > 0 && (val[vl - 1u] == ' ' || val[vl - 1u] == '\t')) vl--;
        if (kl == 14u && strncasecmp((const char *)line, "content-length", 14u) == 0) {
          content_length = 0;
          for (size_t vi = 0; vi < vl && val[vi] >= '0' && val[vi] <= '9';
               vi++) {
            content_length = content_length * 10u + (size_t)(val[vi] - '0');
          }
        } else if (kl == 17u &&
                   strncasecmp((const char *)line, "transfer-encoding",
                               17u) == 0) {
          if (vl >= 7u && strncasecmp((const char *)val, "chunked", 7u) == 0) {
            chunked = true;
          }
        } else if (kl == 10u &&
                   strncasecmp((const char *)line, "connection", 10u) == 0) {
          if (vl == 5u && strncasecmp((const char *)val, "close", 5u) == 0) {
            conn_close = true;
          } else if (vl == 10u &&
                     strncasecmp((const char *)val, "keep-alive", 10u) == 0) {
            conn_keep = true;
          }
        }
      }
      ls = le + (le < hlen ? 1u : 0u);
    }
    break;
  }
  const uint8_t *body = raw->data + split + 4u;
  size_t body_len = raw->len - (split + 4u);
  bool complete = false;
  if (chunked) {
    int r = chunked_complete(body, body_len);
    if (r < 0) {
      *keep_alive = false;
      return true;
    }
    complete = r == 1;
  } else if (content_length != SIZE_MAX) {
    complete = body_len >= content_length;
  }
  if (complete) {
    *keep_alive = !conn_close && (http11 || conn_keep);
  }
  return complete;
}

static bool recv_http_response(VM *vm, int fd, int timeout_ms,
                               ByteBuf *raw, bool *keep_alive_out) {
  if (keep_alive_out) {
    *keep_alive_out = false;
  }
  struct timespec start;
  clock_gettime(CLOCK_MONOTONIC, &start);
  for (;;) {
    int wait_ms = 200;
    int remaining_ms = -1;
    if (timeout_ms > 0) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      int64_t el = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
                   (now.tv_nsec - start.tv_nsec) / 1000000;
      if (el >= timeout_ms) {
        return false;
      }
      remaining_ms = timeout_ms - (int)el;
      if (timeout_ms - el < wait_ms) {
        wait_ms = (int)(timeout_ms - el);
      }
    }
    if (tj_vm_async_context(vm)) {
      if (remaining_ms > 0) {
        bool timed_out = false;
        (void)tj_vm_async_wait_fd_timeout(vm, fd, 1u,
                                          (uint64_t)remaining_ms,
                                          &timed_out);
        if (timed_out) {
          return false;
        }
      } else {
        tj_vm_async_wait_fd(vm, fd, 1u);
      }
    } else {
      struct pollfd pfd;
      pfd.fd = fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      int pr = poll(&pfd, 1, wait_ms);
      if (pr == 0) {
        continue;
      }
      if (pr < 0) {
        if (errno == EINTR) continue;
        return false;
      }
    }
    uint8_t buf[8192];
    ssize_t r = recv(fd, buf, sizeof(buf), 0);
    if (r > 0) {
      bb_append(raw, buf, (size_t)r);
      if (raw->len > 64u * 1024u * 1024u) {
        return false;
      }
      bool ka = false;
      if (http_response_complete(raw, &ka)) {
        if (keep_alive_out) {
          *keep_alive_out = ka;
        }
        return true;
      }
    } else if (r == 0) {
      return true;
    } else if (errno == EINTR || errno == EAGAIN ||
               errno == EWOULDBLOCK) {
      continue;
    } else {
      return false;
    }
  }
}

static bool decode_chunked(const uint8_t *src, size_t len, ByteBuf *out) {
  size_t i = 0;
  while (i < len) {
    size_t line = i;
    while (i + 1u < len && !(src[i] == '\r' && src[i + 1u] == '\n')) {
      i++;
    }
    if (i + 1u >= len) {
      return false;
    }
    size_t sz = 0;
    bool any = false;
    for (size_t j = line; j < i; j++) {
      uint8_t c = src[j];
      if (c == ';' || c == ' ' || c == '\t') {
        break;
      }
      int h = hex_val(c);
      if (h < 0) {
        return false;
      }
      any = true;
      sz = sz * 16u + (size_t)h;
    }
    if (!any) {
      return false;
    }
    i += 2u;
    if (sz == 0) {
      return true;
    }
    if (i + sz + 2u > len) {
      return false;
    }
    bb_append(out, src + i, sz);
    i += sz;
    if (i + 1u < len && src[i] == '\r' && src[i + 1u] == '\n') {
      i += 2u;
    }
  }
  return false;
}

/*
 * Fallback HTTPS through the system curl (when present).  Keeping this out
 * of the VM's own core preserves the compact dependency-free runtime while
 * still providing ordinary https:// calls on developer machines.
 */
static bool https_via_curl(VM *vm, const char *method, const char *url,
                           const uint8_t *body, size_t body_len,
                           int timeout_ms, ByteBuf *raw, const char *what) {
  SpawnSpec spec;
  memset(&spec, 0, sizeof(spec));
  spec.program = os_memdup0((const uint8_t *)"/usr/bin/curl", 14u);
  spec.use_shell = false;
  spec.timeout_ms = timeout_ms > 0 ? timeout_ms : 30000;
  sl_push(&spec.argv, os_memdup0((const uint8_t *)"-sS", 3u));
  sl_push(&spec.argv, os_memdup0((const uint8_t *)"--include", 9u));
  sl_push(&spec.argv, os_memdup0((const uint8_t *)"--max-time", 10u));
  char tbuf[32];
  snprintf(tbuf, sizeof(tbuf), "%d", (spec.timeout_ms + 999) / 1000);
  sl_push(&spec.argv, os_memdup0((const uint8_t *)tbuf, (uint32_t)strlen(tbuf)));
  sl_push(&spec.argv, os_memdup0((const uint8_t *)"-X", 2u));
  sl_push(&spec.argv, os_memdup0((const uint8_t *)method,
                                 (uint32_t)strlen(method)));
  if (strcmp(method, "POST") == 0) {
    sl_push(&spec.argv, os_memdup0((const uint8_t *)"--data-binary", 13u));
    sl_push(&spec.argv, os_memdup0((const uint8_t *)"@-", 2u));
    spec.input = os_xmalloc(body_len ? body_len : 1u);
    if (body_len) memcpy(spec.input, body, body_len);
    spec.input_len = body_len;
  }
  sl_push(&spec.argv, os_memdup0((const uint8_t *)"--", 2u));
  sl_push(&spec.argv, os_memdup0((const uint8_t *)url, (uint32_t)strlen(url)));
  Spawned sp;
  spawn_process(vm, &spec, what, &sp);
  int timeout = spec.timeout_ms;
  ByteBuf eb = {0};
  int code = -1;
  bool timed = false;
  if (tj_vm_async_context(vm)) {
    AsyncCapture *st =
        async_capture_new(vm, sp.pid, sp.fd_in, spec.input, spec.input_len,
                          sp.fd_out, sp.fd_err, timeout, raw, &eb);
    async_capture_run(vm, st, &code, &timed);
  } else {
    poll_capture(sp.pid, sp.fd_in, spec.input, spec.input_len,
                 sp.fd_out, sp.fd_err, timeout, raw, &eb,
                 &code, &timed);
    close_fd_quiet(sp.fd_out);
    close_fd_quiet(sp.fd_err);
  }
  spawn_spec_free(&spec);
  bool ok = code == 0 && raw->len > 0;
  if (!ok) {
    /* Surface curl's error text when it failed. */
    char msg[256];
    size_t n = eb.len < sizeof(msg) - 1u ? eb.len : sizeof(msg) - 1u;
    if (n) memcpy(msg, eb.data, n);
    msg[n] = '\0';
    free(raw->data);
    raw->data = NULL;
    raw->len = raw->cap = 0;
    free(eb.data);
    vm_fail(vm, "%s https request failed (%s)", what,
            n ? msg : "curl unavailable or request failed");
  }
  free(eb.data);
  return true;
}

typedef struct {
  char *key;
  char *val;
} HeaderPair;

static TjValue http_request(VM *vm, uint32_t arg_base, uint32_t argc,
                            bool post) {
  const char *what = post ? "http_post" : "http_get";
  char *url = arg_cstr(vm, arg_base, 0, what, NULL);
  const uint8_t *body = NULL;
  size_t body_len = 0;
  uint32_t body_tmp_len = 0;
  uint8_t *body_tmp = NULL;
  int timeout_ms = 30000;
  if (post) {
    if (argc >= 2u && vm->stack[arg_base + 1u] != TJ_NIL) {
      body_tmp = value_bytes(vm, vm->stack[arg_base + 1u], &body_tmp_len);
      const uint8_t *sb = NULL;
      uint32_t sl = 0;
      if (!body_tmp &&
          !heap_string_view(vm, vm->stack[arg_base + 1u], &sb, &sl)) {
        free(url);
        vm_fail(vm, "%s body must be a string or byte array", what);
      }
      if (body_tmp) {
        body = body_tmp;
        body_len = body_tmp_len;
      } else {
        body = sb;
        body_len = sl;
      }
    }
    if (argc >= 3u) {
      timeout_ms = value_to_i32(vm, vm->stack[arg_base + 2u], what);
    }
  } else if (argc >= 2u) {
    timeout_ms = value_to_i32(vm, vm->stack[arg_base + 1u], what);
  }
  if (timeout_ms < 0) timeout_ms = 0;
  ParsedUrl pu;
  parse_http_url(vm, url, what, &pu);
  ByteBuf raw = {0};
  if (pu.tls) {
    https_via_curl(vm, post ? "POST" : "GET", url, body, body_len,
                   timeout_ms, &raw, what);
  } else {
    int fd = http_pool_take(vm, pu.host, pu.port);
    bool reused = fd >= 0;
    ByteBuf req = {0};
    char hdr[1024];
    int hn = snprintf(hdr, sizeof(hdr),
                      "%s %s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: "
                      "TinyJIT/0.1\r\nAccept: */*\r\nConnection: keep-alive\r\n",
                      post ? "POST" : "GET", pu.path, pu.host,
                      (strcmp(pu.port, "80") == 0 ? "" : ":"), 
                      (strcmp(pu.port, "80") == 0 ? "" : pu.port));
    if (hn < 0) hn = 0;
    bb_append(&req, hdr, (size_t)hn);
    if (post) {
      char cl[64];
      int cn = snprintf(cl, sizeof(cl), "Content-Length: %zu\r\n", body_len);
      if (cn < 0) cn = 0;
      bb_append(&req, cl, (size_t)cn);
    }
    bb_append(&req, "\r\n", 2u);
    if (post && body_len) {
      bb_append(&req, body, body_len);
    }
    bool got = false;
    bool keep_alive = false;
    for (int attempt = 0; attempt < 2; attempt++) {
      if (fd < 0) {
        fd = connect_tcp(pu.host, pu.port, timeout_ms, what, vm);
      }
      bool sent =
          send_all_socket(vm, fd, req.data, req.len, timeout_ms);
      keep_alive = false;
      if (sent) {
        got = recv_http_response(vm, fd, timeout_ms, &raw, &keep_alive);
      } else {
        got = false;
      }
      if (got && raw.len > 0) {
        break;
      }
      close_fd_quiet(fd);
      fd = -1;
      raw.len = 0;
      keep_alive = false;
      if (!reused || attempt >= 1) {
        got = false;
        break;
      }
      reused = false;
    }
    free(req.data);
    if (got && fd >= 0) {
      if (keep_alive) {
        http_pool_put(vm, pu.host, pu.port, fd);
      } else {
        close_fd_quiet(fd);
      }
    } else if (fd >= 0) {
      close_fd_quiet(fd);
    }
    if (!got) {
      free(raw.data);
      parsed_url_free(&pu);
      free(url);
      vm_fail(vm, "%s request failed or timed out", what);
    }
  }
  free(url);
  parsed_url_free(&pu);

  /* Split headers and body. */
  size_t split = SIZE_MAX;
  for (size_t i = 0; i + 3u < raw.len; i++) {
    if (raw.data[i] == '\r' && raw.data[i + 1u] == '\n' &&
        raw.data[i + 2u] == '\r' && raw.data[i + 3u] == '\n') {
      split = i;
      break;
    }
  }
  if (split == SIZE_MAX) {
    free(raw.data);
    vm_fail(vm, "%s response is malformed", what);
  }
  size_t header_end = split + 4u;
  const char *p = (const char *)raw.data;
  const char *headers_end = (const char *)raw.data + split;
  int status = 0;
  if (strncmp(p, "HTTP/", 5u) == 0) {
    const char *sp = strchr(p, ' ');
    if (sp) {
      status = atoi(sp + 1);
    }
  }
  if (status == 100) {
    /* Skip an interim 100 Continue response. */
    size_t body_off = header_end;
    const char *next = strstr((const char *)raw.data + header_end, "\r\n\r\n");
    if (next) {
      size_t extra = (size_t)(next - (const char *)raw.data) + 4u;
      if (extra <= raw.len) {
        memmove(raw.data, raw.data + body_off, raw.len - body_off);
        raw.len -= body_off;
        header_end = extra - body_off;
        p = (const char *)raw.data;
        headers_end = (const char *)raw.data + header_end - 4u;
        const char *s2 = strchr(p, ' ');
        status = s2 ? atoi(s2 + 1) : 0;
      }
    }
  }
  /* Parse headers into an array of pairs. */
  HeaderPair *hp = NULL;
  size_t nh = 0, ch = 0;
  bool chunked = false;
  size_t content_length = SIZE_MAX;
  const char *line = strchr(p, '\n');
  while (line && line < headers_end) {
    line++;
    const char *eol = memchr(line, '\n', (size_t)(headers_end - line));
    if (!eol) break;
    size_t llen = (size_t)(eol - line);
    if (llen > 0 && line[llen - 1u] == '\r') llen--;
    if (llen == 0) break;
    const char *colon = memchr(line, ':', llen);
    if (!colon) {
      line = eol;
      continue;
    }
    size_t kl = (size_t)(colon - line);
    const char *val = colon + 1;
    size_t vl = llen - kl - 1u;
    while (vl > 0 && (*val == ' ' || *val == '\t')) { val++; vl--; }
    while (vl > 0 && (val[vl - 1u] == ' ' || val[vl - 1u] == '\t')) vl--;
    char *k = os_xmalloc(kl + 1u);
    for (size_t i = 0; i < kl; i++) {
      k[i] = (char)tolower((unsigned char)line[i]);
    }
    k[kl] = '\0';
    char *v = os_memdup0((const uint8_t *)val, (uint32_t)vl);
    if (strcmp(k, "transfer-encoding") == 0 &&
        strstr(v, "chunked") != NULL) {
      chunked = true;
    }
    if (strcmp(k, "content-length") == 0) {
      content_length = (size_t)strtoull(v, NULL, 10);
    }
    if (nh == ch) {
      ch = ch ? ch * 2u : 16u;
      hp = os_xrealloc(hp, ch * sizeof(*hp));
    }
    hp[nh].key = k;
    hp[nh].val = v;
    nh++;
    line = eol;
  }
  ByteBuf decoded = {0};
  const uint8_t *raw_body = raw.data + header_end;
  size_t raw_body_len = raw.len - header_end;
  if (chunked) {
    if (!decode_chunked(raw_body, raw_body_len, &decoded)) {
      for (size_t i = 0; i < nh; i++) { free(hp[i].key); free(hp[i].val); }
      free(hp);
      free(decoded.data);
      free(raw.data);
      vm_fail(vm, "%s sent malformed chunked response", what);
    }
  } else {
    size_t n = raw_body_len;
    if (content_length != SIZE_MAX && content_length < n) {
      n = content_length;
    }
    bb_append(&decoded, raw_body, n);
  }

  uint32_t save = vm->sp;
  /* Build header map first, keeping it rooted while building the outer map. */
  uint32_t lock = roots_begin(vm, 1u);
  uint32_t hroot = roots_begin(vm, (uint32_t)(nh * 2u));
  for (size_t i = 0; i < nh; i++) {
    vm->stack[hroot + (uint32_t)i * 2u] =
        make_string(vm, hp[i].key, strlen(hp[i].key));
    vm->stack[hroot + (uint32_t)i * 2u + 1u] =
        make_string(vm, hp[i].val, strlen(hp[i].val));
  }
  vm->sp = hroot + (uint32_t)(nh * 2u);
  TjValue headers =
      heap_make_map_from_stack(vm, hroot, (uint32_t)nh);
  vm->sp = hroot;
  vm->stack[lock] = headers;
  uint32_t base = roots_begin(vm, 6u);
  vm->stack[base] = make_string(vm, "status", 6u);
  vm->stack[base + 1u] = make_i64(vm, status);
  vm->stack[base + 2u] = make_string(vm, "headers", 7u);
  vm->stack[base + 3u] = vm->stack[lock];
  vm->stack[base + 4u] = make_string(vm, "body", 4u);
  vm->stack[base + 5u] = make_string(vm, decoded.data, decoded.len);
  TjValue out = heap_make_map_from_stack(vm, base, 3u);
  vm->sp = save;
  for (size_t i = 0; i < nh; i++) {
    free(hp[i].key);
    free(hp[i].val);
  }
  free(hp);
  free(decoded.data);
  free(raw.data);
  return out;
}

/* ------------------------------------------------------------------------- */
/* Public dispatch                                                           */
/* ------------------------------------------------------------------------- */

bool os_builtin_call(VM *vm, uint32_t bid, uint32_t arg_base, uint32_t argc,
                     TjValue *out) {
  TjValue r;
  switch (bid) {
    case BI_PROC_RUN:
      r = builtin_proc_run(vm, arg_base, argc);
      break;
    case BI_PROC_START:
      r = builtin_proc_start(vm, arg_base, argc);
      break;
    case BI_PROC_WAIT_HANDLE:
      r = handle_wait(vm, arg_base, argc, "proc_wait_handle");
      break;
    case BI_PROC_KILL_HANDLE:
      r = builtin_proc_kill_handle(vm, arg_base, argc);
      break;
    case BI_FD_READ:
      r = builtin_fd_read(vm, arg_base, argc);
      break;
    case BI_FD_WRITE:
      r = builtin_fd_write(vm, arg_base);
      break;
    case BI_FD_CLOSE:
      r = builtin_fd_close(vm, arg_base);
      break;
    case BI_ENV_GET:
      r = builtin_env_get(vm, arg_base);
      break;
    case BI_ENV_SET:
      r = builtin_env_set(vm, arg_base);
      break;
    case BI_ENV_ALL:
      r = builtin_env_all(vm);
      break;
    case BI_GETCWD:
      r = builtin_getcwd(vm);
      break;
    case BI_CHDIR:
      r = builtin_chdir(vm, arg_base);
      break;
    case BI_GETPID:
      r = make_i64(vm, (int64_t)getpid());
      break;
    case BI_PLATFORM:
      r = builtin_platform(vm);
      break;
    case BI_NOW_MS:
      r = make_i64(vm, realtime_us() / 1000);
      break;
    case BI_NOW_US:
      r = make_i64(vm, realtime_us());
      break;
    case BI_MONOTONIC_MS:
      r = make_i64(vm, monotonic_us() / 1000);
      break;
    case BI_SLEEP_MS:
      r = builtin_sleep_ms(vm, arg_base);
      break;
    case BI_WRITE_FILE:
      r = write_file_common(vm, arg_base, false, "write_file");
      break;
    case BI_APPEND_FILE:
      r = write_file_common(vm, arg_base, true, "append_file");
      break;
    case BI_FILE_STAT:
      r = builtin_file_stat(vm, arg_base);
      break;
    case BI_LIST_DIR:
      r = builtin_list_dir(vm, arg_base);
      break;
    case BI_PATH_EXISTS:
      r = builtin_path_exists(vm, arg_base);
      break;
    case BI_REMOVE_FILE:
      r = builtin_unary_path_op(vm, arg_base, "remove_file", unlink);
      break;
    case BI_REMOVE_DIR:
      r = builtin_unary_path_op(vm, arg_base, "remove_dir", rmdir);
      break;
    case BI_RENAME_FILE:
      r = builtin_rename_file(vm, arg_base);
      break;
    case BI_MAKE_DIR: {
      char *p = arg_cstr(vm, arg_base, 0, "make_dir", NULL);
      int rc = mkdir_helper(p);
      free(p);
      r = tj_make_int(rc == 0 ? 0 : -1);
      break;
    }
    case BI_SHA256_HEX:
      r = builtin_sha256_hex(vm, arg_base);
      break;
    case BI_BASE64_ENCODE:
      r = builtin_base64_encode(vm, arg_base);
      break;
    case BI_BASE64_DECODE:
      r = builtin_base64_decode(vm, arg_base);
      break;
    case BI_URL_ENCODE:
      r = builtin_url_encode(vm, arg_base);
      break;
    case BI_URL_DECODE:
      r = builtin_url_decode(vm, arg_base);
      break;
    case BI_PATH_JOIN:
      r = builtin_path_join(vm, arg_base, argc);
      break;
    case BI_PATH_DIRNAME:
      r = builtin_path_dirname(vm, arg_base);
      break;
    case BI_PATH_BASENAME:
      r = builtin_path_basename(vm, arg_base);
      break;
    case BI_PATH_EXTNAME:
      r = builtin_path_extname(vm, arg_base);
      break;
    case BI_PATH_IS_ABS: {
      char *p = arg_cstr(vm, arg_base, 0, "path_is_abs", NULL);
      r = p[0] == '/' ? TJ_TRUE : TJ_FALSE;
      free(p);
      break;
    }
    case BI_PATH_NORMALIZE:
      r = builtin_path_normalize(vm, arg_base);
      break;
    case BI_HTTP_GET:
      r = http_request(vm, arg_base, argc, false);
      break;
    case BI_HTTP_POST:
      r = http_request(vm, arg_base, argc, true);
      break;
    case BI_RANDOM_BYTES:
      r = builtin_random_bytes(vm, arg_base);
      break;
    default:
      return false;
  }
  *out = r;
  return true;
}
