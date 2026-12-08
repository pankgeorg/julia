/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Sockets beyond t4-net: UDP connect (connected sends, receiving only from
 * the peer, getpeername, an ICMP error on the next receive), local socket
 * names, multicast membership and interface over the loopback interface,
 * and the interface table. Julia's Sockets reaches these through
 * join_multicast_group/leave_multicast_group (uv_udp_set_membership),
 * setopt(multicast_loop, multicast_ttl), getipaddrs/getipaddr
 * (uv_interface_addresses), getsockname/getpeername, PipeServer and
 * connect(path) (local sockets). */

#include "check.h"

static uv_loop_t* loop;
static void closed_cb(uv_handle_t* h) { (void) h; }
static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  static char b[4][256];
  static int i;
  (void) h; (void) size;
  i = (i + 1) % 4;
  *buf = uv_buf_init(b[i], sizeof(b[i]));
}

static int port_of(uv_udp_t* u) {
  struct sockaddr_storage a;
  int len = sizeof(a);
  CHECK_EQ(uv_udp_getsockname(u, (struct sockaddr*) &a, &len), 0);
  return ntohs(((struct sockaddr_in*) &a)->sin_port);
}

/* ---- UDP connect */

static uv_udp_t srv, peer, stranger;
static int got_peer, got_stranger, recv_error;
static char last[64];

static void srv_recv_cb(uv_udp_t* h, ssize_t n, const uv_buf_t* buf, const struct sockaddr* addr, unsigned flags) {
  (void) h; (void) flags;
  if (n < 0) { recv_error = (int) n; return; }
  if (n == 0 && addr == NULL) return;
  memcpy(last, buf->base, (size_t) n);
  last[n] = 0;
  if (strcmp(last, "from peer") == 0) got_peer++;
  if (strcmp(last, "from stranger") == 0) got_stranger++;
}

static void stop_cb(uv_timer_t* t) { uv_stop(t->loop); }
static void wait_ms(int ms) {
  uv_timer_t t;
  CHECK_EQ(uv_timer_init(loop, &t), 0);
  CHECK_EQ(uv_timer_start(&t, stop_cb, ms, 0), 0);
  uv_run(loop, UV_RUN_DEFAULT);
  uv_close((uv_handle_t*) &t, closed_cb);
  uv_run(loop, UV_RUN_NOWAIT);
}

static void send_to(uv_udp_t* u, const char* msg, int port) {
  struct sockaddr_in a;
  uv_buf_t b = uv_buf_init((char*) msg, (unsigned) strlen(msg));
  CHECK_EQ(uv_ip4_addr("127.0.0.1", port, &a), 0);
  CHECK_EQ(uv_udp_try_send(u, &b, 1, port ? (struct sockaddr*) &a : NULL), (long) strlen(msg));
}

