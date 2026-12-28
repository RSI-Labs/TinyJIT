#include "runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#endif

static int32_t net_arg_int(VM *vm, uint32_t base, uint32_t index,
                           const char *what) {
  return vm_to_i32(vm, vm->stack[base + index], what);
}

static void socket_options(int fd) {
  (void)fd;
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static void set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

static bool net_ensure_backend(VM *vm) {
  if (vm->net_backend >= 0) {
    return true;
  }
#if defined(__APPLE__)
  int fd = kqueue();
  if (fd < 0) {
    return false;
  }
  vm->net_backend = fd;
  return true;
#elif defined(__linux__)
  int fd = epoll_create1(0);
  if (fd < 0) {
    return false;
  }
  vm->net_backend = fd;
  return true;
#else
  return false;
#endif
}

static void net_ensure_watch(VM *vm, uint32_t fd) {
  if (fd < vm->net_watch_cap) {
    return;
  }
  uint32_t nc = vm->net_watch_cap ? vm->net_watch_cap * 2u : 64u;
  while (nc <= fd) {
    nc *= 2u;
  }
  uint8_t *nw = realloc(vm->net_watch, nc);
  if (!nw) {
    vm_fail(vm, "out of memory growing network watch table");
  }
  memset(nw + vm->net_watch_cap, 0, nc - vm->net_watch_cap);
  vm->net_watch = nw;
  vm->net_watch_cap = nc;
}

static bool net_backend_update(VM *vm, int fd, uint8_t old_events,
                               uint8_t new_events) {
  if (old_events == new_events) {
    return true;
  }
#if defined(__APPLE__)
  struct kevent changes[2];
  int n = 0;
  if ((old_events & 1u) != (new_events & 1u)) {
    EV_SET(&changes[n], (uintptr_t)fd, EVFILT_READ,
           (new_events & 1u) ? (EV_ADD | EV_ENABLE) : EV_DELETE, 0, 0, NULL);
    n++;
  }
  if ((old_events & 2u) != (new_events & 2u)) {
    EV_SET(&changes[n], (uintptr_t)fd, EVFILT_WRITE,
           (new_events & 2u) ? (EV_ADD | EV_ENABLE) : EV_DELETE, 0, 0, NULL);
    n++;
  }
  if (n && kevent(vm->net_backend, changes, n, NULL, 0, NULL) < 0) {
    return false;
  }
  return true;
#elif defined(__linux__)
  struct epoll_event ev;
  memset(&ev, 0, sizeof(ev));
  if (new_events & 1u) ev.events |= EPOLLIN;
  if (new_events & 2u) ev.events |= EPOLLOUT;
#ifdef EPOLLRDHUP
  ev.events |= EPOLLRDHUP;
#endif
  ev.data.fd = fd;
  int op;
  if (old_events == 0) {
    op = EPOLL_CTL_ADD;
  } else if (new_events == 0) {
    op = EPOLL_CTL_DEL;
  } else {
    op = EPOLL_CTL_MOD;
  }
  if (epoll_ctl(vm->net_backend, op, fd, &ev) < 0) {
    if (op == EPOLL_CTL_ADD && errno == EEXIST) {
      return epoll_ctl(vm->net_backend, EPOLL_CTL_MOD, fd, &ev) == 0;
    }
    if (op == EPOLL_CTL_DEL && (errno == ENOENT || errno == EBADF)) {
      return true;
    }
    return false;
  }
  return true;
#else
  (void)vm;
  (void)fd;
  return false;
#endif
}

static void net_unwatch(VM *vm, int fd) {
  if (fd < 0 || (uint32_t)fd >= vm->net_watch_cap ||
      vm->net_backend < 0) {
    return;
  }
  uint8_t old = vm->net_watch[fd];
  if (old) {
    (void)net_backend_update(vm, fd, old, 0);
    vm->net_watch[fd] = 0;
  }
}

static void net_ensure_ready(VM *vm, uint32_t need) {
  if (need <= vm->net_ready_cap) {
    return;
  }
  uint32_t nc = vm->net_ready_cap ? vm->net_ready_cap * 2u : 64u;
  while (nc < need) {
    nc *= 2u;
  }
  TjNetReady *nr =
      realloc(vm->net_ready, (size_t)nc * sizeof(TjNetReady));
  if (!nr) {
    vm_fail(vm, "out of memory growing network ready buffer");
  }
  vm->net_ready = nr;
  vm->net_ready_cap = nc;
}

static void net_ensure_event_buf(VM *vm, uint32_t need, size_t elem) {
  if (need <= vm->net_event_cap) {
    return;
  }
  uint32_t nc = vm->net_event_cap ? vm->net_event_cap * 2u : 64u;
  while (nc < need) {
    nc *= 2u;
  }
  void *nb = realloc(vm->net_event_buf, (size_t)nc * elem);
  if (!nb) {
    vm_fail(vm, "out of memory growing network event buffer");
  }
  vm->net_event_buf = nb;
  vm->net_event_cap = nc;
}

static TjValue net_tcp_listen(VM *vm, int32_t port) {
  (void)vm;
  if (port <= 0 || port > 65535) {
    return TJ_NIL;
  }
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return TJ_NIL;
  }
  socket_options(fd);
  set_nonblocking(fd);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(fd, 4096) < 0) {
    close(fd);
    return TJ_NIL;
  }
  return tj_make_int(fd);
}

