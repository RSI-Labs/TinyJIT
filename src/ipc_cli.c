#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

/*
 * tinyjit-ipc-cli is intentionally self-contained and tiny: it links only
 * libc and never pulls in the compiler, VM, heap or JIT.  Startup latency is
 * the primary design constraint, so the hot path uses fixed stack buffers,
 * one writev request, one read loop and direct write/writev for output.
 */

#define IPC_MAGIC 0x544A5A59u
#define IPC_VERSION 1u
#define IPC_MAX_FN 1024u
#define IPC_MAX_ARGS 64u
#define IPC_MAX_STR (16u * 1024u * 1024u)
#define IPC_MAX_RESP (64u * 1024u * 1024u)
#define IPC_INT_MIN (-(1 << 28))
#define IPC_INT_MAX ((1 << 28) - 1)
#define IPC_SMALL_BUF 2048u

static void write_all(int fd, const void *buf, size_t n) {
  const uint8_t *p = (const uint8_t *)buf;
  while (n) {
    ssize_t w = write(fd, p, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    if (w == 0) {
      return;
    }
    p += (size_t)w;
    n -= (size_t)w;
  }
}

static void writev_all(int fd, const struct iovec *iov_in, int count) {
  struct iovec iov[8];
  if (count <= 0) {
    return;
  }
  if (count > (int)(sizeof(iov) / sizeof(iov[0]))) {
    count = (int)(sizeof(iov) / sizeof(iov[0]));
  }
  for (int i = 0; i < count; i++) {
    iov[i] = iov_in[i];
  }
  while (count > 0) {
    ssize_t w = writev(fd, iov, count);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    if (w == 0) {
      return;
    }
    size_t done = (size_t)w;
    while (count > 0 && done >= iov[0].iov_len) {
      done -= iov[0].iov_len;
      for (int i = 1; i < count; i++) {
        iov[i - 1] = iov[i];
      }
      count--;
    }
    if (count > 0 && done) {
      iov[0].iov_base = (uint8_t *)iov[0].iov_base + done;
      iov[0].iov_len -= done;
    }
  }
}

static bool read_all(int fd, void *buf, size_t n) {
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

static void put_u32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int fail_text(const char *msg) {
  static const char prefix[] = "tinyjit-ipc-cli: ";
  write_all(2, prefix, sizeof(prefix) - 1u);
  write_all(2, msg, strlen(msg));
  write_all(2, "\n", 1u);
  return 2;
}

static int fail_path(const char *what, const char *path) {
  static const char prefix[] = "tinyjit-ipc-cli: ";
  static const char suffix[] = "' failed\n";
  write_all(2, prefix, sizeof(prefix) - 1u);
  write_all(2, what, strlen(what));
  write_all(2, " '", 2u);
  write_all(2, path, strlen(path));
  write_all(2, suffix, sizeof(suffix) - 1u);
  return 2;
}

static void usage_text(int fd) {
  static const char text[] =
      "tinyjit-ipc-cli - minimal low-latency TinyJIT zygote client\n"
      "\n"
      "Usage:\n"
      "  tinyjit-ipc-cli SOCKET FUNCTION [options]\n"
      "  tinyjit-ipc-cli [--socket SOCKET] FUNCTION [options]\n"
      "\n"
      "Options:\n"
      "  -s, --socket PATH   zygote Unix socket (default: $TINYJIT_SOCKET)\n"
      "      --arg N         append integer argument (max 64)\n"
      "      --str-arg S     append one string argument\n"
      "  -h, --help          show this help\n"
      "      --version       show version\n"
      "\n"
      "Environment:\n"
      "  TINYJIT_SOCKET      default Unix socket path\n"
      "  TJ_SOCKET           fallback Unix socket path\n";
  write_all(fd, text, sizeof(text) - 1u);
}

static bool parse_int29(const char *s, int32_t *out) {
  if (!s || !*s) {
    return false;
  }
  bool neg = false;
  if (*s == '-' || *s == '+') {
    neg = *s == '-';
    s++;
    if (!*s) {
      return false;
    }
  }
  uint64_t v = 0;
  for (; *s; s++) {
    if (*s < '0' || *s > '9') {
      return false;
    }
    v = v * 10u + (uint32_t)(*s - '0');
    if (v > 268435456u) {
      return false;
    }
  }
  int64_t sv = neg ? -(int64_t)v : (int64_t)v;
  if (sv < IPC_INT_MIN || sv > IPC_INT_MAX) {
    return false;
  }
  *out = (int32_t)sv;
  return true;
}

static int connect_unix(const char *path) {
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof(sa));
  sa.sun_family = AF_UNIX;
  size_t len = strlen(path);
  memcpy(sa.sun_path, path, len + 1u);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  if (connect(fd, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0) {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }
  return fd;
}

int main(int argc, char **argv) {
  const char *socket_path = NULL;
  const char *explicit_socket = NULL;
  const char *pos[2] = {NULL, NULL};
  uint32_t npos = 0;
  const char *fn = NULL;
  const char *str_arg = NULL;
  bool has_str = false;
  uint32_t n_int = 0;
  int32_t int_args[IPC_MAX_ARGS];

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--") == 0) {
      for (i++; i < argc; i++) {
        if (npos >= 2u) {
          return fail_text("too many arguments");
        }
        pos[npos++] = argv[i];
      }
      break;
    }
    if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
      usage_text(1);
      return 0;
    }
    if (strcmp(a, "--version") == 0) {
      static const char ver[] = "tinyjit-ipc-cli 0.1.0\n";
      write_all(1, ver, sizeof(ver) - 1u);
      return 0;
    }
    if (strcmp(a, "-s") == 0 || strcmp(a, "--socket") == 0) {
      if (i + 1 >= argc) {
        return fail_text("--socket needs a path");
      }
      explicit_socket = argv[++i];
      continue;
    }
    if (strcmp(a, "--arg") == 0) {
      if (i + 1 >= argc) {
        return fail_text("--arg needs a value");
      }
      if (n_int >= IPC_MAX_ARGS) {
        return fail_text("too many --arg values (max 64)");
      }
      if (!parse_int29(argv[++i], &int_args[n_int])) {
        return fail_text("invalid --arg value");
      }
      n_int++;
      continue;
    }
    if (strcmp(a, "--str-arg") == 0) {
      if (i + 1 >= argc) {
        return fail_text("--str-arg needs a value");
      }
      str_arg = argv[++i];
      has_str = true;
      continue;
    }
    if (a[0] == '-' && a[1] != '\0') {
      return fail_text("unknown option (try --help)");
    }
    if (npos >= 2u) {
      return fail_text("too many arguments");
    }
    pos[npos++] = a;
  }

  if (npos == 2u) {
    if (explicit_socket) {
      return fail_text("specify socket either positionally or with --socket");
    }
    socket_path = pos[0];
    fn = pos[1];
  } else if (npos == 1u) {
    fn = pos[0];
    socket_path = explicit_socket;
    if (!socket_path || !*socket_path) {
      socket_path = getenv("TINYJIT_SOCKET");
    }
    if (!socket_path || !*socket_path) {
      socket_path = getenv("TJ_SOCKET");
    }
  } else if (explicit_socket && npos == 0u) {
    return fail_text("missing FUNCTION");
  } else {
    usage_text(2);
    return 2;
  }

  if (!socket_path || !*socket_path) {
    return fail_text("missing SOCKET (or set TINYJIT_SOCKET)");
  }
  if (!fn || !*fn) {
    return fail_text("missing FUNCTION");
  }
  uint32_t fn_len = (uint32_t)strlen(fn);
  if (fn_len > IPC_MAX_FN) {
    return fail_text("function name is too long");
  }
  uint32_t str_len = 0;
  if (has_str) {
    size_t sl = strlen(str_arg ? str_arg : "");
    if (sl > IPC_MAX_STR) {
      return fail_text("string argument is too large");
    }
    str_len = (uint32_t)sl;
  }
  if (strlen(socket_path) >=
      sizeof(((struct sockaddr_un *)0)->sun_path)) {
    return fail_text("socket path is too long");
  }

  (void)signal(SIGPIPE, SIG_IGN);
  int fd = connect_unix(socket_path);
  if (fd < 0) {
    return fail_path("connect", socket_path);
  }

  uint8_t head[12];
  put_u32(head, IPC_MAGIC);
  put_u32(head + 4u, IPC_VERSION);
  put_u32(head + 8u, fn_len);
  uint8_t args_buf[4u + IPC_MAX_ARGS * 4u];
  put_u32(args_buf, n_int);
  for (uint32_t i = 0; i < n_int; i++) {
    put_u32(args_buf + 4u + i * 4u, (uint32_t)int_args[i]);
  }
  uint8_t tail[8];
  memset(tail, 0, sizeof(tail));
  if (has_str) {
    put_u32(tail, 1u);
    put_u32(tail + 4u, str_len);
  }
  struct iovec req[5];
  int nreq = 0;
  req[nreq].iov_base = head;
  req[nreq].iov_len = sizeof(head);
  nreq++;
  req[nreq].iov_base = (void *)fn;
  req[nreq].iov_len = fn_len;
  nreq++;
  req[nreq].iov_base = args_buf;
  req[nreq].iov_len = 4u + (size_t)n_int * 4u;
  nreq++;
  req[nreq].iov_base = tail;
  req[nreq].iov_len = has_str ? 8u : 4u;
  nreq++;
  if (has_str && str_len) {
    req[nreq].iov_base = (void *)str_arg;
    req[nreq].iov_len = str_len;
    nreq++;
  }
  writev_all(fd, req, nreq);

  uint8_t rh[28];
  if (!read_all(fd, rh, sizeof(rh))) {
    close(fd);
    return fail_text("zygote response header read failed");
  }
  uint32_t magic = get_u32(rh);
  uint32_t version = get_u32(rh + 4u);
  uint32_t status = get_u32(rh + 8u);
  uint32_t has_res = get_u32(rh + 12u);
  uint32_t reslen = get_u32(rh + 16u);
  uint32_t outlen = get_u32(rh + 20u);
  uint32_t errlen = get_u32(rh + 24u);
  uint64_t total64 = (uint64_t)reslen + outlen + errlen;
  if (magic != IPC_MAGIC || version != IPC_VERSION || status > 2u ||
      has_res > 1u || reslen > IPC_MAX_RESP || outlen > IPC_MAX_RESP ||
      errlen > IPC_MAX_RESP || total64 > IPC_MAX_RESP) {
    close(fd);
    return fail_text("zygote protocol error");
  }
  size_t total = (size_t)total64;
  uint8_t small[IPC_SMALL_BUF];
  uint8_t *buf = NULL;
  if (total <= sizeof(small)) {
    buf = small;
  } else {
    buf = (uint8_t *)malloc(total);
    if (!buf) {
      close(fd);
      return fail_text("out of memory reading response");
    }
  }
  bool read_ok = total == 0 || read_all(fd, buf, total);
  close(fd);
  if (!read_ok) {
    if (buf != small) {
      free(buf);
    }
    return fail_text("zygote response payload read failed");
  }

  uint8_t *res = buf;
  uint8_t *out = buf + reslen;
  uint8_t *err = out + outlen;

  struct iovec out_iov[3];
  int nout = 0;
  if (outlen) {
    out_iov[nout].iov_base = out;
    out_iov[nout].iov_len = outlen;
    nout++;
  }
  if (status == 0u && has_res) {
    if (reslen) {
      out_iov[nout].iov_base = res;
      out_iov[nout].iov_len = reslen;
      nout++;
    }
    out_iov[nout].iov_base = (void *)"\n";
    out_iov[nout].iov_len = 1u;
    nout++;
  }
  if (nout) {
    writev_all(1, out_iov, nout);
  }
  if (errlen) {
    struct iovec err_iov[2];
    int nerr = 0;
    err_iov[nerr].iov_base = err;
    err_iov[nerr].iov_len = errlen;
    nerr++;
    if (err[errlen - 1u] != '\n') {
      err_iov[nerr].iov_base = (void *)"\n";
      err_iov[nerr].iov_len = 1u;
      nerr++;
    }
    writev_all(2, err_iov, nerr);
  }
  if (buf != small) {
    free(buf);
  }
  return status == 0u ? 0 : 1;
}
