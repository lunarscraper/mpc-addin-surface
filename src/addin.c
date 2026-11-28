/* addin.c: LD_PRELOAD entry points of the surface addin (monitor + remote).
 *
 * Remote (remote=1): a second thread listens to external MIDI controllers on an own ALSA sequencer
 * client. A trigger queues button messages; the hooks below hand them to MPC as if the control
 * surface had sent them: snd_rawmidi_read returns them, and so that MPC wakes up for them the
 * surface's poll descriptors get one more fd (a pipe). Real surface data is never changed or
 * dropped, and nothing is inserted in the middle of a message.
 *
 * Monitor:
 *
 * Inside MPC's process only (checked via /proc/self/exe), this hooks libasound's raw MIDI calls:
 *   snd_rawmidi_open   notes every input and output MPC opens (the built-in control surface is one);
 *   snd_rawmidi_read   after the real read, copies the bytes MPC just received into a small queue;
 *   snd_rawmidi_write  after the real write, copies the bytes MPC just sent (pad and button lights);
 *   snd_rawmidi_close  forgets the handle.
 * A logger thread (SCHED_OTHER, all signals blocked) takes the queue, splits it into MIDI messages
 * and writes one log line per message. Nothing is changed, added or held back: MPC sees exactly
 * the bytes the device sent.
 *
 * Read/write-hook rules: no allocation, no file I/O, no waiting. It takes a mutex with trylock only; when
 * the logger holds it at that instant the chunk is counted as dropped instead of waiting for it.
 * In any other process every hook is a plain pass-through.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "filter.h"
#include "forcepads.h"
#include "log.h"
#include "midi.h"
#include "seq_abi.h"

/* Only the hooks (and test helpers) are exported; everything else is built hidden. */
#define EXPORT __attribute__((visibility("default")))

typedef struct snd_rawmidi snd_rawmidi_t;   /* opaque, as in libasound */

#define MAX_SLOTS 16           /* inputs and outputs */
#define QUEUE_BYTES 8192u
#define CHUNK_MAX 255u

typedef struct {
  _Atomic(snd_rawmidi_t *) h;
  char name[32];
  int out;                    /* 1: an output (what MPC sends), 0: an input */
  mpcsf_parser parser;        /* logger thread only */
  _Atomic unsigned gen;       /* bumped when the slot gets a new handle: the logger resets the parser */
  unsigned seen_gen;          /* logger thread only */
  mpcsf_msg last;             /* logger thread only, outputs: the last message, to fold repeats */
  unsigned long repeats;      /* logger thread only: how often `last` came again, not yet reported */
} io_slot;

static struct {
  int active;                 /* process is MPC and the addin is enabled */
  mpcsf_cfg cfg;
  io_slot in[MAX_SLOTS];
  pthread_mutex_t qlock;
  uint8_t queue[QUEUE_BYTES]; /* records: slot, length, bytes */
  uint32_t qlen;
  _Atomic unsigned long dropped, chunks;
  pthread_once_t once, once_remote;

  /* remote */
  _Atomic(snd_rawmidi_t *) surf;   /* the control surface's input handle */
  _Atomic int surf_nonblock;
  mpcsf_parser surf_parser;        /* MPC's reading thread only: where the real stream stands */
  int pipe_r, pipe_w;              /* wakes MPC's poll (or our own, in a blocking read) */
  pthread_mutex_t ilock;
  uint8_t inj[64];                 /* queued button messages, 3 bytes each */
  uint32_t inj_len;
  _Atomic unsigned long delivered;

  /* matrix mode: the 64 pads belong to the addin's sequencer instead of MPC */
  int mx;                          /* configured (matrix_button set) */
  _Atomic int mx_on;               /* switched on by the matrix button (MPC's reading thread) */
  _Atomic uint64_t steps;          /* test sequencer: bit row*8+col */
  mpcsf_flt in_flt;                /* MPC's reading thread only */
  uint8_t pend[4096];              /* filtered surface bytes not yet handed to MPC (reading thread) */
  uint32_t pend_off;
  _Atomic uint32_t pend_len;
  pthread_once_t once_mx;
  pthread_mutex_t wlock;           /* everything below; every write to the two outputs */
  snd_rawmidi_t *pads_h, *btn_h;   /* MPC's outputs for pad colours and button lights */
  mpcsf_flt pads_flt, btn_flt;
  int mx_pads;                     /* the sequencer owns the pads: MPC's pad colours are held back */
  uint8_t cache_rgb[64][3], cache_known[64];   /* the colours MPC last gave each pad */
  uint8_t btn_val[128], btn_known[128];        /* the lights MPC last gave the matrix and launch buttons */
} g = {.qlock = PTHREAD_MUTEX_INITIALIZER, .once = PTHREAD_ONCE_INIT, .once_remote = PTHREAD_ONCE_INIT,
       .ilock = PTHREAD_MUTEX_INITIALIZER, .pipe_r = -1, .pipe_w = -1, .once_mx = PTHREAD_ONCE_INIT,
       .wlock = PTHREAD_MUTEX_INITIALIZER};

/* The Force's pads: channel 10, notes 54 (top left) .. 117 (bottom right), row by row. Their colours:
 * F0 47 7F 40 65 00 04 <pad 0..63> <r> <g> <b> F7. Read from a Force (3.10.1) on 2026-11-28. */
#define PAD_CH 9
#define PAD_BASE 54

/* The pads for a plugin (forcepads.h): exported, found by plugins with dlsym(RTLD_DEFAULT). */
static forcepads g_fp = {.magic = FORCEPADS_MAGIC, .version = FORCEPADS_VERSION, .size = sizeof(forcepads)};

EXPORT forcepads *forcepads_api(void) { return &g_fp; }

static long long now_ms(void);

/* a plugin paints the pads: it holds `owner` and its last frame is fresh */
static int painter_alive(void) {
  if (!FP_LOAD(g_fp.owner)) return 0;
  long long beat = (long long)FP_LOAD(g_fp.beat_ms);
  return now_ms() - beat < (long long)FORCEPADS_STALE_MS;
}

/* MPC's reading thread only (single producer); a full queue drops the event */
static void fp_push(int kind, int idx, int vel) {
  uint32_t w = g_fp.ev_w;
  if (w - FP_LOAD(g_fp.ev_r) >= FORCEPADS_EVQ) return;
  forcepads_ev *e = &g_fp.ev[w % FORCEPADS_EVQ];
  e->kind = (uint8_t)kind; e->idx = (uint8_t)idx; e->vel = (uint8_t)vel; e->spare = 0;
  FP_STORE(g_fp.ev_w, w + 1);
}

static int is_launch(int note) {
  return g.cfg.launch_base >= 0 && note >= g.cfg.launch_base && note < g.cfg.launch_base + 8;
}

/* ---- real functions ------------------------------------------------------------------------- */

