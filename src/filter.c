/* filter.c: see filter.h. */
#include "filter.h"

#include <string.h>

void mpcsf_flt_init(mpcsf_flt *f) { memset(f, 0, sizeof *f); }

int mpcsf_flt_idle(const mpcsf_flt *f) { return !(f->in_sysex && f->pass); }

static int data_len(uint8_t st) {
  if (st < 0xF0) {
    uint8_t hi = st & 0xF0;
    return (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
  }
  switch (st) {
    case 0xF1: case 0xF3: return 1;
    case 0xF2: return 2;
    default: return 0;
  }
}

static size_t put(uint8_t *out, size_t o, const uint8_t *p, size_t n) {
  memcpy(out + o, p, n);
  return o + n;
}

/* An unfinished SysEx cut off by a new status byte: passed on as it is, not judged. */
static size_t cut_sysex(mpcsf_flt *f, uint8_t *out, size_t o) {
  if (f->in_sysex && !f->pass) o = put(out, o, f->msg, f->n);
  f->in_sysex = 0; f->pass = 0; f->n = 0;
  return o;
}

size_t mpcsf_flt_feed(mpcsf_flt *f, const uint8_t *in, size_t len, uint8_t *out, mpcsf_flt_judge judge, void *ctx) {
  size_t o = 0;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = in[i];
    if (b >= 0xF8) { out[o++] = b; continue; }                 /* realtime: anywhere, at once */
    if (b == 0xF0) {
      o = cut_sysex(f, out, o);
      f->in_sysex = 1; f->pass = 0; f->msg[0] = 0xF0; f->n = 1; f->status = 0;
      continue;
    }
    if (b == 0xF7) {
      if (!f->in_sysex) { out[o++] = b; continue; }             /* stray: leave it to the receiver */
      if (f->pass) out[o++] = b;
      else {
        f->msg[f->n++] = b;                                     /* n < HOLD: checked when bytes were added */
        if (judge(ctx, f->msg, f->n)) o = put(out, o, f->msg, f->n);
      }
      f->in_sysex = 0; f->pass = 0; f->n = 0;
      continue;
    }
    if (b & 0x80) {
      o = cut_sysex(f, out, o);
      f->n = 0;
      f->need = data_len(b);
      if (b >= 0xF0 && f->need == 0) { f->status = 0; out[o++] = b; continue; }   /* tune request etc. */
      f->status = b;
      f->msg[0] = b; f->n = 1;
      continue;
    }
    /* data byte */
    if (f->in_sysex) {
      if (f->pass) { out[o++] = b; continue; }
      if (f->n < MPCSF_FLT_HOLD - 1) { f->msg[f->n++] = b; continue; }
      o = put(out, o, f->msg, f->n);                            /* too long to judge: pass it on */
      out[o++] = b;
      f->pass = 1; f->n = 0;
      continue;
    }
    if (!f->status) { out[o++] = b; continue; }                 /* stray data: leave it to the receiver */
    if (f->n == 0) { f->msg[0] = f->status; f->n = 1; }         /* running status, written out */
    f->msg[f->n++] = b;
    if ((int)f->n - 1 < f->need) continue;
    if (judge(ctx, f->msg, f->n)) o = put(out, o, f->msg, f->n);
    f->n = 0;
    if (f->status >= 0xF0) f->status = 0;                       /* no running status for system common */
  }
  return o;
}
