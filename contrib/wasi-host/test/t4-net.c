/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Name resolution, a TCP echo server and client on the loopback interface
 * (IPv4 with 1 MiB of data, IPv6 if the host has it), a refused connection,
 * a local-socket echo, and UDP datagrams both ways. */

#include "check.h"

static uv_loop_t* loop;

/* Name resolution. */

static int gai_calls;

static void gai_localhost_cb(uv_getaddrinfo_t* req, int status, struct addrinfo* res) {
  struct addrinfo* ai;
  int n = 0;

  CHECK_EQ(status, 0);
  for (ai = res; ai != NULL; ai = ai->ai_next) {
    CHECK(ai->ai_family == AF_INET || ai->ai_family == AF_INET6);
    CHECK_EQ(ai->ai_socktype, SOCK_STREAM);
    if (ai->ai_family == AF_INET)
      CHECK_EQ(ntohs(((struct sockaddr_in*) ai->ai_addr)->sin_port), 80);
    n++;
  }
  CHECK(n >= 1);
  uv_freeaddrinfo(res);
  gai_calls++;
}

static void gai_bad_cb(uv_getaddrinfo_t* req, int status, struct addrinfo* res) {
  CHECK(status == UV_EAI_NONAME || status == UV_EAI_AGAIN || status == UV_EAI_NODATA);
  CHECK(res == NULL);
  gai_calls++;
}

static void gai_cancel_cb(uv_getaddrinfo_t* req, int status, struct addrinfo* res) {
  CHECK_EQ(status, UV_EAI_CANCELED);
  gai_calls++;
}

static void gni_cb(uv_getnameinfo_t* req, int status, const char* host, const char* service) {
  CHECK_EQ(status, 0);
  CHECK(strcmp(host, "127.0.0.1") == 0);
  CHECK(strcmp(service, "8080") == 0);
  gai_calls++;
}

static void test_dns(void) {
  uv_getaddrinfo_t r1, r2, r3, r4;
  uv_getnameinfo_t n1;
  struct addrinfo hints;
  struct sockaddr_in sin;
  char name[64];

  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  CHECK_EQ(uv_getaddrinfo(loop, &r1, gai_localhost_cb, "localhost", "80", &hints), 0);
  CHECK_EQ(uv_getaddrinfo(loop, &r2, gai_bad_cb, "nonexistent.invalid", NULL, &hints), 0);
  CHECK_EQ(uv_getaddrinfo(loop, &r4, gai_cancel_cb, "localhost", "http", &hints), 0);
  CHECK_EQ(uv_cancel((uv_req_t*) &r4), 0);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 8080, &sin), 0);
  CHECK_EQ(uv_getnameinfo(loop, &n1, gni_cb, (struct sockaddr*) &sin,
                          NI_NUMERICHOST | NI_NUMERICSERV), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(gai_calls, 4);

  hints.ai_family = AF_INET;
  hints.ai_flags = AI_NUMERICHOST;
  CHECK_EQ(uv_getaddrinfo(loop, &r3, NULL, "127.0.0.1", "443", &hints), 0);
  CHECK(r3.addrinfo != NULL);
  uv_ip4_name((struct sockaddr_in*) r3.addrinfo->ai_addr, name, sizeof(name));
  CHECK(strcmp(name, "127.0.0.1") == 0);
  CHECK_EQ(ntohs(((struct sockaddr_in*) r3.addrinfo->ai_addr)->sin_port), 443);
  uv_freeaddrinfo(r3.addrinfo);
  CHECK_EQ(uv_getaddrinfo(loop, &r3, NULL, "not-a-number", NULL, &hints), UV_EAI_NONAME);
  OK("getaddrinfo (async, sync, failure, cancel), getnameinfo");
}

/* TCP echo. */

#define BIG (1 << 20)

typedef struct {
  uv_tcp_t handle;
  uv_write_t wreq;
  uv_shutdown_t sreq;
  char* data;
  size_t got;
} conn_t;

static uv_tcp_t server;
static conn_t server_conn;
static conn_t client;
static uv_connect_t creq;
static char* payload;
static int server_closed, client_closed;

static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  buf->base = malloc(size);
  buf->len = size;
}

