/* sfstream.h: the SoundFont streamer. One thread per player keeps a ring buffer ahead of each voice that plays
   past its sample's head, reading the rest of the sample from the font file or the cache (smp_sf_stream_read). See
   the top of sfstream.c for the handoffs. */
#ifndef SFSTREAM_H
#define SFSTREAM_H
#include <windows.h>
#include <stdint.h>
#include "samplosis.h"

#define SF_RING 16384                    /* frames per voice ring (power of two): 64 KB of mono float */
#define SF_RMASK (SF_RING - 1)
#define SF_UFADE 64                      /* samples of fade out and back in around an underrun */
#define SF_XF_MAX 8192                   /* largest streaming loop crossfade kept per voice */
#define SF_XF_POOL 16                    /* concurrent streaming crossfade voices per streamer */

/* need and filled: a voice generation and a "released" bit packed with a path frame count */
#define SF_TAG(g, rel) (((LONG64)((g) & 0x7FFFFF) << 41) | ((LONG64)((rel) ? 1 : 0) << 40))
#define SF_TAGGEN(x) ((LONG)(((x) >> 41) & 0x7FFFFF))
#define SF_TAGREL(x) ((int)(((x) >> 40) & 1))
#define SF_VAL(x) ((int64_t)((x) & ((1LL << 40) - 1)))

/* one voice slot, shared by the audio thread and the streamer */
typedef struct SfSlot {
  volatile LONG live;                    /* audio: the generation of the streaming voice sounding here, 0 when none */
  volatile LONG rel;                     /* audio: -1, or the laps done when a loop-until-release was released */
  volatile LONG64 need;                  /* audio: tag | the oldest path frame the voice still needs */
  volatile LONG64 filled;                /* streamer: tag | path frames written to the ring so far */
  volatile LONG speed;                   /* audio: the voice's sample frames per second (its pitch), for deadlines */
  LONG gen;                              /* audio only: the last generation given out in this slot */
} SfSlot;

/* a streaming voice's start, from the audio thread to the streamer. It carries one hold of the sample (taken by
   the voice for the streamer), which the streamer releases. Frames count from the sample's start. */
typedef struct SfMsg {
  SmpFont *f; const void *stream;
  int slot, sample; LONG gen;
  uint32_t hf;                           /* frames in the head: those are never read into the ring */
  uint32_t t0, t1;                       /* the post-loop head's frames [t0, t1) (none when equal): not read either */
  uint32_t end, ls, le;                  /* the voice's end and loop */
  int64_t p0;                            /* the first path frame the voice reads */
  int loopy;                             /* the voice loops (sample mode 1 or 3, with a loop) */
  int alt;                               /* alternating (ping-pong) loop */
  uint32_t loop_count;                   /* 0 infinite, else number of repeats */
  uint32_t xf;                           /* loop crossfade length in frames */
  int rev;                               /* play backwards from rev_end-1 down to rev_start: path p is sample frame rev_end-1-p */
  uint32_t rev_start, rev_end;
  LONG speed;                            /* sample frames per second, estimated at the start */
} SfMsg;

/* The path coordinate where looping stops (loops continue to the sample end after it), or INT64_MAX when the
   loop is infinite. Standard loops count repeated forward blocks of L-xf after le; alternating loops count
   ping-pong periods 2*(L-1) anchored at ls. rel is the completed-laps count given when a loop-until-release
   lets go. */
static __inline int64_t sf_path_stop(int64_t ls, int64_t le, int loopy, int64_t rel, int alt, int64_t count,
                                     int64_t xf) {
  int64_t L = le - ls;
  if (!loopy || L <= 0) return INT64_MAX;
  if (alt && L > 1) {
    int64_t P = 2 * (L - 1), periods = -1;
    if (count > 0) periods = count + 1;
    if (rel >= 0 && (periods < 0 || rel + 1 < periods)) periods = rel + 1;
    return periods < 0 ? INT64_MAX : ls + periods * P;
  } else {
    int64_t blocks = -1, span = L;
    if (xf > 0 && xf < L) span = L - xf;
    if (count > 0) blocks = count;
    if (rel >= 0 && (blocks < 0 || rel < blocks)) blocks = rel;
    return blocks < 0 ? INT64_MAX : le + blocks * span;
  }
}

/* The sample frame at path frame p. A voice's path is its frames in the order it plays them: straight to the loop
   end, then round the loop (forever, or until a loop count or the laps given by rel when a loop-until-release lets
   go, then on to the end). The voice and the streamer both map path frames with this, so they always agree. */