static int (*real_open)(snd_rawmidi_t **, snd_rawmidi_t **, const char *, int);
static int (*real_close)(snd_rawmidi_t *);
static ssize_t (*real_read)(snd_rawmidi_t *, void *, size_t);
static ssize_t (*real_write)(snd_rawmidi_t *, const void *, size_t);
static int (*real_nonblock)(snd_rawmidi_t *, int);
static int (*real_pd_count)(snd_rawmidi_t *);
static int (*real_pd)(snd_rawmidi_t *, struct pollfd *, unsigned int);
static int (*real_pd_revents)(snd_rawmidi_t *, struct pollfd *, unsigned int, unsigned short *);

static void resolve_reals(void) {
  *(void **)&real_open = dlsym(RTLD_NEXT, "snd_rawmidi_open");
  *(void **)&real_close = dlsym(RTLD_NEXT, "snd_rawmidi_close");
  *(void **)&real_read = dlsym(RTLD_NEXT, "snd_rawmidi_read");
  *(void **)&real_write = dlsym(RTLD_NEXT, "snd_rawmidi_write");
  *(void **)&real_nonblock = dlsym(RTLD_NEXT, "snd_rawmidi_nonblock");
  *(void **)&real_pd_count = dlsym(RTLD_NEXT, "snd_rawmidi_poll_descriptors_count");
  *(void **)&real_pd = dlsym(RTLD_NEXT, "snd_rawmidi_poll_descriptors");
  *(void **)&real_pd_revents = dlsym(RTLD_NEXT, "snd_rawmidi_poll_descriptors_revents");
}

/* ---- activation ------------------------------------------------------------------------------ */

static int exe_is_mpc(void) {
  char p[256];
  ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
  if (n <= 0) return 0;
  p[n] = 0;
  const char *b = strrchr(p, '/');
  return strcmp(b ? b + 1 : p, "MPC") == 0;
}

/* The folder this .so was loaded from (the installer puts its settings and log there), "" if unknown. */
static void addin_dir(char *out, size_t n) {
  out[0] = 0;
  FILE *f = fopen("/proc/self/maps", "re");
  if (!f) return;
  unsigned long me = (unsigned long)(uintptr_t)&addin_dir;
  char line[512];
  while (fgets(line, sizeof line, f)) {
    unsigned long a, b;
    char *path = strchr(line, '/');
    if (!path || sscanf(line, "%lx-%lx", &a, &b) != 2 || me < a || me >= b) continue;
    path[strcspn(path, "\n")] = 0;
    char *slash = strrchr(path, '/');
    if (slash) *slash = 0;
    if (strlen(path) < n) memcpy(out, path, strlen(path) + 1);   /* too long: unknown, never a truncated path */
    break;
  }
  fclose(f);
}

__attribute__((constructor)) static void mpcsf_ctor(void) {
  resolve_reals();
  if (!exe_is_mpc()) return;

  char dir[128], defpath[160];   /* dir + "/surface.log" fits log_path */
  addin_dir(dir, sizeof dir);
  snprintf(defpath, sizeof defpath, "%s/%s", dir[0] ? dir : ".", MPCSF_CONF_NAME);
  const char *path = getenv("MPC_SURFACE_CONF");
  if (!path || !*path) path = defpath;
  char err[160] = "";
  int bad = mpcsf_cfg_load(&g.cfg, path, err, sizeof err);
  if (!strcmp(g.cfg.log_path, "auto"))
    snprintf(g.cfg.log_path, sizeof g.cfg.log_path, "%s/surface.log", dir[0] ? dir : ".");
  mpcsf_log_open(g.cfg.log_path);
  mpcsf_log("---- MPC started (pid %d) ----", (int)getpid());
  if (bad < 0) mpcsf_log("config %s unreadable, using defaults", path);
  else if (bad) mpcsf_log("config %s: %d problem(s), first: %s", path, bad, err);
  else mpcsf_log("config %s", path);
  if (!g.cfg.enabled) { mpcsf_log("disabled in config"); return; }
  if (!real_open || !real_read || !real_close) {
    mpcsf_log("libasound raw MIDI functions not found (open %d, read %d, close %d); staying idle",
              !!real_open, !!real_read, !!real_close);
    return;
  }
  if (g.cfg.remote && (!real_pd_count || !real_pd || !real_pd_revents || !real_nonblock)) {
    mpcsf_log("libasound poll functions not found; remote off, monitoring only");
    g.cfg.remote = 0;
  }
  g.mx = g.cfg.matrix_button >= 0;
  if (g.mx && (!real_write || !real_pd_count || !real_pd || !real_pd_revents || !real_nonblock)) {
    mpcsf_log("libasound write/poll functions not found; matrix mode off");
    g.mx = 0;
  }
  if (g.cfg.remote || g.mx) {
    int p[2];
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) != 0) {
      mpcsf_log("pipe: %s; remote and matrix mode off", strerror(errno));
      g.cfg.remote = 0; g.mx = 0;
    }
    else { g.pipe_r = p[0]; g.pipe_w = p[1]; }
  }
  mpcsf_parser_init(&g.surf_parser);
  mpcsf_flt_init(&g.in_flt);
  g.active = 1;
  if (g.mx)
    mpcsf_log("matrix mode: button %02X switches the pads (colours on %s, button light on %s), test sequencer %d bpm",
              g.cfg.matrix_button, g.cfg.pads_out, g.cfg.buttons_out, g.cfg.matrix_bpm);
  else
    mpcsf_log("matrix mode off (no matrix_button in the config)");
  if (g.cfg.log_output && !real_write) {
    mpcsf_log("snd_rawmidi_write not found; outputs are not logged");
    g.cfg.log_output = 0;
  }
  if (g.cfg.remote) {
    mpcsf_log("active: monitor%s + remote, %d trigger(s):", g.cfg.log_surface ? "" : " (off)", g.cfg.n_maps);
    for (int i = 0; i < g.cfg.n_maps; i++)
      mpcsf_log("  %s ch%d %d = %s", g.cfg.maps[i].trig == MPCSF_TRIG_CC ? "cc" : "note", g.cfg.maps[i].channel,
                g.cfg.maps[i].number, g.cfg.maps[i].text);
  } else {
    mpcsf_log("active: monitoring only%s, nothing is changed", g.cfg.log_output ? " (inputs and outputs)" : "");
  }
}

/* ---- logger thread ---------------------------------------------------------------------------- */

static int same_msg(const mpcsf_msg *a, const mpcsf_msg *b) {
  if (a->len != b->len || !a->len) return 0;
  uint32_t k = a->len < MPCSF_SYSEX_KEEP ? a->len : MPCSF_SYSEX_KEEP;
  return memcmp(a->bytes, b->bytes, k) == 0;
}