static void echo_written(uv_write_t* req, int status) {
  CHECK_EQ(status, 0);
  free(req->data);
  free(req);
}

static void server_closed_cb(uv_handle_t* h) { server_closed++; }

static void server_read(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  if (n == UV_EOF) {
    free(buf->base);
    uv_close((uv_handle_t*) s, server_closed_cb);
    uv_close((uv_handle_t*) &server, server_closed_cb);
    return;
  }
  CHECK(n >= 0);
  if (n == 0) { free(buf->base); return; }
  {
    uv_write_t* w = malloc(sizeof(*w));
    uv_buf_t b = uv_buf_init(buf->base, n);
    w->data = buf->base;
    CHECK_EQ(uv_write(w, s, &b, 1, echo_written), 0);
  }
}

static void on_connection(uv_stream_t* srv, int status) {
  CHECK_EQ(status, 0);
  CHECK_EQ(uv_tcp_init(loop, &server_conn.handle), 0);
  CHECK_EQ(uv_accept(srv, (uv_stream_t*) &server_conn.handle), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &server_conn.handle, alloc_cb, server_read), 0);
}

static void client_closed_cb(uv_handle_t* h) { client_closed++; }

static void client_read(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  if (n == UV_EOF) {
    free(buf->base);
    uv_close((uv_handle_t*) s, client_closed_cb);
    return;
  }
  CHECK(n >= 0);
  CHECK(client.got + n <= BIG);
  memcpy(client.data + client.got, buf->base, n);
  client.got += n;
  free(buf->base);
}

static void client_shutdown(uv_shutdown_t* req, int status) { CHECK_EQ(status, 0); }

static void client_written(uv_write_t* req, int status) {
  CHECK_EQ(status, 0);
  CHECK_EQ(uv_shutdown(&client.sreq, (uv_stream_t*) &client.handle, client_shutdown), 0);
}

static void on_connect(uv_connect_t* req, int status) {
  uv_buf_t b;
  struct sockaddr_storage peer;
  int len = sizeof(peer);

  CHECK_EQ(status, 0);
  CHECK_EQ(uv_tcp_getpeername(&client.handle, (struct sockaddr*) &peer, &len), 0);
  CHECK_EQ(uv_tcp_nodelay(&client.handle, 1), 0);
  CHECK_EQ(uv_tcp_keepalive(&client.handle, 1, 60), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &client.handle, alloc_cb, client_read), 0);
  b = uv_buf_init(payload, BIG);
  CHECK_EQ(uv_write(&client.wreq, (uv_stream_t*) &client.handle, &b, 1, client_written), 0);
}

