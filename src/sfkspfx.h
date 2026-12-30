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
int kspfx_bypass(const KspFx *fx, int slot);
void kspfx_set_param(KspFx *fx, int slot, int par, double value);  /* KSP_EP_* effect parameters */
double kspfx_get_param(const KspFx *fx, int slot, int par);        /* stored value, or 0 for unknown */
/* Load a convolution impulse response into an IRC slot (planar float samples, channel after channel). The slot
   should be KSP_EFX_IRC; its previous IR is replaced. Returns 0 on failure. */
int kspfx_set_ir(KspFx *fx, int slot, const float *data, int chans, long frames, int src_rate);
void kspfx_process(KspFx *fx, float *l, float *r, int n, double bpm);
/* Same as kspfx_process, and a non-bypassed Send Levels slot also taps the signal at its place in the chain
   into send_l/send_r. Those are 8 stereo planes of stride floats (plane k at k * stride), writing at off. */
void kspfx_process_tap(KspFx *fx, float *l, float *r, int n, double bpm,
                       float *send_l, float *send_r, int stride, int off);
/* Process send-bus slots in parallel, adding only their wet returns to l/r (using tmp_l/tmp_r scratch). Each slot
   reads its input from send_l/send_r at slot * stride + off; stride 0 means every slot reads the same input. */
void kspfx_process_sends(KspFx *fx, float *l, float *r, int n, double bpm,
                         const float *send_l, const float *send_r, int stride, int off,
                         float *tmp_l, float *tmp_r);
int kspfx_active(const KspFx *fx);                        /* at least one slot has a sound-changing effect */
int kspfx_has_send_levels(const KspFx *fx);               /* at least one Send Levels slot exists */

#endif