/* Outputs: MPC may send the same light message again and again; one line says how often. */
static void flush_repeats(io_slot *s) {
  if (!s->repeats) return;
  mpcsf_log("out %-10s (same message %lu more time(s))", s->name, s->repeats);
  s->repeats = 0;
}

static void log_chunk(io_slot *s, const uint8_t *p, unsigned n, int *lines, unsigned long *muted) {
  unsigned gen = atomic_load(&s->gen);
  if (gen != s->seen_gen) {
    mpcsf_parser_init(&s->parser); s->seen_gen = gen;
    s->last.len = 0; s->repeats = 0;
  }
  mpcsf_msg m;
  static char text[1024];
  for (unsigned i = 0; i < n; i++) {
    if (!mpcsf_parser_feed(&s->parser, p[i], &m)) continue;
    if (m.bytes[0] == 0xF8 || m.bytes[0] == 0xFE) continue;        /* clock, active sensing */
    if (!g.cfg.log_pressure && mpcsf_msg_is_pressure(&m)) continue;
    if (s->out) {
      if (same_msg(&m, &s->last)) { s->repeats++; continue; }
      flush_repeats(s);
      s->last = m;
    }
    if (*lines >= g.cfg.max_lines) { (*muted)++; continue; }
    (*lines)++;
    mpcsf_log("%s %-10s %s", s->out ? "out" : "in", s->name, mpcsf_msg_describe(&m, text, sizeof text));
  }
}

static void *logger_main(void *arg) {
  (void)arg;
  static uint8_t local[QUEUE_BYTES];
  int lines = 0;
  unsigned long muted = 0, last_dropped = 0;
  time_t second = time(NULL);
  for (;;) {
    struct timespec nap = {0, 10 * 1000 * 1000};
    nanosleep(&nap, NULL);
    pthread_mutex_lock(&g.qlock);
    uint32_t n = g.qlen;
    memcpy(local, g.queue, n);
    g.qlen = 0;
    pthread_mutex_unlock(&g.qlock);

    for (uint32_t o = 0; o + 2 <= n;) {
      unsigned slot = local[o], len = local[o + 1];
      o += 2;
      if (o + len > n || slot >= MAX_SLOTS) break;
      log_chunk(&g.in[slot], local + o, len, &lines, &muted);
      o += len;
    }
    time_t now = time(NULL);
    if (now != second) {
      second = now;
      for (int i = 0; i < MAX_SLOTS; i++) if (g.in[i].out) flush_repeats(&g.in[i]);
      if (muted) mpcsf_log("... %lu more message(s) in that second not logged (max_lines=%d)", muted, g.cfg.max_lines);
      unsigned long d = atomic_load(&g.dropped);
      if (d != last_dropped) { mpcsf_log("... %lu chunk(s) not logged (queue busy or full)", d - last_dropped); last_dropped = d; }
      lines = 0; muted = 0;
    }
  }
  return NULL;
}

/* ---- remote: injection queue ------------------------------------------------------------------ */

static void sleep_ms(int ms) {
  struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&t, NULL);
}

static void drain_pipe(void) {
  char b[16];
  while (read(g.pipe_r, b, sizeof b) > 0) {}
}

static int surf_idle(void) { return !g.surf_parser.in_sysex && g.surf_parser.have == 0; }

/* MPC's reading thread: queued button messages into MPC's buffer, whole messages only, and only
 * between two messages of the real stream. Returns the byte count, 0 if there is nothing to hand over. */
static size_t take_inject(void *buf, size_t size) {
  if (size < 3 || !surf_idle()) return 0;
  if (pthread_mutex_trylock(&g.ilock) != 0) return 0;
  size_t n = g.inj_len < size ? g.inj_len : size;
  n -= n % 3;
  if (n) {
    memcpy(buf, g.inj, n);
    memmove(g.inj, g.inj + n, g.inj_len - n);
    g.inj_len -= (uint32_t)n;
    atomic_fetch_add(&g.delivered, 1);
  }
  if (!g.inj_len) drain_pipe();
  pthread_mutex_unlock(&g.ilock);
  return n;
}

/* ---- matrix mode: what MPC reads from the surface ------------------------------------------- */

static void wake(void) {
  ssize_t w = write(g.pipe_w, "x", 1);
  (void)w;
}

/* MPC's reading thread: hand over filtered bytes; whatever does not fit waits for the next read. */
static size_t take_pend(uint8_t *buf, size_t size) {
  uint32_t len = atomic_load(&g.pend_len);
  if (!len || !size) return 0;
  size_t n = len < size ? len : size;
  memcpy(buf, g.pend + g.pend_off, n);
  mpcsf_msg m;
  for (size_t i = 0; i < n; i++) mpcsf_parser_feed(&g.surf_parser, buf[i], &m);
  g.pend_off += (uint32_t)n;
  atomic_store(&g.pend_len, len - (uint32_t)n);
  if (len - n) wake();                                   /* so MPC's poll comes back for the rest */
  else g.pend_off = 0;
  return n;
}

static void pend_add(const uint8_t *p, size_t n) {
  uint32_t len = atomic_load(&g.pend_len);
  if (g.pend_off && g.pend_off + len + n > sizeof g.pend) {
    memmove(g.pend, g.pend + g.pend_off, len);
    g.pend_off = 0;
  }
  if (g.pend_off + len + n > sizeof g.pend) { atomic_fetch_add(&g.dropped, 1); return; }   /* cannot happen with MPC reading */
  memcpy(g.pend + g.pend_off + len, p, n);
  atomic_store(&g.pend_len, len + (uint32_t)n);
}

/* Judges every whole message the surface sends (MPC's reading thread; no I/O here). The matrix
 * button never reaches MPC; while matrix mode is on, neither do the pads. */
static int judge_in(void *ctx, const uint8_t *m, uint32_t n) {
  (void)ctx;
  uint8_t hi = m[0] & 0xF0, ch = m[0] & 0x0F;
  int on = hi == 0x90 && n == 3 && m[2];
  if (n == 3 && (hi == 0x90 || hi == 0x80) && ch == 0 && m[1] == g.cfg.matrix_button) {
    if (on) {
      int now_on = !atomic_load(&g.mx_on);
      atomic_store(&g.mx_on, now_on);
      FP_STORE(g_fp.mode, (uint32_t)now_on);
    }
    return 0;
  }
  if (!atomic_load(&g.mx_on)) return 1;
  if (n == 3 && (hi == 0x90 || hi == 0x80) && ch == 0 && is_launch(m[1])) {
    if (painter_alive()) fp_push(on ? FP_LAUNCH_ON : FP_LAUNCH_OFF, m[1] - g.cfg.launch_base, on ? m[2] : 0);
    return 0;
  }
  if (ch != PAD_CH) return 1;
  if (n == 3 && (hi == 0x90 || hi == 0x80 || hi == 0xA0) && m[1] >= PAD_BASE && m[1] < PAD_BASE + 64) {
    int pad = m[1] - PAD_BASE;
    if (hi == 0xA0) return 0;                              /* pad pressure */
    if (painter_alive()) fp_push(on ? FP_PAD_ON : FP_PAD_OFF, pad, on ? m[2] : 0);
    else if (on) atomic_fetch_xor(&g.steps, 1ull << pad);  /* no plugin: the test sequencer */
    return 0;
  }
  return hi != 0xD0;                                       /* pad pressure */
}

