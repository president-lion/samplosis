/* sfkspfx.c: the instrument insert effect chain for script-driven (KSP) presets.

   The chain has eight slots, processed in order on the script's stereo bus. What a script puts in a slot comes
   from set_engine_par: EFFECT_TYPE chooses the kind, EFFECT_BYPASS bypasses it, and the effect's own engine
   parameters set its values (normalized 0..1,000,000 like Kontakt).

   - FILTER: one filter from the SV/Kontakt kinds (1 and 2 pole low/high pass, band pass, notch), resonance
     mapped as in the voice engine (0..240 cB above unity). A bypassed or empty filter is transparent.
   - STEREO: mid/side width; 500,000 is the unchanged stereo image.
   - REPLIKA / DELAY: two feedback delay lines with time (absolute or tempo-synced), feedback, low and high
     cut in the feedback path, ping-pong cross feedback, stereo mode, subtle delay-time modulation and
     saturation. Dry level and output gain control the mix like Kontakt's insert delay controls.
   - IRC / REVERB2 / REVERB: Freeverb-style reverb (8 combs, 4 all-passes per side), pre-delay, decay from the
     length-ratio controls, high/low-pass on the wet signal, dry level and output gain.

   All buffers are allocated by kspfx_set_type/kspfx_new, not in kspfx_process. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sfkspfx.h"

#define KFX_NCOMB 8
#define KFX_NAP 4
#define KFX_DELAY_MAX 2.0
#define KFX_PRE_MAX 0.25
#define KFX_PI 3.14159265358979323846
#define KFX_IR_BLK 512
#define KFX_IR_N (2 * KFX_IR_BLK)
#define KFX_IR_DIRECT_MAX 256
#define KFX_IR_MAX_SEC 10.0

typedef struct { float re, im; } KfxC;

static const int kfx_comb_tun[KFX_NCOMB] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
static const int kfx_ap_tun[KFX_NAP] = {556, 441, 341, 225};
#define KFX_SPREAD 23

enum {
  P_CUTOFF, P_RESONANCE, P_SUBTYPE, P_STEREO, P_DRY, P_GAIN, P_OUT_GAIN,
  P_RDL_TYPE, P_RDL_TIME, P_RDL_TIME_UNIT, P_RDL_FEEDBACK, P_RDL_LOWCUT, P_RDL_HIGHCUT,
  P_RDL_PINGPONG, P_RDL_STEREO, P_RDL_DEPTH, P_RDL_RATE, P_RDL_SATURATION,
  P_IRC_PREDELAY, P_IRC_LEN_ER, P_IRC_LP_ER, P_IRC_HP_ER, P_IRC_LEN_LR, P_IRC_LP_LR, P_IRC_HP_LR,
  P_IRC_BOUNDARY, P_IRC_AUTOGAIN, P_IRC_REVERSE,
  P_RV2_TIME, P_RV2_SIZE, P_RV2_DAMPING, P_RV2_PREDELAY, P_RV2_HIGHCUT, P_RV2_LOWSHELF, P_RV2_STEREO,
  P_RV2_TYPE, P_RV2_MOD, P_RV2_DIFF, P_RV_COLOUR, P_RV_STEREO,
  P_DL_TIME, P_DL_TIME_UNIT, P_DL_DAMPING, P_DL_PAN, P_DL_FEEDBACK,
  P_CH_DEPTH, P_CH_SPEED, P_CH_PHASE, P_CH_SPEED_UNIT,
  P_FL_DEPTH, P_FL_SPEED, P_FL_PHASE, P_FL_FEEDBACK, P_FL_COLOR,
  P_PH_DEPTH, P_PH_SPEED, P_PH_PHASE, P_PH_FEEDBACK,
  P_GN_GAIN, P_FILTER_GAIN, P_PHASE_INVERT, P_LR_SWAP,
  P_EQ_G1, P_EQ_G2, P_EQ_G3, P_EQ_F1, P_EQ_BW1, P_EQ_F2, P_EQ_BW2, P_EQ_F3, P_EQ_BW3,
  P_TP_GAIN, P_TP_WARMTH, P_TP_QUALITY, P_TP_HF, P_LIM_IN, P_LIM_REL,
  P_SEND0, P_SEND1, P_SEND2, P_SEND3, P_SEND4, P_SEND5, P_SEND6, P_SEND7,
  P_RDL_MOD, P_RDL_PAN, P_RDL_WIDTH, P_RDL_LR_OFFSET, P_RDL_FEEL, P_RDL_ACCENT,
  P_RDL_TAPEAGE, P_RDL_BBDTYPE, P_RDL_FLUTTER, P_RDL_NOISE, P_RDL_DENSE, P_RDL_QUALITY,
  P_RDL_PINGPONG_FLIP,
  P_CH_FEEDBACK, P_CH_MIX, P_CH_DELAY, P_CH_WIDTH, P_CH_MODE, P_CH_VOICES, P_CH_SCATTER, P_CH_INVERT,
  P_FL_MIX, P_FL_DAMPING, P_FL_SPEED_UNIT,
  P_PH_MIX, P_PH_CENTER, P_PH_NOTCHES, P_PH_SPREAD, P_PH_SPEED_UNIT,
  P_COMP_THRESH, P_COMP_RATIO, P_COMP_ATTACK, P_COMP_RELEASE, P_COMP_MAKEUP, P_COMP_MIX,
  P_COMP_LINK, P_COMP_TYPE, P_COMP_INPUT, P_COMP_HQ,
  P_LIM_THRESH,
  P_SEQ_LF_G, P_SEQ_LF_F, P_SEQ_LF_Q, P_SEQ_LF_BELL,
  P_SEQ_LMF_G, P_SEQ_LMF_F, P_SEQ_LMF_Q,
  P_SEQ_HMF_G, P_SEQ_HMF_F, P_SEQ_HMF_Q,
  P_SEQ_HF_G, P_SEQ_HF_F, P_SEQ_HF_Q, P_SEQ_HF_BELL,
  P_LOFI_BITS, P_LOFI_FREQ, P_DRIVE, P_SHAPE, P_SHAPE_TYPE,
  P_AMP_BASS, P_AMP_MID, P_AMP_TREBLE, P_AMP_PRESENCE,
  P_AMP_DRIVE, P_AMP_GAIN, P_AMP_MASTER, P_AMP_MIX,
  P_AMP_MONO, P_AMP_NOISE, P_AMP_NOISECOLOR,
  P_AMP_TREMDEPTH, P_AMP_TREMSPEED, P_AMP_CAB_SIZE,
  P_AMP_CAB_AIR, P_AMP_TONE, P_AMP_FILTER, P_AMP_SHAPE, P_AMP_SHAPE_TYPE,
  P_TR_ATTACK, P_TR_SUSTAIN, P_TR_INPUT, P_TR_SMOOTH,
  P_N
};

typedef struct {
  float *b; int n, base, cap, i; float last;
} KfxComb;

typedef struct {
  float *b; int n, i;
} KfxAp;

typedef struct {
  int type, bypass;
  double p[P_N];
  /* filter */
  int f_kind;
  double b0, b1, b2, a1, a2, z1[2], z2[2], y1[2];
  /* 3-band and 4-band (SEQ) EQ */
  double eq_z1[2][3], eq_z2[2][3];
  double seq_z1[2][4], seq_z2[2][4];
  /* limiter/compressor and tape saturation state */
  double lim_gain[2];
  double tp_lp[2], tp_out_lp[2];
  double comp_env[2];
  /* delay / chorus / flanger */
  float *dl[2]; int dlen, dw;
  float fb_lp[2], fb_hp[2], dl_in_lp[2], dl_in_hp[2];
  float dl_ap[2][2], dl_ap_out[2][2];
  float fl_fb[2], fl_tone[2];
  uint32_t dl_rng;
  double lfo_phase;
  int running;
  /* phaser all-pass state */
  float ph_z[2][4], ph_fb[2];
  double lofi_phase;
  /* guitar amp / transient shaper state */
  double amp_lp[2], amp_hp[2], amp_mid[2], amp_tone[2], amp_air[2], amp_hp2[2];
  double amp_phase, amp_noise_lp[2], lofi_noise_lp[2];
  double tr_fast[2], tr_slow[2], tr_gain[2];
  /* reverb */
  KfxComb comb[2][KFX_NCOMB];
  KfxAp ap[2][KFX_NAP];
  float *pre[2]; int prelen, prei;
  float rev_lp[2], rev_hp[2], rev_er_lp[2], rev_er_hp[2];
  float rev_fb, rev_damp, rev_diff, rev_mod_depth, rev_size_mul, rev_width;
  double rev_phase; int rev_rphase;
  /* convolution IR (IRC with a loaded sample): direct for short IRs, partitioned FFT for long ones */
  int ir_len, ir_direct;
  float ir_norm;                        /* 1/sqrt(IR energy): unit-gain normalization for IRC Auto Gain */
  int ir_blk, ir_n, ir_parts, ir_blocks;
  int ir_in_pos, ir_out_pos, ir_rpos;
  float *ir_taps[2], *ir_ring[2];
  KfxC *ir_spec[2], *ir_hist[2], *ir_work, *ir_acc;
  float *ir_in[2], *ir_out[2], *ir_over[2];
} KFxSlot;

struct KspFx {
  double rate;
  int max_block;
  KFxSlot s[8];
};

static double kclamp(double x, double lo, double hi) { return x < lo ? lo : x > hi ? hi : x; }
static float kflush(float x) { return fabsf(x) < 1e-18f ? 0.0f : x; }
/* Kontakt's 0 dB reference for insert dry/wet and output gains is 396851; the curve is cubic to +24 dB at 1e6 */
static double ksp_gain(double v) {
  double x = kclamp(v, 0, 1000000) / 396851.0;
  double g = x * x * x;
  return g > 16.0 ? 16.0 : g;
}
/* Effects that mix a dry path with an effect output: their Output Gain scales the wet path, so it must not
   attenuate the separately controlled dry level. Inline processors (filter, EQ, dynamics, ...) apply it to
   their whole output instead. */
static int kfx_has_dry_path(int type) {
  switch (type) {
    case KSP_EFX_REPLIKA: case KSP_EFX_DELAY: case KSP_EFX_IRC:
    case KSP_EFX_REVERB2: case KSP_EFX_REVERB: case KSP_EFX_CHORUS:
    case KSP_EFX_FLANGER: case KSP_EFX_PHASER: case KSP_EFX_PLATEREVERB:
    case KSP_EFX_RAUM:
      return 1;
    default:
      return 0;
  }
}

static void slot_defaults(KFxSlot *s) {
  memset(s->p, 0, sizeof s->p);
  s->p[P_CUTOFF] = 1000000.0; s->p[P_RESONANCE] = 0.0;
  s->p[P_SUBTYPE] = 12.0;                         /* SV LP2 */
  s->p[P_STEREO] = 500000.0;                      /* neutral width */
  s->p[P_DRY] = 396851.0; s->p[P_GAIN] = 396851.0; s->p[P_OUT_GAIN] = 396851.0;
  s->p[P_RDL_TIME_UNIT] = KSP_SYNC_ABS;
  s->p[P_RDL_TIME] = 139796.0;
  s->p[P_RDL_FEEDBACK] = 459961.0;
  s->p[P_RDL_LOWCUT] = 0.0; s->p[P_RDL_HIGHCUT] = 950195.0;
  s->p[P_RDL_PINGPONG] = 0.0; s->p[P_RDL_STEREO] = 0.0;
  s->p[P_RDL_DEPTH] = 0.0; s->p[P_RDL_RATE] = 99609.0; s->p[P_RDL_SATURATION] = 99609.0;
  s->p[P_IRC_PREDELAY] = 0.0;
  s->p[P_IRC_LEN_ER] = 500000.0; s->p[P_IRC_LP_ER] = 1000000.0; s->p[P_IRC_HP_ER] = 0.0;
  s->p[P_IRC_LEN_LR] = 500000.0; s->p[P_IRC_LP_LR] = 1000000.0; s->p[P_IRC_HP_LR] = 0.0;
  s->p[P_IRC_BOUNDARY] = 500000.0; s->p[P_IRC_AUTOGAIN] = 500000.0; s->p[P_IRC_REVERSE] = 0.0;
  s->p[P_RV2_TIME] = 500000.0; s->p[P_RV2_SIZE] = 500000.0; s->p[P_RV2_DAMPING] = 300000.0;
  s->p[P_RV2_PREDELAY] = 0.0; s->p[P_RV2_HIGHCUT] = 1000000.0; s->p[P_RV2_LOWSHELF] = 0.0;
  s->p[P_RV2_STEREO] = 500000.0; s->p[P_RV2_TYPE] = 0.0; s->p[P_RV2_MOD] = 0.0; s->p[P_RV2_DIFF] = 500000.0;
  s->p[P_RV_COLOUR] = 0.0; s->p[P_RV_STEREO] = 500000.0;
  s->p[P_DL_TIME] = 350000.0; s->p[P_DL_TIME_UNIT] = KSP_SYNC_ABS;
  s->p[P_DL_DAMPING] = 300000.0; s->p[P_DL_PAN] = 0.0; s->p[P_DL_FEEDBACK] = 350000.0;
  s->p[P_CH_DEPTH] = 500000.0; s->p[P_CH_SPEED] = 300000.0; s->p[P_CH_PHASE] = 500000.0;
  s->p[P_CH_SPEED_UNIT] = 0.0;
  s->p[P_FL_DEPTH] = 500000.0; s->p[P_FL_SPEED] = 300000.0; s->p[P_FL_PHASE] = 500000.0;
  s->p[P_FL_FEEDBACK] = 0.0; s->p[P_FL_COLOR] = 500000.0;
  s->p[P_PH_DEPTH] = 500000.0; s->p[P_PH_SPEED] = 300000.0; s->p[P_PH_PHASE] = 500000.0;
  s->p[P_PH_FEEDBACK] = 0.0;
  s->p[P_GN_GAIN] = 500000.0; s->p[P_FILTER_GAIN] = 500000.0;
  s->p[P_PHASE_INVERT] = 0.0; s->p[P_LR_SWAP] = 0.0;
  s->p[P_EQ_G1] = s->p[P_EQ_G2] = s->p[P_EQ_G3] = 500000.0;
  s->p[P_EQ_F1] = s->p[P_EQ_F2] = s->p[P_EQ_F3] = 500000.0;
  s->p[P_EQ_BW1] = s->p[P_EQ_BW2] = s->p[P_EQ_BW3] = 500000.0;
  s->p[P_TP_GAIN] = 500000.0; s->p[P_TP_WARMTH] = 500000.0;
  s->p[P_TP_QUALITY] = 500000.0; s->p[P_TP_HF] = 500000.0;
  s->p[P_LIM_IN] = 500000.0; s->p[P_LIM_REL] = 300000.0; s->p[P_LIM_THRESH] = 500000.0;
  s->p[P_RDL_MOD] = 0.0; s->p[P_RDL_PAN] = 500000.0; s->p[P_RDL_WIDTH] = 500000.0;
  s->p[P_RDL_LR_OFFSET] = 0.0; s->p[P_RDL_FEEL] = 500000.0; s->p[P_RDL_ACCENT] = 500000.0;
  s->p[P_RDL_TAPEAGE] = 500000.0; s->p[P_RDL_BBDTYPE] = 500000.0;
  s->p[P_RDL_FLUTTER] = 0.0; s->p[P_RDL_NOISE] = 0.0; s->p[P_RDL_DENSE] = 0.0;
  s->p[P_RDL_QUALITY] = 500000.0; s->p[P_RDL_PINGPONG_FLIP] = 0.0;
  s->p[P_CH_FEEDBACK] = 0.0; s->p[P_CH_MIX] = 1000000.0; s->p[P_CH_DELAY] = 500000.0;
  s->p[P_CH_WIDTH] = 500000.0; s->p[P_CH_MODE] = 0.0; s->p[P_CH_VOICES] = 500000.0;
  s->p[P_CH_SCATTER] = 0.0; s->p[P_CH_INVERT] = 0.0;
  s->p[P_FL_MIX] = 1000000.0; s->p[P_FL_DAMPING] = 500000.0; s->p[P_FL_SPEED_UNIT] = 0.0;
  s->p[P_PH_MIX] = 1000000.0; s->p[P_PH_CENTER] = 500000.0; s->p[P_PH_NOTCHES] = 500000.0;
  s->p[P_PH_SPREAD] = 500000.0; s->p[P_PH_SPEED_UNIT] = 0.0;
  s->p[P_COMP_THRESH] = 500000.0; s->p[P_COMP_RATIO] = 300000.0;
  s->p[P_COMP_ATTACK] = 100000.0; s->p[P_COMP_RELEASE] = 200000.0;
  s->p[P_COMP_MAKEUP] = 500000.0; s->p[P_COMP_MIX] = 1000000.0; s->p[P_COMP_LINK] = 1.0;
  s->p[P_COMP_TYPE] = 0.0; s->p[P_COMP_INPUT] = 500000.0; s->p[P_COMP_HQ] = 0.0;
  s->p[P_SEQ_LF_G] = s->p[P_SEQ_LMF_G] = s->p[P_SEQ_HMF_G] = s->p[P_SEQ_HF_G] = 500000.0;
  s->p[P_SEQ_LF_F] = s->p[P_SEQ_LMF_F] = s->p[P_SEQ_HMF_F] = s->p[P_SEQ_HF_F] = 500000.0;
  s->p[P_SEQ_LF_Q] = s->p[P_SEQ_LMF_Q] = s->p[P_SEQ_HMF_Q] = s->p[P_SEQ_HF_Q] = 500000.0;
  s->p[P_SEQ_LF_BELL] = s->p[P_SEQ_HF_BELL] = 0.0;
  s->p[P_LOFI_BITS] = 500000.0; s->p[P_LOFI_FREQ] = 500000.0;
  s->p[P_DRIVE] = 500000.0; s->p[P_SHAPE] = 500000.0; s->p[P_SHAPE_TYPE] = 0.0;
  s->p[P_AMP_BASS] = s->p[P_AMP_MID] = s->p[P_AMP_TREBLE] = s->p[P_AMP_PRESENCE] = 500000.0;
  s->p[P_AMP_DRIVE] = s->p[P_AMP_GAIN] = s->p[P_AMP_MASTER] = 500000.0;
  s->p[P_AMP_MIX] = 1000000.0; s->p[P_AMP_MONO] = 0.0;
  s->p[P_AMP_NOISE] = s->p[P_AMP_NOISECOLOR] = 0.0;
  s->p[P_AMP_TREMDEPTH] = 0.0; s->p[P_AMP_TREMSPEED] = 300000.0;
  s->p[P_AMP_CAB_SIZE] = s->p[P_AMP_CAB_AIR] = 500000.0;
  s->p[P_AMP_TONE] = s->p[P_AMP_FILTER] = s->p[P_AMP_SHAPE] = 500000.0;
  s->p[P_AMP_SHAPE_TYPE] = 0.0;
  s->p[P_TR_ATTACK] = s->p[P_TR_SUSTAIN] = s->p[P_TR_INPUT] = s->p[P_TR_SMOOTH] = 500000.0;
  s->dl_rng = 0x13579bdfu;
}