static int tcp_echo(const char* ip, int v6) {
  struct sockaddr_storage addr;
  int len = sizeof(addr);
  int port;
  int r;
  size_t i;

  server_closed = client_closed = 0;
  client.got = 0;
  CHECK_EQ(uv_tcp_init(loop, &server), 0);
  if (v6)
    CHECK_EQ(uv_ip6_addr(ip, 0, (struct sockaddr_in6*) &addr), 0);
  else
    CHECK_EQ(uv_ip4_addr(ip, 0, (struct sockaddr_in*) &addr), 0);
  r = uv_tcp_bind(&server, (struct sockaddr*) &addr, 0);
  if (r != 0) {
    uv_close((uv_handle_t*) &server, NULL);
    uv_run(loop, UV_RUN_DEFAULT);
    return r;
  }
  CHECK_EQ(uv_listen((uv_stream_t*) &server, 16, on_connection), 0);
  CHECK_EQ(uv_tcp_getsockname(&server, (struct sockaddr*) &addr, &len), 0);
  port = ntohs(v6 ? ((struct sockaddr_in6*) &addr)->sin6_port : ((struct sockaddr_in*) &addr)->sin_port);
  CHECK(port > 0);

  CHECK_EQ(uv_tcp_init(loop, &client.handle), 0);
  CHECK_EQ(uv_tcp_connect(&creq, &client.handle, (struct sockaddr*) &addr, on_connect), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(server_closed, 2);
  CHECK_EQ(client_closed, 1);
  CHECK_EQ(client.got, BIG);
  for (i = 0; i < BIG; i++)
    if (client.data[i] != payload[i])
      CHECK(!"echoed data differs");
  return 0;
}

static void refused_cb(uv_connect_t* req, int status) {
  CHECK_EQ(status, UV_ECONNREFUSED);
  uv_close((uv_handle_t*) req->handle, NULL);
}

static void test_tcp(void) {
  uv_tcp_t t;
  uv_connect_t c;
  struct sockaddr_in a;
  size_t i;
  int r;

  payload = malloc(BIG);
  client.data = malloc(BIG);
  for (i = 0; i < BIG; i++)
    payload[i] = (char) (i * 7 + (i >> 11));

  CHECK_EQ(tcp_echo("127.0.0.1", 0), 0);
  OK("TCP echo of 1 MiB over 127.0.0.1, shutdown, EOF");

  r = tcp_echo("::1", 1);
  if (r == UV_EADDRNOTAVAIL || r == UV_EAFNOSUPPORT)
    printf("   (no IPv6 loopback on this host: %s)\n", uv_err_name(r));
  else {
    CHECK_EQ(r, 0);
    OK("TCP echo of 1 MiB over ::1");
  }

  /* A port that was just free. */
  CHECK_EQ(uv_tcp_init(loop, &t), 0);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &a), 0);
  CHECK_EQ(uv_tcp_bind(&t, (struct sockaddr*) &a, 0), 0);
  {
    int len = sizeof(a);
    CHECK_EQ(uv_tcp_getsockname(&t, (struct sockaddr*) &a, &len), 0);
  }
  uv_close((uv_handle_t*) &t, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
  CHECK_EQ(uv_tcp_init(loop, &t), 0);
  CHECK_EQ(uv_tcp_connect(&c, &t, (struct sockaddr*) &a, refused_cb), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  OK("connection refused");
}

/* Local sockets (uv_pipe). */

static uv_pipe_t psrv, pconn, pcli;
static uv_connect_t pcreq;
static uv_write_t pwreq;
static char pgot[16];
static int pclosed;

static void pipe_closed(uv_handle_t* h) { pclosed++; }

static void pipe_server_read(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  if (n > 0) {
    uv_write_t* w = malloc(sizeof(*w));
    uv_buf_t b = uv_buf_init(buf->base, n);
    w->data = buf->base;
    CHECK_EQ(uv_write(w, s, &b, 1, echo_written), 0);
    return;
  }
  free(buf->base);
  if (n == UV_EOF) {
    uv_close((uv_handle_t*) s, pipe_closed);
    uv_close((uv_handle_t*) &psrv, pipe_closed);
  }
}

static void pipe_on_connection(uv_stream_t* srv, int status) {
  CHECK_EQ(status, 0);
  CHECK_EQ(uv_pipe_init(loop, &pconn, 0), 0);
  CHECK_EQ(uv_accept(srv, (uv_stream_t*) &pconn), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &pconn, alloc_cb, pipe_server_read), 0);
}

static void pipe_client_read(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  if (n > 0) {
    memcpy(pgot, buf->base, n < 15 ? n : 15);
    uv_close((uv_handle_t*) s, pipe_closed);
  }
  free(buf->base);
}

static void pipe_on_connect(uv_connect_t* req, int status) {
  uv_buf_t b = uv_buf_init("ping", 4);
  CHECK_EQ(status, 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &pcli, alloc_cb, pipe_client_read), 0);
  CHECK_EQ(uv_write(&pwreq, (uv_stream_t*) &pcli, &b, 1, NULL), 0);
}

static void test_pipe(void) {
  char path[256];
  char cwd[200];
  size_t n = sizeof(cwd);
  uv_fs_t req;

  CHECK_EQ(uv_cwd(cwd, &n), 0);
  snprintf(path, sizeof(path), "%s/w3sock-%d", cwd, (int) uv_os_getpid());
  CHECK_EQ(uv_pipe_init(loop, &psrv, 0), 0);
  CHECK_EQ(uv_pipe_bind(&psrv, path), 0);
  CHECK_EQ(uv_listen((uv_stream_t*) &psrv, 4, pipe_on_connection), 0);
  CHECK_EQ(uv_pipe_init(loop, &pcli, 0), 0);
  uv_pipe_connect(&pcreq, &pcli, path, pipe_on_connect);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(strcmp(pgot, "ping") == 0);
  CHECK_EQ(pclosed, 3);
  uv_fs_unlink(NULL, &req, path, NULL);
  uv_fs_req_cleanup(&req);
  OK("local socket (uv_pipe_bind/connect) echo");
}