static int inject_pending(void) {
  pthread_mutex_lock(&g.ilock);
  int p = g.inj_len != 0;
  pthread_mutex_unlock(&g.ilock);
  return p;
}

/* Remote thread: queue one button message and wait until MPC has taken it. 0, or -1 when MPC did
 * not read it in time (the message is then withdrawn, so a button can never arrive late or hang). */
static int inject_msg(uint8_t note, uint8_t vel) {
  if (!atomic_load(&g.surf)) return -1;
  pthread_mutex_lock(&g.ilock);
  if (g.inj_len + 3 > sizeof g.inj) { pthread_mutex_unlock(&g.ilock); return -1; }
  g.inj[g.inj_len] = 0x90; g.inj[g.inj_len + 1] = note; g.inj[g.inj_len + 2] = vel;
  g.inj_len += 3;
  pthread_mutex_unlock(&g.ilock);
  ssize_t w = write(g.pipe_w, "x", 1);
  (void)w;
  for (int i = 0; i < 150; i++) {
    if (!inject_pending()) return 0;
    sleep_ms(2);
  }
  pthread_mutex_lock(&g.ilock);
  int late = g.inj_len != 0;
  g.inj_len = 0;
  drain_pipe();
  pthread_mutex_unlock(&g.ilock);
  return late ? -1 : 0;
}

static void run_action(const mpcsf_map *m) {
  uint8_t held[MPCSF_MAX_STEPS];
  int n_held = 0, ok = 1;
  for (int i = 0; i < m->n_steps && ok; i++) {
    uint8_t note = m->steps[i].note;
    if (i) sleep_ms(g.cfg.gap_ms);
    switch (m->steps[i].kind) {
      case MPCSF_STEP_DOWN:
        ok = inject_msg(note, 0x7F) == 0;
        if (ok) held[n_held++] = note;
        break;
      case MPCSF_STEP_UP:
        ok = inject_msg(note, 0) == 0;
        for (int k = 0; k < n_held; k++) if (held[k] == note) held[k] = held[--n_held];
        break;
      default:
        ok = inject_msg(note, 0x7F) == 0;
        if (ok) { sleep_ms(g.cfg.tap_ms); if (inject_msg(note, 0) != 0) { ok = 0; held[n_held++] = note; } }
    }
  }
  if (ok) return;
  mpcsf_log("  action '%s' not completed: MPC did not read the button message in time", m->text);
  /* never leave a button held down: release what went down, with a few more tries */
  for (int k = 0; k < n_held; k++)
    for (int t = 0; t < 5 && inject_msg(held[k], 0) != 0; t++) sleep_ms(50);
}

/* ---- remote: sequencer listener thread -------------------------------------------------------- */

static struct {
  int (*open)(snd_seq_t **, const char *, int, int);
  int (*set_client_name)(snd_seq_t *, const char *);
  int (*client_id)(snd_seq_t *);
  int (*create_simple_port)(snd_seq_t *, const char *, unsigned int, unsigned int);
  int (*connect_from)(snd_seq_t *, int, int, int);
  int (*event_input)(snd_seq_t *, mpcsf_seq_event **);
  size_t (*client_info_sizeof)(void);
  void (*client_info_set_client)(snd_seq_client_info_t *, int);
  int (*client_info_get_client)(const snd_seq_client_info_t *);
  const char *(*client_info_get_name)(snd_seq_client_info_t *);
  int (*client_info_get_type)(const snd_seq_client_info_t *);
  int (*query_next_client)(snd_seq_t *, snd_seq_client_info_t *);
  int (*get_any_client_info)(snd_seq_t *, int, snd_seq_client_info_t *);
  size_t (*port_info_sizeof)(void);
  void (*port_info_set_client)(snd_seq_port_info_t *, int);
  void (*port_info_set_port)(snd_seq_port_info_t *, int);
  int (*port_info_get_port)(const snd_seq_port_info_t *);
  unsigned int (*port_info_get_capability)(const snd_seq_port_info_t *);
  int (*query_next_port)(snd_seq_t *, snd_seq_port_info_t *);
} sq;

static int resolve_seq(void) {
  int missing = 0;
#define R(field, name) do { *(void **)&sq.field = dlsym(RTLD_DEFAULT, name); if (!sq.field) missing++; } while (0)
  R(open, "snd_seq_open"); R(set_client_name, "snd_seq_set_client_name"); R(client_id, "snd_seq_client_id");
  R(create_simple_port, "snd_seq_create_simple_port"); R(connect_from, "snd_seq_connect_from");
  R(event_input, "snd_seq_event_input");
  R(client_info_sizeof, "snd_seq_client_info_sizeof"); R(client_info_set_client, "snd_seq_client_info_set_client");
  R(client_info_get_client, "snd_seq_client_info_get_client"); R(client_info_get_name, "snd_seq_client_info_get_name");
  R(client_info_get_type, "snd_seq_client_info_get_type"); R(query_next_client, "snd_seq_query_next_client");
  R(get_any_client_info, "snd_seq_get_any_client_info");
  R(port_info_sizeof, "snd_seq_port_info_sizeof"); R(port_info_set_client, "snd_seq_port_info_set_client");
  R(port_info_set_port, "snd_seq_port_info_set_port"); R(port_info_get_port, "snd_seq_port_info_get_port");
  R(port_info_get_capability, "snd_seq_port_info_get_capability"); R(query_next_port, "snd_seq_query_next_port");
#undef R
  return missing;
}

static char names[256][40];   /* client id -> name, for the log (remote thread only) */