static void slot_ir_free(KFxSlot *s) {
  int ch;
  for (ch = 0; ch < 2; ch++) {
    free(s->ir_taps[ch]); s->ir_taps[ch] = NULL;
    free(s->ir_ring[ch]); s->ir_ring[ch] = NULL;
    free(s->ir_spec[ch]); s->ir_spec[ch] = NULL;
    free(s->ir_hist[ch]); s->ir_hist[ch] = NULL;
    free(s->ir_in[ch]); s->ir_in[ch] = NULL;
    free(s->ir_out[ch]); s->ir_out[ch] = NULL;
    free(s->ir_over[ch]); s->ir_over[ch] = NULL;
  }
  free(s->ir_work); s->ir_work = NULL;
  free(s->ir_acc); s->ir_acc = NULL;
  s->ir_len = 0; s->ir_direct = 0; s->ir_norm = 1.0f; s->ir_blk = 0; s->ir_n = 0; s->ir_parts = 0;
  s->ir_blocks = 0; s->ir_in_pos = 0; s->ir_out_pos = 0; s->ir_rpos = 0;
}
static void slot_ir_clear(KFxSlot *s) {
  int ch;
  for (ch = 0; ch < 2; ch++) {
    if (s->ir_ring[ch] && s->ir_len > 0) memset(s->ir_ring[ch], 0, sizeof(float) * (size_t)s->ir_len);
    if (s->ir_hist[ch] && s->ir_parts > 0) memset(s->ir_hist[ch], 0, sizeof(KfxC) * (size_t)s->ir_parts * (size_t)s->ir_n);
    if (s->ir_in[ch] && s->ir_blk > 0) memset(s->ir_in[ch], 0, sizeof(float) * (size_t)s->ir_blk);
    if (s->ir_out[ch] && s->ir_blk > 0) memset(s->ir_out[ch], 0, sizeof(float) * (size_t)s->ir_blk);
    if (s->ir_over[ch] && s->ir_blk > 0) memset(s->ir_over[ch], 0, sizeof(float) * (size_t)s->ir_blk);
  }
  s->ir_blocks = 0; s->ir_in_pos = 0; s->ir_rpos = 0;
  s->ir_out_pos = s->ir_blk > 0 ? s->ir_blk : 0;   /* no FFT output ready yet (B samples latency) */
}
static void slot_free_bufs(KFxSlot *s) {
  int ch, k;
  slot_ir_free(s);
  for (ch = 0; ch < 2; ch++) {
    free(s->dl[ch]); s->dl[ch] = NULL;
    free(s->pre[ch]); s->pre[ch] = NULL;
    for (k = 0; k < KFX_NCOMB; k++) { free(s->comb[ch][k].b); s->comb[ch][k].b = NULL; }
    for (k = 0; k < KFX_NAP; k++) { free(s->ap[ch][k].b); s->ap[ch][k].b = NULL; }
  }
  s->dlen = 0; s->prelen = 0;
}

static int slot_alloc_delay(KFxSlot *s, double rate) {
  int ch, len;
  if (s->dl[0]) return 1;
  len = (int)(KFX_DELAY_MAX * rate) + 8;
  if (len < 8) len = 8;
  for (ch = 0; ch < 2; ch++) {
    s->dl[ch] = (float *)calloc((size_t)len, sizeof(float));
    if (!s->dl[ch]) { slot_free_bufs(s); return 0; }
  }
  s->dlen = len; s->dw = 0;
  return 1;
}

static int slot_alloc_reverb(KFxSlot *s, double rate) {
  int ch, k, n;
  double sc = rate / 44100.0;
  if (s->comb[0][0].b) return 1;
  for (ch = 0; ch < 2; ch++) {
    for (k = 0; k < KFX_NCOMB; k++) {
      int cap;
      n = (int)((kfx_comb_tun[k] + (ch ? KFX_SPREAD : 0)) * sc + 0.5);
      if (n < 1) n = 1;
      cap = n + n / 2 + 8;
      s->comb[ch][k].n = n; s->comb[ch][k].base = n; s->comb[ch][k].cap = cap;
      if (!(s->comb[ch][k].b = (float *)calloc((size_t)cap, sizeof(float)))) { slot_free_bufs(s); return 0; }
    }
    for (k = 0; k < KFX_NAP; k++) {
      n = (int)((kfx_ap_tun[k] + (ch ? KFX_SPREAD : 0)) * sc + 0.5);
      if (n < 1) n = 1;
      s->ap[ch][k].n = n;
      if (!(s->ap[ch][k].b = (float *)calloc((size_t)n, sizeof(float)))) { slot_free_bufs(s); return 0; }
    }
    s->prelen = (int)(KFX_PRE_MAX * rate) + 2;
    if (!(s->pre[ch] = (float *)calloc((size_t)s->prelen, sizeof(float)))) { slot_free_bufs(s); return 0; }
  }
  s->prei = 0;
  return 1;
}

static void slot_clear_state(KFxSlot *s) {
  int ch, k;
  s->z1[0] = s->z1[1] = s->z2[0] = s->z2[1] = s->y1[0] = s->y1[1] = 0;
  { int b; for (ch = 0; ch < 2; ch++) for (b = 0; b < 3; b++) s->eq_z1[ch][b] = s->eq_z2[ch][b] = 0; }
  { int b; for (ch = 0; ch < 2; ch++) for (b = 0; b < 4; b++) s->seq_z1[ch][b] = s->seq_z2[ch][b] = 0; }
  s->lim_gain[0] = s->lim_gain[1] = 1.0;
  s->tp_lp[0] = s->tp_lp[1] = 0.0;
  s->tp_out_lp[0] = s->tp_out_lp[1] = 0.0;
  s->comp_env[0] = s->comp_env[1] = 0.0;
  s->fb_lp[0] = s->fb_lp[1] = s->fb_hp[0] = s->fb_hp[1] = 0;
  s->dl_in_lp[0] = s->dl_in_lp[1] = s->dl_in_hp[0] = s->dl_in_hp[1] = 0;
  s->dl_ap[0][0] = s->dl_ap[0][1] = s->dl_ap[1][0] = s->dl_ap[1][1] = 0;
  s->dl_ap_out[0][0] = s->dl_ap_out[0][1] = s->dl_ap_out[1][0] = s->dl_ap_out[1][1] = 0;
  s->fl_fb[0] = s->fl_fb[1] = 0; s->fl_tone[0] = s->fl_tone[1] = 0;
  { int j; for (j = 0; j < 2; j++) { int k; s->ph_fb[j] = 0; for (k = 0; k < 4; k++) s->ph_z[j][k] = 0; } }
  s->rev_lp[0] = s->rev_lp[1] = s->rev_hp[0] = s->rev_hp[1] = 0;
  s->rev_er_lp[0] = s->rev_er_lp[1] = s->rev_er_hp[0] = s->rev_er_hp[1] = 0;
  s->rev_phase = 0; s->rev_rphase = 0;
  s->lfo_phase = 0; s->lofi_phase = 0; s->running = 0; s->dw = 0; s->prei = 0; s->dl_rng = 0x13579bdfu;
  s->amp_lp[0] = s->amp_lp[1] = 0; s->amp_hp[0] = s->amp_hp[1] = 0; s->amp_mid[0] = s->amp_mid[1] = 0;
  s->tr_fast[0] = s->tr_fast[1] = 0; s->tr_slow[0] = s->tr_slow[1] = 0;
  slot_ir_clear(s);
  for (ch = 0; ch < 2; ch++) {
    if (s->dl[ch]) memset(s->dl[ch], 0, sizeof(float) * (size_t)s->dlen);
    if (s->pre[ch]) memset(s->pre[ch], 0, sizeof(float) * (size_t)s->prelen);
    for (k = 0; k < KFX_NCOMB; k++) {
      s->comb[ch][k].i = 0; s->comb[ch][k].last = 0;
      if (s->comb[ch][k].b) memset(s->comb[ch][k].b, 0, sizeof(float) * (size_t)s->comb[ch][k].cap);
    }
    for (k = 0; k < KFX_NAP; k++) {
      s->ap[ch][k].i = 0;
      if (s->ap[ch][k].b) memset(s->ap[ch][k].b, 0, sizeof(float) * (size_t)s->ap[ch][k].n);
    }
  }
}

KspFx *kspfx_new(double rate, int max_block) {
  KspFx *fx;
  int i;
  if (!(rate >= 8000)) return NULL;
  fx = (KspFx *)calloc(1, sizeof *fx);
  if (!fx) return NULL;
  fx->rate = rate; fx->max_block = max_block > 0 ? max_block : 256;
  for (i = 0; i < 8; i++) slot_defaults(&fx->s[i]);
  return fx;
}

void kspfx_free(KspFx *fx) {
  int i;
  if (!fx) return;
  for (i = 0; i < 8; i++) slot_free_bufs(&fx->s[i]);
  free(fx);
}

void kspfx_clear(KspFx *fx) {
  int i;
  if (!fx) return;
  for (i = 0; i < 8; i++) slot_clear_state(&fx->s[i]);
}

void kspfx_set_type(KspFx *fx, int slot, int type) {
  KFxSlot *s;
  int old;
  if (!fx || slot < 0 || slot >= 8) return;
  s = &fx->s[slot];
  old = s->type;
  if (old == type) return;
  slot_clear_state(s);
  slot_free_bufs(s);
  s->type = type;
  if (type == KSP_EFX_REPLIKA || type == KSP_EFX_DELAY || type == KSP_EFX_CHORUS ||
      type == KSP_EFX_FLANGER) slot_alloc_delay(s, fx->rate);
  else if (type == KSP_EFX_IRC || type == KSP_EFX_REVERB2 || type == KSP_EFX_REVERB)
    slot_alloc_reverb(s, fx->rate);
}

void kspfx_set_bypass(KspFx *fx, int slot, int bypass) {
  KFxSlot *s;
  if (!fx || slot < 0 || slot >= 8) return;
  s = &fx->s[slot];
  bypass = bypass ? 1 : 0;
  if (bypass && !s->bypass) slot_clear_state(s);
  s->bypass = bypass;
}

int kspfx_type(const KspFx *fx, int slot) {
  if (!fx || slot < 0 || slot >= 8) return KSP_EFX_NONE;
  return fx->s[slot].type;
}