static __inline int64_t sf_path_frame(int64_t p, int64_t ls, int64_t le, int loopy, int64_t rel, int alt,
                                      int64_t count, int64_t xf) {
  int64_t L = le - ls, stop;
  if (!loopy || L <= 0 || p < le) return p;
  stop = sf_path_stop(ls, le, 1, rel, alt, count, xf);
  if (alt && L > 1) {
    int64_t P = 2 * (L - 1), off;
    if (stop != INT64_MAX && p >= stop) return le + (p - stop);
    off = (p - ls) % P;
    if (off < 0) off += P;
    return ls + (off <= L - 1 ? off : P - off);
  }
  if (stop != INT64_MAX && p >= stop) return p - (stop - le);
  if (xf > 0 && xf < L) {
    int64_t span = L - xf;
    return ls + xf + (p - le) % span;
  }
  return ls + (p - le) % L;
}

/* Number of path frames a looped voice will play at most, or INT64_MAX when infinite. */
static __inline int64_t sf_path_total(int64_t end, int64_t ls, int64_t le, int loopy, int64_t rel, int alt,
                                      int64_t count, int64_t xf) {
  int64_t stop;
  if (!loopy) return end;
  stop = sf_path_stop(ls, le, loopy, rel, alt, count, xf);
  if (stop == INT64_MAX) return INT64_MAX;
  return stop + (end - le);
}

typedef struct SfStream SfStream;
SfStream *sfs_new(int nslots);           /* main thread: starts the thread; NULL when out of memory */
void sfs_free(SfStream *st);             /* main thread, while no audio thread runs: stops it, releases its holds */
SfSlot *sfs_slot(SfStream *st, int i);
float *sfs_ring(SfStream *st, int i);    /* the slot's ring (committed by the streamer before it writes to it) */
float *sfs_xf_get(SfStream *st);         /* audio thread: a crossfade frame buffer from the pool, or NULL */
void sfs_xf_free(SfStream *st, float *p);
int sfs_push(SfStream *st, const SfMsg *m);   /* audio thread: 1 queued, 0 full (the caller keeps its hold) */
void sfs_wake(SfStream *st);             /* audio thread: a block was played */
void sfs_sync(SfStream *st);             /* offline and main thread: returns after a whole pass that tops every ring
                                            up (not just the half-empty ones) */
int sfs_sync_for(SfStream *st, int timeout_ms);   /* the same, giving up after timeout_ms: 1 done, 0 timed out */
int sfs_release_sync(SfStream *st, int timeout_ms);   /* main thread: returns once every voice ended before the call
                                            has let go of its sample (no top-up asked for); 1 done, 0 timed out */
void sfs_pause(SfStream *st, int on);    /* tests: the streamer reads nothing (forces underruns) */

/* The streamer's features. The default (SFS_F_DEFAULT) is what measured best on a USB hard disk (Bulk-Only
   Transport, one command at a time), cold, 64 and 128 voices: deadline order and whole-stretch reads, with first
   reads in byte order. The others measured no better or worse there and stay off: several records' reads in
   flight (the disk can't reorder them, and they break up each file's sequential reads), one read for both halves
   of a stereo pair (Windows serves the second half from its cache anyway), reading 0.4 s past each head at load
   (it only moves the chord's dropouts from 0.6 s to 1.4 s) and sequential-scan handles. tests\measure.py turns
   them on and off to measure them (smp_sfs_test_features). */
enum {
  SFS_F_DEADLINE = 1,                    /* records served in deadline order, urgent ones first with short reads */
  SFS_F_BIGREAD = 2,                     /* reads up to half a ring (else at most 16 KB, as stage 3 first did) */
  SFS_F_PAIR = 4,                        /* a stereo pair's two halves read with one read */
  SFS_F_ASYNC = 8,                       /* several records' reads in flight at once (else one record's at a time) */
  SFS_F_SORT = 16,                       /* urgent first reads of one file in byte order */
  SFS_F_WARM = 32,                       /* the loader reads 0.4 s past each head into the file cache */
  SFS_F_SEQ = 64,                        /* streaming handles opened for sequential reads (more Windows read-ahead) */
  SFS_F_ALL = 127,
  SFS_F_DEFAULT = SFS_F_DEADLINE | SFS_F_BIGREAD | SFS_F_SORT
};
int sfs_features(void);

#endif