/* Listen to every readable port of one client, if it is a hardware device we may listen to. */
static void consider_client(snd_seq_t *seq, int me, int port, snd_seq_client_info_t *ci, snd_seq_port_info_t *pi) {
  int id = sq.client_info_get_client(ci);
  const char *name = sq.client_info_get_name(ci);
  if (!name) name = "?";
  if (id < 0 || id > 255 || id == me) return;
  snprintf(names[id], sizeof names[id], "%s", name);
  const char *why = NULL;
  if (sq.client_info_get_type(ci) != MPCSF_SEQ_KERNEL_CLIENT) why = "a program, not a device";
  else if (id < 16) why = "system";
  else if (mpcsf_list_match(g.cfg.exclude, name)) why = "in exclude=";
  else if (g.cfg.source[0] && !strstr(name, g.cfg.source)) why = "not source=";
  if (why) { mpcsf_log("  midi device %d '%s': not listening (%s)", id, name, why); return; }
  int n = 0;
  memset(pi, 0, sq.port_info_sizeof());
  sq.port_info_set_client(pi, id);
  sq.port_info_set_port(pi, -1);
  while (sq.query_next_port(seq, pi) >= 0) {
    unsigned cap = sq.port_info_get_capability(pi);
    if ((cap & (MPCSF_SEQ_CAP_READ | MPCSF_SEQ_CAP_SUBS_READ)) != (MPCSF_SEQ_CAP_READ | MPCSF_SEQ_CAP_SUBS_READ)) continue;
    if (sq.connect_from(seq, port, id, sq.port_info_get_port(pi)) >= 0) n++;   /* a second connect just fails */
  }
  mpcsf_log("  midi device %d '%s': listening on %d port(s)", id, name, n);
}

static void handle_event(const mpcsf_seq_event *ev, int *lines, time_t *second) {
  int trig, ch, num, val;
  if (ev->type == MPCSF_SEQ_EV_CONTROLLER) {
    trig = MPCSF_TRIG_CC; ch = ev->data.control.channel + 1; num = (int)ev->data.control.param; val = ev->data.control.value;
  } else if (ev->type == MPCSF_SEQ_EV_NOTEON) {
    trig = MPCSF_TRIG_NOTE; ch = ev->data.note.channel + 1; num = ev->data.note.note; val = ev->data.note.velocity;
  } else return;
  const char *from = names[ev->source.client][0] ? names[ev->source.client] : "?";
  time_t now = time(NULL);
  if (now != *second) { *second = now; *lines = 0; }
  if (g.cfg.log_external && (*lines)++ < 20)
    mpcsf_log("ext '%s'  %s ch%d %d value %d", from, trig == MPCSF_TRIG_CC ? "cc" : "note", ch, num, val);
  int fire = trig == MPCSF_TRIG_CC ? val >= 64 : val > 0;
  if (!fire) return;
  for (int i = 0; i < g.cfg.n_maps; i++) {
    const mpcsf_map *m = &g.cfg.maps[i];
    if (m->trig != trig || m->channel != ch || m->number != num) continue;
    mpcsf_log("trigger %s ch%d %d from '%s' -> %s", trig == MPCSF_TRIG_CC ? "cc" : "note", ch, num, from, m->text);
    run_action(m);
  }
}

static void *remote_main(void *arg) {
  (void)arg;
  int missing = resolve_seq();
  if (missing) { mpcsf_log("remote: %d libasound sequencer functions missing; remote off", missing); return NULL; }
  snd_seq_t *seq = NULL;
  int r = sq.open(&seq, "default", MPCSF_SEQ_OPEN_INPUT, 0);
  if (r < 0 || !seq) { mpcsf_log("remote: snd_seq_open failed: %d; remote off", r); return NULL; }
  sq.set_client_name(seq, "surface-addin");
  /* writable for us only: hidden from other programs' port lists (MPC's MIDI settings included) */
  int port = sq.create_simple_port(seq, "in", MPCSF_SEQ_CAP_WRITE | MPCSF_SEQ_CAP_NO_EXPORT,
                                   MPCSF_SEQ_TYPE_MIDI_GENERIC | MPCSF_SEQ_TYPE_APPLICATION);
  if (port < 0) { mpcsf_log("remote: no sequencer port: %d; remote off", port); return NULL; }
  int me = sq.client_id(seq);
  snd_seq_client_info_t *ci = calloc(1, sq.client_info_sizeof());
  snd_seq_port_info_t *pi = calloc(1, sq.port_info_sizeof());
  if (!ci || !pi) return NULL;
  sq.connect_from(seq, port, MPCSF_SEQ_CLIENT_SYSTEM, MPCSF_SEQ_PORT_ANNOUNCE);   /* devices plugged in later */
  mpcsf_log("remote: listening for triggers (sequencer client %d)", me);
  sq.client_info_set_client(ci, -1);
  while (sq.query_next_client(seq, ci) >= 0) consider_client(seq, me, port, ci, pi);

  int errors = 0, lines = 0;
  time_t second = 0;
  for (;;) {
    mpcsf_seq_event *ev = NULL;
    r = sq.event_input(seq, &ev);
    if (r < 0 || !ev) {
      if (++errors > 100) { mpcsf_log("remote: sequencer input keeps failing (%d); remote off", r); return NULL; }
      sleep_ms(50);
      continue;
    }
    errors = 0;
    if (ev->type == MPCSF_SEQ_EV_PORT_START) {
      int id = ev->data.addr.client;
      sleep_ms(100);   /* let the new device finish registering its ports */
      memset(ci, 0, sq.client_info_sizeof());
      if (sq.get_any_client_info(seq, id, ci) >= 0) consider_client(seq, me, port, ci, pi);
      continue;
    }
    if (ev->source.client == MPCSF_SEQ_CLIENT_SYSTEM) continue;
    handle_event(ev, &lines, &second);
  }
  return NULL;
}

/* ---- matrix mode: lights ------------------------------------------------------------------------ */

/* Under wlock (MPC's writing thread): judges every whole message MPC sends to the pads' or the
 * buttons' output. Pad colours and the matrix button's light are always remembered; while the
 * sequencer owns the pads they are held back. */
static int judge_pads(void *ctx, const uint8_t *m, uint32_t n) {
  (void)ctx;
  if (n == 12 && m[0] == 0xF0 && m[1] == 0x47 && m[3] == 0x40 && m[4] == 0x65 && m[5] == 0 && m[6] == 4 && m[7] < 64) {
    memcpy(g.cache_rgb[m[7]], m + 8, 3);
    g.cache_known[m[7]] = 1;
    return !g.mx_pads;
  }
  return 1;
}

static int judge_btn(void *ctx, const uint8_t *m, uint32_t n) {
  (void)ctx;
  if (n == 3 && m[0] == 0xB0 && (m[1] == g.cfg.matrix_button || is_launch(m[1]))) {
    g.btn_val[m[1]] = m[2]; g.btn_known[m[1]] = 1;
    return !g.mx_pads;
  }
  return 1;
}

/* Under wlock: the addin's own message, only between two of MPC's (never inside one). */
static int own_write(int pads, const uint8_t *p, size_t n) {
  snd_rawmidi_t *h = pads ? g.pads_h : g.btn_h;
  if (!h || !mpcsf_flt_idle(pads ? &g.pads_flt : &g.btn_flt)) return -1;
  return real_write(h, p, n) == (ssize_t)n ? 0 : -1;
}