static int kspfx_par_index(int par) {
  switch (par) {
    case KSP_EP_CUTOFF: return P_CUTOFF;
    case KSP_EP_RESONANCE: return P_RESONANCE;
    case KSP_EP_EFFECT_SUBTYPE: case KSP_EP_FILTER_TYPE: return P_SUBTYPE;
    case KSP_EP_STEREO: return P_STEREO;
    case KSP_EP_SEND_DRY_LEVEL: return P_DRY;
    case KSP_EP_SEND_OUTPUT_GAIN: return P_GAIN;
    case KSP_EP_INSERT_OUTPUT_GAIN: return P_OUT_GAIN;
    case KSP_EP_SENDLEVEL0: return P_SEND0;
    case KSP_EP_SENDLEVEL0 + 1: return P_SEND1;
    case KSP_EP_SENDLEVEL0 + 2: return P_SEND2;
    case KSP_EP_SENDLEVEL0 + 3: return P_SEND3;
    case KSP_EP_SENDLEVEL0 + 4: return P_SEND4;
    case KSP_EP_SENDLEVEL0 + 5: return P_SEND5;
    case KSP_EP_SENDLEVEL0 + 6: return P_SEND6;
    case KSP_EP_SENDLEVEL0 + 7: return P_SEND7;
    case KSP_EP_GN_GAIN: return P_GN_GAIN;
    case KSP_EP_FILTER_GAIN: return P_FILTER_GAIN;
    case KSP_EP_PHASE_INVERT: return P_PHASE_INVERT;
    case KSP_EP_LR_SWAP: return P_LR_SWAP;
    case KSP_EP_GAIN1: return P_EQ_G1;
    case KSP_EP_GAIN2: return P_EQ_G2;
    case KSP_EP_GAIN3: return P_EQ_G3;
    case KSP_EP_FREQ1: return P_EQ_F1;
    case KSP_EP_FREQ2: return P_EQ_F2;
    case KSP_EP_FREQ3: return P_EQ_F3;
    case KSP_EP_BW1: return P_EQ_BW1;
    case KSP_EP_BW2: return P_EQ_BW2;
    case KSP_EP_BW3: return P_EQ_BW3;
    case KSP_EP_SEQ_LF_GAIN: return P_SEQ_LF_G;
    case KSP_EP_SEQ_LF_FREQ: return P_SEQ_LF_F;
    case KSP_EP_SEQ_LMF_GAIN: return P_SEQ_LMF_G;
    case KSP_EP_SEQ_LMF_FREQ: return P_SEQ_LMF_F;
    case KSP_EP_SEQ_LMF_Q: return P_SEQ_LMF_Q;
    case KSP_EP_SEQ_HMF_GAIN: return P_SEQ_HMF_G;
    case KSP_EP_SEQ_HMF_FREQ: return P_SEQ_HMF_F;
    case KSP_EP_SEQ_HMF_Q: return P_SEQ_HMF_Q;
    case KSP_EP_SEQ_HF_GAIN: return P_SEQ_HF_G;
    case KSP_EP_SEQ_HF_FREQ: return P_SEQ_HF_F;
    case KSP_EP_SEQ_LF_BELL: return P_SEQ_LF_BELL;
    case KSP_EP_SEQ_HF_BELL: return P_SEQ_HF_BELL;
    case KSP_EP_TP_GAIN: return P_TP_GAIN;
    case KSP_EP_TP_WARMTH: return P_TP_WARMTH;
    case KSP_EP_TP_QUALITY: return P_TP_QUALITY;
    case KSP_EP_TP_HF: return P_TP_HF;
    case KSP_EP_LIM_IN_GAIN: return P_LIM_IN;
    case KSP_EP_LIM_RELEASE: return P_LIM_REL;
    case KSP_EP_RDL_TYPE: return P_RDL_TYPE;
    case KSP_EP_RDL_TIME: return P_RDL_TIME;
    case KSP_EP_RDL_TIME_UNIT: return P_RDL_TIME_UNIT;
    case KSP_EP_RDL_FEEDBACK: return P_RDL_FEEDBACK;
    case KSP_EP_RDL_LOWCUT: return P_RDL_LOWCUT;
    case KSP_EP_RDL_HIGHCUT: return P_RDL_HIGHCUT;
    case KSP_EP_RDL_PINGPONG: return P_RDL_PINGPONG;
    case KSP_EP_RDL_STEREO: return P_RDL_STEREO;
    case KSP_EP_RDL_DEPTH: return P_RDL_DEPTH;
    case KSP_EP_RDL_RATE: return P_RDL_RATE;
    case KSP_EP_RDL_SATURATION: return P_RDL_SATURATION;
    case KSP_EP_RDL_MODULATION: return P_RDL_MOD;
    case KSP_EP_RDL_PAN: return P_RDL_PAN;
    case KSP_EP_RDL_WIDTH: return P_RDL_WIDTH;
    case KSP_EP_RDL_LR_OFFSET: return P_RDL_LR_OFFSET;
    case KSP_EP_RDL_FEEL: return P_RDL_FEEL;
    case KSP_EP_RDL_ACCENT: return P_RDL_ACCENT;
    case KSP_EP_RDL_TAPEAGE: return P_RDL_TAPEAGE;
    case KSP_EP_RDL_BBDTYPE: return P_RDL_BBDTYPE;
    case KSP_EP_RDL_FLUTTER: return P_RDL_FLUTTER;
    case KSP_EP_RDL_NOISE: return P_RDL_NOISE;
    case KSP_EP_RDL_DENSE: return P_RDL_DENSE;
    case KSP_EP_RDL_QUALITY: return P_RDL_QUALITY;
    case KSP_EP_RDL_PINGPONG_FLIP: return P_RDL_PINGPONG_FLIP;
    case KSP_EP_IRC_PREDELAY: return P_IRC_PREDELAY;
    case KSP_EP_IRC_LEN_ER: return P_IRC_LEN_ER;
    case KSP_EP_IRC_LP_ER: return P_IRC_LP_ER;
    case KSP_EP_IRC_HP_ER: return P_IRC_HP_ER;
    case KSP_EP_IRC_LEN_LR: return P_IRC_LEN_LR;
    case KSP_EP_IRC_LP_LR: return P_IRC_LP_LR;
    case KSP_EP_IRC_HP_LR: return P_IRC_HP_LR;
    case KSP_EP_RV2_TIME: return P_RV2_TIME;
    case KSP_EP_RV2_SIZE: return P_RV2_SIZE;
    case KSP_EP_RV2_DAMPING: return P_RV2_DAMPING;
    case KSP_EP_RV2_PREDELAY: return P_RV2_PREDELAY;
    case KSP_EP_RV2_HIGHCUT: return P_RV2_HIGHCUT;
    case KSP_EP_RV2_LOWSHELF: return P_RV2_LOWSHELF;
    case KSP_EP_RV2_STEREO: return P_RV2_STEREO;
    case KSP_EP_DL_TIME: return P_DL_TIME;
    case KSP_EP_DL_TIME_UNIT: return P_DL_TIME_UNIT;
    case KSP_EP_DL_DAMPING: return P_DL_DAMPING;
    case KSP_EP_DL_FEEDBACK: return P_DL_FEEDBACK;
    case KSP_EP_CH_DEPTH: return P_CH_DEPTH;
    case KSP_EP_CH_SPEED: return P_CH_SPEED;
    case KSP_EP_CH_PHASE: return P_CH_PHASE;
    case KSP_EP_CH_SPEED_UNIT: return P_CH_SPEED_UNIT;
    case KSP_EP_CH_FEEDBACK: return P_CH_FEEDBACK;
    case KSP_EP_CH_MIX: return P_CH_MIX;
    case KSP_EP_CH_DELAY: return P_CH_DELAY;
    case KSP_EP_CH_WIDTH: return P_CH_WIDTH;
    case KSP_EP_CH_MODE: return P_CH_MODE;
    case KSP_EP_CH_VOICES: return P_CH_VOICES;
    case KSP_EP_CH_SCATTER: return P_CH_SCATTER;
    case KSP_EP_CH_INVERT: return P_CH_INVERT;
    case KSP_EP_FL_DEPTH: return P_FL_DEPTH;
    case KSP_EP_FL_SPEED: return P_FL_SPEED;
    case KSP_EP_FL_SPEED_UNIT: return P_FL_SPEED_UNIT;
    case KSP_EP_FL_PHASE: return P_FL_PHASE;
    case KSP_EP_FL_FEEDBACK: return P_FL_FEEDBACK;
    case KSP_EP_FL_COLOR: return P_FL_COLOR;
    case KSP_EP_FL_MIX: return P_FL_MIX;
    case KSP_EP_FL_DAMPING: return P_FL_DAMPING;
    case KSP_EP_PH_DEPTH: return P_PH_DEPTH;
    case KSP_EP_PH_SPEED: return P_PH_SPEED;
    case KSP_EP_PH_SPEED_UNIT: return P_PH_SPEED_UNIT;
    case KSP_EP_PH_PHASE: return P_PH_PHASE;
    case KSP_EP_PH_FEEDBACK: return P_PH_FEEDBACK;
    case KSP_EP_PH_MIX: return P_PH_MIX;
    case KSP_EP_PH_CENTER: return P_PH_CENTER;
    case KSP_EP_PH_NOTCHES: return P_PH_NOTCHES;
    case KSP_EP_PH_SPREAD: return P_PH_SPREAD;
    case KSP_EP_COMP_THRESHOLD: return P_COMP_THRESH;
    case KSP_EP_COMP_RATIO: return P_COMP_RATIO;
    case KSP_EP_COMP_ATTACK: return P_COMP_ATTACK;
    case KSP_EP_COMP_RELEASE: return P_COMP_RELEASE;
    case KSP_EP_COMP_MAKEUP: return P_COMP_MAKEUP;
    case KSP_EP_COMP_MIX: return P_COMP_MIX;
    case KSP_EP_COMP_LINK: return P_COMP_LINK;
    case KSP_EP_COMP_TYPE: return P_COMP_TYPE;
    case KSP_EP_COMP_INPUT: return P_COMP_INPUT;
    case KSP_EP_COMP_HQ: return P_COMP_HQ;
    case KSP_EP_LIM_THRESHOLD: return P_LIM_THRESH;
    case KSP_EP_RV2_TYPE: return P_RV2_TYPE;
    case KSP_EP_RV2_MOD: return P_RV2_MOD;
    case KSP_EP_RV2_DIFF: return P_RV2_DIFF;
    case KSP_EP_RV_COLOUR: return P_RV_COLOUR;
    case KSP_EP_RV_STEREO: return P_RV_STEREO;
    case KSP_EP_IRC_ER_LR_BOUNDARY: return P_IRC_BOUNDARY;
    case KSP_EP_IRC_AUTO_GAIN: return P_IRC_AUTOGAIN;
    case KSP_EP_IRC_REVERSE: return P_IRC_REVERSE;
    case KSP_EP_LOFI_BITS: return P_LOFI_BITS;
    case KSP_EP_FREQUENCY: return P_LOFI_FREQ;
    case KSP_EP_DRIVE: return P_DRIVE;
    case KSP_EP_SHAPE: return P_SHAPE;
    case KSP_EP_SHAPE_TYPE: return P_SHAPE_TYPE;
    case KSP_EP_AMP_BASS: return P_AMP_BASS;
    case KSP_EP_AMP_MID: return P_AMP_MID;
    case KSP_EP_AMP_TREBLE: return P_AMP_TREBLE;
    case KSP_EP_AMP_PRESENCE: return P_AMP_PRESENCE;
    case KSP_EP_AMP_DRIVE: return P_AMP_DRIVE;
    case KSP_EP_AMP_GAIN: return P_AMP_GAIN;
    case KSP_EP_AMP_MASTER: return P_AMP_MASTER;
    case KSP_EP_AMP_MIX: return P_AMP_MIX;
    case KSP_EP_AMP_MONO: return P_AMP_MONO;
    case KSP_EP_AMP_NOISE: return P_AMP_NOISE;
    case KSP_EP_AMP_NOISECOLOR: return P_AMP_NOISECOLOR;
    case KSP_EP_AMP_TREMDEPTH: return P_AMP_TREMDEPTH;
    case KSP_EP_AMP_TREMSPEED: return P_AMP_TREMSPEED;
    case KSP_EP_AMP_CAB_SIZE: return P_AMP_CAB_SIZE;
    case KSP_EP_AMP_CAB_AIR: return P_AMP_CAB_AIR;
    case KSP_EP_AMP_TONE: return P_AMP_TONE;
    case KSP_EP_AMP_FILTER: return P_AMP_FILTER;
    case KSP_EP_AMP_SHAPE: return P_AMP_SHAPE;
    case KSP_EP_AMP_SHAPE_TYPE: return P_AMP_SHAPE_TYPE;
    case KSP_EP_TR_ATTACK: return P_TR_ATTACK;
    case KSP_EP_TR_SUSTAIN: return P_TR_SUSTAIN;
    case KSP_EP_TR_INPUT: return P_TR_INPUT;
    case KSP_EP_TR_SMOOTH: return P_TR_SMOOTH;
    default: return -1;
  }
}
void kspfx_set_param(KspFx *fx, int slot, int par, double value) {
  KFxSlot *s;
  int pi;
  if (!fx || slot < 0 || slot >= 8) return;
  if (value != value) return;
  s = &fx->s[slot];
  pi = kspfx_par_index(par);
  if (pi >= 0) s->p[pi] = value;
}
double kspfx_get_param(const KspFx *fx, int slot, int par) {
  int pi;
  if (!fx || slot < 0 || slot >= 8) return 0.0;
  pi = kspfx_par_index(par);
  return pi >= 0 ? fx->s[slot].p[pi] : 0.0;
}
int kspfx_bypass(const KspFx *fx, int slot) {
  return fx && slot >= 0 && slot < 8 ? fx->s[slot].bypass : 0;
}

/* ---- convolution impulse responses (IRC slots loaded with load_ir_sample) ---- */

static void ir_fft(KfxC *a, int n, int inv) {
  int i, j, len;
  for (i = 1, j = 0; i < n; i++) {
    int bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) { KfxC t = a[i]; a[i] = a[j]; a[j] = t; }
  }
  for (len = 2; len <= n; len <<= 1) {
    double ang = 2.0 * KFX_PI / (double)len * (inv ? 1.0 : -1.0);
    double wr = cos(ang), wi = sin(ang);
    for (i = 0; i < n; i += len) {
      double cr = 1.0, ci = 0.0;
      for (j = 0; j < len / 2; j++) {
        KfxC u = a[i + j], v = a[i + j + len / 2];
        float vr = (float)(v.re * cr - v.im * ci), vi = (float)(v.re * ci + v.im * cr);
        double nr;
        a[i + j].re = u.re + vr; a[i + j].im = u.im + vi;
        a[i + j + len / 2].re = u.re - vr; a[i + j + len / 2].im = u.im - vi;
        nr = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = nr;
      }
    }
  }
  if (inv) for (i = 0; i < n; i++) { a[i].re /= (float)n; a[i].im /= (float)n; }
}
int kspfx_set_ir(KspFx *fx, int slot, const float *data, int chans, long frames, int src_rate) {
  KFxSlot *s;
  long outn, i;
  float *buf[2], norm;
  int ch, p, blk, n, parts;
  if (!fx || slot < 0 || slot >= 8 || !data || chans < 1 || frames < 1 || src_rate < 1) return 0;
  s = &fx->s[slot];
  outn = (long)floor((double)frames * fx->rate / (double)src_rate + 0.5);
  if (outn < 1) outn = 1;
  if ((double)outn > KFX_IR_MAX_SEC * fx->rate) outn = (long)(KFX_IR_MAX_SEC * fx->rate);
  buf[0] = buf[1] = NULL;
  for (ch = 0; ch < 2; ch++) {
    long base = (ch == 1 && chans >= 2) ? frames : 0;
    buf[ch] = (float *)malloc((size_t)outn * sizeof(float));
    if (!buf[ch]) { free(buf[0]); free(buf[1]); return 0; }
    for (i = 0; i < outn; i++) {
      double t = (double)i * (double)src_rate / fx->rate;
      long i0 = (long)floor(t);
      double f = t - (double)i0;
      float a, b;
      if (i0 >= frames - 1) { i0 = frames - 1; f = 0.0; }
      a = data[base + i0];
      b = data[base + (i0 + 1 < frames ? i0 + 1 : i0)];
      buf[ch][i] = (float)(a + (b - a) * f);
    }
  }
  {
    double energy = 0.0;
    long q;
    for (q = 0; q < outn * 2; q++) {
      double v = buf[q / outn][q % outn];
      energy += v * v;
    }
    norm = energy > 1e-20 ? (float)sqrt(2.0 / energy) : 1.0f;
  }
  slot_ir_free(s);
  s->ir_len = (int)outn;
  s->ir_norm = norm;
  if (outn <= KFX_IR_DIRECT_MAX) {
    s->ir_direct = 1;
    for (ch = 0; ch < 2; ch++) {
      s->ir_taps[ch] = buf[ch]; buf[ch] = NULL;
      s->ir_ring[ch] = (float *)calloc((size_t)outn, sizeof(float));
      if (!s->ir_ring[ch]) { free(buf[0]); free(buf[1]); slot_ir_free(s); return 0; }
    }
    s->ir_rpos = 0;
    return 1;
  }
  blk = KFX_IR_BLK; n = KFX_IR_N; parts = (int)((outn + blk - 1) / blk);
  s->ir_direct = 0; s->ir_blk = blk; s->ir_n = n; s->ir_parts = parts;
  s->ir_work = (KfxC *)calloc((size_t)n, sizeof(KfxC));
  s->ir_acc = (KfxC *)calloc((size_t)n, sizeof(KfxC));
  if (!s->ir_work || !s->ir_acc) { free(buf[0]); free(buf[1]); slot_ir_free(s); return 0; }
  for (ch = 0; ch < 2; ch++) {
    s->ir_spec[ch] = (KfxC *)calloc((size_t)parts * (size_t)n, sizeof(KfxC));
    s->ir_hist[ch] = (KfxC *)calloc((size_t)parts * (size_t)n, sizeof(KfxC));
    s->ir_in[ch] = (float *)calloc((size_t)blk, sizeof(float));
    s->ir_out[ch] = (float *)calloc((size_t)blk, sizeof(float));
    s->ir_over[ch] = (float *)calloc((size_t)blk, sizeof(float));
    if (!s->ir_spec[ch] || !s->ir_hist[ch] || !s->ir_in[ch] || !s->ir_out[ch] || !s->ir_over[ch]) {
      free(buf[0]); free(buf[1]); slot_ir_free(s); return 0;
    }
  }
  for (ch = 0; ch < 2; ch++) for (p = 0; p < parts; p++) {
    int k;
    memset(s->ir_work, 0, sizeof(KfxC) * (size_t)n);
    for (k = 0; k < blk; k++) {
      long idx = (long)p * blk + k;
      if (idx < outn) s->ir_work[k].re = buf[ch][idx];
    }
    ir_fft(s->ir_work, n, 0);
    memcpy(&s->ir_spec[ch][(size_t)p * (size_t)n], s->ir_work, sizeof(KfxC) * (size_t)n);
  }
  free(buf[0]); free(buf[1]);
  slot_ir_clear(s);
  return 1;
}
static void ir_block_conv(KFxSlot *s) {
  int ch, p, i, cur = s->ir_blocks, B = s->ir_blk, N = s->ir_n, P = s->ir_parts;
  int lim = cur + 1 < P ? cur + 1 : P;
  for (ch = 0; ch < 2; ch++) {
    KfxC *h, *x;
    memset(s->ir_work, 0, sizeof(KfxC) * (size_t)N);
    for (i = 0; i < B; i++) s->ir_work[i].re = s->ir_in[ch][i];
    ir_fft(s->ir_work, N, 0);
    memcpy(&s->ir_hist[ch][(size_t)(cur % P) * (size_t)N], s->ir_work, sizeof(KfxC) * (size_t)N);
    memset(s->ir_acc, 0, sizeof(KfxC) * (size_t)N);
    for (p = 0; p < lim; p++) {
      x = &s->ir_hist[ch][(size_t)((cur - p + P) % P) * (size_t)N];
      h = &s->ir_spec[ch][(size_t)p * (size_t)N];
      for (i = 0; i < N; i++) {
        s->ir_acc[i].re += x[i].re * h[i].re - x[i].im * h[i].im;
        s->ir_acc[i].im += x[i].re * h[i].im + x[i].im * h[i].re;
      }
    }
    ir_fft(s->ir_acc, N, 1);
    for (i = 0; i < B; i++) {
      s->ir_out[ch][i] = s->ir_acc[i].re + s->ir_over[ch][i];
      s->ir_over[ch][i] = s->ir_acc[B + i].re;
    }
  }
  s->ir_blocks = cur + 1;
}
static void ir_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double dry = ksp_gain(s->p[P_DRY]), wet = ksp_gain(s->p[P_GAIN]) * ksp_gain(s->p[P_OUT_GAIN]);
  double ag = kclamp(s->p[P_IRC_AUTOGAIN] / 1000000.0, 0.0, 1.0);
  int preframes, i;
  if (ag > 0 && s->ir_norm > 0) wet *= pow((double)s->ir_norm, ag);
  if (!s->pre[0]) { if (!slot_alloc_reverb(s, rate)) return; }
  preframes = (int)(kclamp(s->p[P_IRC_PREDELAY] / 1000000.0, 0, 1) * KFX_PRE_MAX * rate + 0.5);
  if (preframes >= s->prelen) preframes = s->prelen - 1;
  if (preframes < 0) preframes = 0;
  for (i = 0; i < n; i++) {
    float inl = l[i], inr = r[i], dl = inl, dr = inr, wl = 0, wr = 0;
    if (preframes > 0) {
      int ri;
      s->pre[0][s->prei] = inl; s->pre[1][s->prei] = inr;
      ri = s->prei - preframes; if (ri < 0) ri += s->prelen;
      dl = s->pre[0][ri]; dr = s->pre[1][ri];
      if (++s->prei >= s->prelen) s->prei = 0;
    }
    if (s->ir_direct) {
      int pos = s->ir_rpos, len = s->ir_len, k;
      s->ir_ring[0][pos] = dl; s->ir_ring[1][pos] = dr;
      for (k = 0; k < len; k++) {
        int idx = pos - k; if (idx < 0) idx += len;
        wl += s->ir_ring[0][idx] * s->ir_taps[0][k];
        wr += s->ir_ring[1][idx] * s->ir_taps[1][k];
      }
      if (++s->ir_rpos >= len) s->ir_rpos = 0;
    } else {
      int B = s->ir_blk;
      if (s->ir_out_pos < B) {
        wl = s->ir_out[0][s->ir_out_pos]; wr = s->ir_out[1][s->ir_out_pos];
        s->ir_out_pos++;
      }
      s->ir_in[0][s->ir_in_pos] = dl; s->ir_in[1][s->ir_in_pos] = dr;
      if (++s->ir_in_pos >= B) {
        s->ir_in_pos = 0;
        ir_block_conv(s);
        s->ir_out_pos = 0;
      }
    }
    l[i] = (float)(inl * dry + wl * wet);
    r[i] = (float)(inr * dry + wr * wet);
  }
}

