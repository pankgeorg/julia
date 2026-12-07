/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Timers, uv_run modes, idle/prepare/check, async (from a callback and from
 * another execution while the loop sleeps), the thread pool without
 * threads, signals, uv_sleep. */

#include "check.h"

static uv_loop_t* loop;
static int order[8];
static int norder;

static void record_cb(uv_timer_t* t) { order[norder++] = (int) (intptr_t) t->data; }

static void test_timers(void) {
  uv_timer_t a, b, c;
  uint64_t t0;

  uv_timer_init(loop, &a);
  uv_timer_init(loop, &b);
  uv_timer_init(loop, &c);
  a.data = (void*) 1; b.data = (void*) 2; c.data = (void*) 3;
  uv_update_time(loop);
  t0 = uv_hrtime();
  uv_timer_start(&c, record_cb, 60, 0);
  uv_timer_start(&a, record_cb, 20, 0);
  uv_timer_start(&b, record_cb, 40, 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(norder, 3);
  CHECK(order[0] == 1 && order[1] == 2 && order[2] == 3);
  CHECK(uv_hrtime() - t0 >= 59 * 1000000ull);
  uv_close((uv_handle_t*) &a, NULL);
  uv_close((uv_handle_t*) &b, NULL);
  uv_close((uv_handle_t*) &c, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
  OK("timers fire in deadline order");
}

static int repeats;
static void repeat_cb(uv_timer_t* t) {
  if (++repeats == 5)
    uv_timer_stop(t);
}

static void test_repeat_and_modes(void) {
  uv_timer_t t;
  uint64_t t0;
  int r;

  uv_timer_init(loop, &t);
  uv_update_time(loop);
  t0 = uv_hrtime();
  uv_timer_start(&t, repeat_cb, 10, 10);

  r = uv_run(loop, UV_RUN_NOWAIT);
  CHECK(r != 0);
  CHECK(uv_hrtime() - t0 < 5 * 1000000ull);
  CHECK_EQ(repeats, 0);
  OK("UV_RUN_NOWAIT returns at once with work left");

  r = uv_run(loop, UV_RUN_ONCE);
  CHECK(r != 0);
  CHECK_EQ(repeats, 1);
  CHECK(uv_hrtime() - t0 >= 9 * 1000000ull);
  OK("UV_RUN_ONCE blocks for one timer");

  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(repeats, 5);
  CHECK(uv_hrtime() - t0 >= 49 * 1000000ull);
  uv_close((uv_handle_t*) &t, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
  OK("repeating timer, UV_RUN_DEFAULT");
}

static int idles, prepares, checks;
static void idle_cb(uv_idle_t* h) { if (++idles == 10) uv_idle_stop(h); }
static void prepare_cb(uv_prepare_t* h) { prepares++; }
static void check_cb(uv_check_t* h) { checks++; }

static void test_idle_prepare_check(void) {
  uv_idle_t i;
  uv_prepare_t p;
  uv_check_t c;

  uv_idle_init(loop, &i);
  uv_prepare_init(loop, &p);
  uv_check_init(loop, &c);
  uv_idle_start(&i, idle_cb);
  uv_prepare_start(&p, prepare_cb);
  uv_check_start(&c, check_cb);
  uv_unref((uv_handle_t*) &p);
  uv_unref((uv_handle_t*) &c);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(idles, 10);
  CHECK(prepares >= 10 && checks >= 10);
  uv_close((uv_handle_t*) &i, NULL);
  uv_close((uv_handle_t*) &p, NULL);
  uv_close((uv_handle_t*) &c, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
  OK("idle, prepare, check");
}

static uv_async_t async;
static int async_calls;
static void async_cb(uv_async_t* h) {
  async_calls++;
  uv_close((uv_handle_t*) h, NULL);
}

static void send_twice(uv_timer_t* t) {
  CHECK_EQ(uv_async_send(&async), 0);
  CHECK_EQ(uv_async_send(&async), 0);
  uv_close((uv_handle_t*) t, NULL);
}

static void test_async_from_callback(void) {
  uv_timer_t t;

  async_calls = 0;
  uv_async_init(loop, &async, async_cb);
  uv_timer_init(loop, &t);
  uv_timer_start(&t, send_twice, 5, 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(async_calls, 1);
  OK("async sends coalesce");
}

/* The driver calls test_poke() from the host while the loop is suspended
 * in wait(). */
static volatile int poke_wanted;

__attribute__((export_name("test_poke_wanted"))) int test_poke_wanted(void) {
  return poke_wanted;
}

__attribute__((export_name("test_poke"))) void test_poke(void) {
  poke_wanted = 0;
  CHECK_EQ(uv_async_send(&async), 0);
}

static void test_async_wakes_sleeping_loop(void) {
  uint64_t t0;

  async_calls = 0;
  uv_async_init(loop, &async, async_cb);
  poke_wanted = 1;
  t0 = uv_hrtime();
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(async_calls, 1);
  CHECK_EQ(poke_wanted, 0);
  printf("   (woken after %.1f ms)\n", (uv_hrtime() - t0) / 1e6);
  OK("async from another execution wakes a sleeping loop");
}

static int work_ran, after_ran;
static void work_cb(uv_work_t* req) { work_ran++; }
static void after_cb(uv_work_t* req, int status) {
  CHECK_EQ(status, 0);
  CHECK_EQ(work_ran, 1);
  after_ran++;
}
static void after_cancel_cb(uv_work_t* req, int status) {
  CHECK_EQ(status, UV_ECANCELED);
  after_ran++;
}

static void test_threadpool(void) {
  uv_work_t w1, w2;

  CHECK_EQ(uv_queue_work(loop, &w1, work_cb, after_cb), 0);
  CHECK_EQ(uv_queue_work(loop, &w2, work_cb, after_cancel_cb), 0);
  CHECK_EQ(uv_cancel((uv_req_t*) &w2), 0);
  CHECK_EQ(work_ran, 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(work_ran, 1);
  CHECK_EQ(after_ran, 2);
  OK("uv_queue_work runs on the loop thread; uv_cancel");
}

static int signals_seen;
static void signal_cb(uv_signal_t* h, int signum) {
  CHECK_EQ(signum, SIGUSR2);
  signals_seen++;
  uv_close((uv_handle_t*) h, NULL);
}

static void test_signal(void) {
  uv_signal_t s;

  CHECK_EQ(uv_signal_init(loop, &s), 0);
  CHECK_EQ(uv_signal_start(&s, signal_cb, SIGUSR2), 0);
  CHECK_EQ(uv_kill(uv_os_getpid(), SIGUSR2), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(signals_seen, 1);
  OK("uv_signal receives a signal sent to the process");
}

static void test_sleep(void) {
  uint64_t t0 = uv_hrtime();
  uv_sleep(30);
  CHECK(uv_hrtime() - t0 >= 29 * 1000000ull);
  OK("uv_sleep");
}

int main(void) {
  test_init();
  loop = uv_default_loop();
  test_timers();
  test_repeat_and_modes();
  test_idle_prepare_check();
  test_async_from_callback();
  test_async_wakes_sleeping_loop();
  test_threadpool();
  test_signal();
  test_sleep();
  CHECK_EQ(uv_loop_close(loop), 0);
  printf("pass t1-loop (%d-bit pointers)\n", (int) (8 * sizeof(void*)));
  return 0;
}
