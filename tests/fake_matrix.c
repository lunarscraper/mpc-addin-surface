/* fake_matrix.c: stands in for /usr/bin/MPC with matrix mode configured (matrix_button=5F).
 * Checks: the matrix button never reaches MPC and switches the pads over; the pads then do not reach
 * MPC but toggle steps; the sequencer paints the pads, MPC's own pad colours are held back and
 * remembered; switching back restores them; everything else from the surface passes unchanged.
 * Usage: MPC <log file> */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include "t.h"
#include "../src/forcepads.h"
#include <time.h>

typedef struct fake_rawmidi fake_rawmidi;
int snd_rawmidi_open(fake_rawmidi **, fake_rawmidi **, const char *, int);
int snd_rawmidi_close(fake_rawmidi *);
int snd_rawmidi_poll_descriptors_count(fake_rawmidi *);
int snd_rawmidi_poll_descriptors(fake_rawmidi *, struct pollfd *, unsigned int);
int snd_rawmidi_poll_descriptors_revents(fake_rawmidi *, struct pollfd *, unsigned int, unsigned short *);
ssize_t snd_rawmidi_read(fake_rawmidi *, void *, size_t);
ssize_t snd_rawmidi_write(fake_rawmidi *, const void *, size_t);
void fake_dev_write(const void *, size_t);
extern unsigned char fake_cap[2][65536];
extern int fake_cap_len[2];

static fake_rawmidi *in;
static char logtext[65536];
static void slurp(const char *path) {
  FILE *f = fopen(path, "r");
  logtext[0] = 0;
  if (f) { size_t r = fread(logtext, 1, sizeof logtext - 1, f); logtext[r] = 0; fclose(f); }
}

/* MPC with a non-blocking handle: poll, revents, read. Returns bytes, or -2000 on timeout. */
static int poll_read(unsigned char *buf, size_t size, int timeout_ms) {
  struct pollfd p[4];
  int n = snd_rawmidi_poll_descriptors_count(in);
  if (n < 1 || n > 4 || snd_rawmidi_poll_descriptors(in, p, (unsigned)n) != n) return -1000;
  for (int tries = 0; tries < 200; tries++) {
    int pr = poll(p, (nfds_t)n, timeout_ms);
    if (pr <= 0) return -2000;
    unsigned short rev = 0;
    if (snd_rawmidi_poll_descriptors_revents(in, p, (unsigned)n, &rev) < 0) return -3000;
    if (!(rev & POLLIN)) continue;
    int r = (int)snd_rawmidi_read(in, buf, size);
    if (r == -EAGAIN) continue;                         /* all of it was for the addin */
    return r;
  }
  return -4000;
}

/* the last colour sent for pad i in a captured stream, -1 if none */
static int last_colour(int pad, unsigned char rgb[3]) {
  int found = -1;
  for (int o = 0; o + 12 <= fake_cap_len[0]; o++) {
    const unsigned char *m = fake_cap[0] + o;
    if (m[0] == 0xF0 && m[4] == 0x65 && m[7] == pad && m[11] == 0xF7) { memcpy(rgb, m + 8, 3); found = o; }
  }
  return found;
}