/* ---- filters ---- */

static int filter_kind(double sub) {
  int v = (int)(sub + 0.5);
  if (v == 10) return 5;   /* LP1 */
  if (v == 11) return 6;   /* HP1 */
  if (v == 13) return 2;   /* HP2 */
  if (v == 15) return 2;   /* HP4 (2-pole approximation) */
  if (v == 12 || v == 14) return 1;  /* LP2 / LP4 */
  if (v == 0) return 1;
  if (v == 17 || v == 18 || v == 19) return 4;  /* SV_BP1/2/4 */
  if (v == 20 || v == 21 || v == 22) return 3;  /* SV_BR1/2/4 */
  /* named Kontakt legacy values some scripts may use: 0..9 are LP/HP/BP/BR families */
  if (v == 2 || v == 3) return 4;    /* BP variants */
  if (v == 8 || v == 9) return 3;    /* notch */
  return 1;
}

static void filter_coeffs(KFxSlot *s, double rate) {
  double fc = 20.0 * pow(1000.0, kclamp(s->p[P_CUTOFF], 0, 1000000) / 1000000.0);
  double qdb = kclamp(s->p[P_RESONANCE], 0, 1000000) / 1000000.0 * 24.0;
  double peak = pow(10.0, qdb / 20.0), q;
  double hz, w, cw, sw, al, a0;
  s->f_kind = filter_kind(s->p[P_SUBTYPE]);
  q = sqrt((peak * peak + peak * sqrt(peak * peak > 1 ? peak * peak - 1 : 0)) / 2.0);
  q = kclamp(q, 0.5, 20.0);
  hz = kclamp(fc, 10.0, 0.45 * rate);
  w = 2.0 * KFX_PI * hz / rate;
  if (s->f_kind == 5 || s->f_kind == 6) {
    s->b0 = 1.0 - exp(-2.0 * KFX_PI * hz / rate);
    s->b1 = s->b2 = s->a1 = s->a2 = 0;
    return;
  }
  cw = cos(w); sw = sin(w); al = sw / (2.0 * q);
  switch (s->f_kind) {
    case 2: s->b0 = (1 + cw) / 2; s->b1 = -(1 + cw); s->b2 = (1 + cw) / 2; break;
    case 4: s->b0 = al; s->b1 = 0; s->b2 = -al; break;
    case 3: s->b0 = 1; s->b1 = -2 * cw; s->b2 = 1; break;
    default: s->b0 = (1 - cw) / 2; s->b1 = 1 - cw; s->b2 = (1 - cw) / 2; break;
  }
  a0 = 1 + al;
  s->b0 /= a0; s->b1 /= a0; s->b2 /= a0;
  s->a1 = -2 * cw / a0; s->a2 = (1 - al) / a0;
}

static void filter_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  int ch, i, wire = 0;
  double fc;
  filter_coeffs(s, rate);
  if (s->f_kind == 1) { /* lowpass at the top is a wire (filter gain still applies) */
    fc = 20.0 * pow(1000.0, kclamp(s->p[P_CUTOFF], 0, 1000000) / 1000000.0);
    if (fc >= 0.45 * rate - 1e-6 && s->p[P_RESONANCE] <= 0) wire = 1;
  }
  for (ch = 0; ch < 2 && !wire; ch++) {
    float *x = ch ? r : l;
    if (s->f_kind == 5 || s->f_kind == 6) {
      double y = s->y1[ch];
      if (s->f_kind == 5) {
        for (i = 0; i < n; i++) { y += s->b0 * (x[i] - y); x[i] = (float)y; }
      } else {
        for (i = 0; i < n; i++) { double in = x[i]; y += s->b0 * (in - y); x[i] = (float)(in - y); }
      }
      s->y1[ch] = fabs(y) < 1e-20 ? 0 : y;
    } else {
      double z1 = s->z1[ch], z2 = s->z2[ch];
      for (i = 0; i < n; i++) {
        double in = x[i], out = s->b0 * in + z1;
        z1 = s->b1 * in - s->a1 * out + z2;
        z2 = s->b2 * in - s->a2 * out;
        x[i] = (float)out;
      }
      s->z1[ch] = fabs(z1) < 1e-20 ? 0 : z1;
      s->z2[ch] = fabs(z2) < 1e-20 ? 0 : z2;
    }
  }
  /* Filter gain is a dB trim around the neutral 500,000 value. */
  {
    double gdb = (kclamp(s->p[P_FILTER_GAIN], 0.0, 1000000.0) - 500000.0) / 500000.0 * 24.0;
    if (fabs(gdb) > 1e-9) {
      float fg = (float)pow(10.0, gdb / 20.0);
      int i;
      for (i = 0; i < n; i++) { l[i] *= fg; r[i] *= fg; }
    }
  }
}

/* ---- stereo width ---- */

static void stereo_run(KFxSlot *s, float *l, float *r, int n) {
  double w = (kclamp(s->p[P_STEREO], 0, 1000000) - 500000.0) / 500000.0;  /* -1 mono .. +1 wide */
  double side = kclamp(1.0 + w, 0.0, 2.0);
  int i;
  for (i = 0; i < n; i++) {
    double m = (l[i] + r[i]) * 0.5, sd = (l[i] - r[i]) * 0.5 * side;
    l[i] = (float)(m + sd); r[i] = (float)(m - sd);
  }
}

/* ---- delay ---- */

static double delay_seconds(const KFxSlot *s, int legacy, double bpm, double rate) {
  double unit = s->p[legacy ? P_DL_TIME_UNIT : P_RDL_TIME_UNIT];
  double val = s->p[legacy ? P_DL_TIME : P_RDL_TIME];
  double beats = 0;
  if (fabs(unit - KSP_SYNC_ABS) < 0.5) {
    double sec = kclamp(val / 1000000.0 * 1.0, 0.001, KFX_DELAY_MAX - 0.01);
    return sec;
  }
  switch ((int)(unit + 0.5)) {
    case KSP_SYNC_WHOLE: beats = 4; break;
    case KSP_SYNC_WHOLE_TRIPLET: beats = 4 * 2.0 / 3.0; break;
    case KSP_SYNC_WHOLE_DOTTED: beats = 6; break;
    case KSP_SYNC_HALF: beats = 2; break;
    case KSP_SYNC_HALF_TRIPLET: beats = 4.0 / 3.0; break;
    case KSP_SYNC_HALF_DOTTED: beats = 3; break;
    case KSP_SYNC_QUARTER: beats = 1; break;
    case KSP_SYNC_QUARTER_TRIPLET: beats = 2.0 / 3.0; break;
    case KSP_SYNC_QUARTER_DOTTED: beats = 1.5; break;
    case KSP_SYNC_8TH: beats = 0.5; break;
    case KSP_SYNC_8TH_TRIPLET: beats = 1.0 / 3.0; break;
    case KSP_SYNC_8TH_DOTTED: beats = 0.75; break;
    case KSP_SYNC_16TH: beats = 0.25; break;
    case KSP_SYNC_16TH_TRIPLET: beats = 1.0 / 6.0; break;
    case KSP_SYNC_16TH_DOTTED: beats = 0.375; break;
    case KSP_SYNC_32ND: beats = 0.125; break;
    case KSP_SYNC_32ND_TRIPLET: beats = 1.0 / 12.0; break;
    case KSP_SYNC_32ND_DOTTED: beats = 0.1875; break;
    case KSP_SYNC_64TH: beats = 0.0625; break;
    case KSP_SYNC_64TH_TRIPLET: beats = 1.0 / 24.0; break;
    case KSP_SYNC_64TH_DOTTED: beats = 0.09375; break;
    default: beats = 0.5; break;
  }
  if (bpm < 20) bpm = 20; if (bpm > 999) bpm = 999;
  {
    double sec = beats * 60.0 / bpm;
    return kclamp(sec, 0.001, KFX_DELAY_MAX - 0.01);
  }
}

static float delay_tap(const KFxSlot *s, int ch, double d) {
  int len = s->dlen;
  double p = (double)s->dw - d;
  int i0; float fr, a, b;
  while (p < 0) p += len;
  while (p >= len) p -= len;
  i0 = (int)p; fr = (float)(p - i0);
  if (i0 >= len) i0 = 0;
  a = s->dl[ch][i0]; b = s->dl[ch][i0 + 1 < len ? i0 + 1 : 0];
  return a + (b - a) * fr;
}