static void test_udp_connect(void) {
  struct sockaddr_in any, to;
  struct sockaddr_storage name;
  int len, srv_port, peer_port;

  /* An explicit port: disconnecting unbinds a port the system chose. */
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &any), 0);
  CHECK_EQ(uv_udp_init(loop, &srv), 0);
  CHECK_EQ(uv_udp_bind(&srv, (struct sockaddr*) &any, 0), 0);
  srv_port = port_of(&srv);
  uv_close((uv_handle_t*) &srv, closed_cb);
  uv_run(loop, UV_RUN_DEFAULT);
  CHECK_EQ(uv_udp_init(loop, &srv), 0);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", srv_port, &to), 0);
  CHECK_EQ(uv_udp_bind(&srv, (struct sockaddr*) &to, 0), 0);
  CHECK_EQ(uv_udp_init(loop, &peer), 0);
  CHECK_EQ(uv_udp_bind(&peer, (struct sockaddr*) &any, 0), 0);
  CHECK_EQ(uv_udp_init(loop, &stranger), 0);
  CHECK_EQ(uv_udp_bind(&stranger, (struct sockaddr*) &any, 0), 0);
  CHECK_EQ(port_of(&srv), srv_port);
  peer_port = port_of(&peer);

  len = sizeof(name);
  CHECK_EQ(uv_udp_getpeername(&srv, (struct sockaddr*) &name, &len), UV_ENOTCONN);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", peer_port, &to), 0);
  CHECK_EQ(uv_udp_connect(&srv, (struct sockaddr*) &to), 0);
  CHECK_EQ(uv_udp_connect(&srv, (struct sockaddr*) &to), UV_EISCONN);
  len = sizeof(name);
  CHECK_EQ(uv_udp_getpeername(&srv, (struct sockaddr*) &name, &len), 0);
  CHECK_EQ(ntohs(((struct sockaddr_in*) &name)->sin_port), peer_port);
  CHECK_EQ(uv_udp_recv_start(&srv, alloc_cb, srv_recv_cb), 0);

  /* A connected socket sends to its peer only, and receives from it only. */
  send_to(&srv, "to peer", 0);
  {
    uv_buf_t b = uv_buf_init("x", 1);
    CHECK_EQ(uv_udp_try_send(&srv, &b, 1, (struct sockaddr*) &any), UV_EISCONN);
  }
  send_to(&stranger, "from stranger", srv_port);
  send_to(&peer, "from peer", srv_port);
  wait_ms(300);
  CHECK_EQ(got_peer, 1);
  CHECK_EQ(got_stranger, 0);
  OK("UDP connect: sends to and receives from the peer only");

  /* Disconnected, it receives from anyone. */
  CHECK_EQ(uv_udp_connect(&srv, NULL), 0);
  CHECK_EQ(uv_udp_connect(&srv, NULL), UV_ENOTCONN);
  send_to(&stranger, "from stranger", srv_port);
  wait_ms(300);
  CHECK_EQ(got_stranger, 1);
  OK("UDP disconnect");

  /* Connected to a port nobody listens on: the ICMP error is reported on
   * the next receive. */
  uv_close((uv_handle_t*) &peer, closed_cb);
  uv_run(loop, UV_RUN_NOWAIT);
  CHECK_EQ(uv_udp_connect(&srv, (struct sockaddr*) &to), 0);
  send_to(&srv, "into the void", 0);
  wait_ms(300);
  CHECK_EQ(recv_error, UV_ECONNREFUSED);
  OK("UDP connect: ICMP port unreachable as ECONNREFUSED");
  uv_close((uv_handle_t*) &srv, closed_cb);
  uv_close((uv_handle_t*) &stranger, closed_cb);
  uv_run(loop, UV_RUN_DEFAULT);
}

/* ---- local socket names */

static uv_pipe_t lsrv, lcli, lacc;
static uv_connect_t lreq;
static int lconnected;
static void lconn_cb(uv_stream_t* s, int status) {
  CHECK_EQ(status, 0);
  CHECK_EQ(uv_pipe_init(loop, &lacc, 0), 0);
  CHECK_EQ(uv_accept(s, (uv_stream_t*) &lacc), 0);
}
static void lconnect_cb(uv_connect_t* r, int status) { (void) r; CHECK_EQ(status, 0); lconnected = 1; }

static void check_name(int r, const char* name, size_t len, const char* want) {
  CHECK_EQ(r, 0);
  CHECK_EQ(len, strlen(want));
  CHECK(memcmp(name, want, len) == 0);
}

