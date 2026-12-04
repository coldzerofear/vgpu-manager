/*
 * Copyright (c) 2026, vgpu-manager authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Observer/worker plumbing for the cross-process import probes (G0-5).
 *
 * The parent only ever uses NVML: it holds no GPU memory, creates no Vulkan or
 * CUDA object, and closes every fd it relays at once, so it cannot be what
 * keeps an allocation alive. Workers are forked before NVML is initialised and
 * do their own initialisation, one command at a time. */
#ifndef VK_PROBE_XPROC_H
#define VK_PROBE_XPROC_H

#include <sys/socket.h>
#include <sys/wait.h>

#include "probe_nvml.h"

typedef struct {
  int op;
  int result; /* API result of the command, 0 = success */
  uint64_t value;
} probe_msg_t;

typedef struct {
  pid_t pid;
  int sock;
  const char *name;
} probe_worker_t;

static inline void probe_send(int sock, const probe_msg_t *m, int fd) {
  struct iovec io = {.iov_base = (void *)m, .iov_len = sizeof(*m)};
  union {
    char buf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
  } u;
  struct msghdr h = {.msg_iov = &io, .msg_iovlen = 1};
  if (fd >= 0) {
    memset(&u, 0, sizeof(u));
    h.msg_control = u.buf;
    h.msg_controllen = sizeof(u.buf);
    struct cmsghdr *c = CMSG_FIRSTHDR(&h);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(int));
  }
  if (sendmsg(sock, &h, 0) != (ssize_t)sizeof(*m)) DIE("sendmsg failed");
}

/* 0 on success, -1 when the peer is gone. *fd is -1 when none came along. */
static inline int probe_recv(int sock, probe_msg_t *m, int *fd) {
  struct iovec io = {.iov_base = m, .iov_len = sizeof(*m)};
  union {
    char buf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
  } u;
  struct msghdr h = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = u.buf,
                     .msg_controllen = sizeof(u.buf)};
  if (fd) *fd = -1;
  if (recvmsg(sock, &h, 0) != (ssize_t)sizeof(*m)) return -1;
  struct cmsghdr *c = CMSG_FIRSTHDR(&h);
  if (c && c->cmsg_type == SCM_RIGHTS) {
    int got;
    memcpy(&got, CMSG_DATA(c), sizeof(int));
    if (fd) {
      *fd = got;
    } else {
      close(got);
    }
  }
  return 0;
}

typedef void (*probe_worker_fn)(int sock);

/* The observer's ends of every worker socket. A later worker inherits them and
 * must close them, or an earlier worker never sees EOF. */
static int g_observer_socks[8];
static int g_observer_nsocks;

static inline void probe_spawn(probe_worker_t *w, const char *name, probe_worker_fn fn) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) DIE("socketpair");
  fflush(stdout);
  pid_t p = fork();
  if (p < 0) DIE("fork");
  if (p == 0) {
    close(sv[0]);
    for (int i = 0; i < g_observer_nsocks; i++) close(g_observer_socks[i]);
    fn(sv[1]);
    fflush(stdout);
    _exit(0);
  }
  close(sv[1]);
  if (g_observer_nsocks >= 8) DIE("too many workers");
  g_observer_socks[g_observer_nsocks++] = sv[0];
  w->pid = p;
  w->sock = sv[0];
  w->name = name;
}

/* Run one command in a worker. fd_in is passed along (and left open here);
 * a returned fd is handed to the caller, who must close it. */
static inline probe_msg_t probe_call(probe_worker_t *w, int op, uint64_t value, int fd_in,
                                     int *fd_out) {
  probe_msg_t m = {.op = op, .value = value};
  probe_send(w->sock, &m, fd_in);
  if (probe_recv(w->sock, &m, fd_out) != 0) DIE("worker %s died on op %d", w->name, op);
  printf("CALL worker=%s op=%d result=%d value=%llu\n", w->name, op, m.result,
         (unsigned long long)m.value);
  return m;
}

static inline void probe_finish(probe_worker_t *w) {
  close(w->sock);
  int st = 0;
  waitpid(w->pid, &st, 0);
  printf("EXIT worker=%s pid=%d status=0x%x\n", w->name, (int)w->pid, st);
}

typedef struct {
  unsigned long long a_gfx, a_comp, b_gfx, b_comp, dev;
} probe_obs_t;

static inline probe_obs_t probe_observe(const probe_nvml_t *n, const char *step,
                                        const probe_worker_t *a, const probe_worker_t *b,
                                        const probe_obs_t *base) {
  static probe_snapshot_t s;
  usleep(200000);
  probe_snapshot(n, &s);
  probe_obs_t o = {0};
  int ag = 0, ac = 0, bg = 0, bc = 0;
  o.a_gfx = probe_used(s.graphics, s.ngraphics, (unsigned int)a->pid, &ag);
  o.a_comp = probe_used(s.compute, s.ncompute, (unsigned int)a->pid, &ac);
  if (b) {
    o.b_gfx = probe_used(s.graphics, s.ngraphics, (unsigned int)b->pid, &bg);
    o.b_comp = probe_used(s.compute, s.ncompute, (unsigned int)b->pid, &bc);
  }
  o.dev = s.dev_used;
  const probe_obs_t zero = {0};
  const probe_obs_t *z = base ? base : &zero;
  printf("OBS step=%s %s[in_gfx=%d in_comp=%d gfx=%llu comp=%llu d_gfx=%lld d_comp=%lld]", step,
         a->name, ag, ac, o.a_gfx, o.a_comp, (long long)(o.a_gfx - z->a_gfx),
         (long long)(o.a_comp - z->a_comp));
  if (b) {
    printf(" %s[in_gfx=%d in_comp=%d gfx=%llu comp=%llu d_gfx=%lld d_comp=%lld]", b->name, bg, bc,
           o.b_gfx, o.b_comp, (long long)(o.b_gfx - z->b_gfx), (long long)(o.b_comp - z->b_comp));
  }
  printf(" dev=%llu d_dev=%lld\n", o.dev, (long long)(o.dev - z->dev));
  return o;
}

#endif /* VK_PROBE_XPROC_H */
