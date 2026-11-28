/* forcepads.h: the Force's 64 pads (and the 8 launch buttons) as a canvas for one plugin.
 *
 * mpc-addin-surface (LD_PRELOAD in MPC's process) exports forcepads_api(); a plugin in the same
 * process finds it with dlsym(RTLD_DEFAULT, FORCEPADS_SYMBOL). Without the addin the symbol is not
 * there and the plugin simply does without the pads.
 *
 * One plugin paints at a time: it claims `owner` (compare-and-swap from 0, or from an owner whose
 * beat is older than FORCEPADS_STALE_MS), then keeps `beat_ms` fresh, writes rgb[] / launch[] and
 * bumps `frame`; it reads the events the addin queues while matrix mode is on. On close it sets
 * owner back to 0. Same file in mpc-addin-surface and in every plugin that paints: keep identical.
 * Plain C, usable from C++; every shared word goes through FP_LOAD / FP_STORE. */
#ifndef FORCEPADS_H
#define FORCEPADS_H

#include <stdint.h>

#define FORCEPADS_SYMBOL "forcepads_api"
#define FORCEPADS_MAGIC 0x31445046u   /* "FPD1" */
#define FORCEPADS_VERSION 1u
#define FORCEPADS_EVQ 256u
#define FORCEPADS_STALE_MS 1000u

enum { FP_PAD_ON = 1, FP_PAD_OFF = 2, FP_LAUNCH_ON = 3, FP_LAUNCH_OFF = 4 };
enum { FP_LIGHT_OFF = 0, FP_LIGHT_DIM = 1, FP_LIGHT_ON = 2 };

typedef struct {
  uint8_t kind;   /* FP_* */
  uint8_t idx;    /* pad 0..63 (0 = top left, row by row) or launch button 0..7 (top to bottom) */
  uint8_t vel;    /* 1..127 for an ON */
  uint8_t spare;
} forcepads_ev;

typedef struct forcepads {
  uint32_t magic, version, size;
  uint32_t mode;          /* addin:  1 while matrix mode is on (the pads show rgb[]) */
  uint32_t owner;         /* plugin: its token while it paints, 0 = nobody */
  uint32_t frame;         /* plugin: bumped after rgb[] / launch[] were written */
  uint64_t beat_ms;       /* plugin: CLOCK_MONOTONIC in ms of its last frame */
  uint8_t rgb[64][3];     /* plugin: pad colours, 0..127 each */
  uint8_t launch[8];      /* plugin: launch button lights, FP_LIGHT_* */
  uint32_t ev_w;          /* addin:  events written (free-running) */
  uint32_t ev_r;          /* plugin: events read (free-running) */
  forcepads_ev ev[FORCEPADS_EVQ];
} forcepads;

typedef forcepads *(*forcepads_api_fn)(void);

#define FP_LOAD(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define FP_STORE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)

#endif