static double lfo_rate_hz(double unit, double speed, double bpm, double rate) {
  double beats = 0, s = kclamp(speed, 0.0, 1.0), hz;
  (void)rate;
  if (fabs(unit - KSP_SYNC_ABS) < 0.5) return 0.05 + s * 4.95;
  switch ((int)(unit + 0.5)) {
    case KSP_SYNC_WHOLE: beats = 4; break;
    case KSP_SYNC_WHOLE_TRIPLET: beats = 4 * 2.0 / 3.0; break;
    case KSP_SYNC_WHOLE_DOTTED: beats = 6; break;
    case KSP_SYNC_HALF: beats = 2; break;
    case KSP_SYNC_HALF_TRIPLET: beats = 4.0 / 3.0; break;
    case KSP_SYNC_HALF_DOTTED: beats = 3; break;
    case KSP_SYNC_QUARTER: beats = 1; break;
    case KSP_SYNC_QUARTER_TRIPLET: beats = 2.0 / 3.0; break;
    case KSP_SYNC_QUARTER_DOTTED: beats = 1.5; break;
    case KSP_SYNC_8TH: beats = 0.5; break;
    case KSP_SYNC_8TH_TRIPLET: beats = 1.0 / 3.0; break;
    case KSP_SYNC_8TH_DOTTED: beats = 0.75; break;
    case KSP_SYNC_16TH: beats = 0.25; break;
    case KSP_SYNC_16TH_TRIPLET: beats = 1.0 / 6.0; break;
    case KSP_SYNC_16TH_DOTTED: beats = 0.375; break;
    case KSP_SYNC_32ND: beats = 0.125; break;
    case KSP_SYNC_32ND_TRIPLET: beats = 1.0 / 12.0; break;
    case KSP_SYNC_32ND_DOTTED: beats = 0.1875; break;
    case KSP_SYNC_64TH: beats = 0.0625; break;
    case KSP_SYNC_64TH_TRIPLET: beats = 1.0 / 24.0; break;
    case KSP_SYNC_64TH_DOTTED: beats = 0.09375; break;
    default: beats = 0.5; break;
  }
  if (bpm < 20) bpm = 20; if (bpm > 999) bpm = 999;
  hz = bpm / (beats * 60.0);
  return kclamp(hz, 0.02, 20.0);
}
static float kfx_ap1(float x, float *z, double a) {
  float y = (float)(-a * x + *z);
  *z = kflush((float)(x + a * y));
  return y;
}
static void delay_run(KFxSlot *s, float *l, float *r, int n, double bpm, double rate, int legacy) {
  double tsec = delay_seconds(s, legacy, bpm, rate);
  double fb = kclamp(s->p[legacy ? P_DL_FEEDBACK : P_RDL_FEEDBACK] / 1000000.0, 0, 0.98) * 0.98;
  double lowv = kclamp(s->p[legacy ? P_DL_DAMPING : P_RDL_LOWCUT] / 1000000.0, 0, 1);
  double highv = legacy ? 1.0 - kclamp(s->p[P_DL_DAMPING] / 1000000.0, 0, 1)
                        : kclamp(s->p[P_RDL_HIGHCUT] / 1000000.0, 0, 1);
  double lc_hz, hc_hz, lpk, hpk, dry, wet, depth, rate_hz, sat, tone;
  int stereo = 1, ping = 0, i, ch, rtype = 0;
  double d0, d1, mod_s, w_width, w_pan, ap_a1 = 0, ap_a2 = 0;
  if (!s->dl[0]) { if (!slot_alloc_delay(s, rate)) return; }
  if (!legacy) {
    rtype = (int)(s->p[P_RDL_TYPE] + 0.5);
    if (rtype < 0) rtype = 0; else if (rtype > 4) rtype = 4;
  }
  lc_hz = legacy ? 20.0 : (20.0 + lowv * 800.0);
  hc_hz = legacy ? 800.0 + highv * 19200.0 : (800.0 + highv * 19200.0);
  tone = 1.0;
  {
    double age = kclamp(s->p[P_RDL_TAPEAGE] / 1000000.0, 0, 1);
    if (rtype == 1) tone = 0.72 - age * 0.24;             /* tape warms/darkens repeats */
    else if (rtype == 2) tone = 0.50 - age * 0.22;         /* vintage rolls off more */
    else if (rtype == 4) tone = 0.62 - age * 0.12;         /* analogue BBD */
  }
  hc_hz *= tone;
  lc_hz = kclamp(lc_hz, 10.0, 0.45 * rate);
  hc_hz = kclamp(hc_hz, lc_hz + 10.0, 0.45 * rate);
  lpk = 1.0 - exp(-2.0 * KFX_PI * lc_hz / rate);          /* one-pole high-pass coefficient */
  hpk = 1.0 - exp(-2.0 * KFX_PI * hc_hz / rate);          /* one-pole low-pass coefficient */
  dry = ksp_gain(s->p[P_DRY]);
  wet = ksp_gain(s->p[P_GAIN]) * ksp_gain(s->p[P_OUT_GAIN]);
  depth = kclamp(s->p[P_RDL_DEPTH] / 1000000.0, 0, 1);
  rate_hz = 0.05 + kclamp(s->p[P_RDL_RATE] / 1000000.0, 0, 1) * 8.0;
  rate_hz *= 0.6 + kclamp(s->p[P_RDL_FEEL] / 1000000.0, 0, 1) * 0.8;
  sat = kclamp(s->p[P_RDL_SATURATION] / 1000000.0, 0, 1);
  if (!legacy) { stereo = s->p[P_RDL_STEREO] > 0.5; ping = s->p[P_RDL_PINGPONG] > 0.5; }
  if (rtype == 1) sat = fmax(sat, 0.22 + kclamp(s->p[P_RDL_TAPEAGE] / 1000000.0, 0, 1) * 0.30);
  else if (rtype == 2) sat = fmax(sat, 0.34 + kclamp(s->p[P_RDL_TAPEAGE] / 1000000.0, 0, 1) * 0.32);
  else if (rtype == 4) sat = fmax(sat, 0.14 + kclamp(s->p[P_RDL_BBDTYPE] / 1000000.0, 0, 1) * 0.16);
  if (rtype == 1 || rtype == 2 || rtype == 4) sat = kclamp(sat * (0.8 + s->p[P_RDL_ACCENT] / 1000000.0 * 0.4), 0, 1);
  mod_s = depth * 0.005;
  if (rtype == 1) mod_s += 0.0012 + kclamp(s->p[P_RDL_FLUTTER] / 1000000.0, 0, 1) * 0.0025;
  else if (rtype == 2) mod_s += 0.0007;
  else if (rtype == 4) mod_s += 0.0016;
  if (!legacy) mod_s += kclamp(s->p[P_RDL_MOD] / 1000000.0, 0, 1) * 0.004;
  w_width = legacy ? 1.0 : kclamp(s->p[P_RDL_WIDTH] / 500000.0, 0.0, 2.0);
  w_pan = legacy ? 0.0 : kclamp((s->p[P_RDL_PAN] - 500000.0) / 500000.0, -1.0, 1.0);
  d0 = kclamp(tsec * rate, 1.0, (double)s->dlen - 2.0);
  d1 = stereo ? kclamp(d0 * 1.02 + 3.0, 1.0, (double)s->dlen - 2.0) : d0;
  if (!legacy) {
    double lr = kclamp(s->p[P_RDL_LR_OFFSET] / 1000000.0, 0, 1) * 0.05 * rate;
    d1 = kclamp(d1 + lr, 1.0, (double)s->dlen - 2.0);
  }
  if (rtype == 3) {
    double hz1 = 700.0, hz2 = 2400.0, t1, t2;
    hz1 = kclamp(hz1, 20.0, 0.4 * rate); hz2 = kclamp(hz2, 20.0, 0.4 * rate);
    t1 = tan(KFX_PI * hz1 / rate); t2 = tan(KFX_PI * hz2 / rate);
    ap_a1 = (t1 - 1.0) / (t1 + 1.0); ap_a2 = (t2 - 1.0) / (t2 + 1.0);
  }
  for (i = 0; i < n; i++) {
    float in[2]; double rd[2], lf[2];
    double noise_l = 0, noise_r = 0;
    if (!s->running) { slot_clear_state(s); s->running = 1; }
    s->lfo_phase += rate_hz / rate;
    if (s->lfo_phase >= 1.0) s->lfo_phase -= 1.0;
    lf[0] = sin(2.0 * KFX_PI * s->lfo_phase) * mod_s * rate;
    lf[1] = sin(2.0 * KFX_PI * (s->lfo_phase + ((rtype == 1 || rtype == 2 || rtype == 4) ? 0.37 : 0.0))) *
            mod_s * rate;
    rd[0] = delay_tap(s, 0, d0 + lf[0]);
    rd[1] = delay_tap(s, 1, d1 + lf[1]);
    in[0] = l[i]; in[1] = r[i];
    if (rtype == 3) {
      int q;
      for (q = 0; q < 2; q++) {
        float d = (float)rd[q];
        d = kfx_ap1(d, &s->dl_ap_out[q][0], ap_a1);
        d = kfx_ap1(d, &s->dl_ap_out[q][1], ap_a2);
        rd[q] = d;
      }
    }
    {
      double m = (rd[0] + rd[1]) * 0.5, sd = (rd[0] - rd[1]) * 0.5 * w_width;
      double ol = m + sd, orr = m - sd;
      if (w_pan > 0) ol *= 1.0 - w_pan; else if (w_pan < 0) orr *= 1.0 + w_pan;
      l[i] = (float)(in[0] * dry + ol * wet);
      r[i] = (float)(in[1] * dry + orr * wet);
      rd[0] = ol; rd[1] = orr;
    }
    if (!legacy && s->p[P_RDL_NOISE] > 0) {
      double amp = kclamp(s->p[P_RDL_NOISE] / 1000000.0, 0, 1) * 0.015;
      s->dl_rng = s->dl_rng * 1664525u + 1013904223u;
      noise_l = ((double)(s->dl_rng >> 8) / 8388608.0 - 1.0) * amp;
      s->dl_rng = s->dl_rng * 1664525u + 1013904223u;
      noise_r = ((double)(s->dl_rng >> 8) / 8388608.0 - 1.0) * amp;
    }
    for (ch = 0; ch < 2; ch++) {
      double fb_in = rd[ch];
      float x;
      if (sat > 0) {
        double g = 1.0 + sat * 4.0;
        fb_in = tanh(fb_in * g) / g;
      }
      /* high-pass then low-pass in the feedback path */
      s->fb_hp[ch] = kflush((float)(s->fb_hp[ch] + lpk * (fb_in - s->fb_hp[ch])));
      fb_in = fb_in - s->fb_hp[ch];
      s->fb_lp[ch] = kflush((float)(s->fb_lp[ch] + hpk * (fb_in - s->fb_lp[ch])));
      if (rtype == 3) {
        float d = s->fb_lp[ch];
        d = kfx_ap1(d, &s->dl_ap[ch][0], ap_a1);
        d = kfx_ap1(d, &s->dl_ap[ch][1], ap_a2);
        s->fb_lp[ch] = kflush(d);
      }
      {
        double inf = in[ch];
        s->dl_in_hp[ch] = kflush((float)(s->dl_in_hp[ch] + lpk * (inf - s->dl_in_hp[ch])));
        inf -= s->dl_in_hp[ch];
        s->dl_in_lp[ch] = kflush((float)(s->dl_in_lp[ch] + hpk * (inf - s->dl_in_lp[ch])));
        inf = s->dl_in_lp[ch];
        x = (float)(inf + (ping ? s->fb_lp[1 - ch] : s->fb_lp[ch]) * fb + (ch ? noise_r : noise_l));
      }
      s->dl[ch][s->dw] = kflush(x);
    }
    if (++s->dw >= s->dlen) s->dw = 0;
  }
}

/* ---- reverb ---- */

static float reverb_side(KFxSlot *s, int side, float in) {
  float sum = 0; int k;
  for (k = 0; k < KFX_NCOMB; k++) {
    KfxComb *c = &s->comb[side][k];
    int len = c->n, ridx;
    float out;
    if (s->rev_size_mul != 1.0f && c->base > 0) {
      len = (int)(c->base * s->rev_size_mul + 0.5);
      if (len < 8) len = 8;
      if (len > c->cap) len = c->cap;
    }
    if (c->i >= len) c->i %= len;
    ridx = c->i;
    if (s->rev_mod_depth > 0.0f) {
      double ph = s->rev_phase + k * 0.73 + (side ? 1.17 : 0.0);
      ridx -= (int)(sin(ph) * s->rev_mod_depth + (sin(ph) >= 0 ? 0.5 : -0.5));
      while (ridx < 0) ridx += len;
      while (ridx >= len) ridx -= len;
    }
    out = c->b[ridx];
    c->last = kflush(out * (1.0f - s->rev_damp) + c->last * s->rev_damp);
    c->b[c->i] = kflush(in + c->last * s->rev_fb);
    if (++c->i >= len) c->i = 0;
    sum += out;
  }
  for (k = 0; k < KFX_NAP; k++) {
    KfxAp *a = &s->ap[side][k];
    float b = a->b[a->i], out = b - sum;
    a->b[a->i] = kflush(sum + b * s->rev_diff);
    if (++a->i >= a->n) a->i = 0;
    sum = out;
  }
  return sum;
}

/* mode: 0 = Reverb2 / plate, 1 = legacy Reverb, 2 = algorithmic IRC (convolution when an IR is loaded) */
static void reverb_run(KFxSlot *s, float *l, float *r, int n, double rate, int mode) {
  static const double er_frac[6] = { 0.07, 0.15, 0.27, 0.41, 0.58, 0.79 };
  static const float er_gl[6] = { 0.62f, -0.42f, 0.36f, 0.27f, -0.20f, 0.13f };
  static const float er_gr[6] = { -0.48f, 0.55f, 0.31f, -0.25f, 0.18f, -0.10f };
  double room, damp, predelay_s, lp_hz, hp_hz, dry, wet;
  double er_lp_hz = 20000.0, er_hp_hz = 20.0, er_window_s = 0.0;
  double er_gain = 0.0, lr_gain = 1.0, wet_scale = 1.0, width = 1.0;
  double rev_len_mul = 1.0, diff = 0.5, mod_depth = 0.0;
  float lpk, hpk, er_lpk = 0, er_hpk = 0;
  int i, preframes, er_frames = 0, reverse = 0, irc = mode == 2;
  if (irc && s->ir_len > 0) { ir_run(s, l, r, n, rate); return; }
  if (!s->comb[0][0].b) { if (!slot_alloc_reverb(s, rate)) return; }
  if (irc) {
    double ler = kclamp(s->p[P_IRC_LEN_ER] / 1000000.0, 0, 1);
    double llr = kclamp(s->p[P_IRC_LEN_LR] / 1000000.0, 0, 1);
    double lper = kclamp(s->p[P_IRC_LP_ER] / 1000000.0, 0, 1);
    double lplr = kclamp(s->p[P_IRC_LP_LR] / 1000000.0, 0, 1);
    double hper = kclamp(s->p[P_IRC_HP_ER] / 1000000.0, 0, 1);
    double hplr = kclamp(s->p[P_IRC_HP_LR] / 1000000.0, 0, 1);
    double bound = kclamp(s->p[P_IRC_BOUNDARY] / 1000000.0, 0, 1);
    room = kclamp(0.25 + 0.75 * llr, 0, 1);
    damp = 0.2;
    predelay_s = kclamp(s->p[P_IRC_PREDELAY] / 1000000.0, 0, 1) * KFX_PRE_MAX;
    lp_hz = 200.0 * pow(100.0, lplr);
    hp_hz = 20.0 + hplr * 1980.0;
    er_lp_hz = 500.0 * pow(40.0, lper);
    er_hp_hz = 20.0 + hper * 1980.0;
    er_window_s = 0.018 + ler * 0.10;
    er_gain = 1.10 - 0.80 * bound;
    lr_gain = 0.55 + 0.70 * bound;
    wet_scale = 0.5 + kclamp(s->p[P_IRC_AUTOGAIN] / 1000000.0, 0, 1);
    reverse = s->p[P_IRC_REVERSE] > 0.5;
    rev_len_mul = 0.72 + 0.56 * llr;
    diff = 0.45; mod_depth = 0.0; width = 1.0;
  } else if (mode == 1) {
    double rr = kclamp(s->p[P_RV2_SIZE] / 1000000.0, 0, 1);
    double tt = kclamp(s->p[P_RV2_TIME] / 1000000.0, 0, 1);
    double colour = kclamp(s->p[P_RV_COLOUR] / 1000000.0, 0, 1);
    room = kclamp(rr * 0.65 + tt * 0.35, 0, 1);
    damp = kclamp(s->p[P_RV2_DAMPING] / 1000000.0, 0, 1) * 0.8;
    predelay_s = kclamp(s->p[P_RV2_PREDELAY] / 1000000.0, 0, 1) * KFX_PRE_MAX;
    lp_hz = 200.0 * pow(100.0, kclamp(s->p[P_RV2_HIGHCUT] / 1000000.0, 0, 1)) * pow(0.18, colour);
    hp_hz = 20.0 + kclamp(s->p[P_RV2_LOWSHELF] / 1000000.0, 0, 1) * 1980.0;
    rev_len_mul = 0.55 + 0.9 * rr;
    width = kclamp(s->p[P_RV_STEREO] / 500000.0, 0, 2);
    diff = 0.5; mod_depth = 0.0;
  } else {
    double tt = kclamp(s->p[P_RV2_TIME] / 1000000.0, 0, 1);
    double sz = kclamp(s->p[P_RV2_SIZE] / 1000000.0, 0, 1);
    int rvtype = (int)(s->p[P_RV2_TYPE] + 0.5);
    if (rvtype < 0) rvtype = 0;
    room = kclamp(tt * (rvtype == 1 ? 1.05 : 0.90), 0, 1);
    damp = kclamp(s->p[P_RV2_DAMPING] / 1000000.0, 0, 1) * 0.8 + (rvtype == 1 ? 0.04 : 0.0);
    predelay_s = kclamp(s->p[P_RV2_PREDELAY] / 1000000.0, 0, 1) * KFX_PRE_MAX * (rvtype == 1 ? 1.15 : 0.9);
    lp_hz = 200.0 * pow(100.0, kclamp(s->p[P_RV2_HIGHCUT] / 1000000.0, 0, 1)) *
            (rvtype == 1 ? 0.78 : 1.08);
    hp_hz = 20.0 + kclamp(s->p[P_RV2_LOWSHELF] / 1000000.0, 0, 1) * 1980.0;
    rev_len_mul = 0.5 + sz;
    diff = kclamp(0.5 + (kclamp(s->p[P_RV2_DIFF] / 1000000.0, 0, 1) - 0.5) * 0.7, 0.1, 0.9);
    mod_depth = kclamp(s->p[P_RV2_MOD] / 1000000.0, 0, 1) * 3.5;
    width = kclamp(s->p[P_RV2_STEREO] / 500000.0, 0, 2);
  }
  lp_hz = kclamp(lp_hz, 200.0, 0.45 * rate);
  hp_hz = kclamp(hp_hz, 10.0, 0.45 * rate);
  lpk = (float)(1.0 - exp(-2.0 * KFX_PI * hp_hz / rate));
  hpk = (float)(1.0 - exp(-2.0 * KFX_PI * lp_hz / rate));
  if (irc) {
    er_lp_hz = kclamp(er_lp_hz, 300.0, 0.45 * rate);
    er_hp_hz = kclamp(er_hp_hz, 10.0, 0.45 * rate);
    er_lpk = (float)(1.0 - exp(-2.0 * KFX_PI * er_hp_hz / rate));
    er_hpk = (float)(1.0 - exp(-2.0 * KFX_PI * er_lp_hz / rate));
  }
  dry = ksp_gain(s->p[P_DRY]);
  wet = ksp_gain(s->p[P_GAIN]) * ksp_gain(s->p[P_OUT_GAIN]);
  if (!s->running) { slot_clear_state(s); s->running = 1; }
  s->rev_fb = (float)(0.7 + 0.28 * room);
  s->rev_damp = (float)damp;
  s->rev_diff = (float)diff;
  s->rev_mod_depth = (float)mod_depth;
  s->rev_size_mul = (float)rev_len_mul;
  preframes = (int)(predelay_s * rate + 0.5);
  if (preframes >= s->prelen) preframes = s->prelen - 1;
  if (preframes < 0) preframes = 0;
  if (irc) {
    int maxer = s->prelen - preframes - 3;
    if (maxer < 8) maxer = 8;
    er_frames = (int)(er_window_s * rate + 0.5);
    if (er_frames > maxer) er_frames = maxer;
    if (er_frames < 4) er_frames = 4;
  }
  for (i = 0; i < n; i++) {
    float inl = l[i], inr = r[i], sum, ol, orr;
    double wl, wr, late_l, late_r, erl = 0.0, err = 0.0;
    int w = s->prei, ri;
    /* write the input ring continuously: it provides pre-delay, early reflections and reverse input */
    s->pre[0][w] = inl; s->pre[1][w] = inr;
    ri = w - preframes; if (ri < 0) ri += s->prelen;
    late_l = s->pre[0][ri]; late_r = s->pre[1][ri];
    if (irc && reverse) {
      int seg = s->prelen / 2, age;
      if (seg < 2) seg = 2;
      age = 2 * s->rev_rphase + 1 + preframes;
      if (age >= s->prelen) age %= s->prelen;
      ri = w - age; if (ri < 0) ri += s->prelen;
      late_l = s->pre[0][ri]; late_r = s->pre[1][ri];
      if (++s->rev_rphase >= seg) s->rev_rphase = 0;
    }
    if (irc) {
      int j;
      for (j = 0; j < 6; j++) {
        int del = preframes + (int)(er_frac[j] * (double)er_frames + 0.5);
        int idx;
        if (del >= s->prelen) del = s->prelen - 1;
        idx = w - del; if (idx < 0) idx += s->prelen;
        erl += (double)s->pre[0][idx] * er_gl[j];
        err += (double)s->pre[1][idx] * er_gr[j];
      }
      s->rev_er_lp[0] = kflush((float)(s->rev_er_lp[0] + er_hpk * (erl - s->rev_er_lp[0])));
      s->rev_er_hp[0] = kflush((float)(s->rev_er_hp[0] + er_lpk * (s->rev_er_lp[0] - s->rev_er_hp[0])));
      s->rev_er_lp[1] = kflush((float)(s->rev_er_lp[1] + er_hpk * (err - s->rev_er_lp[1])));
      s->rev_er_hp[1] = kflush((float)(s->rev_er_hp[1] + er_lpk * (s->rev_er_lp[1] - s->rev_er_hp[1])));
      erl = s->rev_er_lp[0] - s->rev_er_hp[0];
      err = s->rev_er_lp[1] - s->rev_er_hp[1];
    }
    if (++s->prei >= s->prelen) s->prei = 0;
    s->rev_phase += 2.0 * KFX_PI * 0.45 / rate;
    if (s->rev_phase >= 2.0 * KFX_PI) s->rev_phase -= 2.0 * KFX_PI;
    sum = (float)((late_l + late_r) * 0.015);
    wl = reverb_side(s, 0, sum);
    wr = reverb_side(s, 1, sum);
    /* low/high pass on the late wet signal */
    s->rev_lp[0] = kflush((float)(s->rev_lp[0] + hpk * (wl - s->rev_lp[0])));
    s->rev_hp[0] = kflush((float)(s->rev_hp[0] + lpk * (s->rev_lp[0] - s->rev_hp[0])));
    ol = (float)(s->rev_lp[0] - s->rev_hp[0]);
    s->rev_lp[1] = kflush((float)(s->rev_lp[1] + hpk * (wr - s->rev_lp[1])));
    s->rev_hp[1] = kflush((float)(s->rev_hp[1] + lpk * (s->rev_lp[1] - s->rev_hp[1])));
    orr = (float)(s->rev_lp[1] - s->rev_hp[1]);
    if (irc) {
      wl = (double)erl * er_gain + (double)ol * lr_gain;
      wr = (double)err * er_gain + (double)orr * lr_gain;
      ol = (float)wl; orr = (float)wr;
    }
    if (width != 1.0) {
      double m = (ol + orr) * 0.5, sd = (ol - orr) * 0.5 * width;
      ol = (float)(m + sd); orr = (float)(m - sd);
    }
    ol = (float)(ol * wet_scale); orr = (float)(orr * wet_scale);
    l[i] = (float)(inl * dry + ol * wet);
    r[i] = (float)(inr * dry + orr * wet);
  }
}