static int count_colour_msgs(int from) {
  int n = 0;
  for (int o = from; o + 12 <= fake_cap_len[0]; o++) if (fake_cap[0][o] == 0xF0 && fake_cap[0][o + 4] == 0x65) n++;
  return n;
}

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  int (*t_on)(void);
  unsigned long long (*t_steps)(void);
  *(void **)&t_on = dlsym(RTLD_DEFAULT, "mpcsf_test_matrix_on");
  *(void **)&t_steps = dlsym(RTLD_DEFAULT, "mpcsf_test_steps");
  CHECK(t_on && t_steps);
  if (t_fail) T_DONE("matrix: test helpers present");

  fake_rawmidi *btn = NULL, *pads = NULL;
  CHECK_EQ(snd_rawmidi_open(&in, NULL, "hw:0,0,1", 2), 0);
  CHECK_EQ(snd_rawmidi_open(NULL, &btn, "hw:0,0,1", 0), 0);
  CHECK_EQ(snd_rawmidi_open(NULL, &pads, "hw:0,0,0", 0), 0);
  CHECK_EQ(snd_rawmidi_poll_descriptors_count(in), 2);
  unsigned char buf[256], rgb[3];

  /* 1. off: MPC's colours and button lights pass and are remembered; pads reach MPC */
  static const unsigned char c5[] = {0xF0, 0x47, 0x7F, 0x40, 0x65, 0x00, 0x04, 0x05, 0x10, 0x20, 0x30, 0xF7};
  CHECK_EQ(snd_rawmidi_write(pads, c5, sizeof c5), (ssize_t)sizeof c5);
  CHECK_EQ(fake_cap_len[0], 12);
  CHECK_EQ(snd_rawmidi_write(btn, "\xB0\x5F\x01\xB0\x35\x03", 6), 6);
  CHECK_EQ(fake_cap_len[1], 6);
  fake_dev_write("\x99\x36\x40", 3);
  CHECK_EQ(poll_read(buf, sizeof buf, 1000), 3);
  CHECK(!memcmp(buf, "\x99\x36\x40", 3));

  /* 2. the matrix button: swallowed, switches on; the button lights up */
  fake_dev_write("\x90\x5F\x7F", 3);
  CHECK_EQ(poll_read(buf, sizeof buf, 300), -2000);
  fake_dev_write("\x90\x5F\x00", 3);
  CHECK_EQ(poll_read(buf, sizeof buf, 300), -2000);
  CHECK_EQ(t_on(), 1);
  usleep(150 * 1000);
  CHECK(memmem(fake_cap[1] + 6, (size_t)(fake_cap_len[1] - 6), "\xB0\x5F\x03", 3) != NULL);
  CHECK(count_colour_msgs(12) >= 64);                 /* the whole grid painted */

  /* 3. pads toggle steps and do not reach MPC; other notes (running status) and the heartbeat do */
  fake_dev_write("\x99\x36\x7F\x20\x40\x89\x36\x00", 8);   /* pad 0 on, note 32 (no pad), pad 0 off */
  CHECK_EQ(poll_read(buf, sizeof buf, 1000), 3);
  CHECK(!memcmp(buf, "\x99\x20\x40", 3));             /* status written out */
  CHECK_EQ(t_steps(), 1ull);
  fake_dev_write("\x99\x75\x7F\x89\x75\x00", 6);      /* pad 63 */
  CHECK_EQ(poll_read(buf, sizeof buf, 300), -2000);
  CHECK_EQ(t_steps(), 1ull | (1ull << 63));
  static const unsigned char hb[] = {0xF0, 0x47, 0x7F, 0x40, 0x53, 0x00, 0x05, 0x19, 0x11, 0x2C, 0x5C, 0x01, 0xF7};
  fake_dev_write(hb, 6);
  fake_dev_write(hb + 6, sizeof hb - 6);
  int got = 0;
  for (int i = 0; i < 3 && got < (int)sizeof hb; i++) { int r = poll_read(buf + got, sizeof buf - got, 1000); if (r > 0) got += r; }
  CHECK_EQ(got, (int)sizeof hb);
  CHECK(!memcmp(buf, hb, sizeof hb));
  fake_dev_write("\x90\x04\x7F", 3);                  /* other buttons still reach MPC */
  CHECK_EQ(poll_read(buf, sizeof buf, 1000), 3);
  CHECK(!memcmp(buf, "\x90\x04\x7F", 3));

  /* 4. MPC's own pad colour is held back but remembered; its other messages pass */
  usleep(100 * 1000);
  static const unsigned char c5b[] = {0xF0, 0x47, 0x7F, 0x40, 0x65, 0x00, 0x04, 0x05, 0x01, 0x02, 0x03, 0xF7};
  int before = fake_cap_len[0];
  CHECK_EQ(snd_rawmidi_write(pads, c5b, 7), 7);       /* split over two writes */
  CHECK_EQ(snd_rawmidi_write(pads, c5b + 7, 5), 5);
  static const unsigned char other[] = {0xF0, 0x47, 0x00, 0x40, 0x52, 0x00, 0x04, 0x19, 0x11, 0x2C, 0x5C, 0xF7};
  CHECK_EQ(snd_rawmidi_write(pads, other, sizeof other), (ssize_t)sizeof other);
  CHECK(fake_cap_len[0] >= before + 12);
  CHECK(memmem(fake_cap[0] + before, (size_t)(fake_cap_len[0] - before), other, sizeof other) != NULL);
  CHECK(memmem(fake_cap[0] + before, (size_t)(fake_cap_len[0] - before), c5b, sizeof c5b) == NULL);
  CHECK_EQ(snd_rawmidi_write(btn, "\xB0\x5F\x02", 3), 3);   /* MPC's light for the button: held back */

  /* 4b. a plugin paints: its colours reach the pads, pads and launch buttons become its events */
  forcepads_api_fn api = (forcepads_api_fn)dlsym(RTLD_DEFAULT, FORCEPADS_SYMBOL);
  CHECK(api != NULL);
  forcepads *fp = api ? api() : NULL;
  CHECK(fp && fp->magic == FORCEPADS_MAGIC && fp->version == FORCEPADS_VERSION && FP_LOAD(fp->mode) == 1);
  if (fp) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t zero = 0;
    CHECK(__atomic_compare_exchange_n(&fp->owner, &zero, 77u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    for (int i = 0; i < 64; i++) { fp->rgb[i][0] = 9; fp->rgb[i][1] = (uint8_t)i; fp->rgb[i][2] = 1; }
    fp->launch[2] = FP_LIGHT_ON;
    FP_STORE(fp->beat_ms, (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
    FP_STORE(fp->frame, 1u);
    usleep(80 * 1000);
    CHECK(last_colour(17, rgb) >= 0 && !memcmp(rgb, "\x09\x11\x01", 3));
    CHECK(memmem(fake_cap[1], (size_t)fake_cap_len[1], "\xB0\x3A\x02", 3) != NULL);   /* launch 3 lit */
    uint64_t before_steps = t_steps();
    fake_dev_write("\x99\x37\x50\x89\x37\x00\x90\x3B\x7F\x90\x3B\x00", 12);   /* pad 1, launch 4 */
    CHECK_EQ(poll_read(buf, sizeof buf, 300), -2000);
    CHECK_EQ(t_steps(), before_steps);                                    /* not the test sequencer */
    CHECK_EQ(FP_LOAD(fp->ev_w) - FP_LOAD(fp->ev_r), 4u);
    forcepads_ev e0 = fp->ev[fp->ev_r % FORCEPADS_EVQ], e2 = fp->ev[(fp->ev_r + 2) % FORCEPADS_EVQ];
    CHECK(e0.kind == FP_PAD_ON && e0.idx == 1 && e0.vel == 0x50);
    CHECK(e2.kind == FP_LAUNCH_ON && e2.idx == 3);
    FP_STORE(fp->ev_r, FP_LOAD(fp->ev_w));
    FP_STORE(fp->owner, 0u);
  }

  /* 5. the button again: off; MPC's last colours come back, then MPC's writes pass again */
  fake_dev_write("\x90\x5F\x7F\x90\x5F\x00", 6);
  CHECK_EQ(poll_read(buf, sizeof buf, 300), -2000);
  CHECK_EQ(t_on(), 0);
  usleep(150 * 1000);
  CHECK(last_colour(5, rgb) >= 0);
  CHECK(!memcmp(rgb, "\x01\x02\x03", 3));
  CHECK(last_colour(6, rgb) >= 0);
  CHECK(!memcmp(rgb, "\x00\x00\x00", 3));             /* never coloured by MPC: dark */
  CHECK(fake_cap_len[1] >= 27 && !memcmp(fake_cap[1] + fake_cap_len[1] - 27, "\xB0\x5F\x02\xB0\x38\x00", 6));
  int after = fake_cap_len[0];
  CHECK_EQ(snd_rawmidi_write(pads, c5, sizeof c5), (ssize_t)sizeof c5);
  CHECK_EQ(fake_cap_len[0], after + 12);
  fake_dev_write("\x99\x36\x40", 3);
  CHECK_EQ(poll_read(buf, sizeof buf, 1000), 3);
  CHECK(!memcmp(buf, "\x99\x36\x40", 3));

  usleep(50 * 1000);
  snd_rawmidi_close(in); snd_rawmidi_close(btn); snd_rawmidi_close(pads);
  slurp(argv[1]);
  CHECK(strstr(logtext, "matrix mode: button 5F switches the pads") != NULL);
  CHECK(strstr(logtext, "output opened: hw:0,0,0 (logging) (pad colours)") != NULL);
  CHECK(strstr(logtext, "matrix mode on") != NULL);
  CHECK(strstr(logtext, "matrix pad row 1 col 1 -> on") != NULL);
  CHECK(strstr(logtext, "matrix pad row 8 col 8 -> on") != NULL);
  CHECK(strstr(logtext, "matrix mode off") != NULL);
  CHECK(strstr(logtext, "matrix: a plugin paints the pads (token 77)") != NULL);
  if (t_fail) fputs(logtext, stderr);
  T_DONE("matrix: pads switch over and back");
}
