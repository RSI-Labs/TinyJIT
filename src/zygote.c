#define _POSIX_C_SOURCE 200809L

#include "zygote.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define ZY_MAGIC 0x544A5A59u
#define ZY_VERSION 1u
#define ZY_MAX_FN 1024u
#define ZY_MAX_ARGS 64u
#define ZY_MAX_STR (16u * 1024u * 1024u)
#define ZY_MAX_RESP (64u * 1024u * 1024u)
#define ZY_MAX_CHILDREN 4096u
#define ZY_MAX_FDS 65536u

static volatile sig_atomic_t zy_stop = 0;

static void zy_signal(int sig) {
  (void)sig;
  zy_stop = 1;
}

static bool zy_write_all(int fd, const void *buf, size_t n) {
  const uint8_t *p = (const uint8_t *)buf;
  while (n) {
    ssize_t w = write(fd, p, n);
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

static bool zy_read_all(int fd, void *buf, size_t n) {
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

static bool zy_write_u32(int fd, uint32_t v) {
  uint8_t b[4];
  b[0] = (uint8_t)(v & 0xFFu);
  b[1] = (uint8_t)((v >> 8) & 0xFFu);
  b[2] = (uint8_t)((v >> 16) & 0xFFu);
  b[3] = (uint8_t)((v >> 24) & 0xFFu);
  return zy_write_all(fd, b, sizeof(b));
}

static bool zy_read_u32(int fd, uint32_t *v) {
  uint8_t b[4];
  if (!zy_read_all(fd, b, sizeof(b))) {
    return false;
  }
  *v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
       ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
  return true;
}

static int zy_connect(const char *socket_path) {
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
  return fd;
}

static bool zy_send_request(int fd, const char *fn, uint32_t fn_len,
                            const int32_t *int_args, uint32_t n_int_args,
                            const char *str_arg, bool has_str_arg) {
  if (!zy_write_u32(fd, ZY_MAGIC) || !zy_write_u32(fd, ZY_VERSION) ||
      !zy_write_u32(fd, fn_len) || !zy_write_all(fd, fn, fn_len) ||
      !zy_write_u32(fd, n_int_args)) {
    return false;
  }
  for (uint32_t i = 0; i < n_int_args; i++) {
    if (!zy_write_u32(fd, (uint32_t)int_args[i])) {
      return false;
    }
  }
  if (!zy_write_u32(fd, has_str_arg ? 1u : 0u)) {
    return false;
  }
  if (has_str_arg) {
    uint32_t slen = (uint32_t)strlen(str_arg ? str_arg : "");
    if (!zy_write_u32(fd, slen) ||
        (slen && !zy_write_all(fd, str_arg, slen))) {
      return false;
    }
  }
  return true;
}

typedef struct {
  char *fn;
  uint32_t fn_len;
  int32_t *int_args;
  uint32_t n_int_args;
  char *str_arg;
  uint32_t str_len;
  bool has_str_arg;
} ZyRequest;

static void zy_request_free(ZyRequest *req) {
  free(req->fn);
  free(req->int_args);
  free(req->str_arg);
  memset(req, 0, sizeof(*req));
}

static bool zy_read_request(int fd, ZyRequest *req) {
  memset(req, 0, sizeof(*req));
  uint32_t magic = 0, version = 0;
  if (!zy_read_u32(fd, &magic) || !zy_read_u32(fd, &version) ||
      magic != ZY_MAGIC || version != ZY_VERSION) {
    return false;
  }
  if (!zy_read_u32(fd, &req->fn_len) || req->fn_len == 0 ||
      req->fn_len > ZY_MAX_FN) {
    return false;
  }
  req->fn = malloc((size_t)req->fn_len + 1u);
  if (!req->fn) {
    return false;
  }
  if (!zy_read_all(fd, req->fn, req->fn_len)) {
    zy_request_free(req);
    return false;
  }
  req->fn[req->fn_len] = '\0';
  if (!zy_read_u32(fd, &req->n_int_args) ||
      req->n_int_args > ZY_MAX_ARGS) {
    zy_request_free(req);
    return false;
  }
  if (req->n_int_args) {
    req->int_args =
        malloc((size_t)req->n_int_args * sizeof(int32_t));
    if (!req->int_args) {
      zy_request_free(req);
      return false;
    }
    for (uint32_t i = 0; i < req->n_int_args; i++) {
      uint32_t bits = 0;
      if (!zy_read_u32(fd, &bits)) {
        zy_request_free(req);
        return false;
      }
      req->int_args[i] = (int32_t)bits;
    }
  }
  uint32_t has_str = 0;
  if (!zy_read_u32(fd, &has_str) || has_str > 1u) {
    zy_request_free(req);
    return false;
  }
  req->has_str_arg = has_str != 0;
  if (req->has_str_arg) {
    if (!zy_read_u32(fd, &req->str_len) || req->str_len > ZY_MAX_STR) {
      zy_request_free(req);
      return false;
    }
    req->str_arg = malloc((size_t)req->str_len + 1u);
    if (!req->str_arg) {
      zy_request_free(req);
      return false;
    }
    if (req->str_len &&
        !zy_read_all(fd, req->str_arg, req->str_len)) {
      zy_request_free(req);
      return false;
    }
    req->str_arg[req->str_len] = '\0';
  }
  return true;
}

static bool zy_prepare_args(VM *vm, const ZyRequest *req) {
  if (setjmp(vm->err_jmp) != 0) {
    vm->running = false;
    vm->sp = 0;
    return false;
  }
  vm->failed = false;
  vm->error[0] = '\0';
  vm->running = true;
  uint32_t argc = req->n_int_args + (req->has_str_arg ? 1u : 0u);
  if (argc) {
    vm_ensure_stack(vm, argc);
  }
  vm->sp = argc;
  for (uint32_t i = 0; i < argc; i++) {
    vm->stack[i] = TJ_NIL;
  }
  for (uint32_t i = 0; i < req->n_int_args; i++) {
    vm->stack[i] = tj_make_int(req->int_args[i]);
  }
  if (req->has_str_arg) {
    vm->stack[req->n_int_args] =
        heap_make_string(vm, (const uint8_t *)req->str_arg, req->str_len);
  }
  vm->running = false;
  return true;
}

static bool zy_format_result(VM *vm, TjValue value, char **out_buf,
                             uint32_t *out_len) {
  *out_buf = NULL;
  *out_len = 0;
  if (setjmp(vm->err_jmp) != 0) {
    vm->running = false;
    return false;
  }
  vm->failed = false;
  vm->error[0] = '\0';
  vm->running = true;
  char *buf = NULL;
  size_t len = 0;
  FILE *f = open_memstream(&buf, &len);
  if (!f) {
    vm->running = false;
    snprintf(vm->error, sizeof(vm->error),
             "out of memory formatting task result");
    vm->failed = true;
    return false;
  }
  vm_print_value(f, vm, value, false, 0);
  fflush(f);
  fclose(f);
  vm->running = false;
  if (len > UINT32_MAX) {
    free(buf);
    snprintf(vm->error, sizeof(vm->error),
             "task result is too large to return");
    vm->failed = true;
    return false;
  }
  *out_buf = buf;
  *out_len = (uint32_t)len;
  return true;
}

static void zy_reap_children(pid_t *pids, size_t *npids) {
  for (;;) {
    int status = 0;
    pid_t p = waitpid(-1, &status, WNOHANG);
    if (p <= 0) {
      break;
    }
    for (size_t i = 0; i < *npids; i++) {
      if (pids[i] == p) {
        pids[i] = pids[*npids - 1u];
        (*npids)--;
        break;
      }
    }
  }
}

static void zy_sanitize_child_fds(int keep_fd) {
  int dn = open("/dev/null", O_RDWR);
  if (dn >= 0) {
    (void)dup2(dn, STDIN_FILENO);
    (void)dup2(dn, STDOUT_FILENO);
    (void)dup2(dn, STDERR_FILENO);
    if (dn > 2 && dn != keep_fd) {
      close(dn);
    }
  }
  /*
   * Enumerate open descriptors instead of probing every possible fd up to
   * RLIMIT_NOFILE (which can be >1M on macOS and costs milliseconds).
   */
  const char *fd_dirs[] = {"/dev/fd", "/proc/self/fd"};
  for (size_t di = 0; di < sizeof(fd_dirs) / sizeof(fd_dirs[0]); di++) {
    DIR *dir = opendir(fd_dirs[di]);
    if (!dir) {
      continue;
    }
    int dir_fd = dirfd(dir);
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
      const char *name = ent->d_name;
      if (!*name) {
        continue;
      }
      bool digits = true;
      for (const char *p = name; *p; p++) {
        if (!isdigit((unsigned char)*p)) {
          digits = false;
          break;
        }
      }
      if (!digits) {
        continue;
      }
      int fd = atoi(name);
      if (fd > STDERR_FILENO && fd != keep_fd && fd != dir_fd) {
        (void)close(fd);
      }
    }
    closedir(dir);
    return;
  }
  /*
   * Fallback for systems without /dev/fd or /proc/self/fd: still bound the
   * scan to a small range rather than RLIMIT_NOFILE.
   */
  long maxfd = sysconf(_SC_OPEN_MAX);
  if (maxfd < 0 || maxfd > (long)ZY_MAX_FDS) {
    maxfd = (long)ZY_MAX_FDS;
  }
  for (int fd = STDERR_FILENO + 1; fd < (int)maxfd; fd++) {
    if (fd != keep_fd) {
      (void)close(fd);
    }
  }
}

static int zy_child_task(VM *vm, int client_fd) {
  if (client_fd <= STDERR_FILENO) {
    int nfd = fcntl(client_fd, F_DUPFD, STDERR_FILENO + 1);
    if (nfd >= 0) {
      close(client_fd);
      client_fd = nfd;
    }
  }
  signal(SIGINT, SIG_DFL);
  signal(SIGTERM, SIG_DFL);
  tj_vm_after_fork(vm);
  zy_sanitize_child_fds(client_fd);

  ZyRequest req;
  if (!zy_read_request(client_fd, &req)) {
    close(client_fd);
    return 1;
  }
  vm->cfg.nargs = req.n_int_args > TJ_MAX_ARGS
                      ? TJ_MAX_ARGS
                      : req.n_int_args;
  for (uint32_t i = 0; i < vm->cfg.nargs; i++) {
    vm->cfg.args[i] = req.int_args[i];
  }
  vm->cfg.has_str_arg = req.has_str_arg;
  vm->cfg.str_arg = req.has_str_arg ? req.str_arg : NULL;

  uint32_t status = 0;
  bool failed = !zy_prepare_args(vm, &req);
  TjValue result = TJ_NIL;
  char *outbuf = NULL;
  size_t outlen = 0;
  FILE *outf = NULL;
  if (!failed) {
    outf = open_memstream(&outbuf, &outlen);
    if (!outf) {
      failed = true;
      status = 2;
      snprintf(vm->error, sizeof(vm->error),
               "out of memory opening task output stream");
    } else {
      FILE *old_out = vm->out;
      vm->out = outf;
      uint32_t argc =
          req.n_int_args + (req.has_str_arg ? 1u : 0u);
      bool ok = tj_vm_call_named(vm, req.fn, req.fn_len, 0, argc,
                                 &result);
      fflush(outf);
      fclose(outf);
      outf = NULL;
      vm->out = old_out;
      if (!ok) {
        failed = true;
        status = 1;
      }
    }
  } else {
    status = 1;
  }

  char *resbuf = NULL;
  uint32_t reslen = 0;
  bool has_result = false;
  if (!failed && result != TJ_NIL) {
    if (!zy_format_result(vm, result, &resbuf, &reslen)) {
      failed = true;
      status = 1;
    } else {
      has_result = true;
    }
  }
  if (outlen > UINT32_MAX) {
    failed = true;
    status = 2;
    snprintf(vm->error, sizeof(vm->error),
             "task output is too large to return");
    outlen = 0;
  }
  uint32_t out32 = (uint32_t)outlen;
  const char *err = failed ? vm->error : "";
  uint32_t errlen = (uint32_t)strlen(err);
  if ((uint64_t)reslen + out32 + errlen > ZY_MAX_RESP) {
    failed = true;
    status = 2;
    free(resbuf);
    resbuf = NULL;
    reslen = 0;
    has_result = false;
    err = "task response is too large";
    errlen = (uint32_t)strlen(err);
  }
  bool sent =
      zy_write_u32(client_fd, ZY_MAGIC) &&
      zy_write_u32(client_fd, ZY_VERSION) &&
      zy_write_u32(client_fd, status) &&
      zy_write_u32(client_fd, has_result ? 1u : 0u) &&
      zy_write_u32(client_fd, reslen) &&
      zy_write_u32(client_fd, out32) &&
      zy_write_u32(client_fd, errlen);
  if (sent && reslen) {
    sent = zy_write_all(client_fd, resbuf, reslen);
  }
  if (sent && out32) {
    sent = zy_write_all(client_fd, outbuf, out32);
  }
  if (sent && errlen) {
    sent = zy_write_all(client_fd, err, errlen);
  }
  (void)sent;
  free(resbuf);
  free(outbuf);
  zy_request_free(&req);
  close(client_fd);
  return failed ? 1 : 0;
}

int tj_zygote_serve(const char *socket_path, VM *vm) {
  if (!socket_path || !*socket_path || !vm) {
    fprintf(stderr, "tinyjit: invalid zygote socket or VM\n");
    return 2;
  }
  struct sockaddr_un sun;
  memset(&sun, 0, sizeof(sun));
  sun.sun_family = AF_UNIX;
  if (strlen(socket_path) >= sizeof(sun.sun_path)) {
    fprintf(stderr, "tinyjit: zygote socket path is too long\n");
    return 2;
  }
  memcpy(sun.sun_path, socket_path, strlen(socket_path) + 1u);
  struct stat st;
  if (lstat(socket_path, &st) == 0) {
    if (!S_ISSOCK(st.st_mode)) {
      fprintf(stderr,
              "tinyjit: zygote path '%s' exists and is not a socket\n",
              socket_path);
      return 2;
    }
    (void)unlink(socket_path);
  }
  int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (listen_fd < 0) {
    fprintf(stderr, "tinyjit: zygote socket: %s\n", strerror(errno));
    return 2;
  }
  if (bind(listen_fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
    fprintf(stderr, "tinyjit: zygote bind '%s': %s\n", socket_path,
            strerror(errno));
    close(listen_fd);
    return 2;
  }
  (void)chmod(socket_path, 0600);
  if (listen(listen_fd, 128) != 0) {
    fprintf(stderr, "tinyjit: zygote listen: %s\n", strerror(errno));
    close(listen_fd);
    (void)unlink(socket_path);
    return 2;
  }
  signal(SIGINT, zy_signal);
  signal(SIGTERM, zy_signal);
  signal(SIGPIPE, SIG_IGN);
  zy_stop = 0;
  pid_t children[ZY_MAX_CHILDREN];
  size_t nchildren = 0;
  fflush(NULL);
  fprintf(stderr, "tinyjit: zygote ready on %s (pid %ld)\n", socket_path,
          (long)getpid());
  while (!zy_stop) {
    struct pollfd pfd;
    pfd.fd = listen_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 200);
    if (pr < 0) {
      if (errno == EINTR) {
        zy_reap_children(children, &nchildren);
        continue;
      }
      break;
    }
    if (pr > 0 && (pfd.revents & POLLIN)) {
      int client_fd = accept(listen_fd, NULL, NULL);
      if (client_fd >= 0) {
        if (nchildren >= ZY_MAX_CHILDREN) {
          close(client_fd);
        } else {
          fflush(NULL);
          pid_t pid = fork();
          if (pid == 0) {
            int rc = zy_child_task(vm, client_fd);
            _exit(rc);
          } else if (pid > 0) {
            close(client_fd);
            children[nchildren++] = pid;
          } else {
            close(client_fd);
          }
        }
      }
    }
    zy_reap_children(children, &nchildren);
  }
  for (size_t i = 0; i < nchildren; i++) {
    (void)kill(children[i], SIGTERM);
  }
  for (size_t i = 0; i < nchildren; i++) {
    int status = 0;
    while (waitpid(children[i], &status, 0) < 0 && errno == EINTR) {
    }
  }
  close(listen_fd);
  (void)unlink(socket_path);
  return 0;
}

int tj_zygote_call(const char *socket_path, const char *function_name,
                   const int32_t *int_args, uint32_t n_int_args,
                   const char *str_arg, bool has_str_arg) {
  if (!socket_path || !function_name || !*function_name ||
      n_int_args > ZY_MAX_ARGS) {
    fprintf(stderr, "tinyjit: invalid zygote request\n");
    return 2;
  }
  uint32_t fn_len = (uint32_t)strlen(function_name);
  if (fn_len == 0 || fn_len > ZY_MAX_FN) {
    fprintf(stderr, "tinyjit: invalid zygote function name\n");
    return 2;
  }
  if (has_str_arg && str_arg &&
      strlen(str_arg) > (size_t)ZY_MAX_STR) {
    fprintf(stderr, "tinyjit: zygote string argument is too large\n");
    return 2;
  }
  signal(SIGPIPE, SIG_IGN);
  int fd = zy_connect(socket_path);
  if (fd < 0) {
    fprintf(stderr, "tinyjit: zygote connect '%s': %s\n", socket_path,
            strerror(errno));
    return 2;
  }
  if (!zy_send_request(fd, function_name, fn_len, int_args, n_int_args,
                       str_arg, has_str_arg)) {
    fprintf(stderr, "tinyjit: zygote request write failed: %s\n",
            strerror(errno));
    close(fd);
    return 2;
  }
  uint32_t magic = 0, version = 0, status = 0, has_result = 0;
  uint32_t reslen = 0, outlen = 0, errlen = 0;
  bool ok = zy_read_u32(fd, &magic) && zy_read_u32(fd, &version) &&
            zy_read_u32(fd, &status) &&
            zy_read_u32(fd, &has_result) &&
            zy_read_u32(fd, &reslen) &&
            zy_read_u32(fd, &outlen) &&
            zy_read_u32(fd, &errlen) &&
            magic == ZY_MAGIC && version == ZY_VERSION &&
            status <= 2u && has_result <= 1u &&
            reslen <= ZY_MAX_RESP && outlen <= ZY_MAX_RESP &&
            errlen <= ZY_MAX_RESP &&
            (uint64_t)reslen + outlen + errlen <= ZY_MAX_RESP;
  char *res = NULL;
  char *out = NULL;
  char *err = NULL;
  if (ok) {
    res = reslen ? malloc((size_t)reslen + 1u) : NULL;
    out = outlen ? malloc((size_t)outlen + 1u) : NULL;
    err = errlen ? malloc((size_t)errlen + 1u) : NULL;
    ok = (!reslen || res) && (!outlen || out) && (!errlen || err) &&
         (!reslen || zy_read_all(fd, res, reslen)) &&
         (!outlen || zy_read_all(fd, out, outlen)) &&
         (!errlen || zy_read_all(fd, err, errlen));
    if (ok) {
      if (res) res[reslen] = '\0';
      if (out) out[outlen] = '\0';
      if (err) err[errlen] = '\0';
    }
  }
  close(fd);
  if (!ok) {
    fprintf(stderr, "tinyjit: zygote protocol error\n");
    free(res);
    free(out);
    free(err);
    return 2;
  }
  if (outlen) {
    (void)fwrite(out, 1, outlen, stdout);
  }
  if (status == 0 && has_result) {
    if (reslen) {
      (void)fwrite(res, 1, reslen, stdout);
    }
    fputc('\n', stdout);
  }
  if (errlen) {
    (void)fwrite(err, 1, errlen, stderr);
    if (err[errlen - 1u] != '\n') {
      fputc('\n', stderr);
    }
  }
  (void)fflush(stdout);
  (void)fflush(stderr);
  free(res);
  free(out);
  free(err);
  return status == 0 ? 0 : 1;
}