/* ---- chorus / flanger / phaser / gainer ---- */

static void chorus_run(KFxSlot *s, float *l, float *r, int n, double bpm, double rate) {
  double dry = ksp_gain(s->p[P_DRY]), wet = ksp_gain(s->p[P_GAIN]) * ksp_gain(s->p[P_OUT_GAIN]);
  double depth = kclamp(s->p[P_CH_DEPTH] / 1000000.0, 0, 1);
  double speed = kclamp(s->p[P_CH_SPEED] / 1000000.0, 0, 1);
  double phase = kclamp(s->p[P_CH_PHASE] / 1000000.0, 0, 1);
  double mix = kclamp(s->p[P_CH_MIX] / 1000000.0, 0, 1);
  double fb = kclamp(s->p[P_CH_FEEDBACK] / 1000000.0, 0, 0.7) * 0.5;
  double delay_c = kclamp(s->p[P_CH_DELAY] / 1000000.0, 0, 1);
  double width = kclamp(s->p[P_CH_WIDTH] / 500000.0, 0, 2);
  double scatter = kclamp(s->p[P_CH_SCATTER] / 1000000.0, 0, 1);
  double mode = s->p[P_CH_MODE];
  double hz = lfo_rate_hz(s->p[P_CH_SPEED_UNIT], speed, bpm, rate);
  double base_ms = 4.0 + delay_c * 14.0;
  double depth_ms = 1.5 + depth * 6.5;
  int voices = 2 + (int)(kclamp(s->p[P_CH_VOICES] / 1000000.0, 0, 1) * 2.99);
  int i, ch, v;
  if (voices < 1) voices = 1; if (voices > 4) voices = 4;
  if (!s->dl[0]) { if (!slot_alloc_delay(s, rate)) return; }
  if (!s->running) { slot_clear_state(s); s->running = 1; }
  if (mode < 0.5) mode = 0.0; else mode = 1.0;
  for (i = 0; i < n; i++) {
    float in[2] = { l[i], r[i] }, out[2];
    double wl[2];
    s->lfo_phase += hz / rate;
    if (s->lfo_phase >= 1.0) s->lfo_phase -= 1.0;
    for (ch = 0; ch < 2; ch++) {
      double acc = 0.0;
      for (v = 0; v < voices; v++) {
        double po = (double)v * (0.29 + 0.11 * scatter) + (mode > 0.5 ? 0.17 : 0.0);
        double ph = s->lfo_phase + (ch ? phase : 0.0) + po;
        double lf = 0.5 + 0.5 * sin(2.0 * KFX_PI * ph);
        double d = (base_ms * (1.0 + 0.12 * v) + depth_ms * lf) * 0.001 * rate;
        if (d < 1.0) d = 1.0;
        if (d > (double)s->dlen - 2.0) d = (double)s->dlen - 2.0;
        acc += delay_tap(s, ch, d);
      }
      wl[ch] = acc / (double)voices;
    }
    {
      double m = (wl[0] + wl[1]) * 0.5, sd = (wl[0] - wl[1]) * 0.5 * width;
      wl[0] = m + sd; wl[1] = m - sd;
    }
    if (s->p[P_CH_INVERT] > 0.5) wl[1] = -wl[1];
    for (ch = 0; ch < 2; ch++) {
      double rd = wl[ch];
      out[ch] = (float)(in[ch] * dry + rd * wet * mix);
      s->dl[ch][s->dw] = kflush((float)(in[ch] + rd * fb));
    }
    if (++s->dw >= s->dlen) s->dw = 0;
    l[i] = out[0]; r[i] = out[1];
  }
}

static void flanger_run(KFxSlot *s, float *l, float *r, int n, double bpm, double rate) {
  double dry = ksp_gain(s->p[P_DRY]), wet = ksp_gain(s->p[P_GAIN]) * ksp_gain(s->p[P_OUT_GAIN]);
  double depth = kclamp(s->p[P_FL_DEPTH] / 1000000.0, 0, 1);
  double speed = kclamp(s->p[P_FL_SPEED] / 1000000.0, 0, 1);
  double phase = kclamp(s->p[P_FL_PHASE] / 1000000.0, 0, 1);
  double fb = kclamp(s->p[P_FL_FEEDBACK] / 1000000.0, 0, 0.95) * 0.95;
  double mix = kclamp(s->p[P_FL_MIX] / 1000000.0, 0, 1);
  double colour = kclamp(s->p[P_FL_COLOR] / 1000000.0, 0, 1);
  double damping = kclamp(s->p[P_FL_DAMPING] / 1000000.0, 0, 1);
  double tone_hz = 1800.0 + colour * 12200.0 - damping * 1000.0;
  double tone_c = 1.0 - exp(-2.0 * KFX_PI * kclamp(tone_hz, 200.0, 0.45 * rate) / rate);
  double hz = lfo_rate_hz(s->p[P_FL_SPEED_UNIT], speed, bpm, rate);
  int i, ch;
  if (!s->dl[0]) { if (!slot_alloc_delay(s, rate)) return; }
  if (!s->running) { slot_clear_state(s); s->running = 1; }
  for (i = 0; i < n; i++) {
    float in[2] = { l[i], r[i] }, out[2];
    s->lfo_phase += hz / rate;
    if (s->lfo_phase >= 1.0) s->lfo_phase -= 1.0;
    for (ch = 0; ch < 2; ch++) {
      double ph = s->lfo_phase + (ch ? phase : 0.0);
      double lf = 0.5 + 0.5 * sin(2.0 * KFX_PI * ph);
      double d = (0.0005 + depth * 0.0060 * lf) * rate;
      float rd;
      if (d < 1.0) d = 1.0;
      if (d > (double)s->dlen - 2.0) d = (double)s->dlen - 2.0;
      rd = delay_tap(s, ch, d);
      s->fl_tone[ch] = kflush((float)(s->fl_tone[ch] + tone_c * (rd - s->fl_tone[ch])));
      out[ch] = (float)(in[ch] * dry + rd * wet * mix);
      s->dl[ch][s->dw] = kflush(in[ch] + s->fl_tone[ch] * (float)fb);
    }
    if (++s->dw >= s->dlen) s->dw = 0;
    l[i] = out[0]; r[i] = out[1];
  }
}

static void phaser_run(KFxSlot *s, float *l, float *r, int n, double bpm, double rate) {
  double dry = ksp_gain(s->p[P_DRY]), wet = ksp_gain(s->p[P_GAIN]) * ksp_gain(s->p[P_OUT_GAIN]);
  double depth = kclamp(s->p[P_PH_DEPTH] / 1000000.0, 0, 1);
  double speed = kclamp(s->p[P_PH_SPEED] / 1000000.0, 0, 1);
  double phase = kclamp(s->p[P_PH_PHASE] / 1000000.0, 0, 1);
  double fb = kclamp(s->p[P_PH_FEEDBACK] / 1000000.0, 0, 0.95) * 0.9;
  double mix = kclamp(s->p[P_PH_MIX] / 1000000.0, 0, 1);
  double center = kclamp(s->p[P_PH_CENTER] / 1000000.0, 0, 1);
  double notches = kclamp(s->p[P_PH_NOTCHES] / 1000000.0, 0, 1);
  double spread = kclamp(s->p[P_PH_SPREAD] / 1000000.0, 0, 1);
  double center_hz = 180.0 * pow(10.0, center);
  double hz = lfo_rate_hz(s->p[P_PH_SPEED_UNIT], speed, bpm, rate);
  int i, ch, k;
  if (!s->running) { slot_clear_state(s); s->running = 1; }
  for (i = 0; i < n; i++) {
    float in[2] = { l[i], r[i] }, out[2];
    s->lfo_phase += hz / rate;
    if (s->lfo_phase >= 1.0) s->lfo_phase -= 1.0;
    for (ch = 0; ch < 2; ch++) {
      double ph = s->lfo_phase + (ch ? (phase * 0.5 + spread * 0.25) : 0.0);
      double lf = 0.5 + 0.5 * sin(2.0 * KFX_PI * ph);
      double octaves = (0.35 + depth * 2.5) * (0.6 + notches * 0.8);
      double hz_ap = center_hz * pow(2.0, (lf - 0.5) * octaves);
      double t = tan(KFX_PI * kclamp(hz_ap, 20.0, 0.4 * rate) / rate);
      double a = (t - 1.0) / (t + 1.0);
      double x = in[ch] + s->ph_fb[ch] * fb;
      double y = x;
      for (k = 0; k < 4; k++) {
        double z = s->ph_z[ch][k];
        double ny = -a * y + z;
        s->ph_z[ch][k] = (float)(y + a * ny);
        y = ny;
      }
      if (fabs(y) < 1e-18) y = 0;
      s->ph_fb[ch] = (float)y;
      out[ch] = (float)(in[ch] * dry + y * wet * mix);
    }
    l[i] = out[0]; r[i] = out[1];
  }
}

static void gainer_run(KFxSlot *s, float *l, float *r, int n) {
  double db = (kclamp(s->p[P_GN_GAIN], 0, 1000000) - 500000.0) / 500000.0 * 24.0;
  double g = pow(10.0, db / 20.0);
  int i;
  for (i = 0; i < n; i++) { l[i] = (float)(l[i] * g); r[i] = (float)(r[i] * g); }
}

static void inverter_run(KFxSlot *s, float *l, float *r, int n) {
  int inv = s->p[P_PHASE_INVERT] > 0.5, swap = s->p[P_LR_SWAP] > 0.5, i;
  for (i = 0; i < n; i++) {
    float a = l[i], b = r[i];
    if (swap) { float t = a; a = b; b = t; }
    if (inv) { a = -a; b = -b; }
    l[i] = a; r[i] = b;
  }
}

static void apply_out_gain(KFxSlot *s, float *l, float *r, int n) {
  double g = ksp_gain(s->p[P_OUT_GAIN]);
  int i;
  if (fabs(g - 1.0) < 1e-9) return;
  for (i = 0; i < n; i++) { l[i] = (float)(l[i] * g); r[i] = (float)(r[i] * g); }
}

/* ---- tape saturation and dynamics ---- */

