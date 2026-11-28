/* filter.h: a MIDI stream filter that passes whole messages on or drops them.
 *
 * Bytes go in as they arrive (a message may be split over several calls); out come only whole kept
 * messages, every channel message with its own status byte (running status is written out, so
 * dropping one message never changes the meaning of the next). Realtime bytes pass at once. A SysEx
 * longer than MPCSF_FLT_HOLD bytes is not judged: it is passed on as it arrives.
 * Pure: no allocation, no I/O, no locks. */
#ifndef MPCSF_FILTER_H
#define MPCSF_FILTER_H

#include <stddef.h>
#include <stdint.h>

#define MPCSF_FLT_HOLD 64

/* 1 = pass the message on, 0 = drop it. msg[0] is always the status byte. */
typedef int (*mpcsf_flt_judge)(void *ctx, const uint8_t *msg, uint32_t n);

typedef struct {
  uint8_t status;              /* running status, 0 = none */
  uint8_t msg[MPCSF_FLT_HOLD]; /* the message being assembled */
  uint32_t n;
  int need;                    /* data bytes of the current channel / system common message */
  int in_sysex, pass;          /* pass: a long SysEx is being passed on byte by byte */
} mpcsf_flt;

void mpcsf_flt_init(mpcsf_flt *f);
/* Worst case: every input byte completes a running-status message of 3 bytes. */
#define MPCSF_FLT_OUT_MAX(len) ((len) * 3u + MPCSF_FLT_HOLD + 4u)
/* Feed len bytes; writes what passes to out (room for MPCSF_FLT_OUT_MAX(len)). Returns its length. */
size_t mpcsf_flt_feed(mpcsf_flt *f, const uint8_t *in, size_t len, uint8_t *out, mpcsf_flt_judge judge, void *ctx);
/* 1 when the stream that went out is between two messages (nothing half sent). */
int mpcsf_flt_idle(const mpcsf_flt *f);

#endif