static size_t pad_msg(uint8_t *o, int pad, const uint8_t rgb[3]) {
  static const uint8_t head[7] = {0xF0, 0x47, 0x7F, 0x40, 0x65, 0x00, 0x04};
  memcpy(o, head, 7);
  o[7] = (uint8_t)pad; o[8] = rgb[0] & 0x7F; o[9] = rgb[1] & 0x7F; o[10] = rgb[2] & 0x7F; o[11] = 0xF7;
  return 12;
}

static long long now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* The test sequencer's picture: each row its colour, steps bright, the rest dim, the playhead white. */
static void render(uint64_t steps, int col, uint8_t out[64][3]) {
  static const uint8_t row_rgb[8][3] = {{127, 0, 0}, {127, 40, 0}, {127, 110, 0}, {0, 127, 0},
                                        {0, 127, 110}, {0, 30, 127}, {80, 0, 127}, {127, 0, 80}};
  for (int i = 0; i < 64; i++) {
    int r = i / 8, c = i % 8, on = (int)((steps >> i) & 1);
    if (c == col) { uint8_t v = on ? 127 : 22; out[i][0] = out[i][1] = out[i][2] = v; continue; }
    for (int k = 0; k < 3; k++) out[i][k] = on ? row_rgb[r][k] : (uint8_t)(row_rgb[r][k] / 14);
  }
}

/* Gives the pads (and the button light) back to MPC: its last colours, then MPC's writes pass again. */
static int give_back(void) {
  static uint8_t buf[64 * 12 + 3];
  size_t n = 0;
  static const uint8_t black[3] = {0, 0, 0};
  pthread_mutex_lock(&g.wlock);
  for (int i = 0; i < 64; i++) n += pad_msg(buf + n, i, g.cache_known[i] ? g.cache_rgb[i] : black);
  int ok = own_write(1, buf, n) == 0;
  if (ok) {
    uint8_t b[27];
    size_t k = 0;
    int mb = g.cfg.matrix_button;
    b[k++] = 0xB0; b[k++] = (uint8_t)mb; b[k++] = g.btn_known[mb] ? g.btn_val[mb] : 1;
    for (int i = 0; i < 8 && g.cfg.launch_base >= 0; i++) {
      int c = g.cfg.launch_base + i;
      b[k++] = 0xB0; b[k++] = (uint8_t)c; b[k++] = g.btn_known[c] ? g.btn_val[c] : 0;
    }
    own_write(0, b, k);
    g.mx_pads = 0;
  }
  pthread_mutex_unlock(&g.wlock);
  return ok;
}

static void *matrix_main(void *arg) {
  (void)arg;
  uint8_t want[64][3], sent[64][3], buf[64 * 12];
  uint8_t lwant[8], lsent[8];
  int shown = 0, col = 0, ok_sent = 0, lok = 0, painter = -1;
  uint64_t last_steps = atomic_load(&g.steps);
  long long next = 0;
  for (;;) {
    sleep_ms(5);
    int on = atomic_load(&g.mx_on);
    if (on && !shown) {
      pthread_mutex_lock(&g.wlock);
      g.mx_pads = 1;
      uint8_t b[3] = {0xB0, (uint8_t)g.cfg.matrix_button, 3};
      own_write(0, b, 3);
      pthread_mutex_unlock(&g.wlock);
      shown = 1; ok_sent = 0; lok = 0; col = 0; next = now_ms(); painter = -1;
      mpcsf_log("matrix mode on: the pads belong to the test sequencer");
    } else if (!on && shown) {
      if (!give_back()) continue;                         /* MPC is mid-message: next round */
      shown = 0;
      mpcsf_log("matrix mode off: the pads are MPC's again");
    }
    if (!shown) continue;
    int p = painter_alive();
    if (p != painter) {
      if (p) mpcsf_log("matrix: a plugin paints the pads (token %u)", (unsigned)FP_LOAD(g_fp.owner));
      else mpcsf_log("matrix: no plugin paints the pads, test sequencer");
      painter = p; ok_sent = 0; lok = 0;
    }
    if (p) {
      memcpy(want, g_fp.rgb, sizeof want);
      memcpy(lwant, g_fp.launch, sizeof lwant);
    }
    uint64_t st = atomic_load(&g.steps);
    for (int i = 0; i < 64 && st != last_steps; i++)
      if (((st ^ last_steps) >> i) & 1)
        mpcsf_log("matrix pad row %d col %d -> %s", i / 8 + 1, i % 8 + 1, (st >> i) & 1 ? "on" : "off");
    last_steps = st;
    long long t = now_ms();
    if (t >= next) {
      col = (col + 1) & 7;
      next += 60000 / (g.cfg.matrix_bpm * 4);
      if (next <= t) next = t + 1;
    }
    if (!p) { render(st, col, want); memset(lwant, 0, sizeof lwant); }
    if (g.cfg.launch_base >= 0 && (!lok || memcmp(lwant, lsent, sizeof lwant))) {
      static const uint8_t light[3] = {0, 1, 2};
      uint8_t b[24];
      size_t k = 0;
      for (int i = 0; i < 8; i++) {
        b[k++] = 0xB0; b[k++] = (uint8_t)(g.cfg.launch_base + i); b[k++] = light[lwant[i] < 3 ? lwant[i] : 0];
      }
      pthread_mutex_lock(&g.wlock);
      int ok = own_write(0, b, k) == 0;
      pthread_mutex_unlock(&g.wlock);
      if (ok) { memcpy(lsent, lwant, sizeof lsent); lok = 1; }
    }
    size_t n = 0;
    for (int i = 0; i < 64; i++)
      if (!ok_sent || memcmp(want[i], sent[i], 3)) n += pad_msg(buf + n, i, want[i]);
    if (!n) continue;
    pthread_mutex_lock(&g.wlock);
    int ok = own_write(1, buf, n) == 0;
    pthread_mutex_unlock(&g.wlock);
    if (ok) { memcpy(sent, want, sizeof sent); ok_sent = 1; }
  }
  return NULL;
}

static void start_thread(void *(*fn)(void *), const char *name) {
  sigset_t all, old;
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, &old);      /* the thread inherits the mask: MPC's signals stay MPC's */
  pthread_t t;
  pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);   /* never MPC's realtime priority */
  pthread_attr_setschedpolicy(&a, SCHED_OTHER);
  int r = pthread_create(&t, &a, fn, NULL);
  pthread_attr_destroy(&a);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  if (r) mpcsf_log("thread %s not started: %s", name, strerror(r));
  else pthread_setname_np(t, name);
}

static void start_logger(void) { start_thread(logger_main, "surface-log"); }
static void start_remote(void) { start_thread(remote_main, "surface-remote"); }
static void start_matrix(void) { start_thread(matrix_main, "surface-matrix"); }

/* ---- hooks ------------------------------------------------------------------------------------ */