static double eq_norm_db(double v, double range) {
  return (kclamp(v, 0.0, 1000000.0) - 500000.0) / 500000.0 * range;
}
static void tape_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double drive = pow(10.0, eq_norm_db(s->p[P_TP_GAIN], 18.0) / 20.0);
  double warm = kclamp(s->p[P_TP_WARMTH] / 1000000.0, 0.0, 1.0);
  double hf = kclamp(s->p[P_TP_HF] / 1000000.0, 0.0, 1.0);
  double quality = kclamp(s->p[P_TP_QUALITY] / 1000000.0, 0.0, 1.0);
  double hf_hz = (20000.0 - 17500.0 * hf) * (1.0 - warm * 0.35);
  double lp;
  double drive_eff = drive * (0.78 + quality * 0.44);
  double bias = warm * 0.12;
  double makeup = drive > 1.0 ? 1.0 / drive : 1.0;
  double low_amt = warm * 0.38 + quality * 0.08;
  int i;
  hf_hz = kclamp(hf_hz, 800.0, 0.45 * rate);
  lp = exp(-2.0 * KFX_PI * hf_hz / rate);
  for (i = 0; i < n; i++) {
    double a = l[i], b = r[i];
    double la, lb, sa, sb;
    s->tp_lp[0] = s->tp_lp[0] * lp + a * (1.0 - lp);
    s->tp_lp[1] = s->tp_lp[1] * lp + b * (1.0 - lp);
    la = s->tp_lp[0]; lb = s->tp_lp[1];
    sa = tanh(a * drive_eff + bias) - tanh(bias);
    sb = tanh(b * drive_eff + bias) - tanh(bias);
    a = sa * makeup + (la - a) * low_amt;
    b = sb * makeup + (lb - b) * low_amt;
    s->tp_out_lp[0] = s->tp_out_lp[0] * lp + a * (1.0 - lp);
    s->tp_out_lp[1] = s->tp_out_lp[1] * lp + b * (1.0 - lp);
    l[i] = (float)s->tp_out_lp[0]; r[i] = (float)s->tp_out_lp[1];
  }
}
static double comp_gain_db(double env, double thresh_db, double ratio, double knee) {
  double lev_db, over, gr;
  if (env < 1e-9) env = 1e-9;
  lev_db = 20.0 * log10(env);
  over = lev_db - thresh_db;
  if (over <= -knee * 0.5) gr = 0.0;
  else if (over < knee * 0.5) gr = -(1.0 - 1.0 / ratio) * (over + knee * 0.5) * (over + knee * 0.5) / (2.0 * knee);
  else gr = -over * (1.0 - 1.0 / ratio);
  return gr;
}
static void compressor_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double thresh_db = -60.0 + 60.0 * kclamp(s->p[P_COMP_THRESH] / 1000000.0, 0, 1);
  double ratio = 1.0 + 19.0 * kclamp(s->p[P_COMP_RATIO] / 1000000.0, 0, 1);
  double attack_ms = 0.1 + 49.9 * kclamp(s->p[P_COMP_ATTACK] / 1000000.0, 0, 1);
  double release_ms = 5.0 + 995.0 * kclamp(s->p[P_COMP_RELEASE] / 1000000.0, 0, 1);
  double makeup = pow(10.0, eq_norm_db(s->p[P_COMP_MAKEUP], 24.0) / 20.0);
  double mix = kclamp(s->p[P_COMP_MIX] / 1000000.0, 0, 1);
  int link = s->p[P_COMP_LINK] > 0.5;
  int type = (int)(s->p[P_COMP_TYPE] + 0.5);
  double knee, att, rls;
  int i, ch;
  if (type < 0 || type > 2) type = 0;
  knee = type == 2 ? 2.0 : type == 1 ? 6.0 : 9.0;
  if (type == 1) { attack_ms *= 0.8; release_ms *= 0.85; }
  else if (type == 2) { attack_ms *= 0.6; release_ms *= 1.15; ratio *= 1.08; }
  if (s->p[P_COMP_HQ] > 0.5) { attack_ms *= 0.75; }
  att = 1.0 - exp(-1.0 / (attack_ms * 0.001 * rate));
  rls = 1.0 - exp(-1.0 / (release_ms * 0.001 * rate));
  for (i = 0; i < n; i++) {
    double dl = l[i], dr = r[i], pk, gr_l, gr_r, gl, gr;
    double al = fabs(dl), ar = fabs(dr);
    if (link) {
      pk = al > ar ? al : ar;
      al = pk; ar = pk;
    }
    for (ch = 0; ch < 2; ch++) {
      double target = ch ? ar : al;
      double env = s->comp_env[ch];
      env += (target > env ? att : rls) * (target - env);
      if (env < 1e-12) env = 0.0;
      s->comp_env[ch] = env;
    }
    gr_l = comp_gain_db(s->comp_env[0], thresh_db, ratio, knee);
    gr_r = comp_gain_db(s->comp_env[1], thresh_db, ratio, knee);
    gl = pow(10.0, gr_l / 20.0) * makeup;
    gr = pow(10.0, gr_r / 20.0) * makeup;
    if (mix < 1.0) {
      double wl = dl * gl, wr = dr * gr;
      l[i] = (float)(dl * (1.0 - mix) + wl * mix);
      r[i] = (float)(dr * (1.0 - mix) + wr * mix);
    } else {
      l[i] = (float)(dl * gl);
      r[i] = (float)(dr * gr);
    }
  }
}
static void limiter_run(KFxSlot *s, float *l, float *r, int n, double rate, int transparent) {
  double in = pow(10.0, eq_norm_db(s->p[P_LIM_IN], 18.0) / 20.0);
  double rel = kclamp(s->p[P_LIM_REL] / 1000000.0, 0.0, 1.0);
  double rls = 1.0 - exp(-1.0 / ((0.015 + rel * (transparent ? 0.9 : 1.5)) * rate));
  double tsh = kclamp(0.95 + (kclamp(s->p[P_LIM_THRESH] / 1000000.0, 0, 1) - 0.5) * 0.5, 0.3, 0.99);
  double thr = tsh * (transparent ? 0.98 : 0.96);
  int i;
  for (i = 0; i < n; i++) {
    double a = l[i] * in, b = r[i] * in;
    double pk = fabs(a) > fabs(b) ? fabs(a) : fabs(b);
    double g = s->lim_gain[0], want = pk > thr ? thr / pk : 1.0;
    if (want < g) g = want;                  /* instant attack, smooth release */
    else g += (want - g) * rls;
    if (g < 0.0) g = 0.0;
    s->lim_gain[0] = g;
    l[i] = (float)(a * g); r[i] = (float)(b * g);
  }
}

/* ---- 3-band EQ ---- */

/* KSP's three EQ bands use logarithmic frequency and normalized gain/bandwidth controls. */
static double eq_gain_db(double v) {
  return (kclamp(v, 0.0, 1000000.0) - 500000.0) / 500000.0 * 24.0;
}
static double eq_freq_hz(double v) {
  return 20.0 * pow(1000.0, kclamp(v, 0.0, 1000000.0) / 1000000.0);
}
static double eq_bw_oct(double v) {
  return 0.1 + kclamp(v, 0.0, 1000000.0) / 1000000.0 * 4.0;
}
static void eq_band_coeffs(double hz, double bw, double gain, double rate, double *c) {
  double A, w, sn, cs, alpha, a0;
  if (fabs(gain) < 1e-9) { c[0] = 1; c[1] = c[2] = c[3] = c[4] = 0; return; }
  hz = kclamp(hz, 5.0, 0.45 * rate);
  bw = kclamp(bw, 0.05, 4.0);
  gain = kclamp(gain, -96.0, 24.0);
  A = pow(10.0, gain / 40.0);
  w = 2.0 * KFX_PI * hz / rate;
  sn = sin(w); cs = cos(w);
  if (fabs(sn) < 1e-12) { c[0] = 1; c[1] = c[2] = c[3] = c[4] = 0; return; }
  alpha = sn * sinh(log(2.0) / 2.0 * bw * w / sn);
  a0 = 1.0 + alpha / A;
  c[0] = (1.0 + alpha * A) / a0;
  c[1] = -2.0 * cs / a0;
  c[2] = (1.0 - alpha * A) / a0;
  c[3] = -2.0 * cs / a0;
  c[4] = (1.0 - alpha / A) / a0;
}
static void eq3_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double c[3][5], db[3], hz[3], bw[3];
  int b, ch, i, any = 0;
  static const int gp[3] = {P_EQ_G1, P_EQ_G2, P_EQ_G3};
  static const int fp[3] = {P_EQ_F1, P_EQ_F2, P_EQ_F3};
  static const int bp[3] = {P_EQ_BW1, P_EQ_BW2, P_EQ_BW3};
  for (b = 0; b < 3; b++) {
    db[b] = eq_gain_db(s->p[gp[b]]);
    hz[b] = eq_freq_hz(s->p[fp[b]]);
    bw[b] = eq_bw_oct(s->p[bp[b]]);
    eq_band_coeffs(hz[b], bw[b], db[b], rate, c[b]);
    if (fabs(db[b]) > 1e-9) any = 1;
  }
  if (!any) return;
  for (ch = 0; ch < 2; ch++) {
    float *x = ch ? r : l;
    double z1[3], z2[3];
    for (b = 0; b < 3; b++) { z1[b] = s->eq_z1[ch][b]; z2[b] = s->eq_z2[ch][b]; }
    for (i = 0; i < n; i++) {
      double y = x[i];
      for (b = 0; b < 3; b++) {
        double o;
        if (fabs(db[b]) < 1e-9) continue;
        o = c[b][0] * y + z1[b];
        z1[b] = c[b][1] * y - c[b][3] * o + z2[b];
        z2[b] = c[b][2] * y - c[b][4] * o;
        y = o;
      }
      x[i] = (float)y;
    }
    for (b = 0; b < 3; b++) {
      s->eq_z1[ch][b] = fabs(z1[b]) < 1e-20 ? 0 : z1[b];
      s->eq_z2[ch][b] = fabs(z2[b]) < 1e-20 ? 0 : z2[b];
    }
  }
}

/* 4-band SEQ EQ (LF / LMF / HMF / HF with bell switches) used by SOLID GEQ slots alongside the 3-band controls. */
static void seqeq_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double c[4][5], db[4], hz[4], bw[4];
  int b, ch, i, any = 0;
  static const int gp[4] = {P_SEQ_LF_G, P_SEQ_LMF_G, P_SEQ_HMF_G, P_SEQ_HF_G};
  static const int fp[4] = {P_SEQ_LF_F, P_SEQ_LMF_F, P_SEQ_HMF_F, P_SEQ_HF_F};
  static const int qp[4] = {P_SEQ_LF_Q, P_SEQ_LMF_Q, P_SEQ_HMF_Q, P_SEQ_HF_Q};
  for (b = 0; b < 4; b++) {
    db[b] = eq_gain_db(s->p[gp[b]]);
    hz[b] = eq_freq_hz(s->p[fp[b]]);
    bw[b] = eq_bw_oct(s->p[qp[b]]);
    eq_band_coeffs(hz[b], bw[b], db[b], rate, c[b]);
    if (fabs(db[b]) > 1e-9) any = 1;
  }
  if (!any) return;
  for (ch = 0; ch < 2; ch++) {
    float *x = ch ? r : l;
    double z1[4], z2[4];
    for (b = 0; b < 4; b++) { z1[b] = s->seq_z1[ch][b]; z2[b] = s->seq_z2[ch][b]; }
    for (i = 0; i < n; i++) {
      double y = x[i];
      for (b = 0; b < 4; b++) {
        double o;
        if (fabs(db[b]) < 1e-9) continue;
        o = c[b][0] * y + z1[b];
        z1[b] = c[b][1] * y - c[b][3] * o + z2[b];
        z2[b] = c[b][2] * y - c[b][4] * o;
        y = o;
      }
      x[i] = (float)y;
    }
    for (b = 0; b < 4; b++) {
      s->seq_z1[ch][b] = fabs(z1[b]) < 1e-20 ? 0 : z1[b];
      s->seq_z2[ch][b] = fabs(z2[b]) < 1e-20 ? 0 : z2[b];
    }
  }
}

/* Lo-Fi: bit-depth reduction, sample-and-hold rate reduction, and optional noise with a colour control. */
static void lofi_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double bits = 1.0 + 15.0 * kclamp(s->p[P_LOFI_BITS] / 1000000.0, 0.0, 1.0);
  double q = pow(2.0, bits - 1.0);
  double step = 0.02 + 0.98 * kclamp(s->p[P_LOFI_FREQ] / 1000000.0, 0.0, 1.0);
  double noise = kclamp(s->p[P_AMP_NOISE] / 1000000.0, 0.0, 1.0) * 0.35;
  double color = kclamp(s->p[P_AMP_NOISECOLOR] / 1000000.0, 0.0, 1.0);
  double nlp = exp(-2.0 * KFX_PI * (180.0 + 12000.0 * color) / rate);
  int i;
  for (i = 0; i < n; i++) {
    double a = l[i], b = r[i];
    if (noise > 0.0) {
      double ns;
      s->dl_rng = s->dl_rng * 1664525u + 1013904223u;
      ns = ((double)(s->dl_rng >> 8) / 16777216.0) * 2.0 - 1.0;
      s->lofi_noise_lp[0] = s->lofi_noise_lp[0] * nlp + ns * (1.0 - nlp);
      s->dl_rng = s->dl_rng * 1664525u + 1013904223u;
      ns = ((double)(s->dl_rng >> 8) / 16777216.0) * 2.0 - 1.0;
      s->lofi_noise_lp[1] = s->lofi_noise_lp[1] * nlp + ns * (1.0 - nlp);
      a += s->lofi_noise_lp[0] * noise;
      b += s->lofi_noise_lp[1] * noise;
    }
    s->lofi_phase += step;
    if (s->lofi_phase >= 1.0) {
      s->lofi_phase -= floor(s->lofi_phase);
      s->z1[0] = floor(a * q + (a >= 0 ? 0.5 : -0.5)) / q;
      s->y1[0] = floor(b * q + (b >= 0 ? 0.5 : -0.5)) / q;
    }
    l[i] = (float)s->z1[0]; r[i] = (float)s->y1[0];
  }
}

/* Distortion / Skreamer: drive, damping shape control and model curves. */
static double dist_curve(double x, int model) {
  switch (model) {
    case 1: return x > 0 ? tanh(x) : 0.7 * tanh(1.4 * x);              /* asymmetric tube */
    case 2: return x < -1.0 ? -1.0 : x > 1.0 ? 1.0 : x;                 /* hard clip */
    case 3: { double s = x >= 0 ? 1.0 : -1.0; return s * (1.0 - exp(-fabs(x) * 1.5)); } /* fuzz */
    case 4: return x / (1.0 + fabs(x));                                /* soft transistor */
    default: return tanh(x);
  }
}
static void distortion_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double drive = pow(10.0, (kclamp(s->p[P_DRIVE] / 1000000.0, 0.0, 1.0) - 0.5) * 30.0 / 20.0);
  double damp = kclamp(s->p[P_SHAPE] / 1000000.0, 0.0, 1.0);
  int model = (int)(s->p[P_SHAPE_TYPE] + 0.5);
  double lp = exp(-2.0 * KFX_PI * (700.0 + 14000.0 * damp) / rate);
  double makeup = 1.0 / (1.0 + 0.35 * drive);
  int i;
  for (i = 0; i < n; i++) {
    double a = dist_curve(l[i] * (1.0 + drive * 4.0), model);
    double b = dist_curve(r[i] * (1.0 + drive * 4.0), model);
    s->tp_lp[0] = s->tp_lp[0] * lp + a * (1.0 - lp);
    s->tp_lp[1] = s->tp_lp[1] * lp + b * (1.0 - lp);
    l[i] = (float)(s->tp_lp[0] * makeup);
    r[i] = (float)(s->tp_lp[1] * makeup);
  }
}

