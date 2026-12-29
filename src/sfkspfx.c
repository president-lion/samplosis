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
  P_N
};

typedef struct {
  float *b; int n, i; float last;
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
  /* 3-band EQ */
  double eq_z1[2][3], eq_z2[2][3];
  /* limiter/compressor and tape saturation state */
  double lim_gain[2];
  double tp_lp[2];
  /* delay / chorus / flanger */
  float *dl[2]; int dlen, dw;
  float fb_lp[2], fb_hp[2];
  float fl_fb[2];
  double lfo_phase;
  int running;
  /* phaser all-pass state */
  float ph_z[2][4], ph_fb[2];
  /* reverb */
  KfxComb comb[2][KFX_NCOMB];
  KfxAp ap[2][KFX_NAP];
  float *pre[2]; int prelen, prei;
  float rev_lp[2], rev_hp[2];
  float rev_fb, rev_damp;
  /* convolution IR (IRC with a loaded sample): direct for short IRs, partitioned FFT for long ones */
  int ir_len, ir_direct;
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
  s->p[P_RV2_STEREO] = 500000.0; s->p[P_RV2_TYPE] = 0.0; s->p[P_RV2_MOD] = 0.0; s->p[P_RV2_DIFF] = 0.0;
  s->p[P_RV_COLOUR] = 0.0; s->p[P_RV_STEREO] = 500000.0;
  s->p[P_DL_TIME] = 350000.0; s->p[P_DL_TIME_UNIT] = KSP_SYNC_ABS;
  s->p[P_DL_DAMPING] = 300000.0; s->p[P_DL_PAN] = 0.0; s->p[P_DL_FEEDBACK] = 350000.0;
  s->p[P_CH_DEPTH] = 500000.0; s->p[P_CH_SPEED] = 300000.0; s->p[P_CH_PHASE] = 500000.0;
  s->p[P_CH_SPEED_UNIT] = 0.0;
  s->p[P_FL_DEPTH] = 500000.0; s->p[P_FL_SPEED] = 300000.0; s->p[P_FL_PHASE] = 500000.0;
  s->p[P_FL_FEEDBACK] = 0.0; s->p[P_FL_COLOR] = 500000.0;
  s->p[P_PH_DEPTH] = 500000.0; s->p[P_PH_SPEED] = 300000.0; s->p[P_PH_PHASE] = 500000.0;
  s->p[P_PH_FEEDBACK] = 0.0;
  s->p[P_GN_GAIN] = 500000.0; s->p[P_FILTER_GAIN] = 0.0;
  s->p[P_PHASE_INVERT] = 0.0; s->p[P_LR_SWAP] = 0.0;
  s->p[P_EQ_G1] = s->p[P_EQ_G2] = s->p[P_EQ_G3] = 500000.0;
  s->p[P_EQ_F1] = s->p[P_EQ_F2] = s->p[P_EQ_F3] = 500000.0;
  s->p[P_EQ_BW1] = s->p[P_EQ_BW2] = s->p[P_EQ_BW3] = 500000.0;
  s->p[P_TP_GAIN] = 500000.0; s->p[P_TP_WARMTH] = 500000.0;
  s->p[P_TP_QUALITY] = 500000.0; s->p[P_TP_HF] = 500000.0;
  s->p[P_LIM_IN] = 500000.0; s->p[P_LIM_REL] = 300000.0;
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
  s->ir_len = 0; s->ir_direct = 0; s->ir_blk = 0; s->ir_n = 0; s->ir_parts = 0;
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
      n = (int)((kfx_comb_tun[k] + (ch ? KFX_SPREAD : 0)) * sc + 0.5);
      if (n < 1) n = 1;
      s->comb[ch][k].n = n;
      if (!(s->comb[ch][k].b = (float *)calloc((size_t)n, sizeof(float)))) { slot_free_bufs(s); return 0; }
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
  s->lim_gain[0] = s->lim_gain[1] = 1.0;
  s->tp_lp[0] = s->tp_lp[1] = 0.0;
  s->fb_lp[0] = s->fb_lp[1] = s->fb_hp[0] = s->fb_hp[1] = 0;
  s->fl_fb[0] = s->fl_fb[1] = 0;
  { int j; for (j = 0; j < 2; j++) { int k; s->ph_fb[j] = 0; for (k = 0; k < 4; k++) s->ph_z[j][k] = 0; } }
  s->rev_lp[0] = s->rev_lp[1] = s->rev_hp[0] = s->rev_hp[1] = 0;
  s->lfo_phase = 0; s->running = 0; s->dw = 0; s->prei = 0;
  slot_ir_clear(s);
  for (ch = 0; ch < 2; ch++) {
    if (s->dl[ch]) memset(s->dl[ch], 0, sizeof(float) * (size_t)s->dlen);
    if (s->pre[ch]) memset(s->pre[ch], 0, sizeof(float) * (size_t)s->prelen);
    for (k = 0; k < KFX_NCOMB; k++) {
      s->comb[ch][k].i = 0; s->comb[ch][k].last = 0;
      if (s->comb[ch][k].b) memset(s->comb[ch][k].b, 0, sizeof(float) * (size_t)s->comb[ch][k].n);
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

void kspfx_set_param(KspFx *fx, int slot, int par, double value) {
  KFxSlot *s;
  if (!fx || slot < 0 || slot >= 8) return;
  if (value != value) return;
  s = &fx->s[slot];
  switch (par) {
    case KSP_EP_CUTOFF: s->p[P_CUTOFF] = value; break;
    case KSP_EP_RESONANCE: s->p[P_RESONANCE] = value; break;
    case KSP_EP_EFFECT_SUBTYPE: s->p[P_SUBTYPE] = value; break;
    case KSP_EP_STEREO: s->p[P_STEREO] = value; break;
    case KSP_EP_SEND_DRY_LEVEL: s->p[P_DRY] = value; break;
    case KSP_EP_SEND_OUTPUT_GAIN: s->p[P_GAIN] = value; break;
    case KSP_EP_INSERT_OUTPUT_GAIN: s->p[P_OUT_GAIN] = value; break;
    case KSP_EP_SENDLEVEL0: s->p[P_SEND0] = value; break;
    case KSP_EP_SENDLEVEL0 + 1: s->p[P_SEND1] = value; break;
    case KSP_EP_SENDLEVEL0 + 2: s->p[P_SEND2] = value; break;
    case KSP_EP_SENDLEVEL0 + 3: s->p[P_SEND3] = value; break;
    case KSP_EP_SENDLEVEL0 + 4: s->p[P_SEND4] = value; break;
    case KSP_EP_SENDLEVEL0 + 5: s->p[P_SEND5] = value; break;
    case KSP_EP_SENDLEVEL0 + 6: s->p[P_SEND6] = value; break;
    case KSP_EP_SENDLEVEL0 + 7: s->p[P_SEND7] = value; break;
    case KSP_EP_GN_GAIN: s->p[P_GN_GAIN] = value; break;
    case KSP_EP_FILTER_GAIN: s->p[P_FILTER_GAIN] = value; break;
    case KSP_EP_PHASE_INVERT: s->p[P_PHASE_INVERT] = value; break;
    case KSP_EP_LR_SWAP: s->p[P_LR_SWAP] = value; break;
    case KSP_EP_GAIN1: s->p[P_EQ_G1] = value; break;
    case KSP_EP_GAIN2: s->p[P_EQ_G2] = value; break;
    case KSP_EP_GAIN3: s->p[P_EQ_G3] = value; break;
    case KSP_EP_FREQ1: s->p[P_EQ_F1] = value; break;
    case KSP_EP_FREQ2: s->p[P_EQ_F2] = value; break;
    case KSP_EP_FREQ3: s->p[P_EQ_F3] = value; break;
    case KSP_EP_BW1: s->p[P_EQ_BW1] = value; break;
    case KSP_EP_BW2: s->p[P_EQ_BW2] = value; break;
    case KSP_EP_BW3: s->p[P_EQ_BW3] = value; break;
    case KSP_EP_SEQ_LF_GAIN: s->p[P_EQ_G1] = value; break;
    case KSP_EP_SEQ_HF_GAIN: s->p[P_EQ_G3] = value; break;
    case KSP_EP_SEQ_LF_FREQ: s->p[P_EQ_F1] = value; break;
    case KSP_EP_SEQ_HF_FREQ: s->p[P_EQ_F3] = value; break;
    case KSP_EP_TP_GAIN: s->p[P_TP_GAIN] = value; break;
    case KSP_EP_TP_WARMTH: s->p[P_TP_WARMTH] = value; break;
    case KSP_EP_TP_QUALITY: s->p[P_TP_QUALITY] = value; break;
    case KSP_EP_TP_HF: s->p[P_TP_HF] = value; break;
    case KSP_EP_LIM_IN_GAIN: s->p[P_LIM_IN] = value; break;
    case KSP_EP_LIM_RELEASE: s->p[P_LIM_REL] = value; break;
    case KSP_EP_RDL_TYPE: s->p[P_RDL_TYPE] = value; break;
    case KSP_EP_RDL_TIME: s->p[P_RDL_TIME] = value; break;
    case KSP_EP_RDL_TIME_UNIT: s->p[P_RDL_TIME_UNIT] = value; break;
    case KSP_EP_RDL_FEEDBACK: s->p[P_RDL_FEEDBACK] = value; break;
    case KSP_EP_RDL_LOWCUT: s->p[P_RDL_LOWCUT] = value; break;
    case KSP_EP_RDL_HIGHCUT: s->p[P_RDL_HIGHCUT] = value; break;
    case KSP_EP_RDL_PINGPONG: s->p[P_RDL_PINGPONG] = value; break;
    case KSP_EP_RDL_STEREO: s->p[P_RDL_STEREO] = value; break;
    case KSP_EP_RDL_DEPTH: s->p[P_RDL_DEPTH] = value; break;
    case KSP_EP_RDL_RATE: s->p[P_RDL_RATE] = value; break;
    case KSP_EP_RDL_SATURATION: s->p[P_RDL_SATURATION] = value; break;
    case KSP_EP_IRC_PREDELAY: s->p[P_IRC_PREDELAY] = value; break;
    case KSP_EP_IRC_LEN_ER: s->p[P_IRC_LEN_ER] = value; break;
    case KSP_EP_IRC_LP_ER: s->p[P_IRC_LP_ER] = value; break;
    case KSP_EP_IRC_HP_ER: s->p[P_IRC_HP_ER] = value; break;
    case KSP_EP_IRC_LEN_LR: s->p[P_IRC_LEN_LR] = value; break;
    case KSP_EP_IRC_LP_LR: s->p[P_IRC_LP_LR] = value; break;
    case KSP_EP_IRC_HP_LR: s->p[P_IRC_HP_LR] = value; break;
    case KSP_EP_RV2_TIME: s->p[P_RV2_TIME] = value; break;
    case KSP_EP_RV2_SIZE: s->p[P_RV2_SIZE] = value; break;
    case KSP_EP_RV2_DAMPING: s->p[P_RV2_DAMPING] = value; break;
    case KSP_EP_RV2_PREDELAY: s->p[P_RV2_PREDELAY] = value; break;
    case KSP_EP_RV2_HIGHCUT: s->p[P_RV2_HIGHCUT] = value; break;
    case KSP_EP_RV2_LOWSHELF: s->p[P_RV2_LOWSHELF] = value; break;
    case KSP_EP_RV2_STEREO: s->p[P_RV2_STEREO] = value; break;
    case KSP_EP_DL_TIME: s->p[P_DL_TIME] = value; break;
    case KSP_EP_DL_TIME_UNIT: s->p[P_DL_TIME_UNIT] = value; break;
    case KSP_EP_DL_DAMPING: s->p[P_DL_DAMPING] = value; break;
    case KSP_EP_DL_FEEDBACK: s->p[P_DL_FEEDBACK] = value; break;
    case KSP_EP_CH_DEPTH: s->p[P_CH_DEPTH] = value; break;
    case KSP_EP_CH_SPEED: s->p[P_CH_SPEED] = value; break;
    case KSP_EP_CH_PHASE: s->p[P_CH_PHASE] = value; break;
    case KSP_EP_CH_SPEED_UNIT: s->p[P_CH_SPEED_UNIT] = value; break;
    case KSP_EP_FL_DEPTH: s->p[P_FL_DEPTH] = value; break;
    case KSP_EP_FL_SPEED: s->p[P_FL_SPEED] = value; break;
    case KSP_EP_FL_PHASE: s->p[P_FL_PHASE] = value; break;
    case KSP_EP_FL_FEEDBACK: s->p[P_FL_FEEDBACK] = value; break;
    case KSP_EP_FL_COLOR: s->p[P_FL_COLOR] = value; break;
    case KSP_EP_PH_DEPTH: s->p[P_PH_DEPTH] = value; break;
    case KSP_EP_PH_SPEED: s->p[P_PH_SPEED] = value; break;
    case KSP_EP_PH_PHASE: s->p[P_PH_PHASE] = value; break;
    case KSP_EP_PH_FEEDBACK: s->p[P_PH_FEEDBACK] = value; break;
    case KSP_EP_RV2_TYPE: s->p[P_RV2_TYPE] = value; break;
    case KSP_EP_RV2_MOD: s->p[P_RV2_MOD] = value; break;
    case KSP_EP_RV2_DIFF: s->p[P_RV2_DIFF] = value; break;
    case KSP_EP_RV_COLOUR: s->p[P_RV_COLOUR] = value; break;
    case KSP_EP_RV_STEREO: s->p[P_RV_STEREO] = value; break;
    case KSP_EP_IRC_ER_LR_BOUNDARY: s->p[P_IRC_BOUNDARY] = value; break;
    case KSP_EP_IRC_AUTO_GAIN: s->p[P_IRC_AUTOGAIN] = value; break;
    case KSP_EP_IRC_REVERSE: s->p[P_IRC_REVERSE] = value; break;
    default: break;
  }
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
  float *buf[2];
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
  slot_ir_free(s);
  s->ir_len = (int)outn;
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
  double dry = ksp_gain(s->p[P_DRY]), wet = ksp_gain(s->p[P_GAIN]);
  int preframes, i;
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
  int ch, i;
  double fc;
  filter_coeffs(s, rate);
  if (s->f_kind == 1) { /* lowpass at the top is a wire */
    fc = 20.0 * pow(1000.0, kclamp(s->p[P_CUTOFF], 0, 1000000) / 1000000.0);
    if (fc >= 0.45 * rate - 1e-6 && s->p[P_RESONANCE] <= 0) return;
  }
  for (ch = 0; ch < 2; ch++) {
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

static void delay_run(KFxSlot *s, float *l, float *r, int n, double bpm, double rate, int legacy) {
  double tsec = delay_seconds(s, legacy, bpm, rate);
  double fb = kclamp(s->p[legacy ? P_DL_FEEDBACK : P_RDL_FEEDBACK] / 1000000.0, 0, 0.98) * 0.98;
  double lowv = kclamp(s->p[legacy ? P_DL_DAMPING : P_RDL_LOWCUT] / 1000000.0, 0, 1);
  double highv = legacy ? 1.0 - kclamp(s->p[P_DL_DAMPING] / 1000000.0, 0, 1)
                        : kclamp(s->p[P_RDL_HIGHCUT] / 1000000.0, 0, 1);
  double lc_hz, hc_hz, lpk, hpk, dry, wet, depth, rate_hz, sat;
  int stereo = 1, ping = 0, i, ch;
  double d0, d1;
  if (!s->dl[0]) { if (!slot_alloc_delay(s, rate)) return; }
  lc_hz = legacy ? 20.0 : (20.0 + lowv * 800.0);
  hc_hz = legacy ? 800.0 + highv * 19200.0 : (800.0 + highv * 19200.0);
  lc_hz = kclamp(lc_hz, 10.0, 0.45 * rate); hc_hz = kclamp(hc_hz, lc_hz + 10.0, 0.45 * rate);
  lpk = 1.0 - exp(-2.0 * KFX_PI * lc_hz / rate);          /* one-pole high-pass coefficient */
  hpk = 1.0 - exp(-2.0 * KFX_PI * hc_hz / rate);          /* one-pole low-pass coefficient */
  dry = ksp_gain(s->p[P_DRY]);
  wet = ksp_gain(s->p[P_GAIN]);
  depth = kclamp(s->p[P_RDL_DEPTH] / 1000000.0, 0, 1);
  rate_hz = 0.05 + kclamp(s->p[P_RDL_RATE] / 1000000.0, 0, 1) * 8.0;
  sat = kclamp(s->p[P_RDL_SATURATION] / 1000000.0, 0, 1);
  if (!legacy) { stereo = s->p[P_RDL_STEREO] > 0.5; ping = s->p[P_RDL_PINGPONG] > 0.5; }
  d0 = kclamp(tsec * rate, 1.0, (double)s->dlen - 2.0);
  d1 = stereo ? kclamp(d0 * 1.02 + 3.0, 1.0, (double)s->dlen - 2.0) : d0;
  for (i = 0; i < n; i++) {
    float in[2]; double rd[2];
    double lf = 0;
    if (!s->running) { slot_clear_state(s); s->running = 1; }
    s->lfo_phase += rate_hz / rate;
    if (s->lfo_phase >= 1.0) s->lfo_phase -= 1.0;
    lf = sin(2.0 * KFX_PI * s->lfo_phase) * depth * 0.005 * rate;
    rd[0] = delay_tap(s, 0, d0 + lf);
    rd[1] = delay_tap(s, 1, d1 + lf);
    in[0] = l[i]; in[1] = r[i];
    l[i] = (float)(in[0] * dry + rd[0] * wet);
    r[i] = (float)(in[1] * dry + rd[1] * wet);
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
      x = (float)(in[ch] + (ping ? s->fb_lp[1 - ch] : s->fb_lp[ch]) * fb);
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
    float out = c->b[c->i];
    c->last = kflush(out * (1.0f - s->rev_damp) + c->last * s->rev_damp);
    c->b[c->i] = kflush(in + c->last * s->rev_fb);
    if (++c->i >= c->n) c->i = 0;
    sum += out;
  }
  for (k = 0; k < KFX_NAP; k++) {
    KfxAp *a = &s->ap[side][k];
    float b = a->b[a->i], out = b - sum;
    a->b[a->i] = kflush(sum + b * 0.5f);
    if (++a->i >= a->n) a->i = 0;
    sum = out;
  }
  return sum;
}

static void reverb_run(KFxSlot *s, float *l, float *r, int n, double rate, int is_irc) {
  double room, damp, predelay_s, lp_hz, hp_hz, dry, wet;
  float lpk, hpk;
  int i, preframes;
  if (is_irc && s->ir_len > 0) { ir_run(s, l, r, n, rate); return; }
  if (!s->comb[0][0].b) { if (!slot_alloc_reverb(s, rate)) return; }
  if (is_irc) {
    double ler = kclamp(s->p[P_IRC_LEN_ER] / 1000000.0, 0, 1);
    double llr = kclamp(s->p[P_IRC_LEN_LR] / 1000000.0, 0, 1);
    double lper = kclamp(s->p[P_IRC_LP_ER] / 1000000.0, 0, 1);
    double lplr = kclamp(s->p[P_IRC_LP_LR] / 1000000.0, 0, 1);
    double hper = kclamp(s->p[P_IRC_HP_ER] / 1000000.0, 0, 1);
    double hplr = kclamp(s->p[P_IRC_HP_LR] / 1000000.0, 0, 1);
    room = kclamp(llr * 0.7 + ler * 0.3, 0, 1);
    damp = 0.2;
    predelay_s = kclamp(s->p[P_IRC_PREDELAY] / 1000000.0, 0, 1) * KFX_PRE_MAX;
    lp_hz = 200.0 * pow(100.0, kclamp(lplr * 0.7 + lper * 0.3, 0, 1));
    hp_hz = 20.0 + kclamp(hplr * 0.7 + hper * 0.3, 0, 1) * 1980.0;
  } else {
    room = kclamp(s->p[P_RV2_TIME] / 1000000.0, 0, 1);
    damp = kclamp(s->p[P_RV2_DAMPING] / 1000000.0, 0, 1) * 0.8;
    predelay_s = kclamp(s->p[P_RV2_PREDELAY] / 1000000.0, 0, 1) * KFX_PRE_MAX;
    lp_hz = 200.0 * pow(100.0, kclamp(s->p[P_RV2_HIGHCUT] / 1000000.0, 0, 1));
    hp_hz = 20.0 + kclamp(s->p[P_RV2_LOWSHELF] / 1000000.0, 0, 1) * 1980.0;
  }
  lp_hz = kclamp(lp_hz, 200.0, 0.45 * rate);
  hp_hz = kclamp(hp_hz, 10.0, 0.45 * rate);
  lpk = (float)(1.0 - exp(-2.0 * KFX_PI * hp_hz / rate));
  hpk = (float)(1.0 - exp(-2.0 * KFX_PI * lp_hz / rate));
  dry = ksp_gain(s->p[P_DRY]);
  wet = ksp_gain(s->p[P_GAIN]);
  s->rev_fb = (float)(0.7 + 0.28 * room);
  s->rev_damp = (float)damp;
  preframes = (int)(predelay_s * rate + 0.5);
  if (preframes >= s->prelen) preframes = s->prelen - 1;
  if (!s->running) { slot_clear_state(s); s->running = 1; }
  for (i = 0; i < n; i++) {
    float inl = l[i], inr = r[i], sum, ol, orr;
    double wl, wr;
    /* pre-delayed mono input */
    s->pre[0][s->prei] = inl; s->pre[1][s->prei] = inr;
    {
      int ri = s->prei - preframes; if (ri < 0) ri += s->prelen;
      sum = (s->pre[0][ri] + s->pre[1][ri]) * 0.015f;
    }
    if (++s->prei >= s->prelen) s->prei = 0;
    wl = reverb_side(s, 0, sum);
    wr = reverb_side(s, 1, sum);
    /* low/high pass on the wet signal */
    s->rev_lp[0] = kflush((float)(s->rev_lp[0] + hpk * (wl - s->rev_lp[0])));
    s->rev_hp[0] = kflush((float)(s->rev_hp[0] + lpk * (s->rev_lp[0] - s->rev_hp[0])));
    ol = (float)(s->rev_lp[0] - s->rev_hp[0]);
    s->rev_lp[1] = kflush((float)(s->rev_lp[1] + hpk * (wr - s->rev_lp[1])));
    s->rev_hp[1] = kflush((float)(s->rev_hp[1] + lpk * (s->rev_lp[1] - s->rev_hp[1])));
    orr = (float)(s->rev_lp[1] - s->rev_hp[1]);
    l[i] = (float)(inl * dry + ol * wet);
    r[i] = (float)(inr * dry + orr * wet);
  }
}

/* ---- chorus / flanger / phaser / gainer ---- */

static void chorus_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double dry = ksp_gain(s->p[P_DRY]), wet = ksp_gain(s->p[P_GAIN]);
  double depth = kclamp(s->p[P_CH_DEPTH] / 1000000.0, 0, 1);
  double speed = kclamp(s->p[P_CH_SPEED] / 1000000.0, 0, 1);
  double phase = kclamp(s->p[P_CH_PHASE] / 1000000.0, 0, 1);
  double hz = 0.05 + speed * 5.0;
  int i, ch;
  if (!s->dl[0]) { if (!slot_alloc_delay(s, rate)) return; }
  if (!s->running) { slot_clear_state(s); s->running = 1; }
  for (i = 0; i < n; i++) {
    float in[2] = { l[i], r[i] }, out[2];
    s->lfo_phase += hz / rate;
    if (s->lfo_phase >= 1.0) s->lfo_phase -= 1.0;
    for (ch = 0; ch < 2; ch++) {
      double ph = s->lfo_phase + (ch ? phase : 0.0);
      double lf = sin(2.0 * KFX_PI * ph);
      double d = (0.012 + depth * 0.008 * lf) * rate;
      float rd;
      if (d < 1.0) d = 1.0;
      if (d > (double)s->dlen - 2.0) d = (double)s->dlen - 2.0;
      rd = delay_tap(s, ch, d);
      out[ch] = (float)(in[ch] * dry + rd * wet);
      s->dl[ch][s->dw] = kflush(in[ch]);
    }
    if (++s->dw >= s->dlen) s->dw = 0;
    l[i] = out[0]; r[i] = out[1];
  }
}

static void flanger_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double dry = ksp_gain(s->p[P_DRY]), wet = ksp_gain(s->p[P_GAIN]);
  double depth = kclamp(s->p[P_FL_DEPTH] / 1000000.0, 0, 1);
  double speed = kclamp(s->p[P_FL_SPEED] / 1000000.0, 0, 1);
  double phase = kclamp(s->p[P_FL_PHASE] / 1000000.0, 0, 1);
  double fb = kclamp(s->p[P_FL_FEEDBACK] / 1000000.0, 0, 0.95) * 0.95;
  double hz = 0.05 + speed * 5.0;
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
      double d = (0.001 + depth * 0.005 * lf) * rate;
      float rd;
      if (d < 1.0) d = 1.0;
      if (d > (double)s->dlen - 2.0) d = (double)s->dlen - 2.0;
      rd = delay_tap(s, ch, d);
      out[ch] = (float)(in[ch] * dry + rd * wet);
      s->dl[ch][s->dw] = kflush(in[ch] + rd * (float)fb);
    }
    if (++s->dw >= s->dlen) s->dw = 0;
    l[i] = out[0]; r[i] = out[1];
  }
}

static void phaser_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double dry = ksp_gain(s->p[P_DRY]), wet = ksp_gain(s->p[P_GAIN]);
  double depth = kclamp(s->p[P_PH_DEPTH] / 1000000.0, 0, 1);
  double speed = kclamp(s->p[P_PH_SPEED] / 1000000.0, 0, 1);
  double phase = kclamp(s->p[P_PH_PHASE] / 1000000.0, 0, 1);
  double fb = kclamp(s->p[P_PH_FEEDBACK] / 1000000.0, 0, 0.95) * 0.9;
  double hz = 0.05 + speed * 5.0;
  int i, ch, k;
  if (!s->running) { slot_clear_state(s); s->running = 1; }
  for (i = 0; i < n; i++) {
    float in[2] = { l[i], r[i] }, out[2];
    s->lfo_phase += hz / rate;
    if (s->lfo_phase >= 1.0) s->lfo_phase -= 1.0;
    for (ch = 0; ch < 2; ch++) {
      double ph = s->lfo_phase + (ch ? phase : 0.0);
      double lf = 0.5 + 0.5 * sin(2.0 * KFX_PI * ph);
      double hz_ap = 250.0 + depth * (600.0 + 1600.0 * lf);
      double t = tan(KFX_PI * kclamp(hz_ap, 20.0, 0.4 * rate) / rate);
      double a = (t - 1.0) / (t + 1.0);
      double x = in[ch] + s->ph_fb[ch] * fb;
      double y = x;
      for (k = 0; k < 4; k++) {
        double z = s->ph_z[ch][k];
        double ny = -a * y + z;
        s->ph_z[ch][k] = (float)(y - a * ny);
        y = ny;
      }
      if (fabs(y) < 1e-18) y = 0;
      s->ph_fb[ch] = (float)y;
      out[ch] = (float)(in[ch] * dry + y * wet);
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
  double lp = exp(-2.0 * KFX_PI * (20000.0 - 16000.0 * warm) / rate);
  double makeup = 1.0 / (drive > 1.0 ? drive : 1.0);
  int i;
  for (i = 0; i < n; i++) {
    double a = l[i], b = r[i];
    s->tp_lp[0] = s->tp_lp[0] * lp + a * (1.0 - lp);
    s->tp_lp[1] = s->tp_lp[1] * lp + b * (1.0 - lp);
    a = tanh(a * drive) * makeup + (s->tp_lp[0] - a) * warm * 0.3;
    b = tanh(b * drive) * makeup + (s->tp_lp[1] - b) * warm * 0.3;
    l[i] = (float)a; r[i] = (float)b;
  }
}
static void limiter_run(KFxSlot *s, float *l, float *r, int n, double rate) {
  double in = pow(10.0, eq_norm_db(s->p[P_LIM_IN], 18.0) / 20.0);
  double rel = kclamp(s->p[P_LIM_REL] / 1000000.0, 0.0, 1.0);
  double att = 1.0 - exp(-1.0 / (0.001 * rate));
  double rls = 1.0 - exp(-1.0 / ((0.02 + rel * 1.5) * rate));
  double thr = 0.95;
  int i;
  for (i = 0; i < n; i++) {
    double a = l[i] * in, b = r[i] * in;
    double pk = fabs(a) > fabs(b) ? fabs(a) : fabs(b);
    int ch;
    for (ch = 0; ch < 2; ch++) {
      double g = s->lim_gain[ch], want = pk > thr ? thr / pk : 1.0;
      if (want < g) g += (want - g) * att;
      else g += (want - g) * rls;
      if (g < 0.0) g = 0.0;
      s->lim_gain[ch] = g;
      if (ch == 0) a *= g; else b *= g;
    }
    l[i] = (float)a; r[i] = (float)b;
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

/* ---- chain ---- */

static void kfx_run_slot(KFxSlot *s, float *l, float *r, int n, double bpm, double rate) {
  switch (s->type) {
    case KSP_EFX_FILTER: filter_run(s, l, r, n, rate); break;
    case KSP_EFX_STEREO: stereo_run(s, l, r, n); break;
    case KSP_EFX_REPLIKA: delay_run(s, l, r, n, bpm, rate, 0); break;
    case KSP_EFX_DELAY: delay_run(s, l, r, n, bpm, rate, 1); break;
    case KSP_EFX_IRC: reverb_run(s, l, r, n, rate, 1); break;
    case KSP_EFX_REVERB2: case KSP_EFX_REVERB: reverb_run(s, l, r, n, rate, 0); break;
    case KSP_EFX_CHORUS: chorus_run(s, l, r, n, rate); break;
    case KSP_EFX_FLANGER: flanger_run(s, l, r, n, rate); break;
    case KSP_EFX_PHASER: phaser_run(s, l, r, n, rate); break;
    case KSP_EFX_GAINER: gainer_run(s, l, r, n); break;
    case KSP_EFX_INVERTER: inverter_run(s, l, r, n); break;
    case KSP_EFX_SOLID_GEQ: eq3_run(s, l, r, n, rate); break;
    case KSP_EFX_PLATEREVERB: case KSP_EFX_RAUM: reverb_run(s, l, r, n, rate, 0); break;
    case KSP_EFX_TAPE_SAT: tape_run(s, l, r, n, rate); break;
    case KSP_EFX_LIMITER: case KSP_EFX_LIMITER_TC: case KSP_EFX_COMPRESSOR:
      limiter_run(s, l, r, n, rate); break;
    case KSP_EFX_DISTORTION: case KSP_EFX_DSTORTION: case KSP_EFX_SKREAMER:
      tape_run(s, l, r, n, rate); break;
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
    apply_out_gain(s, l, r, n);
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
    apply_out_gain(s, tmp_l, tmp_r, n);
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