static TjValue net_tcp_connect(VM *vm, int32_t port) {
  if (port <= 0 || port > 65535) {
    return TJ_NIL;
  }
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return TJ_NIL;
  }
  socket_options(fd);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  set_nonblocking(fd);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
  if (rc < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK &&
      errno != EINTR) {
    close(fd);
    return TJ_NIL;
  }
  if (rc < 0 && tj_vm_async_context(vm)) {
    tj_vm_async_wait_fd(vm, fd, 2u);
    int err = 0;
    socklen_t elen = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 ||
        err != 0) {
      close(fd);
      return TJ_NIL;
    }
  }
  return tj_make_int(fd);
}

static TjValue net_sock_accept(VM *vm, int32_t fd) {
  for (;;) {
    int cfd = accept(fd, NULL, NULL);
    if (cfd >= 0) {
      socket_options(cfd);
      int one = 1;
      setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      set_nonblocking(cfd);
      return tj_make_int(cfd);
    }
    if (errno == EINTR) {
      continue;
    }
    if ((errno == EAGAIN || errno == EWOULDBLOCK) &&
        tj_vm_async_context(vm)) {
      tj_vm_async_wait_fd(vm, fd, 1u);
      continue;
    }
    return TJ_NIL;
  }
}

static TjValue net_sock_read(VM *vm, int32_t fd) {
  uint8_t buf[8192];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n > 0) {
      return heap_make_string(vm, buf, (uint32_t)n);
    }
    if (n == 0) {
      return heap_make_string(vm, (const uint8_t *)"", 0);
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      if (tj_vm_async_context(vm)) {
        tj_vm_async_wait_fd(vm, fd, 1u);
        continue;
      }
      return TJ_NIL;
    }
    return heap_make_string(vm, (const uint8_t *)"", 0);
  }
}

static TjValue net_sock_write(VM *vm, int32_t fd, TjValue value) {
  const uint8_t *bytes = NULL;
  uint32_t len = 0;
  if (!heap_string_view(vm, value, &bytes, &len)) {
    vm_fail(vm, "sock_write expects a string");
  }
  for (;;) {
    ssize_t n = write(fd, bytes, len);
    if (n >= 0) {
      return tj_make_int((int32_t)n);
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      if (tj_vm_async_context(vm)) {
        tj_vm_async_wait_fd(vm, fd, 2u);
        continue;
      }
      return TJ_NIL;
    }
    return tj_make_int(-1);
  }
}

static TjValue net_sock_error(VM *vm, int32_t fd) {
  (void)vm;
  int err = 0;
  socklen_t len = sizeof(err);
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) {
    return tj_make_int(errno);
  }
  return tj_make_int(err);
}