/* UDP. */

static uv_udp_t ua, ub;
static struct sockaddr_in addr_a, addr_b;
static int udp_got_a, udp_got_b;

static void udp_alloc(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  static char storage[2][65536];
  *buf = uv_buf_init(storage[h == (uv_handle_t*) &ua], sizeof(storage[0]));
}

static void udp_sent(uv_udp_send_t* req, int status) {
  CHECK_EQ(status, 0);
  free(req);
}

static void udp_send(uv_udp_t* from, const struct sockaddr_in* to, const char* text) {
  uv_udp_send_t* req = malloc(sizeof(*req));
  uv_buf_t b = uv_buf_init((char*) text, strlen(text));
  CHECK_EQ(uv_udp_send(req, from, &b, 1, (const struct sockaddr*) to, udp_sent), 0);
}

static void recv_b(uv_udp_t* h, ssize_t n, const uv_buf_t* buf, const struct sockaddr* from, unsigned flags) {
  if (n == 0 && from == NULL)
    return;
  CHECK_EQ(n, 5);
  CHECK(memcmp(buf->base, "hello", 5) == 0);
  CHECK_EQ(((const struct sockaddr_in*) from)->sin_port, addr_a.sin_port);
  udp_got_b++;
  udp_send(&ub, (const struct sockaddr_in*) from, "world!");
  uv_udp_recv_stop(h);
  uv_close((uv_handle_t*) h, NULL);
}

static void recv_a(uv_udp_t* h, ssize_t n, const uv_buf_t* buf, const struct sockaddr* from, unsigned flags) {
  if (n == 0 && from == NULL)
    return;
  CHECK_EQ(n, 6);
  CHECK(memcmp(buf->base, "world!", 6) == 0);
  udp_got_a++;
  if (udp_got_a == 1) {
    uv_buf_t b = uv_buf_init("try", 3);
    /* The peer closed; a datagram to it is still sent. */
    CHECK_EQ(uv_udp_try_send(&ua, &b, 1, (const struct sockaddr*) &addr_b), 3);
  }
  uv_udp_recv_stop(h);
  uv_close((uv_handle_t*) h, NULL);
}

static void test_udp(void) {
  int len;

  CHECK_EQ(uv_udp_init(loop, &ua), 0);
  CHECK_EQ(uv_udp_init(loop, &ub), 0);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &addr_a), 0);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &addr_b), 0);
  CHECK_EQ(uv_udp_bind(&ua, (struct sockaddr*) &addr_a, 0), 0);
  CHECK_EQ(uv_udp_bind(&ub, (struct sockaddr*) &addr_b, 0), 0);
  len = sizeof(addr_a);
  CHECK_EQ(uv_udp_getsockname(&ua, (struct sockaddr*) &addr_a, &len), 0);
  len = sizeof(addr_b);
  CHECK_EQ(uv_udp_getsockname(&ub, (struct sockaddr*) &addr_b, &len), 0);
  CHECK(addr_a.sin_port != 0 && addr_b.sin_port != 0 && addr_a.sin_port != addr_b.sin_port);
  CHECK_EQ(uv_udp_set_broadcast(&ua, 1), 0);
  CHECK_EQ(uv_udp_set_ttl(&ua, 32), 0);
  CHECK_EQ(uv_udp_recv_start(&ua, udp_alloc, recv_a), 0);
  CHECK_EQ(uv_udp_recv_start(&ub, udp_alloc, recv_b), 0);
  udp_send(&ua, &addr_b, "hello");
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(udp_got_a, 1);
  CHECK_EQ(udp_got_b, 1);
  OK("UDP send/recv both ways, sender address, try_send");
}

int main(void) {
  test_init();
  loop = uv_default_loop();
  test_dns();
  test_tcp();
  test_pipe();
  test_udp();
  CHECK_EQ(uv_loop_close(loop), 0);
  printf("pass t4-net (%d-bit pointers)\n", (int) (8 * sizeof(void*)));
  return 0;
}
