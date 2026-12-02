// An idle VLLP link must survive server keepalives that find no buffer

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include <mios/vllp.h>

#include "net/pbuf.h"

#include "hosttest.h"
#include "sim.h"
#include "vcan.h"
#include "../../../host/dsig/vllp_sim_api.h"

#define SEC 1000000ull

#define DEV_TXID 0x200
#define DEV_RXID 0x201
#define MTU 64

typedef struct idle_ctx {
  vcan_t *vcan;
  hvllp_t *v;
  uint32_t s2c_frames;
  int timeouts;
  int failures;
  volatile int done;
} idle_ctx_t;

#define ICHECK(c, cond, ...) \
  do { if(!(cond)) { (c)->failures++; \
       hosttest_check(0, __FILE__, __LINE__, __VA_ARGS__); } } while(0)

static void
idle_client_tx(void *opaque, const void *data, size_t len)
{
  idle_ctx_t *c = opaque;
  vcan_peer_send(c->vcan, DEV_RXID, data, len);
}

static long
idle_client_recv(void *tr, uint32_t *id, void *buf, size_t buflen,
                 int64_t deadline)
{
  idle_ctx_t *c = tr;
  while(1) {
    long n = vcan_peer_recv(c->vcan, id, buf, buflen, (uint64_t)deadline);
    if(n < 0)
      return -1;
    if(*id != DEV_TXID)
      continue;
    c->s2c_frames++;
    return n;
  }
}

static void
idle_client_log(void *opaque, int level, const char *msg)
{
  idle_ctx_t *c = opaque;
  if(level <= 4 /* LOG_WARNING */) {
    if(!strcmp(msg, "Timeout"))
      c->timeouts++;
    hosttest_log("    client WARN at %8.3f s: %s",
                 (double)clock_get() / SEC, msg);
  }
}

/* Idle for `us`, one line per second: frames the server sent */
static void
idle_for(idle_ctx_t *c, const char *label, uint64_t us, int verbose)
{
  const uint64_t end = clock_get() + us;
  while(clock_get() < end) {
    const uint32_t f0 = c->s2c_frames;
    uint64_t step = end - clock_get() < SEC ? end - clock_get() : SEC;
    hvllp_sim_run(c->v, clock_get() + step);
    if(verbose)
      hosttest_log("  %-10s t=%7.2f s  server->client frames %2u  "
                   "connected %d",
                   label, (double)clock_get() / SEC, c->s2c_frames - f0,
                   hvllp_is_connected(c->v));
  }
}

static void
idle_scenario(void *arg)
{
  idle_ctx_t *c = arg;

  c->v = hvllp_create_client(MTU, 5, HVLLP_FDCAN_ADAPTATION, c,
                             idle_client_tx, idle_client_log);
  hvllp_sim_setup(c->v, 0x1234, c, idle_client_recv, DEV_TXID);
  hvllp_start(c->v);

  int64_t dl = clock_get() + 3 * SEC;
  while(!hvllp_is_connected(c->v) && clock_get() < dl)
    hvllp_sim_poll(c->v, dl);
  ICHECK(c, hvllp_is_connected(c->v), "did not connect");

  hosttest_log("-- phase 1: idle, no faults --");
  idle_for(c, "control", 8 * SEC, 1);
  const int t1 = c->timeouts;
  ICHECK(c, t1 == 0, "idle link timed out without any fault");

  hosttest_log("-- phase 2: 1.5 s with every allocation failing --");
  unsigned int f0 = pbuf_alloc_fail_count();
  pbuf_fault_inject(100, 1);
  idle_for(c, "no buffers", 1500000, 1);
  pbuf_fault_inject(0, 1);
  hosttest_log("  %u allocation failures in the window",
               pbuf_alloc_fail_count() - f0);
  idle_for(c, "after", 12 * SEC, 1);
  const int t2 = c->timeouts - t1;
  hosttest_log("  client timeouts after the window: %d", t2);
  ICHECK(c, t2 == 0,
         "the idle link timed out after a 1.5 s window without buffers: "
         "the server's keepalive was not re-armed");

  hosttest_log("-- phase 3: 2%% of allocations failing, 10 min idle --");
  f0 = pbuf_alloc_fail_count();
  pbuf_fault_inject(2, 7);
  idle_for(c, "sporadic", 600 * SEC, 0);
  pbuf_fault_inject(0, 1);
  const int t3 = c->timeouts - t1 - t2;
  hosttest_log("  %u allocation failures, %d client timeouts in 10 min",
               pbuf_alloc_fail_count() - f0, t3);
  ICHECK(c, t3 == 0, "%d link timeouts in 10 min of sporadic allocation "
         "failures on an idle link", t3);

  hvllp_destroy(c->v);
  c->done = 1;
}

static int
idle_done(void *arg)
{
  idle_ctx_t *c = arg;
  return c->done;
}

static int
test_vllp_idle(void)
{
  vcan_t *vcan = vcan_create("vcan0", MTU);
  vllp_server_create(DEV_TXID, DEV_RXID, MTU, 3);
  vcan_set_link(vcan, 1);

  idle_ctx_t *c = calloc(1, sizeof(idle_ctx_t));
  c->vcan = vcan;
  sim_thread_create("vllp-idle", idle_scenario, c, 1 << 20);

  CHECK(hosttest_wait(idle_done, c, 900 * SEC), "scenario did not finish");
  return c->failures;
}

HOSTTEST_SUITE_POOL("vllp-idle", test_vllp_idle, 0, 72, 32);