bool net_builtin_call(VM *vm, uint32_t bid, uint32_t arg_base, uint32_t argc,
                      TjValue *out) {
  (void)argc;
  switch (bid) {
    case BI_TCP_LISTEN: {
      int32_t port = net_arg_int(vm, arg_base, 0, "tcp_listen");
      *out = net_tcp_listen(vm, port);
      return true;
    }
    case BI_TCP_CONNECT: {
      int32_t port = net_arg_int(vm, arg_base, 0, "tcp_connect");
      *out = net_tcp_connect(vm, port);
      return true;
    }
    case BI_SOCK_ACCEPT: {
      int32_t fd = net_arg_int(vm, arg_base, 0, "sock_accept");
      *out = net_sock_accept(vm, fd);
      return true;
    }
    case BI_SOCK_READ: {
      int32_t fd = net_arg_int(vm, arg_base, 0, "sock_read");
      *out = net_sock_read(vm, fd);
      return true;
    }
    case BI_SOCK_WRITE: {
      int32_t fd = net_arg_int(vm, arg_base, 0, "sock_write");
      *out = net_sock_write(vm, fd, vm->stack[arg_base + 1u]);
      return true;
    }
    case BI_SOCK_CLOSE: {
      int32_t fd = net_arg_int(vm, arg_base, 0, "sock_close");
      net_unwatch(vm, fd);
      tj_vm_async_fd_closed(vm, fd);
      if (fd >= 0) {
        close(fd);
      }
      *out = TJ_NIL;
      return true;
    }
    case BI_SOCK_ERROR: {
      int32_t fd = net_arg_int(vm, arg_base, 0, "sock_error");
      *out = net_sock_error(vm, fd);
      return true;
    }
    case BI_NET_WATCH: {
      int32_t fd = net_arg_int(vm, arg_base, 0, "net_watch");
      int32_t events = net_arg_int(vm, arg_base, 1, "net_watch");
      if (fd < 0) {
        vm_fail(vm, "net_watch expects a non-negative fd");
      }
      uint8_t want = (uint8_t)(events & 3);
      if (!net_ensure_backend(vm)) {
        vm_fail(vm, "network event backend unavailable");
      }
      net_ensure_watch(vm, (uint32_t)fd);
      uint8_t old = vm->net_watch[fd];
      if (!net_backend_update(vm, fd, old, want)) {
        vm_fail(vm, "net_watch failed on fd %d", fd);
      }
      vm->net_watch[fd] = want;
      *out = TJ_NIL;
      return true;
    }
    case BI_NET_WAIT: {
      int32_t timeout = net_arg_int(vm, arg_base, 0, "net_wait");
      if (timeout < 0) {
        timeout = 0;
      }
      if (!net_ensure_backend(vm)) {
        vm_fail(vm, "network event backend unavailable");
      }
      uint32_t cap = vm->net_ready_cap ? vm->net_ready_cap : 64u;
      net_ensure_ready(vm, cap);
      int n = 0;
#if defined(__APPLE__)
      net_ensure_event_buf(vm, vm->net_ready_cap, sizeof(struct kevent));
      struct kevent *evs = (struct kevent *)vm->net_event_buf;
      struct timespec ts;
      ts.tv_sec = timeout / 1000;
      ts.tv_nsec = (long)(timeout % 1000) * 1000000L;
      n = kevent(vm->net_backend, NULL, 0, evs,
                 (int)vm->net_ready_cap, &ts);
      if (n < 0) {
        if (errno == EINTR) n = 0;
        else vm_fail(vm, "kevent failed: %s", strerror(errno));
      }
      for (int i = 0; i < n; i++) {
        uint8_t bits = 0;
        if (evs[i].filter == EVFILT_READ) bits |= 1u;
        if (evs[i].filter == EVFILT_WRITE) bits |= 2u;
        if (evs[i].flags & EV_ERROR) {
          if (evs[i].filter == EVFILT_READ) bits |= 1u;
          if (evs[i].filter == EVFILT_WRITE) bits |= 2u;
        }
        vm->net_ready[i].fd = (int32_t)evs[i].ident;
        vm->net_ready[i].events = bits ? bits : 1u;
      }
#elif defined(__linux__)
      net_ensure_event_buf(vm, vm->net_ready_cap, sizeof(struct epoll_event));
      struct epoll_event *evs = (struct epoll_event *)vm->net_event_buf;
      n = epoll_wait(vm->net_backend, evs, (int)vm->net_ready_cap, timeout);
      if (n < 0) {
        if (errno == EINTR) n = 0;
        else vm_fail(vm, "epoll_wait failed: %s", strerror(errno));
      }
      for (int i = 0; i < n; i++) {
        uint8_t bits = 0;
        uint32_t e = evs[i].events;
        if (e & (EPOLLIN | EPOLLHUP | EPOLLERR
#ifdef EPOLLRDHUP
                 | EPOLLRDHUP
#endif
                 )) {
          bits |= 1u;
        }
        if (e & (EPOLLOUT | EPOLLHUP | EPOLLERR)) {
          bits |= 2u;
        }
        vm->net_ready[i].fd = evs[i].data.fd;
        vm->net_ready[i].events = bits ? bits : 1u;
      }
#else
      (void)timeout;
      vm_fail(vm, "network event backend unavailable");
#endif
      vm->net_ready_count = (uint32_t)n;
      *out = tj_make_int(n);
      return true;
    }
    case BI_NET_READY: {
      int32_t idx = net_arg_int(vm, arg_base, 0, "net_ready");
      if (idx < 0 || (uint32_t)idx >= vm->net_ready_count) {
        *out = tj_make_int(-1);
      } else {
        int32_t packed =
            (vm->net_ready[idx].fd << 2) | (int32_t)vm->net_ready[idx].events;
        *out = tj_make_int(packed);
      }
      return true;
    }
    default:
      return false;
  }
}

void net_destroy(VM *vm) {
  for (uint32_t fd = 0; fd < vm->net_watch_cap; fd++) {
    if (vm->net_watch[fd]) {
      close((int)fd);
    }
  }
  if (vm->net_backend >= 0) {
    close(vm->net_backend);
    vm->net_backend = -1;
  }
  free(vm->net_watch);
  vm->net_watch = NULL;
  vm->net_watch_cap = 0;
  free(vm->net_ready);
  vm->net_ready = NULL;
  vm->net_ready_cap = 0;
  vm->net_ready_count = 0;
  free(vm->net_event_buf);
  vm->net_event_buf = NULL;
  vm->net_event_cap = 0;
}
