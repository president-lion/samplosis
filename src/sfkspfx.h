/* sfkspfx.h: the instrument insert effect chain of a script-driven preset (KSP set_engine_par effect slots).
   Slots 0..7 are processed in order on the script's stereo mix. Supported effect kinds: filters, stereo width,
   delay (Replika/legacy) and reverb (convolution/RV2 approximated with an algorithmic reverb). */
#ifndef SFKSPFX_H
#define SFKSPFX_H
#include "sfksp.h"

typedef struct KspFx KspFx;

KspFx *kspfx_new(double rate, int max_block);
void kspfx_free(KspFx *fx);
void kspfx_clear(KspFx *fx);                              /* every tail and filter state back to silence */
void kspfx_set_type(KspFx *fx, int slot, int type);       /* KSP_EFX_* */
void kspfx_set_bypass(KspFx *fx, int slot, int bypass);
int kspfx_type(const KspFx *fx, int slot);                /* KSP_EFX_NONE when empty */
void kspfx_set_param(KspFx *fx, int slot, int par, double value);  /* KSP_EP_* effect parameters */
/* Load a convolution impulse response into an IRC slot (planar float samples, channel after channel). The slot
   should be KSP_EFX_IRC; its previous IR is replaced. Returns 0 on failure. */
int kspfx_set_ir(KspFx *fx, int slot, const float *data, int chans, long frames, int src_rate);
void kspfx_process(KspFx *fx, float *l, float *r, int n, double bpm);
/* process send-bus slots in parallel: each wet return is added to l/r using tmp buffers (no dry through) */
void kspfx_process_sends(KspFx *fx, float *l, float *r, int n, double bpm, float *tmp_l, float *tmp_r);
int kspfx_active(const KspFx *fx);                        /* at least one slot has a sound-changing effect */

#endif