static void test_local_names(void) {
  char name[256], path[256];
  size_t len;
  size_t cwdlen = sizeof(path);

  CHECK_EQ(uv_cwd(path, &cwdlen), 0);
  snprintf(path + cwdlen, sizeof(path) - cwdlen, "/t15.sock");
  remove("t15.sock");
  CHECK_EQ(uv_pipe_init(loop, &lsrv, 0), 0);
  len = sizeof(name);
  CHECK_EQ(uv_pipe_getsockname(&lsrv, name, &len), UV_EBADF);
  CHECK_EQ(uv_pipe_bind(&lsrv, path), 0);
  len = sizeof(name);
  check_name(uv_pipe_getsockname(&lsrv, name, &len), name, len, path);
  len = sizeof(name);
  CHECK_EQ(uv_pipe_getpeername(&lsrv, name, &len), UV_ENOTCONN);
  CHECK_EQ(uv_listen((uv_stream_t*) &lsrv, 1, lconn_cb), 0);
  CHECK_EQ(uv_pipe_init(loop, &lcli, 0), 0);
  uv_pipe_connect(&lreq, &lcli, path, lconnect_cb);
  len = sizeof(name);
  check_name(uv_pipe_getpeername(&lcli, name, &len), name, len, path);
  while (!lconnected)
    uv_run(loop, UV_RUN_ONCE);
  wait_ms(50);
  len = sizeof(name);
  check_name(uv_pipe_getpeername(&lcli, name, &len), name, len, path);
  len = sizeof(name);
  check_name(uv_pipe_getsockname(&lcli, name, &len), name, len, "");
  len = sizeof(name);
  check_name(uv_pipe_getsockname(&lacc, name, &len), name, len, path);
  /* A name that does not fit is reported with its full length. */
  len = 4;
  CHECK_EQ(uv_pipe_getsockname(&lsrv, name, &len), UV_ENOBUFS);
  CHECK_EQ(len, strlen(path) + 1);
  uv_close((uv_handle_t*) &lsrv, closed_cb);
  uv_close((uv_handle_t*) &lcli, closed_cb);
  uv_close((uv_handle_t*) &lacc, closed_cb);
  uv_run(loop, UV_RUN_DEFAULT);
  OK("local socket getsockname and getpeername");
}

/* ---- multicast */

static uv_udp_t mrecv, msend;
static int mgot;
static void mrecv_cb(uv_udp_t* h, ssize_t n, const uv_buf_t* buf, const struct sockaddr* addr, unsigned flags) {
  (void) h; (void) flags; (void) addr;
  if (n > 0 && memcmp(buf->base, "multi", 5) == 0)
    mgot++;
}

static void test_multicast(void) {
  struct sockaddr_in any, group;
  uv_buf_t b = uv_buf_init("multi", 5);
  int port;

  CHECK_EQ(uv_ip4_addr("0.0.0.0", 0, &any), 0);
  CHECK_EQ(uv_udp_init(loop, &mrecv), 0);
  CHECK_EQ(uv_udp_bind(&mrecv, (struct sockaddr*) &any, UV_UDP_REUSEADDR), 0);
  port = port_of(&mrecv);
  CHECK_EQ(uv_udp_set_membership(&mrecv, "239.255.0.7", "127.0.0.1", UV_JOIN_GROUP), 0);
  CHECK_EQ(uv_udp_set_membership(&mrecv, "239.255.0.7", "127.0.0.1", UV_JOIN_GROUP), UV_EADDRINUSE);
  CHECK_EQ(uv_udp_set_membership(&mrecv, "10.0.0.1", "127.0.0.1", UV_JOIN_GROUP), UV_EINVAL);
  CHECK_EQ(uv_udp_recv_start(&mrecv, alloc_cb, mrecv_cb), 0);

  CHECK_EQ(uv_udp_init(loop, &msend), 0);
  CHECK_EQ(uv_udp_bind(&msend, (struct sockaddr*) &any, 0), 0);
  CHECK_EQ(uv_udp_set_multicast_interface(&msend, "127.0.0.1"), 0);
  CHECK_EQ(uv_udp_set_multicast_loop(&msend, 1), 0);
  CHECK_EQ(uv_udp_set_multicast_ttl(&msend, 1), 0);
  CHECK_EQ(uv_ip4_addr("239.255.0.7", port, &group), 0);
  CHECK_EQ(uv_udp_try_send(&msend, &b, 1, (struct sockaddr*) &group), 5);
  wait_ms(300);
  CHECK_EQ(mgot, 1);
  OK("multicast join and interface");

  CHECK_EQ(uv_udp_set_membership(&mrecv, "239.255.0.7", "127.0.0.1", UV_LEAVE_GROUP), 0);
  CHECK_EQ(uv_udp_set_membership(&mrecv, "239.255.0.7", "127.0.0.1", UV_LEAVE_GROUP), UV_EADDRNOTAVAIL);
  CHECK_EQ(uv_udp_try_send(&msend, &b, 1, (struct sockaddr*) &group), 5);
  wait_ms(300);
  CHECK_EQ(mgot, 1);
  OK("multicast leave");

  CHECK_EQ(uv_udp_set_source_membership(&mrecv, "232.1.1.1", "127.0.0.1", "127.0.0.1", UV_JOIN_GROUP), 0);
  CHECK_EQ(uv_ip4_addr("232.1.1.1", port, &group), 0);
  CHECK_EQ(uv_udp_try_send(&msend, &b, 1, (struct sockaddr*) &group), 5);
  wait_ms(300);
  CHECK_EQ(mgot, 2);
  CHECK_EQ(uv_udp_set_source_membership(&mrecv, "232.1.1.1", "127.0.0.1", "127.0.0.1", UV_LEAVE_GROUP), 0);
  OK("source-specific multicast");

  uv_close((uv_handle_t*) &mrecv, closed_cb);
  uv_close((uv_handle_t*) &msend, closed_cb);
  uv_run(loop, UV_RUN_DEFAULT);
}