/* Guitar amp/cabinet family approximation: shared drive, tone, filter, air, tremolo, noise and mix controls. */
static void amp_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double drive = pow(10.0, eq_norm_db(s->p[P_AMP_DRIVE], 24.0) / 20.0);
  double gain = pow(10.0, eq_norm_db(s->p[P_AMP_GAIN], 18.0) / 20.0);
  double master = pow(10.0, eq_norm_db(s->p[P_AMP_MASTER], 18.0) / 20.0);
  double gb = pow(10.0, eq_norm_db(s->p[P_AMP_BASS], 18.0) / 20.0);
  double gm = pow(10.0, eq_norm_db(s->p[P_AMP_MID], 18.0) / 20.0);
  double gt = pow(10.0, eq_norm_db(s->p[P_AMP_TREBLE], 18.0) / 20.0);
  double gp = pow(10.0, eq_norm_db(s->p[P_AMP_PRESENCE], 18.0) / 20.0);
  double pro = 1.0 - kclamp(s->p[P_AMP_MIX] / 1000000.0, 0.0, 1.0);
  double lo_c = 1.0 - exp(-2.0 * KFX_PI * 260.0 / rate);
  double hi_c = 1.0 - exp(-2.0 * KFX_PI * 4200.0 / rate);
  double air_c = 1.0 - exp(-2.0 * KFX_PI * 8000.0 / rate);
  double cab_lp = 1.0 - exp(-2.0 * KFX_PI * (2200.0 + 6000.0 * kclamp(s->p[P_AMP_CAB_SIZE] / 1000000.0, 0, 1)) / rate);
  double mix = kclamp(s->p[P_AMP_MIX] / 1000000.0, 0.0, 1.0);
  double tone_hz = 450.0 + 15500.0 * kclamp(s->p[P_AMP_TONE] / 1000000.0, 0.0, 1.0);
  double tone_c = 1.0 - exp(-2.0 * KFX_PI * tone_hz / rate);
  double filter_hz = 30.0 + 2400.0 * kclamp(s->p[P_AMP_FILTER] / 1000000.0, 0.0, 1.0);
  double filt_c = 1.0 - exp(-2.0 * KFX_PI * filter_hz / rate);
  double cab_air = kclamp(s->p[P_AMP_CAB_AIR] / 1000000.0, 0.0, 1.0);
  double air_hz = 3000.0 + 9000.0 * cab_air, air_hp = 1.0 - exp(-2.0 * KFX_PI * air_hz / rate);
  double trem_d = kclamp(s->p[P_AMP_TREMDEPTH] / 1000000.0, 0.0, 1.0);
  double trem_hz = 0.3 + 15.0 * kclamp(s->p[P_AMP_TREMSPEED] / 1000000.0, 0.0, 1.0);
  double trem_step = 2.0 * KFX_PI * trem_hz / rate;
  double noise = kclamp(s->p[P_AMP_NOISE] / 1000000.0, 0.0, 1.0) * 0.25;
  double ncolor = kclamp(s->p[P_AMP_NOISECOLOR] / 1000000.0, 0.0, 1.0);
  double nlp = exp(-2.0 * KFX_PI * (120.0 + 11000.0 * ncolor) / rate);
  int mono = s->p[P_AMP_MONO] > 0.5, model = (int)(s->p[P_AMP_SHAPE_TYPE] + 0.5), i, ch;
  double shape = 0.25 + 2.5 * kclamp(s->p[P_AMP_SHAPE] / 1000000.0, 0.0, 1.0);
  if (model < 0 || model > 4) model = 0;
  for (i = 0; i < n; i++) {
    double dryl = l[i], dryr = r[i];
    double a = dryl * drive * gain * shape, b = dryr * drive * gain * shape;
    if (mono) { double m = (a + b) * 0.5; a = b = m; }
    a = dist_curve(a, model); b = dist_curve(b, model);
    if (noise > 0.0) {
      double ns;
      s->dl_rng = s->dl_rng * 1664525u + 1013904223u;
      ns = ((double)(s->dl_rng >> 8) / 16777216.0) * 2.0 - 1.0;
      s->amp_noise_lp[0] = s->amp_noise_lp[0] * nlp + ns * (1.0 - nlp);
      s->dl_rng = s->dl_rng * 1664525u + 1013904223u;
      ns = ((double)(s->dl_rng >> 8) / 16777216.0) * 2.0 - 1.0;
      s->amp_noise_lp[1] = s->amp_noise_lp[1] * nlp + ns * (1.0 - nlp);
    } else s->amp_noise_lp[0] = s->amp_noise_lp[1] = 0.0;
    s->amp_phase += trem_step;
    if (s->amp_phase > 2.0 * KFX_PI) s->amp_phase -= 2.0 * KFX_PI;
    {
      double trem = 1.0 - trem_d * 0.5 * (1.0 + sin(s->amp_phase));
      for (ch = 0; ch < 2; ch++) {
        double x = ch ? b : a;
        double ylo, yhp, ymid, yair, y;
        s->amp_lp[ch] += lo_c * (x - s->amp_lp[ch]);
        s->amp_hp[ch] += hi_c * (x - s->amp_hp[ch]);
        s->amp_mid[ch] += air_c * (x - s->amp_mid[ch]);
        ylo = s->amp_lp[ch];
        yhp = x - s->amp_hp[ch];
        ymid = s->amp_hp[ch] - s->amp_lp[ch];
        yair = x - s->amp_mid[ch];
        y = ylo * gb + ymid * gm + yhp * gt + yair * (gp - 1.0) * 0.5;
        y *= master;
        y = y * (1.0 - kclamp(0.9 * cab_lp, 0.0, 0.9)) + (ch ? b : a) * kclamp(0.9 * cab_lp, 0.0, 0.9);
        s->amp_tone[ch] += tone_c * (y - s->amp_tone[ch]);
        y = s->amp_tone[ch];
        s->amp_hp2[ch] += filt_c * (y - s->amp_hp2[ch]);
        y -= s->amp_hp2[ch] * (0.25 + 0.75 * kclamp(s->p[P_AMP_FILTER] / 1000000.0, 0.0, 1.0));
        if (cab_air > 0.0) {
          double ah;
          s->amp_air[ch] += air_hp * (y - s->amp_air[ch]);
          ah = y - s->amp_air[ch];
          y += ah * cab_air * 0.8;
        }
        y = y * trem + s->amp_noise_lp[ch] * noise;
        if (ch == 0) l[i] = (float)(dryl * pro + y * mix);
        else r[i] = (float)(dryr * pro + y * mix);
      }
    }
  }
}

/* Transient Master: fast/slow envelope difference drives attack shaping, slow envelope sustain; smooth reduces
   the attack/sustain detector swing. */
static void transient_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double in = pow(10.0, eq_norm_db(s->p[P_TR_INPUT], 24.0) / 20.0);
  double att = (s->p[P_TR_ATTACK] - 500000.0) / 500000.0;
  double sus = (s->p[P_TR_SUSTAIN] - 500000.0) / 500000.0;
  double smooth = kclamp(s->p[P_TR_SMOOTH] / 1000000.0, 0.0, 1.0);
  double fast_c = 1.0 - exp(-2.0 * KFX_PI * (60.0 - 40.0 * smooth) / rate);
  double slow_c = 1.0 - exp(-2.0 * KFX_PI * (8.0 - 4.5 * smooth) / rate);
  double g_sm = 1.0 - exp(-2.0 * KFX_PI * (350.0 - 300.0 * smooth) / rate);
  int i;
  for (i = 0; i < n; i++) {
    double a = l[i] * in, b = r[i] * in, outl, outr, target;
    double fa = fabs(a), fb = fabs(b), tr;
    s->tr_fast[0] += fast_c * (fa - s->tr_fast[0]);
    s->tr_fast[1] += fast_c * (fb - s->tr_fast[1]);
    s->tr_slow[0] += slow_c * (s->tr_fast[0] - s->tr_slow[0]);
    s->tr_slow[1] += slow_c * (s->tr_fast[1] - s->tr_slow[1]);
    tr = (s->tr_fast[0] - s->tr_slow[0]) * 2.5;
    if (tr < -0.9) tr = -0.9; else if (tr > 2.0) tr = 2.0;
    target = (1.0 + att * tr) * (1.0 + sus * kclamp(s->tr_slow[0] * 1.5, 0.0, 0.6));
    s->tr_gain[0] += g_sm * (target - s->tr_gain[0]);
    outl = a * s->tr_gain[0];
    tr = (s->tr_fast[1] - s->tr_slow[1]) * 2.5;
    if (tr < -0.9) tr = -0.9; else if (tr > 2.0) tr = 2.0;
    target = (1.0 + att * tr) * (1.0 + sus * kclamp(s->tr_slow[1] * 1.5, 0.0, 0.6));
    s->tr_gain[1] += g_sm * (target - s->tr_gain[1]);
    outr = b * s->tr_gain[1];
    if (outl > 4.0) outl = 4.0; else if (outl < -4.0) outl = -4.0;
    if (outr > 4.0) outr = 4.0; else if (outr < -4.0) outr = -4.0;
    l[i] = (float)outl; r[i] = (float)outr;
  }
}

/* ---- chain ---- */

static void kfx_run_slot(KFxSlot *s, float *l, float *r, int n, double bpm, double rate) {
  switch (s->type) {
    case KSP_EFX_FILTER: filter_run(s, l, r, n, rate); break;
    case KSP_EFX_STEREO: stereo_run(s, l, r, n); break;
    case KSP_EFX_REPLIKA: delay_run(s, l, r, n, bpm, rate, 0); break;
    case KSP_EFX_DELAY: delay_run(s, l, r, n, bpm, rate, 1); break;
    case KSP_EFX_IRC: reverb_run(s, l, r, n, rate, 2); break;
    case KSP_EFX_REVERB2: reverb_run(s, l, r, n, rate, 0); break;
    case KSP_EFX_REVERB: reverb_run(s, l, r, n, rate, 1); break;
    case KSP_EFX_CHORUS: chorus_run(s, l, r, n, bpm, rate); break;
    case KSP_EFX_FLANGER: flanger_run(s, l, r, n, bpm, rate); break;
    case KSP_EFX_PHASER: phaser_run(s, l, r, n, bpm, rate); break;
    case KSP_EFX_GAINER: gainer_run(s, l, r, n); break;
    case KSP_EFX_INVERTER: inverter_run(s, l, r, n); break;
    case KSP_EFX_SOLID_GEQ: eq3_run(s, l, r, n, rate); seqeq_run(s, l, r, n, rate); break;
    case KSP_EFX_PLATEREVERB: case KSP_EFX_RAUM: reverb_run(s, l, r, n, rate, 0); break;
    case KSP_EFX_TAPE_SAT: tape_run(s, l, r, n, rate); break;
    case KSP_EFX_COMPRESSOR: compressor_run(s, l, r, n, rate); break;
    case KSP_EFX_LIMITER: limiter_run(s, l, r, n, rate, 0); break;
    case KSP_EFX_LIMITER_TC: limiter_run(s, l, r, n, rate, 1); break;
    case KSP_EFX_LOFI: lofi_run(s, l, r, n, rate); break;
    case KSP_EFX_TRANS_MASTER: transient_run(s, l, r, n, rate); break;
    case KSP_EFX_OTHER: amp_run(s, l, r, n, rate); break;
    case KSP_EFX_DISTORTION: case KSP_EFX_DSTORTION: case KSP_EFX_SKREAMER:
      distortion_run(s, l, r, n, rate); break;
    default: break;
  }
}

static void kfx_tap_sends(KFxSlot *s, const float *l, const float *r, int n,
                          float *send_l, float *send_r, int stride, int off) {
  int k, i;
  for (k = 0; k < 8; k++) {
    double lv = kclamp(s->p[P_SEND0 + k] / 1000000.0, 0.0, 1.0);
    float *dl, *dr;
    if (lv <= 0.0) continue;
    dl = send_l + (size_t)k * (size_t)stride + off;
    dr = send_r + (size_t)k * (size_t)stride + off;
    for (i = 0; i < n; i++) {
      dl[i] += (float)(l[i] * lv);
      dr[i] += (float)(r[i] * lv);
    }
  }
}

void kspfx_process_tap(KspFx *fx, float *l, float *r, int n, double bpm,
                       float *send_l, float *send_r, int stride, int off) {
  int sl, i;
  if (!fx || !l || !r || n <= 0) return;
  for (sl = 0; sl < 8; sl++) {
    KFxSlot *s = &fx->s[sl];
    if (s->type == KSP_EFX_NONE || s->bypass) continue;
    if (s->type == KSP_EFX_SEND_LEVELS) {
      if (send_l && send_r) kfx_tap_sends(s, l, r, n, send_l, send_r, stride, off);
      continue;
    }
    kfx_run_slot(s, l, r, n, bpm, fx->rate);
    if (!kfx_has_dry_path(s->type)) apply_out_gain(s, l, r, n);
  }
  for (i = 0; i < n; i++) {
    if (!(fabsf(l[i]) < 1e30f)) l[i] = 0;
    if (!(fabsf(r[i]) < 1e30f)) r[i] = 0;
  }
}

void kspfx_process(KspFx *fx, float *l, float *r, int n, double bpm) {
  kspfx_process_tap(fx, l, r, n, bpm, NULL, NULL, 0, 0);
}

static int kfx_send_uses_gain(int type) {
  switch (type) {
    case KSP_EFX_REPLIKA: case KSP_EFX_DELAY: case KSP_EFX_IRC:
    case KSP_EFX_REVERB2: case KSP_EFX_REVERB: case KSP_EFX_CHORUS:
    case KSP_EFX_FLANGER: case KSP_EFX_PHASER: case KSP_EFX_PLATEREVERB:
    case KSP_EFX_RAUM:
      return 1;
    default:
      return 0;
  }
}

void kspfx_process_sends(KspFx *fx, float *l, float *r, int n, double bpm,
                         const float *send_l, const float *send_r, int stride, int off,
                         float *tmp_l, float *tmp_r) {
  int sl, i;
  if (!fx || !l || !r || !send_l || !send_r || !tmp_l || !tmp_r || n <= 0) return;
  for (sl = 0; sl < 8; sl++) {
    KFxSlot *s = &fx->s[sl];
    const float *in_l, *in_r;
    double dry;
    if (s->type == KSP_EFX_NONE || s->bypass) continue;
    if (s->p[P_GAIN] <= 0.0) continue;
    switch (s->type) {
      case KSP_EFX_REPLIKA:
      case KSP_EFX_DELAY:
      case KSP_EFX_IRC:
      case KSP_EFX_REVERB2:
      case KSP_EFX_REVERB:
      case KSP_EFX_CHORUS:
      case KSP_EFX_FLANGER:
      case KSP_EFX_PHASER:
      case KSP_EFX_GAINER:
      case KSP_EFX_INVERTER:
      case KSP_EFX_SOLID_GEQ:
      case KSP_EFX_PLATEREVERB:
      case KSP_EFX_RAUM:
      case KSP_EFX_TAPE_SAT:
      case KSP_EFX_LIMITER:
      case KSP_EFX_LIMITER_TC:
      case KSP_EFX_COMPRESSOR:
      case KSP_EFX_DISTORTION:
      case KSP_EFX_DSTORTION:
      case KSP_EFX_SKREAMER:
        break;
      default: continue;
    }
    in_l = send_l + (size_t)sl * (size_t)stride + off;
    in_r = send_r + (size_t)sl * (size_t)stride + off;
    memcpy(tmp_l, in_l, sizeof(float) * (size_t)n);
    memcpy(tmp_r, in_r, sizeof(float) * (size_t)n);
    dry = s->p[P_DRY];
    s->p[P_DRY] = 0.0;              /* a send return is wet only */
    kfx_run_slot(s, tmp_l, tmp_r, n, bpm, fx->rate);
    s->p[P_DRY] = dry;
    if (!kfx_send_uses_gain(s->type)) {
      double g = ksp_gain(s->p[P_GAIN]);
      for (i = 0; i < n; i++) { tmp_l[i] = (float)(tmp_l[i] * g); tmp_r[i] = (float)(tmp_r[i] * g); }
    }
    if (!kfx_has_dry_path(s->type)) apply_out_gain(s, tmp_l, tmp_r, n);
    for (i = 0; i < n; i++) {
      float a = tmp_l[i], b = tmp_r[i];
      if (a == a && fabsf(a) < 1e30f) l[i] += a;
      if (b == b && fabsf(b) < 1e30f) r[i] += b;
    }
  }
}

int kspfx_active(const KspFx *fx) {
  int i;
  if (!fx) return 0;
  for (i = 0; i < 8; i++) if (fx->s[i].type != KSP_EFX_NONE && !fx->s[i].bypass) return 1;
  return 0;
}

int kspfx_has_send_levels(const KspFx *fx) {
  int i;
  if (!fx) return 0;
  for (i = 0; i < 8; i++) if (fx->s[i].type == KSP_EFX_SEND_LEVELS) return 1;
  return 0;
}