/* A free slot for a handle MPC just opened; 1 if it got one. */
static int take_slot(snd_rawmidi_t *h, const char *nm, int out) {
  for (int i = 0; i < MAX_SLOTS; i++) {
    snd_rawmidi_t *none = NULL;
    /* the name is written before the handle is published; the hooks only compare handles */
    if (atomic_load(&g.in[i].h)) continue;
    snprintf(g.in[i].name, sizeof g.in[i].name, "%s", nm);
    g.in[i].out = out;
    atomic_fetch_add(&g.in[i].gen, 1);
    if (!atomic_compare_exchange_strong(&g.in[i].h, &none, h)) continue;
    pthread_once(&g.once, start_logger);
    return 1;
  }
  return 0;
}

static inline int is_surf(snd_rawmidi_t *h) {
  return h && (g.cfg.remote || g.mx) && atomic_load_explicit(&g.surf, memory_order_relaxed) == h;
}

EXPORT int snd_rawmidi_open(snd_rawmidi_t **inp, snd_rawmidi_t **outp, const char *name, int mode) {
  if (!real_open) resolve_reals();
  if (!real_open) return -ENOSYS;
  int r = real_open(inp, outp, name, mode);
  if (r < 0 || !g.active) return r;
  const char *nm = name ? name : "?";
  if (outp && *outp) {
    int out_logging = g.cfg.log_surface && g.cfg.log_output && take_slot(*outp, nm, 1);
    const char *role = "";
    if (g.mx && (!strcmp(nm, g.cfg.pads_out) || !strcmp(nm, g.cfg.buttons_out))) {
      int pads = !strcmp(nm, g.cfg.pads_out);
      pthread_mutex_lock(&g.wlock);
      if (pads) { g.pads_h = *outp; mpcsf_flt_init(&g.pads_flt); }
      else { g.btn_h = *outp; mpcsf_flt_init(&g.btn_flt); }
      pthread_mutex_unlock(&g.wlock);
      role = pads ? " (pad colours)" : " (button lights)";
      pthread_once(&g.once_mx, start_matrix);
    }
    if (!(inp && *inp)) mpcsf_log("output opened: %s%s%s", nm, out_logging ? " (logging)" : "", role);
    else if (out_logging || *role) mpcsf_log("output opened: %s%s%s", nm, out_logging ? " (logging)" : "", role);
  }
  if (!(inp && *inp)) return r;
  int logging = g.cfg.log_surface && take_slot(*inp, nm, 0);
  int surface = 0;
  if ((g.cfg.remote || g.mx) && strstr(nm, g.cfg.surface)) {
    snd_rawmidi_t *none = NULL;
    atomic_store(&g.surf_nonblock, (mode & MPCSF_RAWMIDI_NONBLOCK) != 0);
    if (atomic_compare_exchange_strong(&g.surf, &none, *inp)) {
      surface = 1;
      mpcsf_parser_init(&g.surf_parser);
      mpcsf_flt_init(&g.in_flt);
      atomic_store(&g.pend_len, 0); g.pend_off = 0;
      if (g.cfg.remote) pthread_once(&g.once_remote, start_remote);
    }
  }
  mpcsf_log("input opened: %s%s%s%s", nm, outp && *outp ? " (with output)" : "", logging ? " (logging)" : "",
            surface ? (mode & MPCSF_RAWMIDI_NONBLOCK ? " (control surface, non-blocking)" : " (control surface, blocking)") : "");
  return r;
}

EXPORT int snd_rawmidi_close(snd_rawmidi_t *h) {
  if (!real_close) resolve_reals();
  if (!real_close) return -ENOSYS;
  if (g.active && h) {
    snd_rawmidi_t *want = h;
    if (atomic_compare_exchange_strong(&g.surf, &want, NULL)) mpcsf_log("control surface closed");
    if (g.mx) {
      pthread_mutex_lock(&g.wlock);
      if (g.pads_h == h) g.pads_h = NULL;
      if (g.btn_h == h) g.btn_h = NULL;
      pthread_mutex_unlock(&g.wlock);
    }
    for (int i = 0; i < MAX_SLOTS; i++) {
      want = h;
      if (atomic_compare_exchange_strong(&g.in[i].h, &want, NULL))
        mpcsf_log("%s closed: %s", g.in[i].out ? "output" : "input", g.in[i].name);
    }
  }
  return real_close(h);
}

EXPORT int snd_rawmidi_nonblock(snd_rawmidi_t *h, int nonblock) {
  if (!real_nonblock) resolve_reals();
  if (!real_nonblock) return -ENOSYS;
  int r = real_nonblock(h, nonblock);
  if (r >= 0 && is_surf(h)) atomic_store(&g.surf_nonblock, nonblock != 0);
  return r;
}

/* MPC's poll set for the control surface gets one more descriptor: the pipe that announces queued
 * button messages. A caller that does not use the count from _count is left alone. */
EXPORT int snd_rawmidi_poll_descriptors_count(snd_rawmidi_t *h) {
  if (!real_pd_count) resolve_reals();
  if (!real_pd_count) return -ENOSYS;
  int n = real_pd_count(h);
  return n > 0 && is_surf(h) ? n + 1 : n;
}

EXPORT int snd_rawmidi_poll_descriptors(snd_rawmidi_t *h, struct pollfd *pfds, unsigned int space) {
  if (!real_pd) resolve_reals();
  if (!real_pd) return -ENOSYS;
  if (!is_surf(h) || !pfds) return real_pd(h, pfds, space);
  int want = real_pd_count ? real_pd_count(h) : -1;
  if (want <= 0 || space < (unsigned)want + 1) return real_pd(h, pfds, space);
  int n = real_pd(h, pfds, (unsigned)want);
  if (n != want) return n;
  pfds[n].fd = g.pipe_r; pfds[n].events = POLLIN; pfds[n].revents = 0;
  return n + 1;
}

EXPORT int snd_rawmidi_poll_descriptors_revents(snd_rawmidi_t *h, struct pollfd *pfds, unsigned int nfds,
                                                unsigned short *revents) {
  if (!real_pd_revents) resolve_reals();
  if (!real_pd_revents) return -ENOSYS;
  if (!is_surf(h) || !pfds || nfds < 2 || pfds[nfds - 1].fd != g.pipe_r) return real_pd_revents(h, pfds, nfds, revents);
  int r = real_pd_revents(h, pfds, nfds - 1, revents);
  if (r >= 0 && revents && (pfds[nfds - 1].revents & POLLIN)) {
    if (atomic_load(&g.pend_len)) *revents |= POLLIN;    /* filtered surface bytes wait */
    else if (inject_pending()) { if (surf_idle()) *revents |= POLLIN; }
    else drain_pipe();   /* stale wake-up */
  }
  return r;
}