/* ---- interface table */

static void test_interfaces(void) {
  uv_interface_address_t* ifs;
  int n, i, lo = -1;
  unsigned lo_index = 0;
  char name[UV_IF_NAMESIZE];
  size_t len;
  struct sockaddr_in6 a6;

  CHECK_EQ(uv_interface_addresses(&ifs, &n), 0);
  CHECK(n > 0);
  for (i = 0; i < n; i++) {
    if (ifs[i].address.address4.sin_family == AF_INET &&
        ifs[i].address.address4.sin_addr.s_addr == htonl(0x7f000001)) {
      lo = i;
      CHECK(ifs[i].is_internal);
      CHECK_EQ(ifs[i].netmask.netmask4.sin_addr.s_addr, htonl(0xff000000));
    }
  }
  CHECK(lo >= 0);
  /* The name gives the index and the index the name. */
  {
    char ip6[64];
    snprintf(ip6, sizeof(ip6), "fe80::1%%%s", ifs[lo].name);
    CHECK_EQ(uv_ip6_addr(ip6, 0, &a6), 0);
    lo_index = a6.sin6_scope_id;
    CHECK(lo_index > 0);
  }
  len = sizeof(name);
  CHECK_EQ(uv_if_indextoname(lo_index, name, &len), 0);
  CHECK(strcmp(name, ifs[lo].name) == 0);
  CHECK_EQ(len, strlen(name));
  len = sizeof(name);
  CHECK_EQ(uv_if_indextoiid(lo_index, name, &len), 0);
  len = 1;
  CHECK_EQ(uv_if_indextoname(lo_index, name, &len), UV_ENOBUFS);
  len = sizeof(name);
  CHECK_EQ(uv_if_indextoname(0, name, &len), UV_ENXIO);
  len = sizeof(name);
  CHECK_EQ(uv_if_indextoname(0x7fffffff, name, &len), UV_ENXIO);
  CHECK_EQ(uv_ip6_addr("fe80::1%no-such-if", 0, &a6), UV_ENODEV);
  printf("ok interface table: %d addresses, loopback %s is index %u\n", n, ifs[lo].name, lo_index);
  uv_free_interface_addresses(ifs, n);
}

int main(void) {
  test_init();
  loop = uv_default_loop();
  test_interfaces();
  test_local_names();
  test_udp_connect();
  test_multicast();
  return 0;
}
