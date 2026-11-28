/* test_filter.c: whole messages pass or drop, running status is written out, long SysEx passes. */
#include <string.h>
#include "../src/filter.h"
#include "t.h"

/* drops channel-10 notes 54..117 (the Force's pads) and the pad-colour SysEx for pad 5 */
static int judge(void *ctx, const uint8_t *m, uint32_t n) {
  (void)ctx;
  if ((m[0] == 0x99 || m[0] == 0x89) && n == 3 && m[1] >= 54 && m[1] <= 117) return 0;
  if (n == 12 && m[0] == 0xF0 && m[4] == 0x65 && m[7] == 5) return 0;
  return 1;
}

static size_t run(mpcsf_flt *f, const uint8_t *in, size_t n, uint8_t *out) {
  return mpcsf_flt_feed(f, in, n, out, judge, NULL);
}

int main(void) {
  mpcsf_flt f;
  uint8_t out[1024];

  /* pads dropped, other notes kept; running status after a dropped message gets its status byte */
  mpcsf_flt_init(&f);
  const uint8_t a[] = {0x99, 0x36, 0x7F, 0x20, 0x40, 0x3D, 0x10, 0x90, 0x03, 0x7F};
  size_t n = run(&f, a, sizeof a, out);
  CHECK_EQ(n, 6);
  CHECK(!memcmp(out, "\x99\x20\x40\x90\x03\x7F", 6));

  /* split over calls; realtime byte in the middle passes at once */
  mpcsf_flt_init(&f);
  n = run(&f, (const uint8_t *)"\x99\x36", 2, out);
  CHECK_EQ(n, 0);
  n = run(&f, (const uint8_t *)"\xF8\x7F", 2, out);
  CHECK_EQ(n, 1); CHECK_EQ(out[0], 0xF8);
  CHECK(mpcsf_flt_idle(&f));

  /* SysEx: the heartbeat passes whole, pad 5's colour is dropped, pad 6's passes */
  mpcsf_flt_init(&f);
  const uint8_t hb[] = {0xF0, 0x47, 0x7F, 0x40, 0x53, 0x00, 0x05, 0x19, 0x11, 0x2C, 0x5C, 0x01, 0xF7};
  n = run(&f, hb, 7, out);
  CHECK_EQ(n, 0);
  n = run(&f, hb + 7, sizeof hb - 7, out);
  CHECK_EQ(n, sizeof hb); CHECK(!memcmp(out, hb, sizeof hb));
  const uint8_t c5[] = {0xF0, 0x47, 0x7F, 0x40, 0x65, 0x00, 0x04, 0x05, 0x10, 0x20, 0x30, 0xF7};
  const uint8_t c6[] = {0xF0, 0x47, 0x7F, 0x40, 0x65, 0x00, 0x04, 0x06, 0x10, 0x20, 0x30, 0xF7};
  CHECK_EQ(run(&f, c5, sizeof c5, out), 0);
  CHECK_EQ(run(&f, c6, sizeof c6, out), sizeof c6);

  /* a long SysEx is passed on as it comes; the stream is not idle until it ends */
  mpcsf_flt_init(&f);
  uint8_t big[200];
  big[0] = 0xF0; memset(big + 1, 0x11, 198); big[199] = 0xF7;
  n = run(&f, big, 100, out);
  CHECK_EQ(n, 100);
  CHECK(!mpcsf_flt_idle(&f));
  n = run(&f, big + 100, 100, out);
  CHECK_EQ(n, 100); CHECK_EQ(out[99], 0xF7);
  CHECK(mpcsf_flt_idle(&f));

  /* CC (button lights) and channel pressure; stray data passes */
  mpcsf_flt_init(&f);
  const uint8_t d[] = {0x05, 0xB0, 0x35, 0x03, 0x35, 0x01, 0xD9, 0x22};
  n = run(&f, d, sizeof d, out);
  CHECK_EQ(n, 1 + 3 + 3 + 2);
  CHECK(!memcmp(out, "\x05\xB0\x35\x03\xB0\x35\x01\xD9\x22", 9));
  T_DONE("filter: whole messages");
}