/* Monitor: a copy of what MPC just received or sent, for the logger thread. */
static void tap(snd_rawmidi_t *h, const void *buf, size_t len) {
  int slot = -1;
  for (int i = 0; i < MAX_SLOTS; i++)
    if (atomic_load_explicit(&g.in[i].h, memory_order_relaxed) == h) { slot = i; break; }
  if (slot < 0) return;
  atomic_fetch_add_explicit(&g.chunks, 1, memory_order_relaxed);
  if (pthread_mutex_trylock(&g.qlock) != 0) {
    atomic_fetch_add_explicit(&g.dropped, 1, memory_order_relaxed);
    return;
  }
  const uint8_t *p = buf;
  size_t left = len;
  while (left) {
    unsigned n = left > CHUNK_MAX ? CHUNK_MAX : (unsigned)left;
    if (g.qlen + 2 + n > QUEUE_BYTES) { atomic_fetch_add_explicit(&g.dropped, 1, memory_order_relaxed); break; }
    g.queue[g.qlen] = (uint8_t)slot;
    g.queue[g.qlen + 1] = (uint8_t)n;
    memcpy(g.queue + g.qlen + 2, p, n);
    g.qlen += 2 + n;
    p += n; left -= n;
  }
  pthread_mutex_unlock(&g.qlock);
}

/* Matrix mode: MPC reads the surface through the filter. Whole messages only, the matrix button
 * never, the pads not while matrix mode is on. */
static ssize_t mx_read(snd_rawmidi_t *h, uint8_t *buf, size_t size) {
  static uint8_t tmp[512], fo[MPCSF_FLT_OUT_MAX(512)];   /* MPC's reading thread only */
  for (;;) {
    size_t n = take_pend(buf, size);
    if (!n) n = take_inject(buf, size);
    if (n) return (ssize_t)n;
    int nb = atomic_load_explicit(&g.surf_nonblock, memory_order_relaxed);
    if (!nb) {
      /* blocking handle: wait for the device or for a queued button */
      struct pollfd pfds[5];
      int k = real_pd(h, pfds, 4);
      if (k > 0 && k <= 4) {
        pfds[k].fd = g.pipe_r; pfds[k].events = POLLIN; pfds[k].revents = 0;
        int pr = poll(pfds, (nfds_t)k + 1, -1);
        if (pr < 0 && errno == EINTR) continue;
        if (pr > 0) {
          int dev = 0;
          for (int i = 0; i < k; i++) if (pfds[i].revents) dev = 1;
          if (pfds[k].revents & POLLIN) {
            if (atomic_load(&g.pend_len) || (inject_pending() && surf_idle())) continue;
            if (!inject_pending()) { drain_pipe(); if (!dev) continue; }
          }
        }
      }
    }
    size_t want = size >= 3 ? size * 2 / 3 : size;       /* room for written-out running status */
    if (want > sizeof tmp) want = sizeof tmp;
    ssize_t r = real_read(h, tmp, want);
    if (r <= 0) return r;
    tap(h, tmp, (size_t)r);
    size_t m = mpcsf_flt_feed(&g.in_flt, tmp, (size_t)r, fo, judge_in, NULL);
    if (m) pend_add(fo, m);
    n = take_pend(buf, size);
    if (n) return (ssize_t)n;
    if (nb) return -EAGAIN;                              /* all of it was for the addin */
  }
}

EXPORT ssize_t snd_rawmidi_read(snd_rawmidi_t *h, void *buf, size_t size) {
  if (!real_read) return -ENOSYS;
  if (!g.active) return real_read(h, buf, size);
  if (g.mx && is_surf(h) && buf) return mx_read(h, buf, size);
  if (is_surf(h) && buf) {
    for (;;) {
      size_t n = take_inject(buf, size);
      if (n) return (ssize_t)n;
      if (size < 3 || atomic_load_explicit(&g.surf_nonblock, memory_order_relaxed)) break;
      /* blocking handle: wait for the device or for a queued button, whichever comes first */
      struct pollfd pfds[5];
      int k = real_pd(h, pfds, 4);
      if (k <= 0 || k > 4) break;
      pfds[k].fd = g.pipe_r; pfds[k].events = POLLIN; pfds[k].revents = 0;
      int pr = poll(pfds, (nfds_t)k + 1, -1);
      if (pr < 0) { if (errno == EINTR) continue; break; }
      if (!(pfds[k].revents & POLLIN)) break;          /* the device has data */
      if (!inject_pending()) { drain_pipe(); continue; }
      if (!surf_idle()) break;                         /* finish the real message first */
    }
  }
  ssize_t r = real_read(h, buf, size);
  if (r <= 0) return r;
  if (is_surf(h)) {
    mpcsf_msg m;
    for (ssize_t i = 0; i < r; i++) mpcsf_parser_feed(&g.surf_parser, ((const uint8_t *)buf)[i], &m);
  }
  tap(h, buf, (size_t)r);
  return r;
}

/* Monitor: MPC's bytes to a device (the lights of pads and buttons), unchanged; a copy for the log. */
EXPORT ssize_t snd_rawmidi_write(snd_rawmidi_t *h, const void *buf, size_t size) {
  if (!real_write) resolve_reals();
  if (!real_write) return -ENOSYS;
  if (g.active && g.mx && h && buf) {
    pthread_mutex_lock(&g.wlock);
    int pads = h == g.pads_h, btn = h == g.btn_h;
    if (pads || btn) {
      /* through the filter: whole messages, pad colours and the button light remembered */
      static uint8_t fo[MPCSF_FLT_OUT_MAX(256)];         /* under wlock */
      const uint8_t *p = buf;
      ssize_t res = (ssize_t)size;
      for (size_t o = 0; o < size; o += 256) {
        size_t k = size - o < 256 ? size - o : 256;
        size_t n = mpcsf_flt_feed(pads ? &g.pads_flt : &g.btn_flt, p + o, k, fo, pads ? judge_pads : judge_btn, NULL);
        if (n) { ssize_t w = real_write(h, fo, n); if (w < 0) { res = w; break; } }
      }
      pthread_mutex_unlock(&g.wlock);
      if (res > 0 && g.cfg.log_output) tap(h, buf, size);
      return res;
    }
    pthread_mutex_unlock(&g.wlock);
  }
  ssize_t r = real_write(h, buf, size);
  if (r > 0 && g.active && g.cfg.log_output && buf) tap(h, buf, (size_t)r);
  return r;
}

/* ---- test-only introspection (x86 host test build) ------------------------------------------ */
#ifdef MPCSF_TEST_HOOKS
EXPORT int mpcsf_test_active(void) { return g.active; }
EXPORT unsigned long mpcsf_test_chunks(void) { return atomic_load(&g.chunks); }
EXPORT unsigned long mpcsf_test_delivered(void) { return atomic_load(&g.delivered); }
EXPORT int mpcsf_test_matrix_on(void) { return atomic_load(&g.mx_on); }
EXPORT unsigned long long mpcsf_test_steps(void) { return (unsigned long long)atomic_load(&g.steps); }
#endif
