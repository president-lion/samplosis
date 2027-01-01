/* sfsynth.c: the SoundFont player. It holds the 16 MIDI channels and their state, picks each channel's preset,
   allocates and steals voices (sfvoice.c), and mixes them into 16 stereo outputs. It also reads and writes its
   state lines and has a test render.

   Threads and the contract that keeps fonts safe:
   - The audio thread (smp_synth_midi, process, reset) never allocates, locks, waits or touches the disk. Its
     only kernel calls are the loader's SetEvent inside smp_sf_use. (The one exception is the offline test
     render, which waits for the loader on purpose so its output is exact.)
   - The main thread loads fonts and applies state. It hands things to the audio thread three ways:
     1. Parameters: atomic doubles, read at the start of every block.
     2. The mode, preset, channel, pinned presets and outputs: a seqlock. The audio thread copies them at the
        start of a block only when the copy is whole, and otherwise keeps the last one.
     3. The font: smp_synth_load publishes the new font's pointer. At its next block the audio thread kills
        every voice of the old font at once (each releases its sample), drops the old font's preset use
        counts, and makes the new font current. The old font goes on a retired list with the block counter
        (epoch) of that moment. smp_synth_collect closes it only after two more blocks have finished and the
        audio thread no longer has it as current. So a font is never closed while a voice holds its samples or
        its presets are counted as used.
   - smp_synth_free is called on the main thread while nothing processes (after the plugin's deactivate). It
     kills every voice at once (each releases its sample), drops every use count, and only then closes the
     fonts. smp_sf_close joins the loader thread when the last font goes, so it must never run inside
     DllMain or process detach. Free is therefore never called from there either.
   - The presets of the state's sf_used line are used (smp_sf_use) by the main thread when the state loads. They
     are released once, by whichever side gets there first: the audio thread 10 s after the first note-on it gets
     (a project loads long before Play is pressed), at smp_synth_reset or when the player goes dormant (the
     sampler plays), or the main thread when the next state or font replaces them. A small state word decides
     who does it. The plugin's reset on stop, seek and loop is smp_synth_flush, which keeps them.

   Region conditions (SmpSfCond, as sfzformat.com defines the SFZ opcodes; the SF2 family leaves them at "always",
   so its regions play exactly as before). Their state is per channel, in fixed arrays inside the synth, and in
   the round-robin counters, which smp_synth_load sizes on the main thread (see Seq below). An event looks only at
   the regions that cover its key (the font's key index, sf_key_regions), and skips the passes its preset can't
   need (no release regions, nothing that stops other voices).
   - trigger: attack regions start at note-on only, release regions at note-off only. first plays only when no
     other key of the channel is down, legato only when one is (keys physically down, keyswitches aside).
   - Round robin (seq_len, seq_pos): a counter per round-robin set (sf_finish_regions: one preset's regions with
     the same key and velocity ranges and the same conditions but seq_pos), per channel. It advances once per
     note-on (or note-off, for release triggers) on which the set is otherwise eligible, and the region plays when
     (the count before that note % seq_len) + 1 == seq_pos, so the first note plays seq_pos 1. There is a counter
     for every set of the font's largest preset. The counters start again on a GM, GS or XG reset, a font change
     and a channel's preset change; they are kept across a host's stop, seek and loop (smp_synth_flush), so a song
     that stops and plays on keeps cycling.
   - Random (lorand, hirand): one draw in [0, 1) per note-on (xorshift32, seeded the same in every new synth;
     smp_synth_test_seed), shared by every region of the note; a region plays when lorand <= draw < hirand (or
     hirand is 1 or more). A note's release triggers use its note-on's draw.
   - Keyswitches: a region's sw_last key (sw_lokey..sw_hikey alone switches nothing, as in sfizz) sets the
     channel's last keyswitch; those keys never sound (sf_preset_swmask). sw_last plays when the last keyswitch (or, before any since the
     channel's preset was chosen, the region's sw_default) is that key; sw_down and sw_up test whether that key is
     down now (any key, a keyswitch or not); sw_previous whether the channel's previous note-on (keyswitches too)
     was that key.
   - CC ranges (locc): each controller within its range at the moment the region would start.
   - Release triggers: at note-off, or when the sustain pedal (or the sostenuto that caught the key) lets go, with
     the note-on's velocity and the time from the note-on to then (rt_decay, rt_linear; sfvoice.c). They count against the
     voice limit and can be stolen, but no note-off or pedal releases them: they play their sample through its own
     envelope (one whose sample loops is released at once, so it can't drone on). A key struck again while its
     release waits for the pedal drops that waiting release: the new note's own note-off (or the pedal after it)
     plays one, timed from the new strike, and a pedal let go while the key is down plays none. All Notes Off and
     Sound Off drop waiting releases without playing them.
   - Crossfades that put a note at 0 start no voice at all.
   - group and off_by: a region starting in group G stops this channel's voices whose region has off_by G (off_by
     0 is none), with that voice's off_mode: fast is the 5 ms kill, normal its release. SF2's exclusive classes
     work as before beside them.
   - Crossfades and amp_veltrack: a fixed gain worked out when the voice starts (sfvoice.c).
   - polyphony and note_polyphony (SFZ): before a region starts, while its group already has that many voices
     sounding on the channel (not released or fading), or that many on its key, the oldest stops by its own
     off_mode (poly_limit).
   - one_shot (SFZ loop_mode=one_shot): note-offs and the pedals don't release the voice (release_voice); an
     off_by stop with off_mode normal and the polyphony limits do (stop_voice), and kills always do. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "sf2.h"
#include "sfvoice.h"
#include "sffx.h"
#include "sfstream.h"
#include "sfdsfx.h"
#include "sfksp.h"
#include "sfkspfx.h"
#include "sfnkx.h"
#include "decode.h"

#define NCH 16
#define NOUT 16
#define MAXV 1088                 /* the voice array, allocated once: more than sf_voices' top (1024), so
                                     voices stolen at the limit still have slots to fade out in */
#define MAXEV 4096                /* queued MIDI events per block */
#define MAXUSED 1024              /* presets in an sf_used line */
#define KILL_MS 5.0               /* a stolen or killed voice fades out over this */
#define PENDING_MS 1000           /* a voice waiting for its sample is dropped after this much real time (not in an
                                     offline render, which never drops one) */
#define HOLD_SECONDS 10.0         /* sf_used presets are let go this long after the first note-on after the state
                                     loaded (a project loads long before Play is pressed) */
#define G_START 0                 /* startAddrsOffset */
#define G_STARTCOARSE 4           /* startAddrsCoarseOffset */
#define G_PAN 17                  /* pan (-500..500) */
#define G_FC 8                    /* initialFilterFc (absolute cents) */
#define G_Q 9                     /* initialFilterQ (centibels) */
#define G_ATTACK_VOLENV 34
#define G_HOLD_VOLENV 35
#define G_DECAY_VOLENV 36
#define G_SUSTAIN_VOLENV 37
#define G_RELEASE_VOLENV 38
#define G_EXCL 57                 /* exclusiveClass */
#define OFFLINE_STEP 256          /* an offline render with streaming voices plays at most this many frames between
                                     looks at the rings (fewer at high pitches: see render) */
#define COLLECT_WAIT_MS 200       /* collect waits this long for the streamer, else tries again on its next call */
#define NPAR (SMP_NALLPARAMS - SMP_NPARAMS)
#define KSLOTS SF_KNOB_PRESETS     /* knobbed presets of a font that keep values (Decent Sampler) */
#define KLAYERS SF_KNOB_LAYERS    /* layers of a knobbed preset the knobs reach (sfds.c bakes the rest) */
#define KSHOWN 16                 /* knobs the window shows */
#define G_MODES 54                /* sampleModes */

enum { V_FREE, V_PENDING, V_LIVE };
enum { EV_MSG, EV_SYSRESET, EV_RESET, EV_NOTE_CTRL };
enum { NE_NONE, NE_VOL_DB, NE_PAN, NE_TUNE_CENTS, NE_VIBRATO, NE_EXPRESSION, NE_BRIGHTNESS };
enum { MODE_ONE = 0, MODE_ALL = 1 };
/* who has the sf_used presets: nobody, held (either side may release), the main thread or the audio thread
   releasing them right now */
enum { U_NONE = 0, U_HELD = 1, U_MAIN = 3, U_AUDIO = 4 };

typedef struct { int at, kind; uint8_t b[3]; int x, y, z; int ekind; double eval; } Ev;

/* KSP UI control values saved with the project: one immutable snapshot per change is published through Cfg
   (main thread writes, audio thread reads at script configuration). Entries are a script slot, control name and value. */
typedef struct { int slot; char name[64]; double value; } KspUiOverEntry;
typedef struct { int n; KspUiOverEntry e[1]; } KspUiOverSnap;

typedef struct {
  int mode;                       /* MODE_ONE or MODE_ALL */
  int bank, program;              /* one mode's preset */
  int channel;                    /* one mode: 0 every channel, else 1..16 */
  int pin[NCH];                   /* all mode: (bank << 16) | program the channel always plays, or -1 */
  int out[NCH];                   /* all mode: the channel's output, 0..15 */
  const KspUiOverSnap *uiover;    /* KSP UI control values to restore */
} Cfg;

static int pin_pack(int bank, int program) { return (bank << 16) | (program & 0xFFFF); }
static int pin_bank(int v) { return (v >> 16) & 0xFFFF; }
static int pin_program(int v) { return v & 0xFFFF; }

typedef struct ScriptCtx ScriptCtx;

typedef struct {
  SmpSfChan c;                    /* what the modulators read */
  int msb, lsb;                   /* bank select as it came in */
  int bank, program;              /* taken at the last program change (bank select acts then, as MIDI says) */
  int preset;                     /* the public preset index this channel uses (smp_sf_use), or -1 */
  int rpn_msb, rpn_lsb, nrpn;     /* the selected parameter; 127/127 is none */
  int nrpn_msb, nrpn_lsb, rpn_val, nrpn_val;  /* current parameter number and accumulated data entry */
  int range_semis, range_cents, fine14;   /* RPN 0 and RPN 1 as their data entry registers */
  /* region conditions (see the top) */
  uint8_t held[128];              /* keys down now, the pedals aside */
  uint8_t on_vel[128];            /* each key's last note-on velocity, for its release triggers */
  uint64_t on_at[128];            /* and its frame on the synth's clock */
  float rnd[128];                 /* and its random draw */
  uint8_t rel_wait[128];          /* a note-off came while a pedal held the key: its release triggers wait */
  uint8_t ksost[128];             /* the sostenuto pedal caught the key */
  uint8_t cc_set[128];            /* controllers given a value (script, MIDI, set_cc) */
  int sw_last;                    /* the last keyswitch pressed, -1 none */
  int prev_key;                   /* the previous note-on's key, -1 none */
  int drum;                       /* the channel plays drums (a drum bank asked for, or its preset's bank): not
                                     panned by key */
  int amb_started;                /* the preset this channel's ambient (trigger=ambient) voices play, -1 none */
  ScriptCtx *scr;                 /* KSP runtime for a script-driven preset, NULL otherwise */
} Chan;

/* Round-robin counters: n per channel (by the channel preset's set ids) and n event stamps, in one allocation.
   smp_synth_load makes a bigger one, on the main thread, when a font needs more sets than the last held, and
   publishes it before the font; the audio thread takes it with the font. Old ones stay until smp_synth_free, so
   the audio thread never uses a freed one (sizes only grow, so there are few). */
typedef struct { int n; uint32_t *stamp, *last; uint32_t seq[1]; } Seq;

typedef struct {
  int st;                         /* V_FREE, V_PENDING (waiting for its sample) or V_LIVE */
  int chan, key, vel;
  int keydown;                    /* the key is still held */
  int sost;                       /* sostenuto caught this note */
  int excl;                       /* the region's exclusive class */
  int rt;                         /* a release trigger: no note-off or pedal releases it */
  double held;                    /* a release trigger's seconds held, else -1 (kept for a pending start) */
  uint64_t age;                   /* when it started; smaller is older */
  const SmpSfRegion *reg;         /* the region a pending voice waits to start */
  ULONGLONG since;                 /* when a pending voice began to wait (GetTickCount64, real time) */
  uint64_t vid;                   /* this start's own number, so a partner link can be checked */
  int partner; uint64_t partner_vid;   /* the other half of a stereo pair (SmpSfCond.pair), -1 none */
  uint32_t ev;                    /* the note event (serial) that started it */
  int kslot;                      /* its channel's knobbed preset (Decent Sampler) when it started, or -1 */
  int keydelta;                   /* its key less the channel's previous note-on key (0 with none): SFZ's CC140 */
  int ambient;                    /* an ambient (trigger=ambient) voice: no note releases it */
  int script;                     /* a KSP play_note voice, released by its script event rather than a MIDI key */
  int script_ev;                  /* index of its ScriptEvent */
  ScriptCtx *script_ctx;          /* its channel's script */
  int script_group;               /* template NKI group */
  double script_transpose;        /* extra semitones from group tuning and the event */
  float script_base_gain;         /* the region's gain before group/mod/event volume */
  float script_lfo_applied;       /* group LFO gain last folded into cond_gain */
  float script_cc_factor;         /* NKI group controller->volume curves last folded into cond_gain */
  int script_base_pan;            /* template region's pan (SF2 units) */
  int8_t script_pair_side;        /* 0 mono/not a stereo pair, -1 left, +1 right */
  SmpSfRegion dyn;                /* the script voice's own copy of its template region */
  SmpFont *script_font;           /* a user-zone sample's minimal font, else NULL */
  SmpSfxDsp script_eq;            /* runtime 3-band group EQ for this voice */
  const SmpSfxDsp *script_eq_base;/* the region's original second filter/EQ, if any */
} Slot;

/* A decoded KSP user-zone sample wrapped as a one-sample SmpFont so the regular voice player can render it. */
typedef struct ScriptUserFont {
  const KspUserZone *uz;
  int version;
  SmpFont font;
  SmpSfSample sh;
  SfPcm pcm;
  volatile LONG voices[1];
  struct SfPcm *pcm_ptr[1];
  float *buf;
  struct ScriptUserFont *next;
} ScriptUserFont;

#define KSP_MAX_EV 128

typedef struct {
  int active, started, stopped;
  int id, key, vel, zone_id;
  double offset_us, length_us;
  double tune_semi, vol_gain, pan_sf2;
  double custom[4];               /* $EVENT_PAR_0..3 */
  uint32_t marks;                 /* $MARK_1..28 bits */
  double stop_at;                 /* clock frame when its duration ends, or -1 */
  int voice_count;
  uint8_t *mask;                  /* per-group allow bits (see ScriptCtx.mask_bytes) */
} ScriptEvent;

/* an incoming MIDI note event's parameters, kept from note-on through release (same $EVENT_ID) */
typedef struct {
  int used, active;
  int id, key, vel, rel_vel;
  double custom[4];
  uint32_t marks;
} ExtEvent;

/* last value written to an engine parameter, so get_engine_par returns what set_engine_par was given:
   scripts poll get_engine_par in while(...) wait(...) loops after setting a parameter */
typedef struct { int par, group, slot, bus; double val; } EpEntry;
#define EP_EMPTY 0x7fffffff
#define ZONE_OV_UNSET 0x7fffffff

/* the internal modulators scripts find with find_mod() */
enum {
  KSPMOD_GLOBAL_ADSR = 1, KSPMOD_VOL_ENV_TABLE, KSPMOD_TABLE_VOL, KSPMOD_ENV_AHDSR,
  KSPMOD_CV_PAN, KSPMOD_CV_PITCH, KSPMOD_LFO_SINE, KSPMOD_XY_HPF, KSPMOD_XY_LPF,
  KSPMOD_TABLE_PAN, KSPMOD_TABLE_CUTOFF, KSPMOD_TABLE_LFO,
  KSPMOD_VEL_VOLUME, KSPMOD_PB_PITCH
};
#define KSPMOD_GENERIC_BASE 64

typedef struct { char *name; int size, is_str; int *vals; char *sval; } PgsKey;

struct ScriptCtx {
  struct SmpSynth *s;
  int chan, preset, ngroups, mask_bytes;
  const KspPart *part;            /* scripted part metadata for this channel's preset */
  KspState *sts[KSP_MAX_SCRIPT_SLOTS];
  int nst, cur_slot;
  int fx_only;                    /* no script slots: normal voices route through this channel's saved engine FX */
  char persist_buf[160];          /* an overridden persistent value, for read_persistent_var during init */
  PgsKey *pgs; int npgs, cappgs;
  KspHost host;
  float *group_gain, *group_tune, *group_pan;
  float *group_fc, *group_q;
  float *group_mod_adsr, *group_mod_venv, *group_mod_tvol;
  float *group_cvpan_int, *group_cvpan;
  uint8_t *group_cvpan_inv, *group_pan_tbl;
  float *group_cvpitch_int, *group_cvpitch;
  uint8_t *group_cvpitch_inv;
  float *group_cut_mod, *group_xy_lpf, *group_xy_hpf;
  float *group_att, *group_hold, *group_dec, *group_sus, *group_rel;
  float *group_lfo_freq, *group_lfo_depth;
  uint8_t *group_lfo_bypass;
  float *group_vel_int;           /* velocity->volume modulator intensity 0..1, -1 until set */
  float *group_pb_range;          /* pitch-bend->pitch modulator intensity (stored) */
  float *gmod_int;                /* per named NKI modulator intensity (KSPMOD_GENERIC_BASE + index) */
  /* per-group insert slots (8 slots per group) and the stereo modeller width per group */
  uint8_t *gslot_type, *gslot_sub, *gslot_bypass;
  float *gslot_fc, *gslot_q;
  float *group_stereo;
  /* three-band group EQ (gain/frequency/bandwidth per band, normalized 0..1e6) */
  float *group_eq_gain, *group_eq_freq, *group_eq_bw;
  uint8_t *group_eq_used;
  /* group and instrument-bus routing / amp state */
  int *group_out;                 /* -1 instrument output, -2 bypass instrument inserts, 0..63 output, BUS_OFFSET+b bus */
  uint8_t *group_phase_inv, *group_lr_swap;
  float *gslot_send;              /* per group/slot: 8 Send Levels values */
  KspFx **gfx;                    /* per-group non-inline insert effect chains (lazy, ngroups entries) */
  float *grp_l, *grp_r;           /* per-group polyphonic mix buffers, ngroups * buf_stride */
  KspFx *bfx[16];                 /* instrument bus insert chains */
  float bus_gain[16], bus_pan[16];
  int bus_out[16];
  uint8_t bus_phase_inv[16], bus_lr_swap[16];
  int explicit_sends;             /* a Send Levels module / parameter was set up anywhere in this script */
  float global_fc, global_q;
  float master_gain, master_pan, master_tune;
  uint8_t *group_allow;
  uint8_t *group_purged;          /* 1 when the group's samples are purged (get_purge_state 0) */
  KspFx *kfx;                     /* instrument insert effect chain (slots 0..7) */
  KspFx *mfx;                     /* main-bus effect chain (slots 0..7) */
  KspFx *sfx;                     /* send-bus effects (bus 0, slots 0..7), each slot a parallel return */
  float *bus_l, *bus_r;           /* this script's stereo mix before its effect chain */
  float *send_l, *send_r;         /* scratch for the send bus returns */
  float *byp_l, *byp_r;           /* instrument-bus mix bypassing the instrument insert chain */
  float *vox_l, *vox_r;           /* scratch for one group voice while routing */
  float *ibus_l, *ibus_r;         /* 16 instrument-bus input buffers, stride buf_stride */
  float *dir_l, *dir_r;           /* NOUT direct-output buffers, stride buf_stride */
  float *sndin_l, *sndin_r;       /* 8 explicit Send Levels inputs, stride buf_stride */
  int buf_stride;                 /* frames per routed buffer plane (frame 0 is the block start) */
  ScriptEvent ev[KSP_MAX_EV];
  uint8_t *masks;
  EpEntry *ep; int nep, epcap;
  uint32_t next_id;
  int live_events;
  int auto_ev[128];               /* event id of the default note-on per held key (scripts that don't ignore it) */
  ExtEvent xev[KSP_MAX_EV];       /* incoming MIDI note events by id (same id on note and release) */
  int note_ev_id[128];            /* active incoming note id per key */
  int note_eid, note_ignored;     /* the MIDI event being delivered to the script, and whether it was ignored */
  int note_key, note_vel;         /* possibly changed by change_note/change_velo in that callback */
  double note_vol_gain, note_tune_semi, note_pan_sf2;
  int slots[MAXV]; int nslots;
  char folder_buf[1024];          /* get_folder() result */
  uint8_t zone_sample_buf[1024];  /* zone_sample() result */
  int *zone_ov;                   /* nzones * KSP_ZP_COUNT zone parameter overrides, ZONE_OV_UNSET none */
  int *loop_ov;                   /* nzones * 8 * KSP_LP_NPARAMS loop overrides, ZONE_OV_UNSET none */
  ScriptUserFont *ufonts;         /* user-zone sample wrappers made for this script context */
};

/* published KSP UI snapshots, read on the main thread: all controls of the chosen scripted channel, including hidden
   ones (the window filters visible controls) */
typedef struct {
  char label[128], script_title[96], name[64];
  int kind, script, sym, visible, is_int;
  double lo, hi, step, value;
  int item_start, item_count;
} KspUiCtlSnap;
typedef struct { char label[128]; double value; int visible; } KspUiItemSnap;
typedef struct KspUiSnap {
  struct KspUiSnap *next;
  const SmpFont *font;
  int chan, preset, nctl, nitem, nunlabeled;
  KspUiCtlSnap *ctl;
  KspUiItemSnap *item;
} KspUiSnap;

#define KUI_Q 4096
typedef struct { int chan, slot, sym; char name[64]; double value; } KspUiReq;
typedef struct { int n, cap; KspUiOverEntry *e; } KspUiOverList;
typedef struct { KspUiOverSnap *p; LONG64 a0; } KspUiRet;

typedef struct { SmpFont *f; LONG64 a0; } Retired;

/* Decent Sampler's effects chains for one load of a font: one per knobbed preset slot that has <effects> (NULL for
   the others). Made on the main thread with the load, taken by the audio thread with the font (only when made for
   the font it plays), retired by the next load and freed once the audio thread has let go of it. */
typedef struct { const SmpFont *f; SfDsChain *c[KSLOTS]; LONG64 a0; } Chains;

struct SmpSynth {
  double rate; int max_block;
  volatile LONG64 p[NPAR];        /* parameters 31..34, any thread */

  /* main thread */
  char path[1024];                /* the loaded font's path as given */
  SmpFont *font;                  /* the font loaded last (owns one reference) */
  Retired *ret; int nret, cret;   /* replaced fonts, each owning one reference */
  Cfg mcfg;                       /* the main thread's copy of the configuration */

  /* hand-offs */
  SmpFont *volatile want;         /* the font the audio thread should play */
  SmpFont *volatile cur;          /* the font the audio thread plays (written by it) */
  volatile LONG64 epoch;          /* blocks finished */
  volatile LONG cfg_seq;          /* odd while the main thread writes cfg_shared */
  Cfg cfg_shared;
  volatile LONG used_state;       /* U_* */
  volatile LONG used_left;        /* frames until the audio thread lets the sf_used presets go */
  volatile LONG used_armed;       /* the countdown runs: a note-on came after the state loaded */
  SmpFont *used_font; int used[MAXUSED]; int nused;
  volatile LONG chan_preset[NCH]; /* the channels' presets, for writing sf_used (-1 none) */

  /* audio thread */
  Cfg cfg; LONG cfg_seen;
  Chan ch[NCH];
  SmpSfVoice *v; Slot *sl;
  uint64_t age;
  uint64_t protect;               /* during a note-on: voices this old or newer were started by it (0: none) */
  uint64_t clock;                 /* frames processed so far */
  uint64_t now;                   /* the frame of the event being handled, on that clock */
  long long ext_event;            /* ids given to real MIDI events for KSP's $EVENT_ID */
  uint32_t rng;                   /* xorshift32 state for the random draw */
  uint32_t serial;                /* note events so far: a round-robin set advances once per event */
  uint64_t vid;                   /* voice starts so far (Slot.vid) */
  const SmpSfRegion *last_reg; int last_slot; uint64_t last_vid;   /* this event's last start, for stereo pairs */
  Seq *sq;                        /* the counters the audio thread uses (taken with the font), or NULL */
  Seq *volatile sq_want;          /* the newest counters smp_synth_load made (main thread writes) */
  Seq **sq_all; int nsq;          /* every Seq made, freed by smp_synth_free (main thread) */
  Ev ev[MAXEV]; int nev;
  float *rev, *cho;               /* effect sends of output 1, one block at a time */
  SmpSfFx *fx;                    /* the reverb and chorus: their output joins output 1 before sf_volume */
  double gain;                    /* the volume gain at the end of the last block */
  int offline;                    /* wait for the loader (the offline test render) */
  volatile LONG render_offline;   /* wait for the loader (the host renders offline: smp_synth_set_offline) */
  int test_wait;                  /* render_test's waiting, on by default */
  int dormant;                    /* the player isn't playing (smp_synth_skip: the sampler plays). The channels'
                                     presets aren't used (their samples can be freed), but chan_preset still says
                                     what each channel would play; the next process uses them again */
  volatile LONG peak;
  /* streaming: the streamer thread and its rings, made when the first font with long samples loads (main thread)
     and kept until free; the voice slots are its slots */
  SfStream *volatile st;
  volatile LONG underruns;
  volatile LONG underruns_onset;  /* of those, the ones of voices whose first streamed read hadn't come yet */
  /* Decent Sampler's knobs (sfknob.h). The values, for the font's first KSLOTS knobbed presets in public order:
     doubles any thread writes (the window, the state, the audio thread for a bound CC), each write counted in
     kgen. smp_synth_load_font writes the new font's values after publishing it, and the audio thread writes a CC's
     only while the font it plays is the one wanted, so a load's values are never overwritten by the font before. */
  volatile LONG64 kval[KSLOTS][SF_KNOB_MAX];
  volatile LONG kgen;
  /* audio thread: the playing font's knobbed presets (public index and description), the kgen last applied, and
     what the values work out to: each layer's gain (linear) and tuning (cents), which voices point at */
  int nks; int kpub[KSLOTS]; const SfKnobs *kk[KSLOTS];
  LONG kseen;
  float lgain[KSLOTS][KLAYERS + 1], lcents[KSLOTS][KLAYERS + 1];
  float lfx[KSLOTS][KLAYERS + 1][SF_LFX_N];   /* each layer's group filters and envelope (sf_knobs_levels_ex) */
  float kmod[KSLOTS][SF_MOD_MAX * SF_MP_N];   /* each slot's modulators' values */
  /* their effects chains: the newest load's (main thread writes), the one the audio thread plays (it writes), the
     retired ones (main thread), each slot's stereo bus (max_block frames) and the host's tempo (any thread) */
  Chains *volatile chs_want, *volatile chs;
  Chains **chret; int nchret, cchret;
  float *bus[KSLOTS][2];
  volatile LONG64 bpm;
  volatile LONG transport_running;
  volatile LONG64 song_pos_ticks, song_pos_frame, bar_start_ticks;
  volatile LONG sig_num, sig_den;
  volatile LONG transport_edge;   /* 1 start, 2 stop; delivered as on listener at the next block */
  /* KSP UI controls: main-thread overrides (saved in the project), published immutable copies retired after the
     audio thread has moved on, the queue of live changes to apply, and the latest snapshot the audio thread published */
  KspUiOverList kuiover;
  KspUiOverSnap *kuiover_pub;
  KspUiRet *kuiret; int nkuiret, ckuiret;
  KspUiReq *kui_q; volatile LONG kui_wr, kui_rd;
  KspUiSnap *volatile kui_pub;
  KspUiSnap *kui_cur;             /* main thread: newest snapshot adopted (or the preview built before audio runs) */
  int kui_dirty;                  /* audio thread: a script's UI metadata/value changed */
};

static void script_channel_configure(SmpSynth *s, int c);
static void script_channel_free(SmpSynth *s, int c);
static void script_finalize_events(SmpSynth *s, int c);
static void script_block_tick(SmpSynth *s);
static void script_channel_flush(SmpSynth *s, int c);
static void script_note(SmpSynth *s, int c, int on, int key, int vel);
static void script_control(SmpSynth *s, int c, int cc, int val);
static int script_controller_ignored(ScriptCtx *sc);
static void update_chan(SmpSynth *s, int c);
static void script_poly_at(SmpSynth *s, int c, int note, int val);
static void script_rpn(SmpSynth *s, int c, int is_nrpn, int addr, int val);
static void script_update_slot_gain(ScriptCtx *sc, int at);
static int script_slot_pan(const ScriptCtx *sc, const Slot *t);
static void script_update_event_pan(ScriptCtx *sc, int ei);
static float draw(SmpSynth *s);
static int region_seq_random_ok(SmpSynth *s, int c, const SmpSfRegion *r, float rnd);
static float script_mod_gain(const ScriptCtx *sc, int group);
static float script_lfo_factor(const ScriptCtx *sc, int group);
static double script_cc_gain(const ScriptCtx *sc, int group);
static float clamp01(float x);
static void ksp_ui_over_sync(SmpSynth *s, int publish_cfg);
static void ksp_ui_queue(SmpSynth *s, int chan, int slot, int sym, const char *name, double value);
static void ksp_ui_apply_cfg_overrides(SmpSynth *s, ScriptCtx *sc);
static int ksp_ui_apply_requests(SmpSynth *s);
static void ksp_ui_flush(SmpSynth *s);
static void ksp_ui_snap_free(KspUiSnap *snap);
static KspUiSnap *ksp_ui_snap_build(KspFont *kf, KspState **sts, int nst, const SmpFont *font, int chan, int preset);
static void ksp_ui_main_free(SmpSynth *s);
static void ksp_ui_over_reset(SmpSynth *s);
static void ksp_ui_main_invalidate(SmpSynth *s);
static int script_slot_fc(const ScriptCtx *sc, int group);
static int script_slot_filt(const ScriptCtx *sc, int group);
static int script_slot_q(const ScriptCtx *sc, int group);
static int ksp_env_tc(float v, double max_sec);
static int ksp_sustain_cb(float v);
static void script_update_group_filter(ScriptCtx *sc, int group);
static void script_update_group_pan(ScriptCtx *sc, int group);
static void script_update_group_width(ScriptCtx *sc, int group);
static int script_group_eff_filter(const ScriptCtx *sc, int group, float *fc, float *q);
static void script_set_slot_filter(ScriptCtx *sc, Slot *t);
static void script_slot_apply_eq(ScriptCtx *sc, Slot *t);
static void script_update_group_eq(ScriptCtx *sc, int group);
static int script_slot_pan(const ScriptCtx *sc, const Slot *t);
static const KspZoneMeta *script_zone_meta(const ScriptCtx *sc, int zi);
static int zone_ov_get(const ScriptCtx *sc, int zi, int par, int def);

static double clampd(double x, double lo, double hi) { return x < lo ? lo : x > hi ? hi : x; }

/* ---- parameters ---- */
static LONG64 bits_of(double v) { LONG64 b; memcpy(&b, &v, 8); return b; }
static double param(const SmpSynth *s, int id) { LONG64 b = s->p[id - SMP_NPARAMS]; double v; memcpy(&v, &b, 8); return v; }

SMP_API void smp_synth_set_param(SmpSynth *s, int id, double v) {
  const SmpParamInfo *pi;
  if (!s || id < SMP_NPARAMS || id >= SMP_NALLPARAMS || v != v) return;
  pi = smp_param_info(id);
  InterlockedExchange64(&s->p[id - SMP_NPARAMS], bits_of(clampd(v, pi->lo, pi->hi)));
}

SMP_API void smp_synth_set_tempo(SmpSynth *s, double bpm) {
  if (!s || bpm != bpm) return;
  InterlockedExchange64(&s->bpm, bits_of(clampd(bpm, 20, 999)));
}
SMP_API void smp_synth_set_transport(SmpSynth *s, int running, double song_pos_ticks, int sig_num,
                                     int sig_den, double bar_start_ticks) {
  int was;
  if (!s) return;
  was = s->transport_running ? 1 : 0;
  running = running ? 1 : 0;
  if (sig_num < 1 || sig_num > 64) sig_num = 4;
  if (!(sig_den == 1 || sig_den == 2 || sig_den == 4 || sig_den == 8 || sig_den == 16 || sig_den == 32))
    sig_den = 4;
  if (song_pos_ticks != song_pos_ticks) song_pos_ticks = 0;
  if (bar_start_ticks != bar_start_ticks) bar_start_ticks = 0;
  s->song_pos_ticks = (LONG64)llround(song_pos_ticks);
  s->song_pos_frame = (LONG64)s->clock;
  s->bar_start_ticks = (LONG64)llround(bar_start_ticks);
  s->sig_num = sig_num; s->sig_den = sig_den;
  s->transport_running = running;
  if (running != was) s->transport_edge = running ? 1 : 2;
}

SMP_API double smp_synth_get_param(const SmpSynth *s, int id) {
  if (id < SMP_NPARAMS || id >= SMP_NALLPARAMS) return 0;
  return s ? param(s, id) : smp_param_info(id)->def;
}

/* ---- Decent Sampler's knobs ---- */

static double kget(const SmpSynth *s, int slot, int k) { LONG64 b = s->kval[slot][k]; double v; memcpy(&v, &b, 8); return v; }
static void kput(SmpSynth *s, int slot, int k, double v) { InterlockedExchange64(&s->kval[slot][k], bits_of(v)); InterlockedIncrement(&s->kgen); }

/* font f's knobbed presets that keep values: their public indices and descriptions, at most KSLOTS (either thread:
   the font's description never changes) */
static int knob_slots(const SmpFont *f, int *pub, const SfKnobs **kk) {
  int i, n = 0, np = f ? smp_sf_preset_count(f) : 0;
  if (!f || !f->knobs) return 0;
  for (i = 0; i < np && n < KSLOTS; i++) {
    const SfKnobs *k = f->knobs[f->order[i]];
    if (!k || (!k->nknob && !k->nfx && !k->nmod)) continue;
    pub[n] = i; kk[n] = k; n++;
  }
  return n;
}

/* audio thread: the slot of public preset pub in the playing font, or -1 */
static int kslot_of(const SmpSynth *s, int pub) {
  int i;
  for (i = 0; i < s->nks; i++) if (s->kpub[i] == pub) return i;
  return -1;
}

static double kvalue(const SfKnob *n, double v) { return sf_knob_value(n, v); }

/* audio thread: every slot's layer gains and tunings from the values now (sf_knobs_levels), its effects' bound
   parameters set in its chain, and the voices that point at them told */
static void knob_apply(SmpSynth *s) {
  int sl, i, j;
  for (sl = 0; sl < s->nks; sl++) {
    const SfKnobs *k = s->kk[sl];
    double vals[SF_KNOB_MAX];
    for (i = 0; i < k->nknob; i++) vals[i] = kget(s, sl, i);
    sf_knobs_levels_ex(k, vals, k->nlayer < KLAYERS ? k->nlayer : KLAYERS, s->lgain[sl], s->lcents[sl], s->lfx[sl],
                       s->kmod[sl]);
    if (!s->chs || !s->chs->c[sl]) continue;
    for (i = 0; i < k->nknob; i++) {           /* an effect's parameter: its chain's */
      const SfKnob *n = &k->knob[i];
      float v = (float)kvalue(n, vals[i]);
      for (j = 0; j < n->nb; j++)
        if (n->b[j].target == SF_KT_FX && n->b[j].param != SF_FXP_LEVEL &&
            (n->b[j].state < 0 || (int)floor(v + 0.5) == n->b[j].state))   /* a button's: in its state */
          sf_chain_set(s->chs->c[sl], n->b[j].fx, n->b[j].param, sf_trans(&n->b[j].tr, v, n->lo, n->hi));
    }
  }
  for (i = 0; i < MAXV; i++)
    if (s->sl[i].st == V_LIVE && s->v[i].lgain) smp_sfv_update(&s->v[i], &s->ch[s->sl[i].chan].c);
}

/* audio thread: a CC on channel c (whose preset is pub) moves the knobs it is bound to; 1 when it moved any */
static int knob_cc(SmpSynth *s, int pub, int n, int v) {
  int sl = kslot_of(s, pub), i, any = 0;
  const SfKnobs *k;
  if (sl < 0 || s->want != s->cur) return 0;
  k = s->kk[sl];
  if (!((k->bound[n >> 3] >> (n & 7)) & 1)) return 0;
  for (i = 0; i < k->ncc; i++) {
    const SfKnob *kn;
    float x;
    if (k->cc[i].cc != n) continue;
    kn = &k->knob[k->cc[i].knob];
    x = sf_trans(&k->cc[i].tr, v / 127.0f, 0, 1);
    kput(s, sl, k->cc[i].knob, kvalue(kn, x));
    any = 1;
  }
  return any;
}

/* ---- configuration hand-off (seqlock) ---- */
static void cfg_default(Cfg *c) {
  int i;
  memset(c, 0, sizeof *c);
  c->mode = MODE_ALL;
  for (i = 0; i < NCH; i++) { c->pin[i] = -1; c->out[i] = 0; }
}

static void cfg_publish(SmpSynth *s) {
  InterlockedIncrement(&s->cfg_seq);           /* odd: being written */
  _ReadWriteBarrier();
  memcpy(&s->cfg_shared, &s->mcfg, sizeof s->mcfg);
  _ReadWriteBarrier();
  InterlockedIncrement(&s->cfg_seq);           /* even: whole */
}

/* audio thread: 1 when a new configuration was taken */
static int cfg_take(SmpSynth *s) {
  LONG a = s->cfg_seq; Cfg c;
  if (a == s->cfg_seen || (a & 1)) return 0;
  MemoryBarrier();
  memcpy(&c, &s->cfg_shared, sizeof c);
  MemoryBarrier();
  if (s->cfg_seq != a) return 0;                /* written meanwhile: keep the last one this block */
  s->cfg = c; s->cfg_seen = a;
  return 1;
}

/* ---- channels ---- */
static void chan_controllers(Chan *h) {    /* Reset All Controllers, as GM's recommended practice (RP-015) has it */
  int k;
  h->c.cc[1] = 0; h->c.cc[11] = 127;
  for (k = 64; k <= 67; k++) h->c.cc[k] = 0;
  h->c.bend = 8192; h->c.pressure = 0;
  for (k = 0; k < 128; k++) h->c.poly[k] = 0;
  smp_sf_chan_notes_reset(&h->c);
  h->rpn_msb = h->rpn_lsb = 127; h->nrpn = 0;
  h->nrpn_msb = h->nrpn_lsb = 0; h->rpn_val = h->nrpn_val = 0;
}

static void chan_defaults(Chan *h) {        /* power on, and the GM, GS and XG resets */
  int keep = h->preset;
  memset(h, 0, sizeof *h);
  h->preset = keep;
  smp_sf_chan_notes_reset(&h->c);
  h->c.cc[7] = 100; h->c.cc[8] = 64; h->c.cc[10] = 64; h->c.cc[11] = 127;
  h->cc_set[7] = h->cc_set[8] = h->cc_set[10] = h->cc_set[11] = 1;
  h->c.cc[91] = 40;                         /* GM2's (and FluidSynth's) default reverb send */
  h->cc_set[91] = 1;
  h->c.bend = 8192; h->c.bend_range_cents = 200;
  h->range_semis = 2; h->range_cents = 0; h->fine14 = 8192;
  h->rpn_msb = h->rpn_lsb = 127;
  h->sw_last = h->prev_key = -1;           /* the condition state too: no keys, keyswitch or counters */
  h->amb_started = -1;                     /* no ambient voices yet */
}

/* SFZ's set_ccN: the font's starting controller values, after every reset (power on, the system resets, Reset All
   Controllers, a stop or seek) and when the font comes in, so a region gated on a controller (locc/hicc) or scaled
   by one (gain_ccN) starts where the instrument means it to */
static void font_ccs(const SmpSynth *s, Chan *h) {
  const SmpFont *f = s->cur;
  int k;
  if (!f || !f->has_cc_init) return;
  for (k = 0; k < 128; k++) if (f->cc_init[k] >= 0) { h->c.cc[k] = (uint8_t)f->cc_init[k]; h->cc_set[k] = 1; }
}

/* the condition state that names keys and set ids of the font: on a font change, all of it */
static void chan_cond_reset(Chan *h) {
  memset(h->held, 0, sizeof h->held); memset(h->rel_wait, 0, sizeof h->rel_wait); memset(h->ksost, 0, sizeof h->ksost);
  h->sw_last = h->prev_key = -1;
}

/* the round-robin counters of channel c (c < 0: every channel) start again */
static void seq_clear(SmpSynth *s, int c) {
  Seq *q = s->sq;
  if (!q || q->n <= 0) return;
  if (c < 0) {
    memset(q->seq, 0, sizeof(uint32_t) * (size_t)q->n * NCH);
    memset(q->last, 0, sizeof(uint32_t) * (size_t)q->n * NCH);
  } else {
    memset(q->seq + (size_t)c * q->n, 0, sizeof(uint32_t) * (size_t)q->n);
    memset(q->last + (size_t)c * q->n, 0, sizeof(uint32_t) * (size_t)q->n);
  }
}

static int listens(const SmpSynth *s, int c) {
  return s->cfg.mode == MODE_ALL || s->cfg.channel == 0 || s->cfg.channel - 1 == c;
}

static int out_of(const SmpSynth *s, int c) { return s->cfg.mode == MODE_ALL ? s->cfg.out[c] : 0; }

static int has_bank(const SmpFont *f, int bank) {
  int i, n = smp_sf_preset_count(f), b;
  for (i = 0; i < n; i++) if (smp_sf_preset_info(f, i, &b, NULL, NULL, 0) && b == bank) return 1;
  return 0;
}

/* the program fallback: the exact bank and program; then bank 0 with the same program (for drums, a bank of 127
   or more: bank 128 with the same program, as XG's kits are numbered, then bank 128 program 0); then the first
   preset in the font */
static int lookup(const SmpFont *f, int bank, int program, int drum) {
  int p = smp_sf_find_preset(f, bank, program);
  if (p < 0 && drum) p = smp_sf_find_preset(f, 128, program);
  if (p < 0) p = drum ? smp_sf_find_preset(f, 128, 0) : smp_sf_find_preset(f, 0, program);
  if (p < 0 && smp_sf_preset_count(f) > 0) p = 0;
  return p;
}

/* the preset channel c should play now, or -1; *drum: it asks for drums */
static int want_preset(const SmpSynth *s, int c, int *drum) {
  const SmpFont *f = s->cur; const Chan *h = &s->ch[c]; int bank;
  *drum = 0;
  if (!f) return -1;
  if (s->cfg.mode == MODE_ONE) {
    if (!listens(s, c)) return -1;
    *drum = s->cfg.bank >= 127;
    return lookup(f, s->cfg.bank, s->cfg.program, *drum);
  }
  if (s->cfg.pin[c] >= 0) {
    bank = pin_bank(s->cfg.pin[c]);
    *drum = bank >= 127;
    return lookup(f, bank, pin_program(s->cfg.pin[c]), *drum);
  }
  bank = h->bank;
  if (c == 9 && bank != 127 && bank != 128) bank = 128;   /* channel 10: drums unless a drum bank came in */
  *drum = bank >= 127;
  return lookup(f, bank, h->program, *drum);
}

/* use the channel's new preset and release the old one (smp_sf_use; safe on the audio thread) */
static void resolve(SmpSynth *s, int c) {
  Chan *h = &s->ch[c]; int drum, p = want_preset(s, c, &drum), b = 0, pr = 0;
  if (p >= 0 && smp_sf_preset_info(s->cur, p, &b, &pr, NULL, 0) && b >= 127) drum = 1;   /* a kit, however reached */
  h->drum = drum;
  if (p == h->preset) return;
  if (h->scr) script_channel_free(s, c);
  if (p >= 0) smp_sf_use(s->cur, p, 1);
  if (h->preset >= 0) smp_sf_use(s->cur, h->preset, -1);
  h->preset = p;
  seq_clear(s, c);                            /* set ids are the preset's own */
  h->sw_last = -1;                            /* so the new preset's sw_default applies */
  InterlockedExchange(&s->chan_preset[c], p);
  if (p >= 0 && s->cur && s->cur->ksp && ksp_font_preset_part((KspFont *)s->cur->ksp, p))
    script_channel_configure(s, c);
}

static void resolve_all(SmpSynth *s) { int c; for (c = 0; c < NCH; c++) resolve(s, c); }

/* ---- voices ---- */
static int sounding(const SmpSynth *s, int i) { return s->sl[i].st == V_LIVE && !s->v[i].killing; }

static void script_slot_gone(SmpSynth *s, int i);
static void slot_free(SmpSynth *s, int i) {
  if (s->sl[i].st != V_FREE) script_slot_gone(s, i);
  s->sl[i].st = V_FREE;
}

static void kill_voice(SmpSynth *s, int i, double ms) {
  if (s->sl[i].st == V_PENDING) { slot_free(s, i); return; }
  if (s->sl[i].st != V_LIVE) return;
  smp_sfv_kill(&s->v[i], ms);
  if (!s->v[i].live) slot_free(s, i);
}

/* the other half of slot i's stereo pair, while it is still that voice; -1 when there is none */
static int partner_of(const SmpSynth *s, int i) {
  int k = s->sl[i].partner;
  if (k < 0 || k >= MAXV || s->sl[k].st == V_FREE || s->sl[k].vid != s->sl[i].partner_vid) return -1;
  return k;
}

/* a note-off or a pedal's let-go: a one-shot region (SFZ loop_mode=one_shot) ignores it, even while pending */
static void release_voice(SmpSynth *s, int i) {
  if (s->sl[i].reg && s->sl[i].reg->cond.one_shot) return;
  if (s->sl[i].st == V_PENDING) { slot_free(s, i); return; }
  if (s->sl[i].st == V_LIVE) smp_sfv_release(&s->v[i]);
}

/* a stop by another region (off_by with off_mode normal, or a polyphony limit): the release, one-shots too */
static void stop_voice(SmpSynth *s, int i) {
  if (s->sl[i].st == V_PENDING) { slot_free(s, i); return; }
  if (s->sl[i].st == V_LIVE) smp_sfv_off(&s->v[i]);
}

/* how loud a voice counts for stealing. One still in its delay or attack is judged by the level it is rising
   to (its attenuation), not by its envelope so far, or every new note of a chord would look the quietest. */
static double steal_level(const SmpSfVoice *v) {
  if (!v->released && v->venv.stage <= SMP_SFV_ATTACK) return v->atten_gain * (v->killing ? v->fade : 1);   /* delay, attack */
  return smp_sfv_level(v);
}

/* the voice to steal: released voices first, then the quietest, then the oldest. Never one the note-on being
   handled has just started (as FluidSynth does), so a chord or a layered note keeps all its voices. */
static int victim(const SmpSynth *s, int except) {
  int i, best = -1, brel = 0; double blev = 0;
  for (i = 0; i < MAXV; i++) {
    int rel; double lev;
    if (i == except || s->sl[i].ambient || !sounding(s, i) || (s->protect && s->sl[i].age >= s->protect)) continue;
    rel = s->v[i].released; lev = steal_level(&s->v[i]);
    if (best < 0 || rel > brel || (rel == brel && (lev < blev || (lev == blev && s->sl[i].age < s->sl[best].age)))) {
      best = i; brel = rel; blev = lev;
    }
  }
  return best;
}

/* keeps the sounding voices within sf_voices, voice `except` (just started) aside */
static void limit(SmpSynth *s, int except) {
  int i, n = 0, lim = (int)param(s, SMP_P_SF_VOICES);
  for (i = 0; i < MAXV; i++) if (sounding(s, i)) n++;
  while (n > lim) {
    int k = victim(s, except), pk;
    if (k < 0) break;
    pk = partner_of(s, k);
    kill_voice(s, k, KILL_MS);
    n--;
    if (pk >= 0 && pk != except && sounding(s, pk)) { kill_voice(s, pk, KILL_MS); n--; }   /* a pair goes together */
  }
  if (n > s->peak) s->peak = n;
}

/* a free slot: an unused one, else the oldest fading voice, else a victim, ended at once */
static int free_slot(SmpSynth *s) {
  int i, k = -1;
  for (i = 0; i < MAXV; i++) if (s->sl[i].st == V_FREE) return i;
  for (i = 0; i < MAXV; i++)
    if (s->sl[i].st == V_LIVE && s->v[i].killing && (k < 0 || s->sl[i].age < s->sl[k].age)) k = i;
  if (k < 0) for (i = 0; i < MAXV; i++) if (s->sl[i].st == V_PENDING) { k = i; break; }
  if (k < 0) k = victim(s, -1);
  if (k < 0) return -1;
  {
    int pk = partner_of(s, k);
    if (pk >= 0) kill_voice(s, pk, KILL_MS);              /* its other half fades with it */
  }
  kill_voice(s, k, 0);
  slot_free(s, k);
  return k;
}

/* starts slot i's region; 1 when it sounds */
static int try_start(SmpSynth *s, int i) {
  Slot *t = &s->sl[i];
  if (!smp_sfv_start(&s->v[i], t->script_font ? t->script_font : s->cur, t->reg, t->key, t->vel, &s->ch[t->chan].c, s->rate,
                     floor(param(s, SMP_P_SF_TRANSPOSE) + 0.5) + (t->script ? t->script_transpose : 0.0),
                     s->st, i, t->held))
    return 0;
  if (t->kslot >= 0 && t->kslot < s->nks && t->reg->cond.layer && t->reg->cond.layer <= KLAYERS) {
    int L = t->reg->cond.layer;               /* its knobbed layer's gain, tuning and filters, and the modulators, live */
    smp_sfv_set_layer(&s->v[i], &s->lgain[t->kslot][L], &s->lcents[t->kslot][L], s->lfx[t->kslot][L],
                      s->kk[t->kslot]->nmod ? s->kmod[t->kslot] : NULL, &s->ch[t->chan].c);
  }
  if (t->keydelta && s->v[i].nfx) { s->v[i].keydelta = t->keydelta; smp_sfv_update(&s->v[i], &s->ch[t->chan].c); }
  if (t->rt && ((t->reg->gen[G_MODES] & 3) == 1 || (t->reg->gen[G_MODES] & 3) == 3))
    smp_sfv_release(&s->v[i]);                /* a looping release trigger would never end: released at once */
  /* an offline render waits for the streamer when the note's first frames are past its head */
  if ((s->offline || s->render_offline) && s->st && smp_sfv_needs_ring_now(&s->v[i])) sfs_sync(s->st);
  t->st = V_LIVE;
  t->age = ++s->age;
  limit(s, i);
  return 1;
}

/* one voice stopped by another region (a polyphony limit), by its own off_mode (fast: the 5 ms kill; normal: its
   release), so that it no longer counts as sounding */
static void stop_by_mode(SmpSynth *s, int i) {
  if (s->sl[i].reg && s->sl[i].reg->cond.off_mode == 1 && s->sl[i].st == V_LIVE) {
    smp_sfv_off(&s->v[i]);
    if (!s->v[i].released) kill_voice(s, i, KILL_MS);       /* never loop forever on one that can't release */
  } else kill_voice(s, i, KILL_MS);
  if (s->sl[i].st == V_PENDING) slot_free(s, i);
}


/* ---------------- KSP (script-driven presets) ---------------- */
static double script_now_us(ScriptCtx *sc) {
  return (double)sc->s->now / sc->s->rate * 1e6;
}
static int script_ev_find(ScriptCtx *sc, int id) {
  int i;
  for (i = 0; i < KSP_MAX_EV; i++) if (sc->ev[i].active && sc->ev[i].id == id) return i;
  return -1;
}
static void script_slot_gone(SmpSynth *s, int at) {
  Slot *t = &s->sl[at];
  if (!t->script || !t->script_ctx) return;
  {
    ScriptCtx *sc = t->script_ctx;
    int ei = t->script_ev, k;
    if (ei >= 0 && ei < KSP_MAX_EV && sc->ev[ei].voice_count > 0) {
      sc->ev[ei].voice_count--;
      if (sc->ev[ei].voice_count == 0) {
        sc->ev[ei].stopped = 1;
        sc->ev[ei].active = 0;
      }
    }
    for (k = 0; k < sc->nslots; k++) if (sc->slots[k] == at) { sc->slots[k] = sc->slots[--sc->nslots]; break; }
    t->script_ctx = NULL;
  }
}
static void script_release_event(SmpSynth *s, ScriptCtx *sc, int ei, int kill) {
  ScriptEvent *ev = &sc->ev[ei];
  int i;
  ev->stopped = 1;
  for (i = 0; i < MAXV; i++) {
    Slot *t = &s->sl[i];
    if (t->st == V_FREE || !t->script || t->script_ctx != sc || t->script_ev != ei) continue;
    if (kill) kill_voice(s, i, KILL_MS);
    else release_voice(s, i);
  }
  if (ev->voice_count == 0) ev->active = 0;
}
static void script_gen_addr(int16_t *gen, int fine, int coarse, int64_t v);

static ScriptUserFont *script_user_font(ScriptCtx *sc, const KspUserZone *uz) {
  ScriptUserFont *uf;
  uint32_t i, n;
  int ch;
  if (!sc || !uz || uz->status != KSP_ZS_LOADED || !uz->pcm || uz->frames == 0) return NULL;
  for (uf = sc->ufonts; uf; uf = uf->next)
    if (uf->uz == uz && uf->version == uz->pcm_version) return uf;
  uf = (ScriptUserFont *)calloc(1, sizeof *uf);
  if (!uf) return NULL;
  n = uz->frames; ch = uz->pcm_channels > 0 ? uz->pcm_channels : 1;
  uf->buf = (float *)calloc((size_t)n + 2 * SF_PCM_PAD, sizeof(float));
  if (!uf->buf) { free(uf); return NULL; }
  {
    float *dst = uf->buf + SF_PCM_PAD;
    if (ch == 1) memcpy(dst, uz->pcm, (size_t)n * sizeof(float));
    else {
      for (i = 0; i < n; i++) {
        double v = 0; int c;
        for (c = 0; c < ch; c++) v += uz->pcm[(size_t)c * n + i];
        dst[i] = (float)(v / ch);
      }
    }
  }
  uf->uz = uz; uf->version = uz->pcm_version;
  uf->pcm.frames = n; uf->pcm.head_frames = n;
  uf->pcm.loop_start = 0; uf->pcm.loop_end = 0;
  uf->pcm.is_float = 1; uf->pcm.data = uf->buf + SF_PCM_PAD;
  uf->pcm.rate = (uint32_t)(uz->rate > 0 ? uz->rate : 44100);
  uf->sh.rate = (uint32_t)(uz->rate > 0 ? uz->rate : 44100);
  uf->sh.pitch = 60; uf->sh.correction = 0; uf->sh.type = SF_MONO;
  snprintf(uf->sh.name, sizeof uf->sh.name, "%s", "user zone");
  uf->pcm_ptr[0] = &uf->pcm;
  uf->voices[0] = 0;
  uf->font.shdr = &uf->sh; uf->font.nshdr = 1;
  uf->font.voices = uf->voices;
  uf->font.pcm = (struct SfPcm *volatile *)uf->pcm_ptr;
  uf->next = sc->ufonts; sc->ufonts = uf;
  return uf;
}

static void script_start_user_voice(SmpSynth *s, int c, ScriptCtx *sc, ScriptEvent *ev, int ei,
                                    ScriptUserFont *uf, const KspUserZone *uz, int ui) {
  int grp = uz->par[KSP_ZP_GROUP];
  int at;
  Slot *t;
  float gg;
  if (grp < 0 || grp >= sc->ngroups) return;
  if (!((ev->mask[grp >> 3] >> (grp & 7)) & 1)) return;
  if (sc->group_purged && sc->group_purged[grp]) return;
  gg = sc->group_gain ? sc->group_gain[grp] : 1.0f;
  if (gg <= 0) return;
  at = free_slot(s);
  if (at < 0) return;
  t = &s->sl[at];
  memset(t, 0, sizeof *t);
  t->chan = c; t->key = ev->key; t->vel = ev->vel; t->keydown = 0; t->held = -1; t->rt = 0;
  t->excl = 0; t->vid = ++s->vid; t->ev = s->serial; t->partner = -1; t->kslot = -1;
  t->script = 1; t->script_ev = ei; t->script_ctx = sc; t->script_group = grp;
  t->script_font = &uf->font;
  t->script_transpose = sc->master_tune + sc->group_tune[grp] + sc->group_cvpitch[grp] + ev->tune_semi;
  t->script_pair_side = 0;
  memset(&t->dyn, 0, sizeof t->dyn);
  sf_gen_defaults(t->dyn.gen);
  sf_cond_defaults(&t->dyn.cond);
  t->reg = &t->dyn;
  t->dyn.sample = 0;
  {
    int root = uz->par[KSP_ZP_ROOT_KEY];
    if (root < 0) root = 0; if (root > 127) root = 127;
    t->dyn.gen[58] = (int16_t)root;
  }
  t->dyn.gen[56] = 100;
  {
    int st = uz->par[KSP_ZP_SAMPLE_START], en = uz->par[KSP_ZP_SAMPLE_END];
    int64_t frames = (int64_t)uz->frames;
    if (st < 0) st = 0;
    if ((int64_t)st >= frames) st = frames > 0 ? (int)frames - 1 : 0;
    if (en <= 0 || (int64_t)en > frames) en = (int)frames;
    if ((int64_t)en <= (int64_t)st) en = st + 1;
    if ((int64_t)en > frames) en = (int)frames;
    script_gen_addr(t->dyn.gen, G_START, G_STARTCOARSE, st);
    t->dyn.cond.end_frame = (uint32_t)en;
  }
  {
    int mode = uz->loop[0][KSP_LP_MODE], ls = uz->loop[0][KSP_LP_START], ll = uz->loop[0][KSP_LP_LENGTH];
    int frames = (int)uz->frames, on = (mode >= 1 && mode <= 4);
    int alt = (mode == 2 || mode == 4);
    int lc = uz->loop[0][KSP_LP_COUNT];
    t->dyn.cond.alt_loop = 0;
    t->dyn.cond.loop_count = lc > 0 ? (uint32_t)lc : 0;
    t->dyn.cond.loop_tuning = (float)uz->loop[0][KSP_LP_TUNING];
    t->dyn.cond.loop_xfade_frames = 0;
    {
      int lx = uz->loop[0][KSP_LP_XFADE];
      if (lx > 0 && uz->rate > 0)
        t->dyn.cond.loop_xfade_frames = (uint32_t)llround((double)lx * (double)uz->rate / 1000000.0);
    }
    if (on) {
      if (ls < 0) ls = 0;
      if (ls >= frames) ls = 0;
      if (ll <= 0) ll = frames - ls;
      if (ls + ll > frames) ll = frames - ls;
      if (ll > 1) {
        uf->pcm.loop_start = (uint32_t)ls; uf->pcm.loop_end = (uint32_t)(ls + ll);
        t->dyn.gen[G_MODES] = (mode >= 3) ? 3 : 1;
        t->dyn.cond.alt_loop = alt ? 1 : 0;
      } else { uf->pcm.loop_start = 0; uf->pcm.loop_end = 0; t->dyn.gen[G_MODES] = 0; }
    } else { uf->pcm.loop_start = 0; uf->pcm.loop_end = 0; t->dyn.gen[G_MODES] = 0; }
  }
  {
    double vol = pow(10.0, (double)uz->par[KSP_ZP_VOLUME] / 2000.0);
    int pan = uz->par[KSP_ZP_PAN], tune = uz->par[KSP_ZP_TUNE];
    int p = (int)llround((double)pan * 0.5);
    int semis, cents;
    if (p < -500) p = -500; else if (p > 500) p = 500;
    t->dyn.gen[G_PAN] = (int16_t)p;
    semis = (int)floor((double)tune / 100.0); cents = tune - semis * 100;
    if (semis < -120) semis = -120; else if (semis > 120) semis = 120;
    if (cents < -99) cents = -99; else if (cents > 99) cents = 99;
    t->dyn.gen[51] = (int16_t)semis; t->dyn.gen[52] = (int16_t)cents;
    t->dyn.cond.gain = (float)vol;
  }
  t->dyn.lokey = (uint8_t)(uz->par[KSP_ZP_LOW_KEY] < 0 ? 0 : uz->par[KSP_ZP_LOW_KEY] > 127 ? 127 : uz->par[KSP_ZP_LOW_KEY]);
  t->dyn.hikey = (uint8_t)(uz->par[KSP_ZP_HIGH_KEY] < 0 ? 0 : uz->par[KSP_ZP_HIGH_KEY] > 127 ? 127 : uz->par[KSP_ZP_HIGH_KEY]);
  t->dyn.lovel = (uint8_t)(uz->par[KSP_ZP_LOW_VELO] < 0 ? 0 : uz->par[KSP_ZP_LOW_VELO] > 127 ? 127 : uz->par[KSP_ZP_LOW_VELO]);
  t->dyn.hivel = (uint8_t)(uz->par[KSP_ZP_HIGH_VELO] < 0 ? 0 : uz->par[KSP_ZP_HIGH_VELO] > 127 ? 127 : uz->par[KSP_ZP_HIGH_VELO]);
  t->script_base_pan = t->dyn.gen[G_PAN];
  t->script_eq_base = NULL;
  t->script_base_gain = t->dyn.cond.gain;
  t->script_lfo_applied = script_lfo_factor(sc, grp);
  t->script_cc_factor = (float)script_cc_gain(sc, grp);
  {
    double velgain = 1.0;
    if (sc->group_vel_int && sc->group_vel_int[grp] >= 0) {
      double amt = sc->group_vel_int[grp], v = ev->vel / 127.0;
      if (amt > 1) amt = 1;
      velgain = 1.0 - amt * (1.0 - v * v);
    }
    t->dyn.cond.gain = (float)((double)t->script_base_gain * gg * ev->vol_gain * script_mod_gain(sc, grp) *
                               t->script_lfo_applied * t->script_cc_factor * velgain);
  }
  if (sc->group_att[grp] >= 0) t->dyn.gen[G_ATTACK_VOLENV] = (int16_t)ksp_env_tc(sc->group_att[grp], 15000.0);
  if (sc->group_hold[grp] >= 0) t->dyn.gen[G_HOLD_VOLENV] = (int16_t)ksp_env_tc(sc->group_hold[grp], 15000.0);
  if (sc->group_dec[grp] >= 0) t->dyn.gen[G_DECAY_VOLENV] = (int16_t)ksp_env_tc(sc->group_dec[grp], 15000.0);
  if (sc->group_sus[grp] >= 0) t->dyn.gen[G_SUSTAIN_VOLENV] = (int16_t)ksp_sustain_cb(sc->group_sus[grp]);
  if (sc->group_rel[grp] >= 0) t->dyn.gen[G_RELEASE_VOLENV] = (int16_t)ksp_env_tc(sc->group_rel[grp], 25000.0);
  if (sc->group_fc) script_set_slot_filter(sc, t);
  script_slot_apply_eq(sc, t);
  if (ev->offset_us > 0) {
    int rate = uz->rate > 0 ? uz->rate : (int)(s->rate + 0.5);
    int64_t off = (int64_t)(ev->offset_us * 1e-6 * rate + 0.5);
    int64_t val = (int64_t)t->dyn.gen[G_START] + 32768LL * (int64_t)t->dyn.gen[G_STARTCOARSE] + off;
    int64_t frames = (int64_t)uz->frames;
    if (val < 0) val = 0;
    if (val >= frames) val = frames - 1;
    script_gen_addr(t->dyn.gen, G_START, G_STARTCOARSE, val);
    if ((int64_t)t->dyn.cond.end_frame <= val) t->dyn.cond.end_frame = (uint32_t)(val + 1);
  }
  if (sc->group_pan) t->dyn.gen[G_PAN] = (int16_t)script_slot_pan(sc, t);
  if (ev->voice_count == 0) ev->zone_id = KSP_USER_ZONE_BASE + ui;
  t->st = V_PENDING;
  ev->voice_count++;
  if (sc->nslots < MAXV) sc->slots[sc->nslots++] = at;
  if (!try_start(s, at)) slot_free(s, at);
}

static void script_gen_addr(int16_t *gen, int fine, int coarse, int64_t v) {
  int64_t c = v / 32768;
  if (c > 32767) c = 32767;
  if (c < -32768) c = -32768;
  gen[coarse] = (int16_t)c;
  gen[fine] = (int16_t)(v - c * 32768);
}
static void script_apply_zone_overrides(const ScriptCtx *sc, int zi, const KspZoneMeta *zm, Slot *t) {
  const int *ov;
  int64_t start;
  if (!sc->zone_ov || !zm || zi < 0 || !sc->part || zi >= sc->part->nzones) return;
  ov = sc->zone_ov + (size_t)zi * KSP_ZP_COUNT;
  if (ov[KSP_ZP_ROOT_KEY] != ZONE_OV_UNSET) {
    int v = ov[KSP_ZP_ROOT_KEY];
    if (v < 0) v = 0; if (v > 127) v = 127;
    t->dyn.gen[58] = (int16_t)v;
  }
  if (ov[KSP_ZP_VOLUME] != ZONE_OV_UNSET) {
    double ratio = pow(10.0, (double)(ov[KSP_ZP_VOLUME] - zm->volume) / 2000.0);
    t->dyn.cond.gain = (float)((double)t->dyn.cond.gain * ratio);
  }
  if (ov[KSP_ZP_PAN] != ZONE_OV_UNSET) {
    double p = (double)t->dyn.gen[G_PAN] + (double)(ov[KSP_ZP_PAN] - zm->pan) * 0.5;
    if (p < -500) p = -500; else if (p > 500) p = 500;
    t->dyn.gen[G_PAN] = (int16_t)llround(p);
  }
  if (ov[KSP_ZP_TUNE] != ZONE_OV_UNSET) {
    int total = (int)t->dyn.gen[51] * 100 + (int)t->dyn.gen[52] + (ov[KSP_ZP_TUNE] - zm->tune);
    int semis = (int)floor((double)total / 100.0);
    int cents = total - semis * 100;
    if (semis < -120) semis = -120; else if (semis > 120) semis = 120;
    if (cents < -99) cents = -99; else if (cents > 99) cents = 99;
    t->dyn.gen[51] = (int16_t)semis; t->dyn.gen[52] = (int16_t)cents;
  }
  if (ov[KSP_ZP_SAMPLE_START] != ZONE_OV_UNSET) {
    int64_t cur = (int64_t)t->dyn.gen[G_START] + 32768 * (int64_t)t->dyn.gen[G_STARTCOARSE];
    int64_t v = cur + ((int64_t)ov[KSP_ZP_SAMPLE_START] - (int64_t)zm->sample_start);
    if (v < 0) v = 0;
    script_gen_addr(t->dyn.gen, G_START, G_STARTCOARSE, v);
  }
  if (ov[KSP_ZP_SAMPLE_END] != ZONE_OV_UNSET) {
    int64_t cur = t->dyn.cond.end_frame ? (int64_t)t->dyn.cond.end_frame : (int64_t)zm->sample_end;
    int64_t v = cur + ((int64_t)ov[KSP_ZP_SAMPLE_END] - (int64_t)zm->sample_end);
    start = (int64_t)t->dyn.gen[G_START] + 32768 * (int64_t)t->dyn.gen[G_STARTCOARSE];
    if (v < start + 1) v = start + 1;
    if (v > 0x7FFFFFFF) v = 0x7FFFFFFF;
    t->dyn.cond.end_frame = (uint32_t)v;
  }
  if (ov[KSP_ZP_SAMPLE_MOD_RANGE] != ZONE_OV_UNSET) {
    int v = ov[KSP_ZP_SAMPLE_MOD_RANGE];
    t->dyn.cond.offset_random = (uint32_t)(v < 0 ? 0 : v > 1000000 ? 1000000 : v);
  }
}
static int64_t script_gen_get(const int16_t *gen, int fine, int coarse) {
  return (int64_t)gen[fine] + 32768LL * (int64_t)gen[coarse];
}
static void script_gen_add(int16_t *gen, int fine, int coarse, int64_t d) {
  script_gen_addr(gen, fine, coarse, script_gen_get(gen, fine, coarse) + d);
}
/* Loop edits made by set_loop_par() apply when the zone's voices start: loop points shift the SFZ generators
   by the difference from the zone metadata, and mode/count/tuning/crossfade fill the condition fields. */
static void script_apply_loop_overrides(const ScriptCtx *sc, int zi, const KspZoneMeta *zm, Slot *t) {
  const int *ov;
  int k, any = 0, old_start, old_len, new_start, new_len, old_end, new_end;
  int mode;
  if (!sc->loop_ov || !zm || zi < 0 || !sc->part || zi >= sc->part->nzones) return;
  ov = sc->loop_ov + ((size_t)zi * 8u + 0u) * KSP_LP_NPARAMS;
  for (k = 0; k < KSP_LP_NPARAMS; k++) if (ov[k] != ZONE_OV_UNSET) any = 1;
  if (!any) return;
  old_start = zm->loops[0].present ? zm->loops[0].start : 0;
  old_len = zm->loops[0].present ? zm->loops[0].length : 0;
  if (old_len <= 0 && zm->sample_end > old_start) old_len = zm->sample_end - old_start;
  old_end = old_start + old_len - 1;
  new_start = ov[KSP_LP_START] != ZONE_OV_UNSET ? ov[KSP_LP_START] : old_start;
  new_len = ov[KSP_LP_LENGTH] != ZONE_OV_UNSET ? ov[KSP_LP_LENGTH] : old_len;
  if (new_start < 0) new_start = 0;
  if (new_len <= 0) {
    int frames = sc->part->zone_frames && zi < sc->part->nzones ? (int)sc->part->zone_frames[zi] : zm->sample_end;
    new_len = frames > new_start ? frames - new_start : old_len;
  }
  new_end = new_start + new_len - 1;
  if ((ov[KSP_LP_START] != ZONE_OV_UNSET || ov[KSP_LP_LENGTH] != ZONE_OV_UNSET) && old_len > 0) {
    script_gen_add(t->dyn.gen, 2, 45, (int64_t)new_start - old_start);   /* G_LOOPSTART, G_LOOPSTARTCOARSE */
    script_gen_add(t->dyn.gen, 3, 50, (int64_t)new_end - old_end);       /* G_LOOPEND, G_LOOPENDCOARSE */
  }
  mode = ov[KSP_LP_MODE] != ZONE_OV_UNSET ? ov[KSP_LP_MODE] :
         (zm->loops[0].present ? (zm->loops[0].mode == 2 ? (zm->loops[0].alt ? 4 : 3) :
                                  (zm->loops[0].mode == 1 ? (zm->loops[0].alt ? 2 : 1) : 0)) :
                                (t->dyn.gen[G_MODES] & 3));
  if (ov[KSP_LP_MODE] != ZONE_OV_UNSET) {
    if (mode <= 0) { t->dyn.gen[G_MODES] = 0; t->dyn.cond.alt_loop = 0; }
    else {
      t->dyn.gen[G_MODES] = (int16_t)(mode >= 3 ? 3 : 1);
      t->dyn.cond.alt_loop = (uint8_t)(mode == 2 || mode == 4);
    }
  }
  if (ov[KSP_LP_COUNT] != ZONE_OV_UNSET) {
    int c = ov[KSP_LP_COUNT];
    t->dyn.cond.loop_count = c > 0 ? (uint32_t)c : 0;
  }
  if (ov[KSP_LP_TUNING] != ZONE_OV_UNSET) t->dyn.cond.loop_tuning = (float)ov[KSP_LP_TUNING];
  if (ov[KSP_LP_XFADE] != ZONE_OV_UNSET) {
    int xf = ov[KSP_LP_XFADE];
    int rate = sc->part->zone_rate && zi < sc->part->nzones && sc->part->zone_rate[zi] > 0
                 ? sc->part->zone_rate[zi] : 44100;
    t->dyn.cond.loop_xfade_frames = xf > 0 ? (uint32_t)llround((double)xf * (double)rate / 1000000.0) : 0;
    t->dyn.cond.loop_xfade = 0;
  }
}
static void script_start_event(SmpSynth *s, int c, ScriptCtx *sc, int ei) {
  const KspPart *kp = sc->part;
  ScriptEvent *ev = &sc->ev[ei];
  int k;
  float rnd;
  if (!kp || !ev->active || ev->started) return;
  ev->started = 1;
  s->serial++;
  rnd = draw(s);
  if (ev->length_us > 0) ev->stop_at = (double)(s->now ? s->now : s->clock) + ev->length_us * 1e-6 * s->rate;
  for (k = 0; k < kp->nregions; k++) {
    const SmpSfRegion *r = &kp->regions[k];
    int zi = kp->region_zone ? kp->region_zone[k] : -1;
    const KspZoneMeta *zm = script_zone_meta(sc, zi);
    int baseg = kp->region_group ? kp->region_group[k] : 0;
    int g = zone_ov_get(sc, zi, KSP_ZP_GROUP, baseg);
    if (g < 0 || g >= sc->ngroups) g = baseg;
    int lok = zone_ov_get(sc, zi, KSP_ZP_LOW_KEY, r->lokey);
    int hik = zone_ov_get(sc, zi, KSP_ZP_HIGH_KEY, r->hikey);
    int lov = zone_ov_get(sc, zi, KSP_ZP_LOW_VELO, r->lovel);
    int hiv = zone_ov_get(sc, zi, KSP_ZP_HIGH_VELO, r->hivel);
    int at; Slot *t; float gg;
    if (g < 0 || g >= sc->ngroups) continue;
    if (!((ev->mask[g >> 3] >> (g & 7)) & 1)) continue;
    if (sc->group_purged && sc->group_purged[g]) continue;
    if (ev->key < lok || ev->key > hik || ev->vel < lov || ev->vel > hiv) continue;
    if (!region_seq_random_ok(s, c, r, rnd)) continue;
    gg = sc->group_gain ? sc->group_gain[g] : 1.0f;
    if (gg <= 0) continue;
    at = free_slot(s);
    if (at < 0) break;
    if (ev->voice_count == 0) {
      ev->zone_id = (zi >= 0 && kp->zone_ids && zi < kp->nzones) ? kp->zone_ids[zi] : (zi >= 0 ? zi : 0);
    }
    t = &s->sl[at];
    memset(t, 0, sizeof *t);
    t->chan = c; t->key = ev->key; t->vel = ev->vel; t->keydown = 0; t->held = -1; t->rt = 0;
    t->excl = r->gen[G_EXCL]; t->vid = ++s->vid; t->ev = s->serial; t->partner = -1; t->kslot = -1;
    t->script = 1; t->script_ev = ei; t->script_ctx = sc; t->script_group = g;
    t->script_transpose = sc->master_tune + sc->group_tune[g] + sc->group_cvpitch[g] + ev->tune_semi;
    if (r->cond.pair) t->script_pair_side = 1;
    else if (k + 1 < kp->nregions && kp->regions[k + 1].cond.pair &&
             kp->region_group[k + 1] == g && kp->region_zone[k + 1] == kp->region_zone[k])
      t->script_pair_side = -1;
    t->dyn = *r; t->reg = &t->dyn;
    script_apply_zone_overrides(sc, zi, zm, t);
    script_apply_loop_overrides(sc, zi, zm, t);
    t->dyn.lokey = (uint8_t)(lok < 0 ? 0 : lok > 127 ? 127 : lok);
    t->dyn.hikey = (uint8_t)(hik < 0 ? 0 : hik > 127 ? 127 : hik);
    t->dyn.lovel = (uint8_t)(lov < 0 ? 0 : lov > 127 ? 127 : lov);
    t->dyn.hivel = (uint8_t)(hiv < 0 ? 0 : hiv > 127 ? 127 : hiv);
    t->script_base_pan = t->dyn.gen[G_PAN];
    t->script_eq_base = t->dyn.cond.xdsp;
    t->script_base_gain = t->dyn.cond.gain;
    t->script_lfo_applied = script_lfo_factor(sc, g);
    t->script_cc_factor = (float)script_cc_gain(sc, g);
    {
      double velgain = 1.0;
      if (sc->group_vel_int && sc->group_vel_int[g] >= 0) {
        double amt = sc->group_vel_int[g];
        double v = ev->vel / 127.0;
        if (amt > 1) amt = 1;
        velgain = 1.0 - amt * (1.0 - v * v);
      }
      t->dyn.cond.gain = (float)((double)t->script_base_gain * gg * ev->vol_gain * script_mod_gain(sc, g) *
                                 t->script_lfo_applied * t->script_cc_factor * velgain);
    }
    if (sc->group_att[g] >= 0) t->dyn.gen[G_ATTACK_VOLENV] = (int16_t)ksp_env_tc(sc->group_att[g], 15000.0);
    if (sc->group_hold[g] >= 0) t->dyn.gen[G_HOLD_VOLENV] = (int16_t)ksp_env_tc(sc->group_hold[g], 15000.0);
    if (sc->group_dec[g] >= 0) t->dyn.gen[G_DECAY_VOLENV] = (int16_t)ksp_env_tc(sc->group_dec[g], 15000.0);
    if (sc->group_sus[g] >= 0) t->dyn.gen[G_SUSTAIN_VOLENV] = (int16_t)ksp_sustain_cb(sc->group_sus[g]);
    if (sc->group_rel[g] >= 0) t->dyn.gen[G_RELEASE_VOLENV] = (int16_t)ksp_env_tc(sc->group_rel[g], 25000.0);
    if (sc->group_fc) script_set_slot_filter(sc, t);
    script_slot_apply_eq(sc, t);
    if (ev->offset_us > 0) {
      int64_t off = (int64_t)(ev->offset_us * 1e-6 * (s->cur->shdr[r->sample].rate ? s->cur->shdr[r->sample].rate : 48000) + 0.5);
      int64_t val = (int64_t)t->dyn.gen[G_START] + 32768LL * (int64_t)t->dyn.gen[G_STARTCOARSE] + off;
      int64_t coarse;
      if (val < 0) val = 0;
      coarse = val / 32768;
      if (coarse > 32767) coarse = 32767;
      t->dyn.gen[G_STARTCOARSE] = (int16_t)coarse;
      t->dyn.gen[G_START] = (int16_t)(val - coarse * 32768);
    }
    if (sc->group_pan) t->dyn.gen[G_PAN] = (int16_t)script_slot_pan(sc, t);
    /* link stereo pairs for voice counting and stealing (the follower follows the leader in the template bank) */
    if (r->cond.pair && k > 0 && kp->regions[k - 1].sample >= 0) {
      int j2;
      for (j2 = sc->nslots - 1; j2 >= 0; j2--) {
        int pa = sc->slots[j2];
        if (s->sl[pa].script_ev == ei && s->sl[pa].script_group == g &&
            s->sl[pa].partner < 0 && s->sl[pa].script_pair_side < 0) {
          t->partner = pa; t->partner_vid = s->sl[pa].vid;
          s->sl[pa].partner = at; s->sl[pa].partner_vid = t->vid;
          break;
        }
      }
    }
    t->st = V_PENDING;
    ev->voice_count++;
    if (sc->nslots < MAXV) sc->slots[sc->nslots++] = at;
    if (!try_start(s, at)) {
      smp_sf_hint(s->cur, t->reg->sample);
      if (s->offline || s->render_offline) {
        smp_sf_wait_loaded(s->cur, t->reg->sample);
        try_start(s, at);
      }
    }
  }
  if (sc->sts[0]) {
    KspUserZone *uzs = NULL;
    int nu = ksp_state_user_zones(sc->sts[0], &uzs), ui;
    for (ui = 0; ui < nu; ui++) {
      KspUserZone *uz = &uzs[ui];
      int g, lok, hik, lov, hiv;
      ScriptUserFont *uf;
      if (uz->status != KSP_ZS_LOADED || !uz->pcm || !uz->frames) continue;
      g = uz->par[KSP_ZP_GROUP];
      lok = uz->par[KSP_ZP_LOW_KEY]; hik = uz->par[KSP_ZP_HIGH_KEY];
      lov = uz->par[KSP_ZP_LOW_VELO]; hiv = uz->par[KSP_ZP_HIGH_VELO];
      if (g < 0 || g >= sc->ngroups) continue;
      if (ev->key < lok || ev->key > hik || ev->vel < lov || ev->vel > hiv) continue;
      uf = script_user_font(sc, uz);
      if (!uf) continue;
      script_start_user_voice(s, c, sc, ev, ei, uf, uz, ui);
    }
  }
  if (ev->voice_count == 0) { ev->stopped = 1; ev->active = 0; }
}
static void script_finalize_events(SmpSynth *s, int c) {
  ScriptCtx *sc = s->ch[c].scr;
  int i;
  if (!sc) return;
  for (i = 0; i < KSP_MAX_EV; i++) {
    ScriptEvent *ev = &sc->ev[i];
    if (!ev->active) continue;
    if (!ev->started) script_start_event(s, c, sc, i);
    else if (!ev->stopped && ev->stop_at >= 0 && (double)s->clock >= ev->stop_at)
      script_release_event(s, sc, i, 0);
  }
}
static int host_play_note(void *ctx, int note, int vel, int offset_us, int length_us) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i;
  if (note < 0) note = 0; if (note > 127) note = 127;
  if (vel < 1) vel = 1; if (vel > 127) vel = 127;
  for (i = 0; i < KSP_MAX_EV; i++) if (!sc->ev[i].active && sc->ev[i].voice_count == 0) {
    ScriptEvent *ev = &sc->ev[i]; int g;
    memset(ev, 0, sizeof *ev);
    sc->next_id++; if (sc->next_id == 0 || sc->next_id > 0x3fffffff) sc->next_id = 1;
    ev->active = 1; ev->id = (int)sc->next_id;
    ev->key = note; ev->vel = vel; ev->offset_us = offset_us > 0 ? offset_us : 0;
    ev->length_us = length_us; ev->tune_semi = 0; ev->vol_gain = 1; ev->stop_at = -1;
    ev->mask = sc->masks + (size_t)i * sc->mask_bytes;
    memset(ev->mask, 0, (size_t)sc->mask_bytes);
    for (g = 0; g < sc->ngroups; g++) if (sc->group_allow[g]) ev->mask[g >> 3] |= (uint8_t)(1u << (g & 7));
    return ev->id;
  }
  return 0;
}
static int event_id_matches(const ScriptEvent *ev, int id) {
  if (id == -1) return 1;                    /* $ALL_EVENTS */
  if (id <= -2) {                            /* by_marks() token */
    uint32_t mask = (uint32_t)(-id - 2);
    return (ev->marks & mask) != 0;
  }
  return ev->id == id;
}
static ExtEvent *xev_find(ScriptCtx *sc, int id) {
  int i;
  if (!id) return NULL;
  for (i = 0; i < KSP_MAX_EV; i++) if (sc->xev[i].used && sc->xev[i].id == id) return &sc->xev[i];
  return NULL;
}
static ExtEvent *xev_new(ScriptCtx *sc, int id, int key, int vel) {
  int i, pick = -1;
  for (i = 0; i < KSP_MAX_EV; i++) {
    if (!sc->xev[i].used) { pick = i; break; }
    if (!sc->xev[i].active && pick < 0) pick = i;
  }
  if (pick < 0) pick = 0;
  memset(&sc->xev[pick], 0, sizeof sc->xev[pick]);
  sc->xev[pick].used = 1; sc->xev[pick].active = 1;
  sc->xev[pick].id = id; sc->xev[pick].key = key; sc->xev[pick].vel = vel;
  return &sc->xev[pick];
}
static void host_ignore_event(void *ctx, int id) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  if (id && id == sc->note_eid) sc->note_ignored = 1;
}
static void host_note_off(void *ctx, int id) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei, i;
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) script_release_event(sc->s, sc, i, 0);
    return;
  }
  ei = script_ev_find(sc, id);
  if (ei >= 0) script_release_event(sc->s, sc, ei, 0);
}
static void event_apply_tune(ScriptCtx *sc, int ei, double amount, int relative) {
  int i; double semis = amount / 100000.0, base;
  if (relative == 1) sc->ev[ei].tune_semi += semis; else sc->ev[ei].tune_semi = semis;
  base = floor(param(sc->s, SMP_P_SF_TRANSPOSE) + 0.5);
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i]; Slot *t = &sc->s->sl[at];
    if (t->script_ev != ei) continue;
    t->script_transpose = sc->master_tune + sc->group_tune[t->script_group] + sc->group_cvpitch[t->script_group] + sc->ev[ei].tune_semi;
    if (t->st == V_LIVE) {
      sc->s->v[at].transpose = base + t->script_transpose;
      smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c);
    }
  }
}
static void host_change_tune(void *ctx, int id, double amount, int relative) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei, i;
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) event_apply_tune(sc, i, amount, relative);
    return;
  }
  ei = script_ev_find(sc, id);
  if (ei >= 0) { event_apply_tune(sc, ei, amount, relative); return; }
  if (id == sc->note_eid) {
    double semis = amount / 100000.0;
    if (relative == 1) sc->note_tune_semi += semis; else sc->note_tune_semi = semis;
  }
}
static void event_apply_note(ScriptCtx *sc, int ei, int note) {
  if (note < 0) note = 0; if (note > 127) note = 127;
  if (!sc->ev[ei].started) sc->ev[ei].key = note;
}
static void host_change_note(void *ctx, int id, double semis, int relative) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei, note = (int)floor(semis + 0.5), i;
  (void)relative;
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) event_apply_note(sc, i, note);
    return;
  }
  ei = script_ev_find(sc, id);
  if (ei >= 0) { event_apply_note(sc, ei, note); return; }
  if (id == sc->note_eid) {
    if (note < 0) note = 0; if (note > 127) note = 127;
    sc->note_key = note;
  }
}
static void host_change_velo(void *ctx, int id, int vel) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i;
  if (vel < 1) vel = 1; if (vel > 127) vel = 127;
  for (i = 0; i < KSP_MAX_EV; i++)
    if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) sc->ev[i].vel = vel;
  if (id == sc->note_eid) sc->note_vel = vel;
}
static void event_apply_vol(ScriptCtx *sc, int ei, double amount, int relative) {
  int i; double mul = pow(10.0, (amount / 1000.0) / 20.0);
  if (relative == 1) sc->ev[ei].vol_gain *= mul; else sc->ev[ei].vol_gain = mul;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i];
    if (sc->s->sl[at].script_ev == ei) script_update_slot_gain(sc, at);
  }
}
static void host_change_vol(void *ctx, int id, double amount, int relative) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei, i;
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) event_apply_vol(sc, i, amount, relative);
    return;
  }
  ei = script_ev_find(sc, id);
  if (ei >= 0) { event_apply_vol(sc, ei, amount, relative); return; }
  if (id == sc->note_eid) {
    double mul = pow(10.0, (amount / 1000.0) / 20.0);
    if (relative == 1) sc->note_vol_gain *= mul; else sc->note_vol_gain = mul;
  }
}
static void event_apply_pan(ScriptCtx *sc, int ei, double amount, int relative) {
  double v = amount * 0.5;                  /* -1000..1000 -> SF2 -500..500 */
  if (relative == 1) sc->ev[ei].pan_sf2 += v; else sc->ev[ei].pan_sf2 = v;
  if (sc->ev[ei].pan_sf2 < -500) sc->ev[ei].pan_sf2 = -500;
  if (sc->ev[ei].pan_sf2 > 500) sc->ev[ei].pan_sf2 = 500;
  script_update_event_pan(sc, ei);
}
static void host_change_pan(void *ctx, int id, double amount, int relative) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei, i;
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) event_apply_pan(sc, i, amount, relative);
    return;
  }
  ei = script_ev_find(sc, id);
  if (ei >= 0) { event_apply_pan(sc, ei, amount, relative); return; }
  if (id == sc->note_eid) {
    double v = amount * 0.5;
    if (relative == 1) sc->note_pan_sf2 += v; else sc->note_pan_sf2 = v;
    if (sc->note_pan_sf2 < -500) sc->note_pan_sf2 = -500;
    if (sc->note_pan_sf2 > 500) sc->note_pan_sf2 = 500;
  }
}
static void host_fade_in(void *ctx, int id, double us) { (void)ctx; (void)id; (void)us; }
static void event_fade_out(ScriptCtx *sc, int ei, double us) {
  int i; double ms = us / 1000.0;
  for (i = 0; i < MAXV; i++) if (sc->s->sl[i].st != V_FREE && sc->s->sl[i].script_ctx == sc && sc->s->sl[i].script_ev == ei) {
    if (sc->s->sl[i].st == V_PENDING) slot_free(sc->s, i); else smp_sfv_kill(&sc->s->v[i], ms > 0 ? ms : 0);
  }
  sc->ev[ei].stopped = 1;
  if (sc->ev[ei].voice_count == 0) sc->ev[ei].active = 0;
}
static void host_fade_out(void *ctx, int id, double us) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei, i;
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) event_fade_out(sc, i, us);
    return;
  }
  ei = script_ev_find(sc, id);
  if (ei >= 0) event_fade_out(sc, ei, us);
}
static void host_allow_group(void *ctx, int ev, int group) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i; (void)ev;
  if (group == -1) { for (i = 0; i < sc->ngroups; i++) sc->group_allow[i] = 1; return; }
  if (group >= 0 && group < sc->ngroups) sc->group_allow[group] = 1;
}
static void host_disallow_group(void *ctx, int ev, int group) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i; (void)ev;
  if (group == -1) { for (i = 0; i < sc->ngroups; i++) sc->group_allow[i] = 0; return; }
  if (group >= 0 && group < sc->ngroups) sc->group_allow[group] = 0;
}
static void event_set_par(ScriptCtx *sc, int ei, int par, double value, int last) {
  ScriptEvent *ev = &sc->ev[ei];
  if (par >= 0 && par <= 3) { ev->custom[par] = value; return; }
  if (par == KSP_EVP_ALLOW_GROUP) {
    int g = last;
    if (g == -1) {                             /* $ALL_GROUPS: every group in one call */
      memset(ev->mask, value != 0 ? 0xFF : 0x00, (size_t)sc->mask_bytes);
      if (sc->ngroups & 7) ev->mask[(sc->ngroups - 1) >> 3] &= (uint8_t)((1u << (sc->ngroups & 7)) - 1u);
    } else if (g >= 0 && g < sc->ngroups) {
      if (value != 0) ev->mask[g >> 3] |= (uint8_t)(1u << (g & 7));
      else ev->mask[g >> 3] &= (uint8_t)~(1u << (g & 7));
    }
  } else if (par == KSP_EVP_VOLUME) {
    double db = value / 1000.0;
    if (last == 1) ev->vol_gain *= pow(10.0, db / 20.0); else ev->vol_gain = pow(10.0, db / 20.0);
  } else if (par == KSP_EVP_TUNE) {
    double semis = value / 100000.0;
    if (last == 1) ev->tune_semi += semis; else ev->tune_semi = semis;
  } else if (par == KSP_EVP_PAN) {
    event_apply_pan(sc, ei, value, 0);
  } else if (par == KSP_EVP_NOTE) {
    event_apply_note(sc, ei, (int)floor(value + 0.5));
  } else if (par == KSP_EVP_VELOCITY || par == KSP_EVP_REL_VELOCITY) {
    int v = (int)floor(value + 0.5);
    if (v < 1) v = 1; if (v > 127) v = 127;
    ev->vel = v;
  } else if (par == KSP_EVP_CUSTOM) {
    if (last >= 0 && last < 4) ev->custom[last] = value;
  }
}
static void host_set_event_par(void *ctx, int id, int par, double value, int last) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei, i;
  if (par >= 0 && par <= 3) {
    ExtEvent *xe = xev_find(sc, id);
    if (xe) xe->custom[par] = value;
  } else if (par == KSP_EVP_CUSTOM) {
    ExtEvent *xe = xev_find(sc, id);
    if (xe && last >= 0 && last < 4) xe->custom[last] = value;
  }
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) event_set_par(sc, i, par, value, last);
    return;
  }
  ei = script_ev_find(sc, id);
  if (ei >= 0) { event_set_par(sc, ei, par, value, last); return; }
  if (id == sc->note_eid) {
    if (par == KSP_EVP_ALLOW_GROUP) {
      /* The incoming MIDI event's group selection is the same allow mask its default auto-play uses. */
      int g = last;
      if (g == -1) { for (i = 0; i < sc->ngroups; i++) sc->group_allow[i] = value != 0; }
      else if (g >= 0 && g < sc->ngroups) sc->group_allow[g] = value != 0;
    }
  }
}
static double event_get_par(ScriptCtx *sc, int ei, int par) {
  ScriptEvent *ev = &sc->ev[ei];
  if (par >= 0 && par <= 3) return ev->custom[par];
  switch (par) {
    case KSP_EVP_PLAY_POS: return (ev->started && !ev->stopped && ev->voice_count > 0) ? 1.0 : 0.0;
    case KSP_EVP_SOURCE: return 0.0;
    case KSP_EVP_VOLUME: return ev->vol_gain > 0 ? 20000.0 * log10(ev->vol_gain) : -96000.0;
    case KSP_EVP_TUNE: return ev->tune_semi * 100000.0;
    case KSP_EVP_PAN: return ev->pan_sf2 * 2.0;
    case KSP_EVP_NOTE: return ev->key;
    case KSP_EVP_VELOCITY: case KSP_EVP_REL_VELOCITY: return ev->vel;
    case KSP_EVP_MIDI_CHANNEL: return sc->chan;
    case KSP_EVP_ZONE_ID: return ev->zone_id;
    default: return 0.0;
  }
}
static double host_get_event_par(void *ctx, int id, int par) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei, i;
  if (par >= 0 && par <= 3) {
    ei = script_ev_find(sc, id);
    if (ei >= 0) return sc->ev[ei].custom[par];
    { ExtEvent *xe = xev_find(sc, id); if (xe) return xe->custom[par]; }
    return 0.0;
  }
  if (id == sc->note_eid) {
    if (par == KSP_EVP_SOURCE) return -1.0;
    if (par == KSP_EVP_NOTE) return sc->note_key;
    if (par == KSP_EVP_VELOCITY || par == KSP_EVP_REL_VELOCITY) return sc->note_vel;
    if (par == KSP_EVP_PAN) return sc->note_pan_sf2 * 2.0;
    if (par == KSP_EVP_TUNE) return sc->note_tune_semi * 100000.0;
    if (par == KSP_EVP_VOLUME) return sc->note_vol_gain > 0 ? 20000.0 * log10(sc->note_vol_gain) : -96000.0;
    if (par == KSP_EVP_MIDI_CHANNEL) return sc->chan;
    return 0.0;
  }
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) return event_get_par(sc, i, par);
    return par == KSP_EVP_SOURCE ? -1.0 : 0.0;
  }
  ei = script_ev_find(sc, id);
  if (ei >= 0) return event_get_par(sc, ei, par);
  {
    ExtEvent *xe = xev_find(sc, id);
    if (xe) {
      if (par == KSP_EVP_SOURCE) return -1.0;
      if (par == KSP_EVP_NOTE) return xe->key;
      if (par == KSP_EVP_VELOCITY) return xe->vel;
      if (par == KSP_EVP_REL_VELOCITY) return xe->rel_vel;
      if (par == KSP_EVP_MIDI_CHANNEL) return sc->chan;
      return 0.0;
    }
  }
  if (par == KSP_EVP_SOURCE) return -1.0;
  return 0.0;
}
static int host_get_event_par_arr(void *ctx, int id, int par, int index) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int ei = script_ev_find(sc, id);
  if (id == sc->note_eid && par == KSP_EVP_ALLOW_GROUP) {
    return index >= 0 && index < sc->ngroups ? (sc->group_allow[index] ? 1 : 0) : 0;
  }
  if (ei < 0 && (id == -1 || id <= -2)) {
    int i;
    for (i = 0; i < KSP_MAX_EV; i++) if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) { ei = i; break; }
  }
  if (ei < 0) return 0;
  if (par == KSP_EVP_ALLOW_GROUP) {
    if (index < 0 || index >= sc->ngroups) return 0;
    return (sc->ev[ei].mask[index >> 3] >> (index & 7)) & 1;
  }
  if (par == KSP_EVP_CUSTOM) {
    if (index >= 0 && index < 4) return (int)sc->ev[ei].custom[index];
  }
  return 0;
}
static unsigned ep_hash(int par, int group, int slot, int bus) {
  unsigned x = (unsigned)par * 2654435761u ^ (unsigned)group * 2246822519u ^
               (unsigned)slot * 3266489917u ^ (unsigned)bus * 668265263u;
  x ^= x >> 16; x *= 2246822519u; x ^= x >> 13; return x;
}
static int ep_insert_raw(ScriptCtx *sc, int par, int group, int slot, int bus, double val) {
  unsigned mask = (unsigned)sc->epcap - 1, h = ep_hash(par, group, slot, bus) & mask;
  while (sc->ep[h].par != EP_EMPTY) h = (h + 1) & mask;
  sc->ep[h].par = par; sc->ep[h].group = group; sc->ep[h].slot = slot; sc->ep[h].bus = bus;
  sc->ep[h].val = val; sc->nep++;
  return 1;
}
static int ep_grow(ScriptCtx *sc) {
  int nc = sc->epcap ? sc->epcap * 2 : 256, i, oldcap = sc->epcap;
  EpEntry *old = sc->ep, *na = malloc((size_t)nc * sizeof *na);
  if (!na) return 0;
  for (i = 0; i < nc; i++) na[i].par = EP_EMPTY;
  sc->ep = na; sc->epcap = nc; sc->nep = 0;
  for (i = 0; i < oldcap; i++) if (old[i].par != EP_EMPTY)
    ep_insert_raw(sc, old[i].par, old[i].group, old[i].slot, old[i].bus, old[i].val);
  free(old);
  return 1;
}
static double *ep_slot(ScriptCtx *sc, int par, int group, int slot, int bus, int create) {
  unsigned mask, h;
  if (!sc->ep) {
    if (!create) return NULL;
    if (!ep_grow(sc)) return NULL;
  }
  for (;;) {
    mask = (unsigned)sc->epcap - 1; h = ep_hash(par, group, slot, bus) & mask;
    while (sc->ep[h].par != EP_EMPTY) {
      EpEntry *e = &sc->ep[h];
      if (e->par == par && e->group == group && e->slot == slot && e->bus == bus) return &e->val;
      h = (h + 1) & mask;
    }
    if (!create) return NULL;
    if ((sc->nep + 1) * 5 >= sc->epcap * 3) {
      if (!ep_grow(sc)) return NULL;
      continue;
    }
    sc->ep[h].par = par; sc->ep[h].group = group; sc->ep[h].slot = slot; sc->ep[h].bus = bus;
    sc->ep[h].val = 0; sc->nep++;
    return &sc->ep[h].val;
  }
}
static int ksp_fc_cents(double v) {
  double hz;
  if (v >= 1000000.0) return 13500;
  if (v <= 1.0) return 1500;
  hz = 20.0 * pow(1000.0, v / 1000000.0);
  if (hz <= 8.176) return 1500;
  return (int)lround(1200.0 * log2(hz / 8.176));
}
static int ksp_q_cb(double v) {
  if (v <= 0) return 0;
  if (v >= 1000000.0) return 240;
  return (int)lround(v / 1000000.0 * 240.0);
}
static int script_filter_kind(double sub) {
  int v = (int)(sub + 0.5);
  if (v == 10) return SMP_FIL_LP1;
  if (v == 11) return SMP_FIL_HP1;
  if (v == 13 || v == 15) return SMP_FIL_HP;
  return SMP_FIL_LP;
}
static double synth_eq_gain_db(double v) {
  if (v < 0) v = 0; else if (v > 1000000.0) v = 1000000.0;
  return (v - 500000.0) / 500000.0 * 24.0;
}
static double synth_eq_freq_hz(double v) {
  if (v < 0) v = 0; else if (v > 1000000.0) v = 1000000.0;
  return 20.0 * pow(1000.0, v / 1000000.0);
}
static double synth_eq_bw_oct(double v) {
  if (v < 0) v = 0; else if (v > 1000000.0) v = 1000000.0;
  return 0.1 + v / 1000000.0 * 4.0;
}
typedef struct { int kind; float fc, q; } ScriptGroupFilter;
static int script_group_filter_list(const ScriptCtx *sc, int group, ScriptGroupFilter *out, int max);
/* Put a group's three-band EQ into a script voice slot, using the same biquad path as SFZ's EQ bands. */
static void script_slot_apply_eq(ScriptCtx *sc, Slot *t) {
  int g = t ? t->script_group : -1, b, nf;
  ScriptGroupFilter fl[8];
  int use_eq = g >= 0 && g < sc->ngroups && sc->group_eq_used && sc->group_eq_used[g];
  if (!t || !t->script || g < 0 || g >= sc->ngroups) return;
  nf = script_group_filter_list(sc, g, fl, 8);
  if (!use_eq && nf < 2 && !t->script_eq_base) {
    if (t->dyn.cond.xdsp == &t->script_eq) {
      memset(&t->script_eq, 0, sizeof t->script_eq);
      t->dyn.cond.xdsp = &t->script_eq;
    } else t->dyn.cond.xdsp = NULL;
    return;
  }
  if (!use_eq && nf < 2) {
    t->dyn.cond.xdsp = t->script_eq_base;
    return;
  }
  if (t->script_eq_base) memcpy(&t->script_eq, t->script_eq_base, sizeof t->script_eq);
  else memset(&t->script_eq, 0, sizeof t->script_eq);
  t->script_eq.nfil = 0;
  if (nf >= 2) {
    t->script_eq.fil2_on = 1;
    t->script_eq.fil2_type = (uint8_t)fl[1].kind;
    t->script_eq.cutoff2 = (float)synth_eq_freq_hz(fl[1].fc);
    t->script_eq.resonance2 = (float)(fl[1].q / 1000000.0 * 24.0);
    t->script_eq.fil2_keytrack = t->script_eq.fil2_veltrack = 0;
    for (b = 2; b < nf && b < 8; b++) {
      struct SmpSfExtraFilter *ex = &t->script_eq.fil[t->script_eq.nfil++];
      ex->kind = (uint8_t)fl[b].kind;
      ex->fc = (float)synth_eq_freq_hz(fl[b].fc);
      ex->q = (float)(fl[b].q / 1000000.0 * 24.0);
    }
  }
  if (use_eq) {
    for (b = 0; b < 3; b++) {
      int idx = g * 3 + b;
      double db = synth_eq_gain_db(sc->group_eq_gain[idx]);
      t->script_eq.eq[b].freq = (float)synth_eq_freq_hz(sc->group_eq_freq[idx]);
      t->script_eq.eq[b].bw = (float)synth_eq_bw_oct(sc->group_eq_bw[idx]);
      t->script_eq.eq[b].gain = (float)db;
      t->script_eq.eq[b].vel2freq = 0;
      t->script_eq.eq[b].vel2gain = 0;
      t->script_eq.eq_on[b] = fabs(db) > 1e-6;
    }
  } else {
    for (b = 0; b < 3; b++) t->script_eq.eq_on[b] = 0;
  }
  t->dyn.cond.xdsp = &t->script_eq;
}
static void script_update_group_eq(ScriptCtx *sc, int group) {
  int i;
  if (!sc || group < 0 || group >= sc->ngroups) return;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i];
    Slot *t = &sc->s->sl[at];
    if (!t->script || t->script_group != group) continue;
    script_slot_apply_eq(sc, t);
    if (t->st == V_LIVE) smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c);
  }
}
/* active group insert filter slots in slot order (up to max); returns how many */
static int script_group_filter_list(const ScriptCtx *sc, int group, ScriptGroupFilter *out, int max) {
  int i, n = 0;
  if (!sc || !out || max <= 0 || group < 0 || group >= sc->ngroups) return 0;
  if (sc->gslot_type && sc->gslot_bypass) {
    for (i = 0; i < 8 && n < max; i++) {
      int idx = group * 8 + i;
      if (sc->gslot_type[idx] != KSP_EFX_FILTER || sc->gslot_bypass[idx]) continue;
      out[n].kind = script_filter_kind(sc->gslot_sub[idx]);
      out[n].fc = sc->gslot_fc[idx];
      out[n].q = sc->gslot_q[idx];
      n++;
    }
  }
  if (n == 0) {
    out[0].kind = SMP_FIL_LP; out[0].fc = sc->group_fc[group]; out[0].q = sc->group_q[group];
    n = 1;
  }
  for (i = 0; i < n; i++) {
    double gv = out[i].fc + clamp01(sc->group_cut_mod[group]) * 1003433.0;   /* full intensity: +12000 cents */
    if (gv > 1000000.0) gv = 1000000.0;
    if (sc->group_xy_lpf[group] > 0) gv *= 1.0 - clamp01(sc->group_xy_lpf[group]);
    else if (sc->group_xy_hpf[group] > 0) {
      gv *= clamp01(sc->group_xy_hpf[group]);
      if (out[i].kind == SMP_FIL_LP || out[i].kind == SMP_FIL_LP1) out[i].kind = SMP_FIL_HP;
    }
    out[i].fc = (float)gv;
  }
  return n;
}
/* the effective first filter of a group's active insert filter slots; returns kind and raw cutoff/resonance */
static int script_group_eff_filter(const ScriptCtx *sc, int group, float *fc_out, float *q_out) {
  ScriptGroupFilter f[8];
  int n = script_group_filter_list(sc, group, f, 8);
  if (fc_out) *fc_out = f[0].fc;
  if (q_out) *q_out = f[0].q;
  return n ? f[0].kind : SMP_FIL_LP;
}
static int script_slot_fc(const ScriptCtx *sc, int group) {
  float fc, q;
  script_group_eff_filter(sc, group, &fc, &q);
  return ksp_fc_cents(fc);
}
static int script_slot_filt(const ScriptCtx *sc, int group) {
  float fc, q;
  return script_group_eff_filter(sc, group, &fc, &q);
}
static int script_slot_q(const ScriptCtx *sc, int group) {
  float fc, q;
  script_group_eff_filter(sc, group, &fc, &q);
  return ksp_q_cb(q);
}
static void script_set_slot_filter(ScriptCtx *sc, Slot *t) {
  int fc = 13500, q = 0, ft = SMP_FIL_LP;
  if (t->script_group >= 0 && t->script_group < sc->ngroups) {
    fc = script_slot_fc(sc, t->script_group); q = script_slot_q(sc, t->script_group);
    ft = script_slot_filt(sc, t->script_group);
  }
  /* a template's sfz fil_keytrack modulator adds cents-per-key * key from key 0; take the key-centre
     (60) part out of the base the script sets, as sfz's finish_region does for its own cutoff */
  {
    int i, n;
    double shift = 0;
    const SmpSfMod *lists[2] = { t->dyn.imod, t->dyn.pmod };
    int counts[2] = { t->dyn.nimod, t->dyn.npmod };
    for (n = 0; n < 2; n++) for (i = 0; i < counts[n]; i++)
      if (lists[n][i].dest == G_FC && !(lists[n][i].src & 0x80) && (lists[n][i].src & 127) == 3 &&
          (lists[n][i].src >> 10) == 0 && lists[n][i].amt_src == 0 && lists[n][i].trans == 0)
        shift += (double)lists[n][i].amount * 60.0 / 128.0;
    fc -= (int)llround(shift);
  }
  t->dyn.gen[G_FC] = (int16_t)fc;
  t->dyn.gen[G_Q] = (int16_t)q;
  t->dyn.cond.fil_type = (uint8_t)ft;
}
static void script_apply_filter(ScriptCtx *sc, int at) {
  Slot *t = &sc->s->sl[at];
  if (t->script_group < 0 || t->script_group >= sc->ngroups) return;
  script_set_slot_filter(sc, t);
  script_slot_apply_eq(sc, t);
  if (t->st == V_LIVE) smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c);
}
static void script_update_group_filter(ScriptCtx *sc, int group) {
  int i;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i];
    if (sc->s->sl[at].script_group == group) script_apply_filter(sc, at);
  }
}
static float clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
static float script_mod_gain(const ScriptCtx *sc, int group) {
  return (1.0f - clamp01(sc->group_mod_adsr[group])) *
         (1.0f - clamp01(sc->group_mod_venv[group])) *
         (1.0f - clamp01(sc->group_mod_tvol[group]));
}
static float script_lfo_factor(const ScriptCtx *sc, int group) {
  double phase, s;
  if (sc->group_lfo_bypass[group] || sc->group_lfo_depth[group] <= 0 || sc->group_lfo_freq[group] <= 0)
    return 1.0f;
  phase = (double)sc->s->now / sc->s->rate * sc->group_lfo_freq[group];
  phase -= floor(phase);
  s = sin(phase * 2.0 * 3.14159265358979323846);
  return (float)(1.0 - (double)sc->group_lfo_depth[group] * sc->group_lfo_depth[group] * (0.5 - 0.5 * s));
}
static double script_cc_gain(const ScriptCtx *sc, int group) {
  const KspPart *kp = sc->part;
  double g = 1.0; int i, n;
  if (!kp || group < 0 || group >= kp->ngroups || !kp->group_nccvol || !kp->group_ccvol) return 1.0;
  n = kp->group_nccvol[group];
  if (n > KSP_MAX_GROUP_CCVOL) n = KSP_MAX_GROUP_CCVOL;
  for (i = 0; i < n; i++) {
    const KspCcVol *m = &kp->group_ccvol[group * KSP_MAX_GROUP_CCVOL + i];
    int cc = m->cc & 127, v;
    double c;
    if (!sc->s->ch[sc->chan].cc_set[cc]) continue;   /* a controller never given a value is neutral */
    v = sc->s->ch[sc->chan].c.cc[cc];
    c = (m->curve >= 0 && m->curve < kp->ncc_curves && kp->cc_curves)
          ? kp->cc_curves[m->curve][v] : (double)v / 127.0;
    g *= (double)m->depth * c;
  }
  return g;
}
static void script_update_slot_gain(ScriptCtx *sc, int at) {
  Slot *t = &sc->s->sl[at];
  double evgain, gain;
  float lfo, ccf;
  if (t->st == V_FREE || !t->script || t->script_group < 0 || t->script_group >= sc->ngroups) return;
  evgain = t->script_ev >= 0 && t->script_ev < KSP_MAX_EV ? sc->ev[t->script_ev].vol_gain : 1.0;
  lfo = script_lfo_factor(sc, t->script_group);
  t->script_lfo_applied = lfo;
  ccf = (float)script_cc_gain(sc, t->script_group);
  t->script_cc_factor = ccf;
  gain = (double)t->script_base_gain * sc->group_gain[t->script_group] * evgain *
         script_mod_gain(sc, t->script_group) * lfo * ccf;
  t->dyn.cond.gain = (float)gain;
  if (t->st == V_LIVE) {
    sc->s->v[at].cond_gain = gain;
    smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c);
  }
}
static void script_update_lfo_group(ScriptCtx *sc, int group) {
  int i;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i]; Slot *t = &sc->s->sl[at];
    if (t->script_group != group) continue;
    if (fabs((double)(script_lfo_factor(sc, group) - t->script_lfo_applied)) > 0.0005)
      script_update_slot_gain(sc, at);
  }
}
static int ksp_env_tc(float v, double max_sec) {
  double base = log2(max_sec + 2.0) - 1.0, secs, tc;
  if (v <= 0) return -12000;
  secs = pow(2.0, 1.0 + (double)v / 1000000.0 * base) - 2.0;
  if (secs <= 0.00003) return -12000;
  tc = 1200.0 * log2(secs);
  if (tc > 5000.0) tc = 5000.0;
  if (tc < -12000.0) tc = -12000.0;
  return (int)lround(tc);
}
static int ksp_sustain_cb(float v) {
  double p = (double)v / 1000000.0;
  double db;
  if (p >= 1.0) return 0;
  if (p < 0.0001) return 1440;
  db = -200.0 * log10(p);
  if (db < 0) db = 0;
  if (db > 1440) db = 1440;
  return (int)lround(db);
}
static void script_apply_env(ScriptCtx *sc, int group) {
  int i;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i]; Slot *t = &sc->s->sl[at];
    if (t->script_group != group) continue;
    if (sc->group_att[group] >= 0) t->dyn.gen[G_ATTACK_VOLENV] = (int16_t)ksp_env_tc(sc->group_att[group], 15000.0);
    if (sc->group_hold[group] >= 0) t->dyn.gen[G_HOLD_VOLENV] = (int16_t)ksp_env_tc(sc->group_hold[group], 15000.0);
    if (sc->group_dec[group] >= 0) t->dyn.gen[G_DECAY_VOLENV] = (int16_t)ksp_env_tc(sc->group_dec[group], 15000.0);
    if (sc->group_sus[group] >= 0) t->dyn.gen[G_SUSTAIN_VOLENV] = (int16_t)ksp_sustain_cb(sc->group_sus[group]);
    if (sc->group_rel[group] >= 0) t->dyn.gen[G_RELEASE_VOLENV] = (int16_t)ksp_env_tc(sc->group_rel[group], 25000.0);
    if (t->st == V_LIVE) smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c);
  }
}
static void script_update_group_gain(ScriptCtx *sc, int group) {
  int i;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i];
    if (sc->s->sl[at].script_group == group) script_update_slot_gain(sc, at);
  }
}
static int script_slot_pan(const ScriptCtx *sc, const Slot *t) {
  int g = t->script_group;
  double pan = t->script_base_pan;
  if (t->script_pair_side != 0 && sc->group_stereo) {
    double w = ((double)sc->group_stereo[g] - 500000.0) / 500000.0;
    double sep = 1.0 + w;
    if (sep < 0) sep = 0;
    if (sep > 2) sep = 2;
    pan *= sep;
  }
  pan += (double)(sc->group_pan[g] + sc->group_cvpan[g]) * 500.0;
  if (t->script_ev >= 0 && t->script_ev < KSP_MAX_EV) pan += sc->ev[t->script_ev].pan_sf2;
  if (pan < -500) pan = -500; else if (pan > 500) pan = 500;
  return (int)lround(pan);
}
static void script_update_event_pan(ScriptCtx *sc, int ei) {
  int i;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i]; Slot *t = &sc->s->sl[at];
    if (t->script_ev != ei) continue;
    t->dyn.gen[G_PAN] = (int16_t)script_slot_pan(sc, t);
    if (t->st == V_LIVE) smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c);
  }
}
static void script_update_group_pan(ScriptCtx *sc, int group) {
  int i;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i]; Slot *t = &sc->s->sl[at]; int pan;
    if (t->script_group != group) continue;
    pan = script_slot_pan(sc, t);
    t->dyn.gen[G_PAN] = (int16_t)pan;
    if (t->st == V_LIVE) smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c);
  }
}
static void script_update_group_width(ScriptCtx *sc, int group) {
  script_update_group_pan(sc, group);
}
static void script_update_group_pitch(ScriptCtx *sc, int group, float old_semi) {
  float delta = sc->group_cvpitch[group] - old_semi;
  int i;
  if (delta == 0) return;
  for (i = 0; i < sc->nslots; i++) {
    int at = sc->slots[i]; Slot *t = &sc->s->sl[at];
    if (t->script_group != group) continue;
    t->script_transpose += delta;
    if (t->st == V_LIVE) {
      sc->s->v[at].transpose += delta;
      smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c);
    }
  }
}
static float cvpitch_value(const ScriptCtx *sc, int group) {
  float a = sc->group_cvpitch_int[group];
  return (sc->group_cvpitch_inv[group] ? -1.0f : 1.0f) * a * 12.0f;
}
static int script_group_slot_par(int par) {
  return par == KSP_EP_EFFECT_TYPE || par == KSP_EP_EFFECT_SUBTYPE || par == KSP_EP_EFFECT_BYPASS ||
         par == KSP_EP_CUTOFF || par == KSP_EP_RESONANCE || par == KSP_EP_STEREO ||
         par == KSP_EP_FILTER_TYPE;
}
static int script_seq_eq_par(int par) {
  return par == KSP_EP_SEQ_LF_GAIN || par == KSP_EP_SEQ_HF_GAIN || par == KSP_EP_SEQ_LF_FREQ ||
         par == KSP_EP_SEQ_HF_FREQ || par == KSP_EP_SEQ_LMF_GAIN || par == KSP_EP_SEQ_LMF_FREQ ||
         par == KSP_EP_SEQ_LMF_Q || par == KSP_EP_SEQ_HMF_GAIN || par == KSP_EP_SEQ_HMF_FREQ ||
         par == KSP_EP_SEQ_HMF_Q || par == KSP_EP_SEQ_LF_BELL || par == KSP_EP_SEQ_HF_BELL;
}
/* Effect families whose parameters identify the effect when a slot has no explicit EFFECT_TYPE yet.
   Delay/reverb are deliberately not inferred on insert/main slots: parameters alone must not enable them. */
static int effect_kind_for_param(int par) {
  if (par >= KSP_EP_COMP_THRESHOLD && par <= KSP_EP_COMP_HQ) return KSP_EFX_COMPRESSOR;
  if (par == KSP_EP_LIM_IN_GAIN || par == KSP_EP_LIM_RELEASE || par == KSP_EP_LIM_THRESHOLD)
    return KSP_EFX_LIMITER;
  if (par >= KSP_EP_TP_GAIN && par <= KSP_EP_TP_HF) return KSP_EFX_TAPE_SAT;
  if (par == KSP_EP_CUTOFF || par == KSP_EP_RESONANCE || par == KSP_EP_FILTER_GAIN ||
      par == KSP_EP_FILTER_TYPE)
    return KSP_EFX_FILTER;
  if ((par >= KSP_EP_GAIN1 && par <= KSP_EP_BW3) || script_seq_eq_par(par)) return KSP_EFX_SOLID_GEQ;
  if (par == KSP_EP_LOFI_BITS || par == KSP_EP_FREQUENCY) return KSP_EFX_LOFI;
  if (par >= KSP_EP_AMP_BASS && par <= KSP_EP_AMP_SHAPE_TYPE) return KSP_EFX_OTHER;
  if (par >= KSP_EP_TR_ATTACK && par <= KSP_EP_TR_SMOOTH) return KSP_EFX_TRANS_MASTER;
  return 0;
}
/* which effect kind a send-bus slot takes from a parameter's name (0: not a send effect parameter) */
static int send_effect_kind(int par, int slot) {
  if ((par >= KSP_EP_RDL_TYPE && par <= KSP_EP_RDL_SATURATION) ||
      (par >= KSP_EP_RDL_MODULATION && par <= KSP_EP_RDL_PINGPONG_FLIP)) return KSP_EFX_REPLIKA;
  if (par >= KSP_EP_DL_TIME && par <= KSP_EP_DL_FEEDBACK) return KSP_EFX_DELAY;
  if (par == KSP_EP_IRC_PREDELAY || par == KSP_EP_IRC_LEN_ER || par == KSP_EP_IRC_LP_ER ||
      par == KSP_EP_IRC_HP_ER || par == KSP_EP_IRC_LEN_LR || par == KSP_EP_IRC_LP_LR ||
      par == KSP_EP_IRC_HP_LR || par == KSP_EP_IRC_ER_LR_BOUNDARY || par == KSP_EP_IRC_AUTO_GAIN ||
      par == KSP_EP_IRC_REVERSE) return KSP_EFX_IRC;
  if (par == KSP_EP_RV2_TIME || par == KSP_EP_RV2_SIZE || par == KSP_EP_RV2_DAMPING ||
      par == KSP_EP_RV2_PREDELAY || par == KSP_EP_RV2_HIGHCUT || par == KSP_EP_RV2_LOWSHELF ||
      par == KSP_EP_RV2_STEREO || par == KSP_EP_RV2_TYPE || par == KSP_EP_RV2_MOD ||
      par == KSP_EP_RV2_DIFF || par == KSP_EP_RV_COLOUR || par == KSP_EP_RV_STEREO) return KSP_EFX_REVERB2;
  if (par == KSP_EP_CH_DEPTH || par == KSP_EP_CH_SPEED || par == KSP_EP_CH_PHASE ||
      par == KSP_EP_CH_SPEED_UNIT || (par >= KSP_EP_CH_FEEDBACK && par <= KSP_EP_CH_INVERT)) return KSP_EFX_CHORUS;
  if ((par >= KSP_EP_FL_DEPTH && par <= KSP_EP_FL_COLOR) || par == KSP_EP_FL_MIX ||
      par == KSP_EP_FL_DAMPING) return KSP_EFX_FLANGER;
  if ((par >= KSP_EP_PH_DEPTH && par <= KSP_EP_PH_FEEDBACK) || par == KSP_EP_PH_MIX ||
      par == KSP_EP_PH_CENTER || par == KSP_EP_PH_NOTCHES || par == KSP_EP_PH_SPREAD) return KSP_EFX_PHASER;
  if (par == KSP_EP_GN_GAIN) return KSP_EFX_GAINER;
  if (par == KSP_EP_TP_GAIN || par == KSP_EP_TP_WARMTH || par == KSP_EP_TP_QUALITY || par == KSP_EP_TP_HF)
    return KSP_EFX_TAPE_SAT;
  if (par == KSP_EP_LIM_IN_GAIN || par == KSP_EP_LIM_RELEASE || par == KSP_EP_LIM_THRESHOLD)
    return KSP_EFX_LIMITER;
  if (par >= KSP_EP_COMP_THRESHOLD && par <= KSP_EP_COMP_HQ) return KSP_EFX_COMPRESSOR;
  if (par == KSP_EP_SEND_OUTPUT_GAIN || par == KSP_EP_SEND_DRY_LEVEL ||
      par == KSP_EP_SEND_BYPASS || par == KSP_EP_EFFECT_BYPASS)
    return slot == 0 ? KSP_EFX_REPLIKA : KSP_EFX_REVERB2;
  return 0;
}

static int script_bus_index(int bus) {
  return bus >= KSP_NI_BUS_OFFSET && bus < KSP_NI_BUS_OFFSET + 16 ? bus - KSP_NI_BUS_OFFSET : -1;
}
static int group_inline_effect(int t) {
  return t == KSP_EFX_NONE || t == KSP_EFX_FILTER || t == KSP_EFX_STEREO || t == KSP_EFX_SEND_LEVELS;
}
static KspFx *script_group_fx(ScriptCtx *sc, int group, int create) {
  if (!sc || !sc->gfx || group < 0 || group >= sc->ngroups) return NULL;
  if (!sc->gfx[group] && create) sc->gfx[group] = kspfx_new(sc->s->rate, sc->s->max_block);
  return sc->gfx[group];
}
static int script_group_fx_active(const ScriptCtx *sc, int group) {
  if (!sc || !sc->gfx || group < 0 || group >= sc->ngroups || !sc->gfx[group]) return 0;
  return kspfx_active(sc->gfx[group]);
}
/* keep Send Levels slots inside an active group's polyphonic FX chain so they tap the signal at their slot
   position instead of after the whole chain */
static void script_group_fx_sync_sends(ScriptCtx *sc, int group) {
  KspFx *fx;
  int slot, k, idx;
  if (!sc || !sc->gfx || group < 0 || group >= sc->ngroups) return;
  fx = sc->gfx[group];
  if (!fx || !sc->gslot_type || !sc->gslot_send || !sc->gslot_bypass) return;
  for (slot = 0; slot < 8; slot++) {
    idx = group * 8 + slot;
    if (sc->gslot_type[idx] == KSP_EFX_SEND_LEVELS && !sc->gslot_bypass[idx]) {
      if (kspfx_type(fx, slot) != KSP_EFX_SEND_LEVELS)
        kspfx_set_type(fx, slot, KSP_EFX_SEND_LEVELS);
      for (k = 0; k < 8; k++)
        kspfx_set_param(fx, slot, KSP_EP_SENDLEVEL0 + k,
                        sc->gslot_send[(size_t)idx * 8 + (size_t)k]);
    } else if (kspfx_type(fx, slot) == KSP_EFX_SEND_LEVELS) {
      kspfx_set_type(fx, slot, KSP_EFX_NONE);
    }
  }
}
static int group_effect_kind_for_param(int par, int slot) {
  int k = effect_kind_for_param(par);
  if (k == KSP_EFX_FILTER || k == KSP_EFX_STEREO) return 0;
  if (k) return k;
  k = send_effect_kind(par, slot);
  if (k == KSP_EFX_FILTER || k == KSP_EFX_STEREO || k == KSP_EFX_SEND_LEVELS) return 0;
  return k;
}
static void script_fx_set_param(ScriptCtx *sc, KspFx *fx, int slot, int par, double value) {
  int want;
  if (!fx || slot < 0 || slot >= 8) return;
  if (par == KSP_EP_EFFECT_TYPE || par == KSP_EP_SEND_TYPE) {
    int t = (int)(value >= 0 ? value + 0.5 : value - 0.5);
    if (t == KSP_EFX_SEND_LEVELS) sc->explicit_sends = 1;
    kspfx_set_type(fx, slot, t);
    return;
  }
  if (par == KSP_EP_EFFECT_BYPASS || par == KSP_EP_SEND_BYPASS) {
    kspfx_set_bypass(fx, slot, value != 0);
    return;
  }
  if (par >= KSP_EP_SENDLEVEL0 && par <= KSP_EP_SENDLEVEL0 + 7) {
    if (kspfx_type(fx, slot) == KSP_EFX_NONE) kspfx_set_type(fx, slot, KSP_EFX_SEND_LEVELS);
    if (kspfx_type(fx, slot) == KSP_EFX_SEND_LEVELS) sc->explicit_sends = 1;
    kspfx_set_param(fx, slot, par, value);
    return;
  }
  if (kspfx_type(fx, slot) == KSP_EFX_NONE) {
    want = effect_kind_for_param(par);
    if (want) kspfx_set_type(fx, slot, want);
  }
  kspfx_set_param(fx, slot, par, value);
}
static int gmod_index(const ScriptCtx *sc, int slot) {
  int i;
  if (!sc || !sc->part || slot < KSPMOD_GENERIC_BASE || !sc->gmod_int) return -1;
  i = slot - KSPMOD_GENERIC_BASE;
  return i >= 0 && i < sc->part->nmod_names ? i : -1;
}
static void gmod_apply(ScriptCtx *sc, int i, float amt) {
  const KspModName *m;
  int g;
  if (!sc || !sc->part || i < 0 || i >= sc->part->nmod_names) return;
  m = &sc->part->mod_names[i];
  g = m->group;
  if (g < 0 || g >= sc->ngroups) return;
  if (m->is_lfo) {
    sc->group_lfo_depth[g] = amt;
    script_update_lfo_group(sc, g);
    return;
  }
  if (m->target == KSP_GMOD_VOLUME) {
    sc->group_mod_tvol[g] = amt;
    script_update_group_gain(sc, g);
  } else if (m->target == KSP_GMOD_CUTOFF) {
    sc->group_cut_mod[g] = amt;
    script_update_group_filter(sc, g);
  } else if (m->target == KSP_GMOD_PAN) {
    sc->group_cvpan_int[g] = amt;
    sc->group_pan_tbl[g] = 1;
    sc->group_cvpan[g] = (sc->group_cvpan_inv[g] ? 1.0f : -1.0f) * amt * amt;
    script_update_group_pan(sc, g);
  } else if (m->target == KSP_GMOD_PITCH) {
    float old = sc->group_cvpitch[g];
    sc->group_cvpitch_int[g] = amt;
    sc->group_cvpitch[g] = cvpitch_value(sc, g);
    script_update_group_pitch(sc, g, old);
  }
}
static void host_set_engine_par(void *ctx, int par, double value, int group, int slot, int bus) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i, bi; double *stored;
  stored = ep_slot(sc, par, group, slot, bus, 1);
  if (stored) *stored = value;
  /* instrument buses: group -1 and generic selector $NI_BUS_OFFSET + 0..15 */
  bi = script_bus_index(bus);
  if (group < 0 && bi >= 0) {
    if (slot >= 0 && slot < 8) {
      if (sc->bfx[bi]) script_fx_set_param(sc, sc->bfx[bi], slot, par, value);
      return;
    }
    if (par == KSP_EP_VOLUME) {
      float ng = value <= 0 ? 0.0f : (float)pow(value / 630000.0, 3.0);
      if (ng > 4.0f) ng = 4.0f;
      sc->bus_gain[bi] = ng;
      return;
    }
    if (par == KSP_EP_PAN || par == KSP_EP_STEREO_PAN) {
      float np = (float)((value - 500000.0) / 500000.0);
      if (np < -1) np = -1; if (np > 1) np = 1;
      sc->bus_pan[bi] = np;
      return;
    }
    if (par == KSP_EP_OUTPUT_CHANNEL) {
      int v = (int)(value >= 0 ? value + 0.5 : value - 0.5);
      if (v >= -2 && v <= 63) sc->bus_out[bi] = v;
      return;
    }
    if (par == KSP_EP_PHASE_INVERT) { sc->bus_phase_inv[bi] = value != 0; return; }
    if (par == KSP_EP_LR_SWAP) { sc->bus_lr_swap[bi] = value != 0; return; }
    return;
  }
  /* instrument insert and main-bus effects (slots 0..7, group -1, insert/main bus) */
  if (group < 0) {
    if (slot >= 0 && slot < 8 && (bus == KSP_NI_INSERT_BUS || bus == KSP_NI_MAIN_BUS)) {
      KspFx *fx = bus == KSP_NI_INSERT_BUS ? sc->kfx : sc->mfx;
      if (fx) { script_fx_set_param(sc, fx, slot, par, value); return; }
    }
    /* send-bus effects (slots 0..7, send bus or the legacy generic -1): parallel wet returns. A script may set
       an effect type explicitly, or only its parameters/output gain (the common Kontakt send rack, inferred from
       the parameter names: delay on slot 0, reverb on the other slots). They stay silent until the script gives
       them output gain, so a library never gets default reverb or delay on its own. */
    if ((bus == KSP_NI_SEND_BUS || bus < 0) && slot >= 0 && slot < 8 && sc->sfx) {
      int want = send_effect_kind(par, slot);
      if (par == KSP_EP_EFFECT_TYPE || par == KSP_EP_SEND_TYPE) {
        int t = (int)(value >= 0 ? value + 0.5 : value - 0.5);
        kspfx_set_type(sc->sfx, slot, t);
        return;
      }
      if (!want) want = effect_kind_for_param(par);
      if (!want) {
        if (par == KSP_EP_CUTOFF) sc->global_fc = (float)value;
        else if (par == KSP_EP_RESONANCE) sc->global_q = (float)value;
        return;
      }
      if (kspfx_type(sc->sfx, slot) == KSP_EFX_NONE) kspfx_set_type(sc->sfx, slot, want);
      if (par == KSP_EP_EFFECT_BYPASS || par == KSP_EP_SEND_BYPASS) kspfx_set_bypass(sc->sfx, slot, value != 0);
      else kspfx_set_param(sc->sfx, slot, par, value);
      return;
    }
    if (par == KSP_EP_VOLUME) {
      float ng = value <= 0 ? 0.0f : (float)pow(value / 630000.0, 3.0);
      if (ng > 4.0f) ng = 4.0f;
      sc->master_gain = ng;
      return;
    }
    if (par == KSP_EP_PAN || par == KSP_EP_STEREO_PAN) {
      float np = (float)((value - 500000.0) / 500000.0);
      if (np < -1) np = -1; if (np > 1) np = 1;
      sc->master_pan = np;
      return;
    }
    if (par == KSP_EP_TUNE) {
      float ns = (float)((value - 500000.0) / 500000.0 * 36.0);
      float delta = ns - sc->master_tune;
      int k;
      sc->master_tune = ns;
      for (k = 0; k < sc->nslots; k++) {
        int at = sc->slots[k]; Slot *t = &sc->s->sl[at];
        t->script_transpose += delta;
        if (t->st == V_LIVE) { sc->s->v[at].transpose += delta; smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c); }
      }
      return;
    }
    if (par == KSP_EP_CUTOFF) sc->global_fc = (float)value;
    else if (par == KSP_EP_RESONANCE) sc->global_q = (float)value;
    return;
  }
  if (group >= sc->ngroups) return;
  if (par == KSP_EP_OUTPUT_CHANNEL) {
    int v = (int)(value >= 0 ? value + 0.5 : value - 0.5);
    if (v >= -2 && (v <= 63 || (v >= KSP_NI_BUS_OFFSET && v < KSP_NI_BUS_OFFSET + 16)))
      sc->group_out[group] = v;
    return;
  }
  if (par == KSP_EP_PHASE_INVERT) { sc->group_phase_inv[group] = value != 0; return; }
  if (par == KSP_EP_LR_SWAP) { sc->group_lr_swap[group] = value != 0; return; }
  if (slot >= 0 && slot < 8 && par >= KSP_EP_SENDLEVEL0 && par <= KSP_EP_SENDLEVEL0 + 7) {
    int idx = group * 8 + slot;
    sc->gslot_send[(size_t)idx * 8 + (size_t)(par - KSP_EP_SENDLEVEL0)] = (float)value;
    if (sc->gslot_type[idx] == KSP_EFX_NONE) sc->gslot_type[idx] = KSP_EFX_SEND_LEVELS;
    if (sc->gslot_type[idx] == KSP_EFX_SEND_LEVELS) sc->explicit_sends = 1;
    return;
  }
  /* three-band group EQ: gain1..3 / freq1..3 / bw1..3 are stored per group and audibly applied on each voice */
  if (par >= KSP_EP_GAIN1 && par <= KSP_EP_BW3) {
    int idx;
    if (par == KSP_EP_GAIN1) { idx = group * 3 + 0; sc->group_eq_gain[idx] = (float)value; }
    else if (par == KSP_EP_GAIN2) { idx = group * 3 + 1; sc->group_eq_gain[idx] = (float)value; }
    else if (par == KSP_EP_GAIN3) { idx = group * 3 + 2; sc->group_eq_gain[idx] = (float)value; }
    else if (par == KSP_EP_FREQ1) { idx = group * 3 + 0; sc->group_eq_freq[idx] = (float)value; }
    else if (par == KSP_EP_FREQ2) { idx = group * 3 + 1; sc->group_eq_freq[idx] = (float)value; }
    else if (par == KSP_EP_FREQ3) { idx = group * 3 + 2; sc->group_eq_freq[idx] = (float)value; }
    else if (par == KSP_EP_BW1) { idx = group * 3 + 0; sc->group_eq_bw[idx] = (float)value; }
    else if (par == KSP_EP_BW2) { idx = group * 3 + 1; sc->group_eq_bw[idx] = (float)value; }
    else { idx = group * 3 + 2; sc->group_eq_bw[idx] = (float)value; }
    if (sc->group_eq_used) sc->group_eq_used[group] = 1;
    (void)idx;
    script_update_group_eq(sc, group);
    return;
  }
  /* group insert effects: slot 0..7. Filters and the stereo modeller stay inline on the voices; all other
     effects run as a per-group stereo chain on the summed group voices. */
  if (slot >= 0 && slot < 8 && script_group_slot_par(par)) {
    int idx = group * 8 + slot;
    if (par == KSP_EP_STEREO) {
      sc->group_stereo[group] = (float)value;
      script_update_group_width(sc, group);
    } else if (par == KSP_EP_EFFECT_TYPE) {
      int t = (int)(value >= 0 ? value + 0.5 : value - 0.5);
      if (t < 0) t = 0; else if (t > 255) t = 255;
      sc->gslot_type[idx] = (uint8_t)t;
      if (t == KSP_EFX_SEND_LEVELS) sc->explicit_sends = 1;
      if (t == KSP_EFX_FILTER && sc->gslot_sub[idx] == 0) sc->gslot_sub[idx] = 12;
      if (group_inline_effect(t)) {
        KspFx *fx = script_group_fx(sc, group, 0);
        if (fx) kspfx_set_type(fx, slot, KSP_EFX_NONE);
      } else {
        KspFx *fx = script_group_fx(sc, group, 1);
        if (fx) kspfx_set_type(fx, slot, t);
      }
      script_update_group_filter(sc, group);
    } else if (par == KSP_EP_EFFECT_SUBTYPE || par == KSP_EP_FILTER_TYPE) {
      sc->gslot_sub[idx] = (uint8_t)(int)(value >= 0 ? value + 0.5 : value - 0.5);
      if (!group_inline_effect(sc->gslot_type[idx])) {
        KspFx *fx = script_group_fx(sc, group, 1);
        if (fx) script_fx_set_param(sc, fx, slot, par, value);
      }
      script_update_group_filter(sc, group);
    } else if (par == KSP_EP_EFFECT_BYPASS) {
      sc->gslot_bypass[idx] = value != 0;
      { KspFx *fx = script_group_fx(sc, group, 0); if (fx) kspfx_set_bypass(fx, slot, value != 0); }
      script_update_group_filter(sc, group);
    } else if (par == KSP_EP_CUTOFF) {
      sc->gslot_fc[idx] = (float)value;
      script_update_group_filter(sc, group);
    } else if (par == KSP_EP_RESONANCE) {
      sc->gslot_q[idx] = (float)value;
      script_update_group_filter(sc, group);
    }
    return;
  }
  if (slot >= 0 && slot < 8) {
    int idx = group * 8 + slot;
    int t = sc->gslot_type[idx];
    int want = group_effect_kind_for_param(par, slot);
    int gain_par = par == KSP_EP_INSERT_OUTPUT_GAIN || par == KSP_EP_SEND_OUTPUT_GAIN ||
                   par == KSP_EP_SEND_DRY_LEVEL;
    if (!group_inline_effect(t)) {
      if (want || gain_par) {
        KspFx *fx = script_group_fx(sc, group, 1);
        if (fx) script_fx_set_param(sc, fx, slot, par, value);
        return;
      }
    } else if (t == KSP_EFX_NONE && want) {
      KspFx *fx = script_group_fx(sc, group, 1);
      if (fx) {
        sc->gslot_type[idx] = (uint8_t)want;
        kspfx_set_type(fx, slot, want);
        kspfx_set_param(fx, slot, par, value);
      }
      return;
    } else if (t == KSP_EFX_NONE && gain_par) {
      KspFx *fx = script_group_fx(sc, group, 0);
      if (fx) { script_fx_set_param(sc, fx, slot, par, value); return; }
    }
  }
  if ((par == KSP_EP_CUTOFF || par == KSP_EP_RESONANCE) && slot < 0) {
    if (par == KSP_EP_CUTOFF) sc->group_fc[group] = (float)value; else sc->group_q[group] = (float)value;
    script_update_group_filter(sc, group);
    return;
  }
  if (par == KSP_EP_MOD_INTENSITY) {
    float amt = (float)(value / 1000000.0);
    if (amt < 0) amt = 0; if (amt > 1) amt = 1;
    if (slot >= KSPMOD_GENERIC_BASE) {
      int gi = gmod_index(sc, slot);
      if (gi >= 0) { sc->gmod_int[gi] = amt; gmod_apply(sc, gi, amt); }
      return;
    }
    if (slot == KSPMOD_VEL_VOLUME) { if (sc->group_vel_int) sc->group_vel_int[group] = amt; return; }
    if (slot == KSPMOD_PB_PITCH) { if (sc->group_pb_range) sc->group_pb_range[group] = amt; return; }
    if (slot == KSPMOD_TABLE_LFO) {
      sc->group_lfo_depth[group] = amt;
      script_update_lfo_group(sc, group);
      return;
    }
    if (slot == KSPMOD_GLOBAL_ADSR) sc->group_mod_adsr[group] = amt;
    else if (slot == KSPMOD_VOL_ENV_TABLE) sc->group_mod_venv[group] = amt;
    else if (slot == KSPMOD_TABLE_VOL) sc->group_mod_tvol[group] = amt;
    else if (slot == KSPMOD_CV_PAN || slot == KSPMOD_TABLE_PAN) {
      int tbl = slot == KSPMOD_TABLE_PAN;
      sc->group_cvpan_int[group] = amt;
      sc->group_pan_tbl[group] = (uint8_t)tbl;
      sc->group_cvpan[group] = ((sc->group_cvpan_inv[group] != 0) ^ (tbl != 0) ? 1.0f : -1.0f) * amt * amt;
      script_update_group_pan(sc, group);
      return;
    } else if (slot == KSPMOD_TABLE_CUTOFF) {
      sc->group_cut_mod[group] = amt;
      script_update_group_filter(sc, group);
      return;
    } else if (slot == KSPMOD_XY_LPF || slot == KSPMOD_XY_HPF) {
      if (slot == KSPMOD_XY_LPF) { sc->group_xy_lpf[group] = amt; sc->group_xy_hpf[group] = 0; }
      else { sc->group_xy_hpf[group] = amt; sc->group_xy_lpf[group] = 0; }
      script_update_group_filter(sc, group);
      return;
    } else if (slot == KSPMOD_CV_PITCH) {
      float old_pitch = sc->group_cvpitch[group];
      sc->group_cvpitch_int[group] = amt;
      sc->group_cvpitch[group] = cvpitch_value(sc, group);
      script_update_group_pitch(sc, group, old_pitch);
      return;
    } else if (slot == KSPMOD_LFO_SINE) {
      sc->group_lfo_depth[group] = amt;
      script_update_lfo_group(sc, group);
      return;
    } else return;
    script_update_group_gain(sc, group);
  } else if (par == KSP_EP_MOD_BYPASS) {
    int gi = gmod_index(sc, slot);
    if (gi >= 0) {
      const KspModName *m = &sc->part->mod_names[gi];
      if (m->is_lfo && m->group >= 0 && m->group < sc->ngroups) {
        sc->group_lfo_bypass[m->group] = value != 0;
        script_update_lfo_group(sc, m->group);
      }
      return;
    }
    if (slot == KSPMOD_LFO_SINE || slot == KSPMOD_TABLE_LFO) {
      sc->group_lfo_bypass[group] = value != 0;
      script_update_lfo_group(sc, group);
    }
  } else if (par == KSP_EP_MOD_FREQUENCY) {
    int gi = gmod_index(sc, slot);
    if (gi >= 0) {
      const KspModName *m = &sc->part->mod_names[gi];
      if (m->is_lfo && m->group >= 0 && m->group < sc->ngroups) {
        sc->group_lfo_freq[m->group] = value > 0 ? (float)(value / 100000.0) : 0;
        script_update_lfo_group(sc, m->group);
      }
      return;
    }
    if (slot == KSPMOD_LFO_SINE || slot == KSPMOD_TABLE_LFO) {
      sc->group_lfo_freq[group] = value > 0 ? (float)(value / 100000.0) : 0;
      script_update_lfo_group(sc, group);
    }
  } else if (par == KSP_EP_MOD_FREQ_UNIT) {
    /* absolute frequency units are what the script always uses */
  } else if (par == KSP_EP_MOD_INVERT) {
    int gi = gmod_index(sc, slot);
    if (gi >= 0) {
      const KspModName *m = &sc->part->mod_names[gi];
      int g = m->group;
      if (g >= 0 && g < sc->ngroups) {
        if (m->target == KSP_GMOD_PAN) {
          sc->group_cvpan_inv[g] = value != 0;
          sc->group_cvpan[g] = (sc->group_cvpan_inv[g] ? 1.0f : -1.0f) *
                               sc->group_cvpan_int[g] * sc->group_cvpan_int[g];
          script_update_group_pan(sc, g);
        } else if (m->target == KSP_GMOD_PITCH) {
          float old = sc->group_cvpitch[g];
          sc->group_cvpitch_inv[g] = value != 0;
          sc->group_cvpitch[g] = cvpitch_value(sc, g);
          script_update_group_pitch(sc, g, old);
        }
      }
      return;
    }
    if (slot == KSPMOD_CV_PAN || slot == KSPMOD_TABLE_PAN) {
      float a = sc->group_cvpan_int[group];
      int tbl = slot == KSPMOD_TABLE_PAN || (slot == KSPMOD_CV_PAN && sc->group_pan_tbl[group]);
      if (slot == KSPMOD_TABLE_PAN) sc->group_pan_tbl[group] = 1;
      else if (slot == KSPMOD_CV_PAN) sc->group_pan_tbl[group] = 0;
      sc->group_cvpan_inv[group] = value != 0;
      sc->group_cvpan[group] = ((sc->group_cvpan_inv[group] != 0) ^ (tbl != 0) ? 1.0f : -1.0f) * a * a;
      script_update_group_pan(sc, group);
    } else if (slot == KSPMOD_CV_PITCH) {
      float old_pitch = sc->group_cvpitch[group];
      sc->group_cvpitch_inv[group] = value != 0;
      sc->group_cvpitch[group] = cvpitch_value(sc, group);
      script_update_group_pitch(sc, group, old_pitch);
    }
  } else if (par == KSP_EP_VOLUME) {
    float ng = value <= 0 ? 0.0f : (float)pow(value / 630000.0, 3.0);
    if (ng > 4.0f) ng = 4.0f;
    sc->group_gain[group] = ng;
    script_update_group_gain(sc, group);
  } else if (par == KSP_EP_ATTACK || par == KSP_EP_HOLD || par == KSP_EP_DECAY ||
             par == KSP_EP_SUSTAIN || par == KSP_EP_RELEASE) {
    float v = value < 0 ? 0.0f : value > 1000000.0 ? 1000000.0f : (float)value;
    if (par == KSP_EP_ATTACK) sc->group_att[group] = v;
    else if (par == KSP_EP_HOLD) sc->group_hold[group] = v;
    else if (par == KSP_EP_DECAY) sc->group_dec[group] = v;
    else if (par == KSP_EP_SUSTAIN) sc->group_sus[group] = v;
    else sc->group_rel[group] = v;
    script_apply_env(sc, group);
  } else if (par == KSP_EP_TUNE) {
    /* group tuning runs -36..+36 semitones over 0..1000000, 500000 neutral */
    float nsemi = (float)((value - 500000.0) / 500000.0 * 36.0);
    float delta = nsemi - sc->group_tune[group];
    sc->group_tune[group] = nsemi;
    for (i = 0; i < sc->nslots; i++) {
      int at = sc->slots[i]; Slot *t = &sc->s->sl[at];
      if (t->script_group != group) continue;
      t->script_transpose += delta;
      if (t->st == V_LIVE) { sc->s->v[at].transpose += delta; smp_sfv_update(&sc->s->v[at], &sc->s->ch[t->chan].c); }
    }
  } else if (par == KSP_EP_PAN || par == KSP_EP_STEREO_PAN) {
    sc->group_pan[group] = (float)((value - 500000.0) / 500000.0);
    script_update_group_pan(sc, group);
  } else if (par == KSP_EP_STEREO && slot < 0) {
    sc->group_stereo[group] = (float)value;
    script_update_group_width(sc, group);
  }
}
static double host_get_engine_par(void *ctx, int par, int group, int slot, int bus) {
  ScriptCtx *sc = (ScriptCtx *)ctx; double *stored; int bi;
  if (par == KSP_EP_MOD_INTENSITY && slot >= KSPMOD_GENERIC_BASE) {
    int gi = gmod_index(sc, slot);
    if (gi >= 0) return (double)sc->gmod_int[gi] * 1000000.0;
  }
  stored = ep_slot(sc, par, group, slot, bus, 0);
  if (stored && par != KSP_EP_OUTPUT_CHANNEL) return *stored;
  bi = script_bus_index(bus);
  if (group < 0 && bi >= 0) {
    if (slot >= 0 && slot < 8) return 0;
    if (par == KSP_EP_VOLUME) return pow((double)sc->bus_gain[bi], 1.0 / 3.0) * 630000.0;
    if (par == KSP_EP_PAN || par == KSP_EP_STEREO_PAN) return sc->bus_pan[bi] * 500000.0 + 500000.0;
    if (par == KSP_EP_OUTPUT_CHANNEL) return sc->bus_out[bi];
    if (par == KSP_EP_PHASE_INVERT) return sc->bus_phase_inv[bi] ? 1.0 : 0.0;
    if (par == KSP_EP_LR_SWAP) return sc->bus_lr_swap[bi] ? 1.0 : 0.0;
    return 0;
  }
  if (group < 0) {
    if (slot >= 0 && slot < 8) {
      KspFx *fx = NULL;
      if (bus == KSP_NI_INSERT_BUS) fx = sc->kfx;
      else if (bus == KSP_NI_MAIN_BUS) fx = sc->mfx;
      else if (bus == KSP_NI_SEND_BUS || bus < 0) fx = sc->sfx;
      if (fx) {
        if (par == KSP_EP_EFFECT_TYPE || par == KSP_EP_SEND_TYPE) return kspfx_type(fx, slot);
        if (par == KSP_EP_EFFECT_BYPASS || par == KSP_EP_SEND_BYPASS) return kspfx_bypass(fx, slot) ? 1.0 : 0.0;
        return kspfx_get_param(fx, slot, par);
      }
    }
    if (par == KSP_EP_OUTPUT_CHANNEL) return -1.0;
    if (par == KSP_EP_VOLUME) return pow((double)sc->master_gain, 1.0 / 3.0) * 630000.0;
    if (par == KSP_EP_TUNE) return sc->master_tune / 36.0 * 500000.0 + 500000.0;
    if (par == KSP_EP_PAN || par == KSP_EP_STEREO_PAN) return sc->master_pan * 500000.0 + 500000.0;
    if (par == KSP_EP_GAIN1 || par == KSP_EP_GAIN2 || par == KSP_EP_GAIN3 ||
        par == KSP_EP_FREQ1 || par == KSP_EP_BW1 || par == KSP_EP_FREQ2 || par == KSP_EP_BW2 ||
        par == KSP_EP_FREQ3 || par == KSP_EP_BW3) return 500000.0;
    if (par == KSP_EP_CUTOFF) return sc->global_fc;
    if (par == KSP_EP_RESONANCE) return sc->global_q;
    return 0;
  }
  if (group >= sc->ngroups) return 0;
  if (par == KSP_EP_OUTPUT_CHANNEL) return sc->group_out ? sc->group_out[group] : -1.0;
  if (par == KSP_EP_MOD_INTENSITY) {
    if (slot == KSPMOD_VEL_VOLUME) return sc->group_vel_int ? sc->group_vel_int[group] * 1000000.0 : 0;
    if (slot == KSPMOD_PB_PITCH) return sc->group_pb_range ? sc->group_pb_range[group] * 1000000.0 : 0;
  }
  if (par == KSP_EP_PHASE_INVERT) return sc->group_phase_inv && sc->group_phase_inv[group] ? 1.0 : 0.0;
  if (par == KSP_EP_LR_SWAP) return sc->group_lr_swap && sc->group_lr_swap[group] ? 1.0 : 0.0;
  if (par == KSP_EP_VOLUME) return pow((double)sc->group_gain[group], 1.0 / 3.0) * 630000.0;
  if (par == KSP_EP_TUNE) return sc->group_tune[group] / 36.0 * 500000.0 + 500000.0;
  if (par == KSP_EP_PAN || par == KSP_EP_STEREO_PAN) return sc->group_pan[group] * 500000.0 + 500000.0;
  if (sc->group_eq_gain) {
    if (par == KSP_EP_GAIN1) return sc->group_eq_gain[group * 3 + 0];
    if (par == KSP_EP_GAIN2) return sc->group_eq_gain[group * 3 + 1];
    if (par == KSP_EP_GAIN3) return sc->group_eq_gain[group * 3 + 2];
    if (par == KSP_EP_FREQ1) return sc->group_eq_freq[group * 3 + 0];
    if (par == KSP_EP_FREQ2) return sc->group_eq_freq[group * 3 + 1];
    if (par == KSP_EP_FREQ3) return sc->group_eq_freq[group * 3 + 2];
    if (par == KSP_EP_BW1) return sc->group_eq_bw[group * 3 + 0];
    if (par == KSP_EP_BW2) return sc->group_eq_bw[group * 3 + 1];
    if (par == KSP_EP_BW3) return sc->group_eq_bw[group * 3 + 2];
  }
  if (par == KSP_EP_CUTOFF) return sc->group_fc[group];
  if (par == KSP_EP_RESONANCE) return sc->group_q[group];
  if (slot >= 0 && slot < 8 && sc->gslot_type) {
    int idx = group * 8 + slot;
    int t = sc->gslot_type[idx];
    if (par == KSP_EP_EFFECT_TYPE || par == KSP_EP_SEND_TYPE) return t;
    if (par == KSP_EP_EFFECT_BYPASS || par == KSP_EP_SEND_BYPASS)
      return sc->gslot_bypass && sc->gslot_bypass[idx] ? 1.0 : 0.0;
    if (par == KSP_EP_CUTOFF) return sc->gslot_fc ? sc->gslot_fc[idx] : 1000000.0;
    if (par == KSP_EP_RESONANCE) return sc->gslot_q ? sc->gslot_q[idx] : 0.0;
    if (par == KSP_EP_STEREO) return sc->group_stereo ? sc->group_stereo[group] : 500000.0;
    if (!group_inline_effect(t)) {
      KspFx *fx = sc->gfx ? sc->gfx[group] : NULL;
      if (fx) return kspfx_get_param(fx, slot, par);
    }
  }
  return 0;
}
static int script_zone_index(ScriptCtx *sc, int id) {
  const KspPart *kp = sc->part;
  if (!kp || id < 0) return -1;
  if (kp->zone_map) return id < kp->zone_map_n ? kp->zone_map[id] : -1;
  return id < kp->nzones ? id : -1;
}
static int host_get_sample_length(void *ctx, int zone) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part;
  int rate, zi;
  if (!kp || kp->nzones <= 0) return 0;
  zi = script_zone_index(sc, zone);
  if (zi < 0) return 0;
  rate = (kp->zone_rate && kp->zone_rate[zi] > 0) ? kp->zone_rate[zi] : (int)(sc->s->rate + 0.5);
  if (rate <= 0 || kp->zone_frames[zi] == 0) return 0;
  return (int)((double)kp->zone_frames[zi] * 1000000.0 / (double)rate);
}
static const KspZoneMeta *script_zone_meta(const ScriptCtx *sc, int zi) {
  const KspPart *kp = sc ? sc->part : NULL;
  return (kp && kp->zone_meta && zi >= 0 && zi < kp->nzones) ? &kp->zone_meta[zi] : NULL;
}
static int zone_ov_get(const ScriptCtx *sc, int zi, int par, int def) {
  const KspPart *kp = sc ? sc->part : NULL;
  if (sc && sc->zone_ov && kp && zi >= 0 && zi < kp->nzones && par >= 0 && par < KSP_ZP_COUNT) {
    int v = sc->zone_ov[(size_t)zi * KSP_ZP_COUNT + par];
    if (v != ZONE_OV_UNSET) return v;
  }
  return def;
}
static double script_zone_rate(const ScriptCtx *sc, int zi) {
  const KspPart *kp = sc ? sc->part : NULL;
  int r = (kp && kp->zone_rate && zi >= 0 && zi < kp->nzones) ? kp->zone_rate[zi] : 0;
  if (r <= 0) r = sc && sc->s ? (int)(sc->s->rate + 0.5) : 48000;
  return r > 0 ? (double)r : 48000.0;
}
static int script_slice_us(const ScriptCtx *sc, int zi, int frames) {
  double us = (double)frames * 1000000.0 / script_zone_rate(sc, zi);
  if (!(us > 0)) return 0;
  if (us > 2147483000.0) us = 2147483000.0;
  return (int)llround(us);
}
static int host_zone_slice_start(void *ctx, int zone, int slice) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part; const KspZoneMeta *m;
  int zi = script_zone_index(sc, zone);
  if (!kp || !kp->slices) return 0;
  m = script_zone_meta(sc, zi);
  if (!m || slice < 0 || slice >= m->nslices || m->slice_off < 0 || m->slice_off + slice >= kp->nslices) return 0;
  return script_slice_us(sc, zi, kp->slices[m->slice_off + slice].start);
}
static int host_num_slices(void *ctx, int zone) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  const KspZoneMeta *m = script_zone_meta(sc, script_zone_index(sc, zone));
  return m ? m->nslices : 0;
}
static int host_zone_slice_length(void *ctx, int zone, int slice) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part; const KspZoneMeta *m;
  int zi = script_zone_index(sc, zone), len;
  if (!kp || !kp->slices) return 0;
  m = script_zone_meta(sc, zi);
  if (!m || slice < 0 || slice >= m->nslices || m->slice_off < 0 || m->slice_off + slice >= kp->nslices) return 0;
  len = kp->slices[m->slice_off + slice].end - kp->slices[m->slice_off + slice].start;
  if (len <= 0) return 0;
  return script_slice_us(sc, zi, len);
}
static int host_zone_slice_loop(void *ctx, int zone, int loop, int which) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part; const KspZoneMeta *m;
  int zi = script_zone_index(sc, zone), frames, start, len, end, i, si = 0, ei = 0, n;
  if (!kp) return 0;
  m = script_zone_meta(sc, zi);
  if (!m || loop < 0 || loop >= 8 || !m->loops[loop].present) return 0;
  if (which == 2) return m->loops[loop].count;
  n = m->nslices;
  if (n <= 0 || !kp->slices || m->slice_off < 0) return 0;
  frames = (kp->zone_frames && zi >= 0 && zi < kp->nzones) ? (int)kp->zone_frames[zi] : 0;
  start = m->loops[loop].start;
  len = m->loops[loop].length;
  if (start < 0) start = 0;
  if (len <= 0) len = frames > start ? frames - start : 0;
  end = start + len;
  if (end <= start) return 0;
  for (i = 0; i < n; i++) {
    int pos = kp->slices[m->slice_off + i].start;
    if (pos <= start) si = i;
    if (pos < end) ei = i;
  }
  return which == 0 ? si : ei;
}
static int host_num_zones(void *ctx) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  return sc->part ? sc->part->nzones : 0;
}
static int script_zone_region(ScriptCtx *sc, int zone) {
  const KspPart *kp = sc->part; int i, zi;
  if (!kp) return -1;
  zi = script_zone_index(sc, zone);
  if (zi < 0) return -1;
  for (i = 0; i < kp->nregions; i++) if (kp->region_zone && kp->region_zone[i] == zi) return i;
  return -1;
}
static int host_zone_get_par(void *ctx, int zone, int par) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part;
  int ri, zi; const SmpSfRegion *r; const KspZoneMeta *m;
  if (!kp || par < 0 || par >= KSP_ZP_COUNT) return 0;
  zi = script_zone_index(sc, zone);
  if (zi < 0) return 0;
  if (sc->zone_ov) { int v = sc->zone_ov[zi * KSP_ZP_COUNT + par]; if (v != ZONE_OV_UNSET) return v; }
  m = script_zone_meta(sc, zi);
  if (m) {
    switch (par) {
      case KSP_ZP_HIGH_KEY: return m->high_key;
      case KSP_ZP_LOW_KEY: return m->low_key;
      case KSP_ZP_HIGH_VELO: return m->high_velo;
      case KSP_ZP_LOW_VELO: return m->low_velo;
      case KSP_ZP_ROOT_KEY: return m->root_key;
      case KSP_ZP_FADE_LOW_KEY: return m->fade_low_key;
      case KSP_ZP_FADE_HIGH_KEY: return m->fade_high_key;
      case KSP_ZP_FADE_LOW_VELO: return m->fade_low_velo;
      case KSP_ZP_FADE_HIGH_VELO: return m->fade_high_velo;
      case KSP_ZP_GROUP: return m->group;
      case KSP_ZP_VOLUME: return m->volume;
      case KSP_ZP_PAN: return m->pan;
      case KSP_ZP_TUNE: return m->tune;
      case KSP_ZP_SAMPLE_START: return m->sample_start;
      case KSP_ZP_SAMPLE_END: return m->sample_end;
      case KSP_ZP_SAMPLE_MOD_RANGE: return m->sample_mod_range;
      case KSP_ZP_BPM: return m->bpm;
      case KSP_ZP_SAMPLE_RATE:
        if (kp->zone_rate && kp->zone_rate[zi] > 0) return kp->zone_rate[zi];
        { ri = script_zone_region(sc, zone);
          if (ri >= 0 && sc->s->cur && sc->s->cur->shdr && kp->regions[ri].sample >= 0 &&
              kp->regions[ri].sample < sc->s->cur->nshdr)
            return (int)sc->s->cur->shdr[kp->regions[ri].sample].rate;
        }
        return 0;
      case KSP_ZP_SELECTED: return 0;
      default: return 0;
    }
  }
  ri = script_zone_region(sc, zone); if (ri < 0) return 0;
  r = &kp->regions[ri];
  switch (par) {
    case KSP_ZP_HIGH_KEY: return r->hikey;
    case KSP_ZP_LOW_KEY: return r->lokey;
    case KSP_ZP_HIGH_VELO: return r->hivel;
    case KSP_ZP_LOW_VELO: return r->lovel;
    case KSP_ZP_ROOT_KEY: return (r->gen[58] > 0 && r->gen[58] <= 127) ? r->gen[58] : 60;
    case KSP_ZP_GROUP: return kp->region_group ? kp->region_group[ri] : 0;
    case KSP_ZP_VOLUME: return (int)(r->cond.gain * 630000.0 + 0.5);
    case KSP_ZP_PAN: return 500000;
    case KSP_ZP_TUNE: return 500000;
    case KSP_ZP_SAMPLE_START: return r->gen[0] > 0 ? r->gen[0] : 0;
    case KSP_ZP_SAMPLE_END: return (int)r->cond.end_frame;
    case KSP_ZP_SAMPLE_MOD_RANGE: return 0;
    case KSP_ZP_SAMPLE_RATE:
      if (sc->s->cur && sc->s->cur->shdr && r->sample >= 0 && r->sample < sc->s->cur->nshdr)
        return (int)sc->s->cur->shdr[r->sample].rate;
      return 0;
    case KSP_ZP_SELECTED: return 0;
    case KSP_ZP_BPM: return 120000;
    default: return 0;
  }
}
static void host_zone_set_par(void *ctx, int zone, int par, int value) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part;
  int zi;
  if (!kp || !sc->zone_ov || par < 0 || par >= KSP_ZP_COUNT) return;
  zi = script_zone_index(sc, zone);
  if (zi < 0) return;
  sc->zone_ov[zi * KSP_ZP_COUNT + par] = value;
}
static const char *host_zone_sample(void *ctx, int zone, int which) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part;
  int ri, si; const SmpSfSample *sh;
  sc->zone_sample_buf[0] = 0;
  ri = script_zone_region(sc, zone); if (ri < 0) return (const char *)sc->zone_sample_buf;
  if (!sc->s->cur || !sc->s->cur->shdr || kp->regions[ri].sample < 0) return (const char *)sc->zone_sample_buf;
  si = kp->regions[ri].sample;
  if (si >= sc->s->cur->nshdr) return (const char *)sc->zone_sample_buf;
  sh = &sc->s->cur->shdr[si];
  if (which == KSP_FILE_EXTENSION) {
    const char *dot = strrchr(sh->name, '.');
    snprintf((char *)sc->zone_sample_buf, sizeof sc->zone_sample_buf, "%s", dot ? dot : "");
  } else snprintf((char *)sc->zone_sample_buf, sizeof sc->zone_sample_buf, "%s", sh->name);
  return (const char *)sc->zone_sample_buf;
}
static int host_find_zone(void *ctx, const char *name) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part; int z;
  if (!kp || !name || !name[0]) return -1;
  for (z = 0; z < kp->nzones; z++)
    if (kp->zone_names && kp->zone_names[z] && !_stricmp(kp->zone_names[z], name))
      return kp->zone_ids ? kp->zone_ids[z] : z;
  for (z = 0; z < kp->nzones; z++) {
    int zid = kp->zone_ids ? kp->zone_ids[z] : z;
    const char *s = host_zone_sample(sc, zid, KSP_FILE_NAME);
    if (s && !_stricmp(s, name)) return zid;
  }
  return -1;
}
static int host_zone_get_loop(void *ctx, int zone, int loop, int par) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  const KspPart *kp = sc->part;
  const KspZoneMeta *m;
  int zi = script_zone_index(sc, zone);
  if (!kp || loop < 0 || loop >= 8 || par < 0 || par >= KSP_LP_NPARAMS) return 0;
  if (sc->loop_ov && zi >= 0 && zi < kp->nzones) {
    int v = sc->loop_ov[((size_t)zi * 8u + (size_t)loop) * KSP_LP_NPARAMS + par];
    if (v != ZONE_OV_UNSET) return v;
  }
  m = script_zone_meta(sc, zi);
  if (!m || !m->loops[loop].present) return 0;
  switch (par) {
    case KSP_LP_MODE: {
      const int raw = m->loops[loop].mode;
      if (raw == 1) return m->loops[loop].alt ? 2 : 1;
      if (raw == 2) return m->loops[loop].alt ? 4 : 3;
      return 0;
    }
    case KSP_LP_START: return m->loops[loop].start;
    case KSP_LP_LENGTH:
      if (m->loops[loop].length > 0) return m->loops[loop].length;
      if (kp->zone_frames && zi >= 0 && zi < kp->nzones && (int)kp->zone_frames[zi] > m->loops[loop].start)
        return (int)kp->zone_frames[zi] - m->loops[loop].start;
      return 0;
    case KSP_LP_XFADE: return m->loops[loop].xfade;
    case KSP_LP_COUNT: return m->loops[loop].count;
    case KSP_LP_TUNING:
      if (m->loops[loop].tuning > 0 && m->loops[loop].tuning != 1.0f)
        return (int)llround(1200.0 * log((double)m->loops[loop].tuning) / log(2.0));
      return 0;
    default: return 0;
  }
}
static void host_zone_set_loop(void *ctx, int zone, int loop, int par, int value) {
  ScriptCtx *sc = (ScriptCtx *)ctx; const KspPart *kp = sc->part;
  int zi = script_zone_index(sc, zone);
  if (!kp || !sc->loop_ov || zi < 0 || zi >= kp->nzones || loop < 0 || loop >= 8 ||
      par < 0 || par >= KSP_LP_NPARAMS) return;
  sc->loop_ov[((size_t)zi * 8u + (size_t)loop) * KSP_LP_NPARAMS + par] = value;
}
static int host_find_mod(void *ctx, int zone, const char *name) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  if (!name) return -1;
  if (!_stricmp(name, "GLOBAL_ADSR")) return KSPMOD_GLOBAL_ADSR;
  if (!_stricmp(name, "VOL_ENV_TABLE")) return KSPMOD_VOL_ENV_TABLE;
  if (!_stricmp(name, "TABLE_VOL")) return KSPMOD_TABLE_VOL;
  if (!_stricmp(name, "ENV_AHDSR")) return KSPMOD_ENV_AHDSR;
  if (!_stricmp(name, "CV_PAN")) return KSPMOD_CV_PAN;
  if (!_stricmp(name, "CV_PITCH")) return KSPMOD_CV_PITCH;
  if (!_stricmp(name, "LFO_SINE")) return KSPMOD_LFO_SINE;
  if (!_stricmp(name, "XY_HPF")) return KSPMOD_XY_HPF;
  if (!_stricmp(name, "XY_LPF")) return KSPMOD_XY_LPF;
  if (!_stricmp(name, "TABLE_PAN")) return KSPMOD_TABLE_PAN;
  if (!_stricmp(name, "TABLE_CUTOFF")) return KSPMOD_TABLE_CUTOFF;
  if (!_stricmp(name, "TABLE_LFO")) return KSPMOD_TABLE_LFO;
  if (!_stricmp(name, "VEL_VOLUME")) return KSPMOD_VEL_VOLUME;
  if (!_stricmp(name, "PB_PITCH")) return KSPMOD_PB_PITCH;
  if (sc && sc->part && sc->part->mod_names) {
    int i;
    for (i = 0; i < sc->part->nmod_names; i++) {
      const KspModName *m = &sc->part->mod_names[i];
      if ((zone < 0 || m->group == zone) && !_stricmp(m->name, name))
        return KSPMOD_GENERIC_BASE + i;
    }
  }
  return -1;
}
static void host_set_controller(void *ctx, int dest, int value) {
  ScriptCtx *sc = (ScriptCtx *)ctx; Chan *h = &sc->s->ch[sc->chan]; int i, cur = sc->cur_slot;
  if (dest == 128) {
    if (value < -8192) value = -8192; if (value > 8191) value = 8191;
    h->c.bend = value + 8192;
    update_chan(sc->s, sc->chan);
  } else if (dest == 129) {
    if (value < 0) value = 0; if (value > 127) value = 127;
    h->c.pressure = value;
    update_chan(sc->s, sc->chan);
  } else if (dest >= 0 && dest < 128) {
    if (value < 0) value = 0; if (value > 127) value = 127;
    h->c.cc[dest] = (uint8_t)value;
    h->cc_set[dest] = 1;
    update_chan(sc->s, sc->chan);
  } else return;
  for (i = 0; i < sc->nst; i++) {
    sc->cur_slot = i;
    if (i == cur) {
      ksp_state_set_cc(sc->sts[i], dest, value);
      if (dest >= 0 && dest < 128) ksp_state_ui_cc(sc->sts[i], dest, value);
    } else ksp_state_controller(sc->sts[i], dest, value);
  }
  sc->cur_slot = cur;
  script_finalize_events(sc->s, sc->chan);
}
static void host_set_poly_at(void *ctx, int note, int value) {
  ScriptCtx *sc = (ScriptCtx *)ctx; Chan *h = &sc->s->ch[sc->chan]; int i, cur = sc->cur_slot;
  if (note < 0) note = 0; if (note > 127) note = 127;
  if (value < 0) value = 0; if (value > 127) value = 127;
  h->c.poly[note] = (uint8_t)value;
  update_chan(sc->s, sc->chan);
  for (i = 0; i < sc->nst; i++) if (i != cur) {
    sc->cur_slot = i;
    ksp_state_poly_at(sc->sts[i], note, value);
  }
  sc->cur_slot = cur;
  script_finalize_events(sc->s, sc->chan);
}
static void host_send_rpn(void *ctx, int is_nrpn, int address, int value) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i, cur = sc->cur_slot;
  for (i = 0; i < sc->nst; i++) if (i != cur) {
    sc->cur_slot = i;
    ksp_state_rpn(sc->sts[i], is_nrpn, address, value);
  }
  sc->cur_slot = cur;
  script_finalize_events(sc->s, sc->chan);
}
static void host_purge_group(void *ctx, int group, int mode) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i;
  if (group < 0 || group >= sc->ngroups || !sc->group_purged) return;
  sc->group_purged[group] = mode ? 0 : 1;
  if (!mode) {
    for (i = 0; i < MAXV; i++) {
      Slot *t = &sc->s->sl[i];
      if (t->st != V_FREE && t->script && t->script_ctx == sc && t->script_group == group)
        kill_voice(sc->s, i, 0);
    }
  }
}
static int host_get_purge_state(void *ctx, int group) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  if (group < 0 || group >= sc->ngroups || !sc->group_purged) return 1;
  return sc->group_purged[group] ? 0 : 1;
}
static const char *host_group_name(void *ctx, int group) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  const KspPart *kp = sc->part;
  if (!kp || group < 0 || group >= kp->ngroups || !kp->group_names) return "";
  return kp->group_names[group] ? kp->group_names[group] : "";
}
static int host_get_event_ids(void *ctx, int *out, int max) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i, n = 0;
  if (!out || max <= 0) return 0;
  for (i = 0; i < KSP_MAX_EV && n < max; i++)
    if (sc->ev[i].active) out[n++] = sc->ev[i].id;
  if (n < max) out[n] = 0;
  return n;
}
static int host_event_status(void *ctx, int id) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i;
  if (id == sc->note_eid) return 1;
  if (id == -1) {
    for (i = 0; i < KSP_MAX_EV; i++) if (sc->ev[i].active) return 1;
    return 0;
  }
  if (id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) return 1;
    return 0;
  }
  { ExtEvent *xe = xev_find(sc, id); if (xe && xe->active) return 1; }
  return script_ev_find(sc, id) >= 0 ? 1 : 0;
}
static void host_set_event_mark(void *ctx, int id, int mask) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i;
  if (mask == 0) return;
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) sc->ev[i].marks |= (uint32_t)mask;
    return;
  }
  {
    ExtEvent *xe = xev_find(sc, id);
    if (xe) xe->marks |= (uint32_t)mask;
  }
  i = script_ev_find(sc, id);
  if (i >= 0) sc->ev[i].marks |= (uint32_t)mask;
}
static void host_delete_event_mark(void *ctx, int id, int mask) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i;
  if (id == -1 || id <= -2) {
    for (i = 0; i < KSP_MAX_EV; i++)
      if (sc->ev[i].active && event_id_matches(&sc->ev[i], id)) sc->ev[i].marks &= ~(uint32_t)mask;
    return;
  }
  {
    ExtEvent *xe = xev_find(sc, id);
    if (xe) xe->marks &= ~(uint32_t)mask;
  }
  i = script_ev_find(sc, id);
  if (i >= 0) sc->ev[i].marks &= ~(uint32_t)mask;
}
static int host_get_event_mark(void *ctx, int id, int mask) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i = script_ev_find(sc, id);
  if (i >= 0) return (sc->ev[i].marks & (uint32_t)mask) ? 1 : 0;
  {
    ExtEvent *xe = xev_find(sc, id);
    if (xe) return (xe->marks & (uint32_t)mask) ? 1 : 0;
  }
  return 0;
}
static void host_set_key_pressed(void *ctx, int key, int down) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int i;
  if (key >= 0 && key < 128) for (i = 0; i < sc->nst; i++) ksp_state_key_down(sc->sts[i], key, down);
}
static int host_get_cc(void *ctx, int cc) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  if (cc == 128) return sc->s->ch[sc->chan].c.bend - 8192;
  if (cc == 129) return sc->s->ch[sc->chan].c.pressure;
  return cc >= 0 && cc < 128 ? sc->s->ch[sc->chan].c.cc[cc] : 0;
}
static double host_now_us(void *ctx) { return script_now_us((ScriptCtx *)ctx); }
static int host_num_groups(void *ctx) { return ((ScriptCtx *)ctx)->ngroups; }
static int host_played_voices(void *ctx) {
  ScriptCtx *sc = (ScriptCtx *)ctx; SmpSynth *s = sc->s; int i, n = 0;
  for (i = 0; i < MAXV; i++) if (s->sl[i].st == V_LIVE && !s->v[i].killing) n++;
  return n;
}
static int host_transport_running(void *ctx) { ScriptCtx *sc = (ScriptCtx *)ctx; return sc->s->transport_running ? 1 : 0; }
static long host_song_position(void *ctx) {
  ScriptCtx *sc = (ScriptCtx *)ctx; SmpSynth *s = sc->s; LONG64 pos = s->song_pos_ticks;
  if (s->transport_running && s->rate > 0) {
    LONG64 df = (LONG64)s->now - s->song_pos_frame;
    if (df > 0) {
      LONG64 bb = s->bpm; double bpm;
      memcpy(&bpm, &bb, 8);
      pos += (LONG64)llround((double)df / s->rate * bpm / 60.0 * 960.0);
    }
  }
  return (long)pos;
}
static double host_tempo(void *ctx) {
  ScriptCtx *sc = (ScriptCtx *)ctx; LONG64 bb = sc->s->bpm; double bpm;
  memcpy(&bpm, &bb, 8);
  return bpm;
}
static int host_signature_num(void *ctx) { return (int)((ScriptCtx *)ctx)->s->sig_num; }
static int host_signature_den(void *ctx) { return (int)((ScriptCtx *)ctx)->s->sig_den; }
static long host_bar_start_position(void *ctx) { return (long)((ScriptCtx *)ctx)->s->bar_start_ticks; }
static int host_current_slot(void *ctx) { return ((ScriptCtx *)ctx)->cur_slot; }
static int host_load_array(void *ctx, const char *path, int is_str, void *var, int sz) {
  (void)ctx; (void)path; (void)is_str; (void)var; (void)sz; return 1;
}
static int ssf_wpath(const char *path, wchar_t *out, int cap) {
  int n;
  if (!path || !path[0]) return 0;
  n = MultiByteToWideChar(CP_UTF8, 0, path, -1, out, cap);
  if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, path, -1, out, cap);
  if (n <= 0) return 0;
  for (n = 0; out[n]; n++) if (out[n] == L'/') out[n] = L'\\';
  return 1;
}
static int ssf_exists(const char *path) {
  wchar_t w[1024]; DWORD a;
  if (!ssf_wpath(path, w, 1024)) return 0;
  a = GetFileAttributesW(w);
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static int ssf_dir_exists(const char *path) {
  wchar_t w[1024]; DWORD a;
  if (!ssf_wpath(path, w, 1024)) return 0;
  a = GetFileAttributesW(w);
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static int ssf_mkdir_one(const char *path) {
  wchar_t w[1024];
  if (ssf_dir_exists(path)) return 1;
  if (!ssf_wpath(path, w, 1024)) return 0;
  return CreateDirectoryW(w, NULL) != 0 || GetLastError() == ERROR_ALREADY_EXISTS;
}
static unsigned char *ssf_read_file(const char *path, int *outlen) {
  wchar_t w[1024]; FILE *f; long sz; unsigned char *b;
  if (outlen) *outlen = 0;
  if (!ssf_wpath(path, w, 1024) || !(f = _wfopen(w, L"rb"))) return NULL;
  if (_fseeki64(f, 0, SEEK_END) || (sz = (long)_ftelli64(f)) < 0 || sz > 64 * 1024 * 1024 ||
      _fseeki64(f, 0, SEEK_SET)) { fclose(f); return NULL; }
  b = (unsigned char *)malloc((size_t)sz + 1);
  if (!b) { fclose(f); return NULL; }
  if (sz > 0 && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
  fclose(f);
  if (outlen) *outlen = (int)sz;
  return b;
}
static const char *host_get_folder(void *ctx, int which) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  KspFont *kf = sc->s->cur ? (KspFont *)sc->s->cur->ksp : NULL;
  const char *s = "";
  if (kf) {
    if (which == 1 && kf->library_dir) s = kf->library_dir;
    else if (which == 2 && kf->library_dir) s = kf->library_dir;   /* no separate factory folder: use the library root */
    else if (which == 3 && kf->patch_dir) s = kf->patch_dir;
    else if (which == 4 && kf->rc_dir) s = kf->rc_dir;
  }
  snprintf(sc->folder_buf, sizeof sc->folder_buf, "%s", s ? s : "");
  return sc->folder_buf;
}
static int ssf_array_data_path(ScriptCtx *sc, const char *name, int is_save, char *out, int cap) {
  KspFont *kf = sc->s->cur ? (KspFont *)sc->s->cur->ksp : NULL;
  const char *dirs[3]; int nd = 0, i; char cand[1200];
  if (!kf || !out || cap <= 0) return 0;
  if (kf->rc_dir && kf->rc_dir[0]) dirs[nd++] = kf->rc_dir;
  if (kf->library_dir && kf->library_dir[0]) dirs[nd++] = kf->library_dir;
  if (kf->patch_dir && kf->patch_dir[0]) dirs[nd++] = kf->patch_dir;
  if (!is_save) {
    for (i = 0; i < nd; i++) {
      snprintf(cand, sizeof cand, "%sData/%s", dirs[i], name);
      if (ssf_exists(cand)) { snprintf(out, (size_t)cap, "%s", cand); return 1; }
    }
    for (i = 0; i < nd; i++) {
      snprintf(cand, sizeof cand, "%sdata/%s", dirs[i], name);
      if (ssf_exists(cand)) { snprintf(out, (size_t)cap, "%s", cand); return 1; }
    }
  }
  for (i = 0; i < nd; i++) {
    char dd[1100];
    snprintf(dd, sizeof dd, "%sData", dirs[i]);
    if (ssf_dir_exists(dd)) { snprintf(out, (size_t)cap, "%s/%s", dd, name); return 1; }
  }
  if (is_save && nd > 0) {
    char dd[1100];
    snprintf(dd, sizeof dd, "%sData", dirs[0]);
    if (ssf_mkdir_one(dd)) { snprintf(out, (size_t)cap, "%s/%s", dd, name); return 1; }
  }
  if (nd > 0) { snprintf(out, (size_t)cap, "%sData/%s", dirs[0], name); return 1; }
  return 0;
}
static int host_resolve_array(void *ctx, int mode, int is_save, const char *name, char *path, int cap,
                              unsigned char **bytes, int *len) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  KspFont *kf = sc->s->cur ? (KspFont *)sc->s->cur->ksp : NULL;
  if (bytes) *bytes = NULL;
  if (len) *len = 0;
  if (!name || !name[0]) return 0;
  if (mode == 2) {
    const char *dirs[3]; int nd = 0, i; char cand[1200];
    if (kf) {
      if (kf->rc_dir && kf->rc_dir[0]) dirs[nd++] = kf->rc_dir;
      if (kf->library_dir && kf->library_dir[0]) dirs[nd++] = kf->library_dir;
      if (kf->patch_dir && kf->patch_dir[0]) dirs[nd++] = kf->patch_dir;
    }
    if (is_save) {
      for (i = 0; i < nd; i++) {
        char rdir[1100], ddir[1100];
        snprintf(rdir, sizeof rdir, "%sResources", dirs[i]);
        if (!ssf_dir_exists(rdir)) ssf_mkdir_one(rdir);
        snprintf(ddir, sizeof ddir, "%sResources/data", dirs[i]);
        if (ssf_dir_exists(ddir) || ssf_mkdir_one(ddir)) {
          snprintf(path, (size_t)cap, "%s/%s", ddir, name);
          return 1;
        }
      }
      return ssf_array_data_path(sc, name, 1, path, cap) ? 1 : 0;
    }
    for (i = 0; i < nd; i++) {
      int L = 0; unsigned char *b;
      snprintf(cand, sizeof cand, "%sResources/data/%s", dirs[i], name);
      if (!ssf_exists(cand)) continue;
      b = ssf_read_file(cand, &L);
      if (b) { if (bytes) *bytes = b; else free(b); if (len) *len = L; return 2; }
    }
    if (kf && kf->rc_file && kf->rc_file[0]) {
      int L = 0;
      unsigned char *b = sf_nkr_read_file(kf->rc_file, "Resources/data", name, &L, NULL, 0);
      if (b) { if (bytes) *bytes = b; else free(b); if (len) *len = L; return 2; }
    }
    return 0;
  }
  if (mode == 0 || mode == 1) return ssf_array_data_path(sc, name, is_save, path, cap) ? 1 : 0;
  return 0;
}
static void host_set_note_controller(void *ctx, int controller, int note, int value) {
  ScriptCtx *sc = (ScriptCtx *)ctx; int j;
  for (j = 0; j < sc->nst; j++)
    if (j != sc->cur_slot) ksp_state_note_controller(sc->sts[j], controller, note, value);
}
static int host_load_ir(void *ctx, const char *name, int slot, int bus) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  KspFont *kf = sc->s->cur ? (KspFont *)sc->s->cur->ksp : NULL;
  int bi = script_bus_index(bus);
  KspFx *fx = bus == KSP_NI_INSERT_BUS ? sc->kfx : bus == KSP_NI_MAIN_BUS ? sc->mfx :
              bi >= 0 ? sc->bfx[bi] : sc->sfx;
  float *data = NULL; int chans = 0, rate = 0; long frames = 0;
  char err[160]; int ok = 0;
  if (!kf || !fx || !name || !name[0] || slot < 0 || slot >= 8) return 0;
  err[0] = 0;
  if (strchr(name, '/') || strchr(name, '\\') || strchr(name, ':')) {
    if (ssf_exists(name)) data = decode_audio(name, &chans, &frames, &rate, err, sizeof err);
  } else {
    static const char *const exts[] = { "", ".wav", ".aif", ".aiff", ".ncw" };
    const char *dirs[3]; int nd = 0, i, e; char cand[1300];
    int has_dot = strrchr(name, '.') != NULL;
    if (kf->rc_dir && kf->rc_dir[0]) dirs[nd++] = kf->rc_dir;
    if (kf->library_dir && kf->library_dir[0]) dirs[nd++] = kf->library_dir;
    if (kf->patch_dir && kf->patch_dir[0]) dirs[nd++] = kf->patch_dir;
    for (e = 0; e < 5 && !data; e++) {
      if (e > 0 && has_dot) break;   /* only add an extension when the name has none */
      for (i = 0; i < nd && !data; i++) {
        static const char *const pref[2] = { "Resources/ir_samples/", "ir_samples/" };
        int p;
        for (p = 0; p < 2 && !data; p++) {
          snprintf(cand, sizeof cand, "%s%s%s%s", dirs[i], pref[p], name, exts[e]);
          if (ssf_exists(cand)) data = decode_audio(cand, &chans, &frames, &rate, err, sizeof err);
        }
      }
    }
    if (!data && kf->rc_file && kf->rc_file[0]) {
      int L = 0;
      unsigned char *bytes = sf_nkr_read_file(kf->rc_file, "Resources/ir_samples", name, &L, err, sizeof err);
      if (bytes && L > 0) data = decode_memory(bytes, (size_t)L, &chans, &frames, &rate, err, sizeof err);
      free(bytes);
    }
  }
  if (data && frames > 0 && chans > 0) {
    kspfx_set_type(fx, slot, KSP_EFX_IRC);
    ok = kspfx_set_ir(fx, slot, data, chans, (long)frames, rate);
  }
  free(data);
  return ok;
}
static PgsKey *pgs_find(ScriptCtx *sc, const char *name, int create, int size, int is_str) {
  int i;
  PgsKey *k = NULL;
  if (!name) return NULL;
  for (i = 0; i < sc->npgs; i++) if (!_stricmp(sc->pgs[i].name, name)) return &sc->pgs[i];
  if (!create) return NULL;
  if (sc->npgs >= sc->cappgs) {
    int nc = sc->cappgs ? sc->cappgs * 2 : 16;
    PgsKey *na = realloc(sc->pgs, (size_t)nc * sizeof *na);
    if (!na) return NULL;
    sc->pgs = na; sc->cappgs = nc;
  }
  if (size < 1) size = 1;
  if (size > 65536) size = 65536;
  k = &sc->pgs[sc->npgs];
  memset(k, 0, sizeof *k);
  k->name = _strdup(name);
  if (!k->name) return NULL;
  k->size = is_str ? 1 : size;
  k->is_str = is_str;
  if (is_str) { k->sval = _strdup(""); if (!k->sval) { free(k->name); return NULL; } }
  else { k->vals = calloc((size_t)k->size, sizeof *k->vals); if (!k->vals) { free(k->name); return NULL; } }
  sc->npgs++;
  return k;
}
static int host_pgs_create(void *ctx, const char *name, int size, int is_str) {
  pgs_find((ScriptCtx *)ctx, name, 1, size, is_str);
  return 0;
}
static int host_pgs_get(void *ctx, const char *name, int index) {
  PgsKey *k = pgs_find((ScriptCtx *)ctx, name, 0, 1, 0);
  if (!k || k->is_str || !k->vals || index < 0 || index >= k->size) return 0;
  return k->vals[index];
}
static void host_pgs_set(void *ctx, const char *name, int index, double value) {
  PgsKey *k = pgs_find((ScriptCtx *)ctx, name, 1, index + 1, 0);
  if (!k || k->is_str || !k->vals || index < 0 || index >= k->size) return;
  k->vals[index] = (int)floor(value + (value >= 0 ? 0.5 : -0.5));
}
static int host_pgs_exists(void *ctx, const char *name) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  return pgs_find(sc, name, 0, 0, 0) != NULL;
}
static const char *host_pgs_get_str(void *ctx, const char *name) {
  PgsKey *k = pgs_find((ScriptCtx *)ctx, name, 0, 1, 1);
  return k && k->is_str && k->sval ? k->sval : "";
}
static void host_pgs_set_str(void *ctx, const char *name, const char *value) {
  PgsKey *k = pgs_find((ScriptCtx *)ctx, name, 1, 1, 1);
  char *cp;
  if (!k || !k->is_str) return;
  cp = _strdup(value ? value : "");
  if (!cp) return;
  free(k->sval); k->sval = cp;
}
static int host_find_group(void *ctx, const char *name) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  const KspPart *kp = sc->part;
  int i;
  if (!kp || !name) return -1;
  for (i = 0; i < kp->ngroups; i++)
    if (kp->group_names && kp->group_names[i] && !_stricmp(kp->group_names[i], name)) return i;
  return -1;
}
static const char *host_persist_get(void *ctx, const char *name) {
  ScriptCtx *sc = (ScriptCtx *)ctx;
  KspFont *kf = sc->s->cur ? (KspFont *)sc->s->cur->ksp : NULL;
  int i;
  if (!kf || !name || sc->preset < 0 || sc->preset >= kf->npresets) return NULL;
  {
    const KspUiOverSnap *ov = sc->s->cfg.uiover;
    if (ov && (name[0] == '$' || name[0] == '~')) {
      for (i = 0; i < ov->n; i++)
        if (ov->e[i].slot == sc->cur_slot && !strcmp(ov->e[i].name, name)) {
          snprintf(sc->persist_buf, sizeof sc->persist_buf, "%s %.9g", name, ov->e[i].value);
          return sc->persist_buf;
        }
    }
  }
  {
    KspPresetData *pd = &kf->presets[sc->preset];
    size_t nl = strlen(name);
    for (i = 0; i < pd->nrec; i++) {
      const char *r = pd->recs[i];
      int rs = pd->rec_slot ? pd->rec_slot[i] : 0;
      if (!r || (rs >= 0 && rs != sc->cur_slot)) continue;
      if (!strncmp(r, name, nl) && (r[nl] == ' ' || r[nl] == '\t' || r[nl] == '\n' || r[nl] == '\r' || r[nl] == 0))
        return r;
    }
  }
  return NULL;
}

static void script_host_init(ScriptCtx *sc) {
  KspHost *h = &sc->host;
  memset(h, 0, sizeof *h);
  h->ctx = sc; h->rate = sc->s->rate;
  h->now_us = host_now_us; h->num_groups = host_num_groups; h->played_voices = host_played_voices;
  h->play_note = host_play_note; h->ignore_event = host_ignore_event; h->note_off = host_note_off;
  h->change_tune = host_change_tune; h->change_note = host_change_note; h->change_vol = host_change_vol;
  h->change_pan = host_change_pan; h->fade_in = host_fade_in; h->fade_out = host_fade_out;
  h->allow_group = host_allow_group; h->disallow_group = host_disallow_group;
  h->set_event_par = host_set_event_par; h->get_event_par = host_get_event_par;
  h->set_engine_par = host_set_engine_par; h->get_engine_par = host_get_engine_par;
  h->get_sample_length = host_get_sample_length; h->zone_slice_start = host_zone_slice_start;
  h->find_mod = host_find_mod; h->set_controller = host_set_controller; h->purge_group = host_purge_group;
  h->set_key_pressed = host_set_key_pressed; h->get_cc = host_get_cc;
  h->transport_running = host_transport_running; h->song_position = host_song_position;
  h->load_array = host_load_array;
  h->find_group = host_find_group; h->pgs_create = host_pgs_create;
  h->pgs_get = host_pgs_get; h->pgs_set = host_pgs_set;
  h->pgs_get_str = host_pgs_get_str; h->pgs_set_str = host_pgs_set_str;
  h->persist_get = host_persist_get;
  h->change_velo = host_change_velo; h->get_event_ids = host_get_event_ids;
  h->event_status = host_event_status; h->get_event_par_arr = host_get_event_par_arr;
  h->set_event_mark = host_set_event_mark; h->delete_event_mark = host_delete_event_mark;
  h->get_event_mark = host_get_event_mark; h->get_purge_state = host_get_purge_state;
  h->group_name = host_group_name; h->pgs_exists = host_pgs_exists;
  h->get_folder = host_get_folder; h->resolve_array = host_resolve_array;
  h->set_note_controller = host_set_note_controller; h->load_ir = host_load_ir;
  h->num_zones = host_num_zones; h->zone_get_par = host_zone_get_par; h->zone_set_par = host_zone_set_par;
  h->zone_sample = host_zone_sample; h->find_zone = host_find_zone;
  h->zone_get_loop = host_zone_get_loop; h->zone_set_loop = host_zone_set_loop;
  h->num_slices = host_num_slices; h->zone_slice_length = host_zone_slice_length;
  h->zone_slice_loop = host_zone_slice_loop;
  h->tempo = host_tempo; h->signature_num = host_signature_num;
  h->signature_den = host_signature_den; h->bar_start_position = host_bar_start_position;
  h->set_poly_at = host_set_poly_at; h->send_rpn = host_send_rpn;
  h->current_slot = host_current_slot;
}
static void script_ctx_dispose(ScriptCtx *sc) {
  int i;
  if (!sc) return;
  for (i = 0; i < sc->nst; i++) if (sc->sts[i]) ksp_state_free(sc->sts[i]);
  for (i = 0; i < sc->npgs; i++) { free(sc->pgs[i].name); free(sc->pgs[i].vals); free(sc->pgs[i].sval); }
  free(sc->pgs);
  free(sc->group_gain); free(sc->group_tune); free(sc->group_pan); free(sc->group_fc); free(sc->group_q);
  free(sc->group_mod_adsr); free(sc->group_mod_venv); free(sc->group_mod_tvol);
  free(sc->group_cvpan_int); free(sc->group_cvpan); free(sc->group_cvpan_inv); free(sc->group_pan_tbl);
  free(sc->group_cvpitch_int); free(sc->group_cvpitch); free(sc->group_cvpitch_inv); free(sc->group_cut_mod);
  free(sc->group_xy_lpf); free(sc->group_xy_hpf);
  free(sc->group_att); free(sc->group_hold); free(sc->group_dec); free(sc->group_sus); free(sc->group_rel);
  free(sc->group_lfo_freq); free(sc->group_lfo_depth); free(sc->group_lfo_bypass);
  free(sc->group_vel_int); free(sc->group_pb_range); free(sc->gmod_int);
  free(sc->gslot_type); free(sc->gslot_sub); free(sc->gslot_bypass); free(sc->gslot_fc); free(sc->gslot_q);
  free(sc->gslot_send); free(sc->group_out); free(sc->group_phase_inv); free(sc->group_lr_swap);
  if (sc->gfx) {
    for (i = 0; i < sc->ngroups; i++) if (sc->gfx[i]) kspfx_free(sc->gfx[i]);
    free(sc->gfx);
  }
  free(sc->grp_l); free(sc->grp_r);
  free(sc->group_eq_gain); free(sc->group_eq_freq); free(sc->group_eq_bw); free(sc->group_eq_used);
  free(sc->group_stereo); if (sc->kfx) kspfx_free(sc->kfx); if (sc->mfx) kspfx_free(sc->mfx); if (sc->sfx) kspfx_free(sc->sfx);
  for (i = 0; i < 16; i++) if (sc->bfx[i]) kspfx_free(sc->bfx[i]);
  free(sc->bus_l); free(sc->bus_r); free(sc->send_l); free(sc->send_r);
  free(sc->byp_l); free(sc->byp_r); free(sc->vox_l); free(sc->vox_r);
  free(sc->ibus_l); free(sc->ibus_r); free(sc->dir_l); free(sc->dir_r);
  free(sc->sndin_l); free(sc->sndin_r); free(sc->zone_ov); free(sc->loop_ov);
  while (sc->ufonts) {
    ScriptUserFont *uf = sc->ufonts;
    sc->ufonts = uf->next;
    free(uf->buf);
    free(uf);
  }
  free(sc->group_allow); free(sc->group_purged); free(sc->masks); free(sc->ep);
  free(sc);
}
static void script_channel_configure(SmpSynth *s, int c) {
  Chan *h = &s->ch[c]; KspFont *kf = s->cur ? (KspFont *)s->cur->ksp : NULL;
  const KspPart *kp;
  ScriptCtx *sc; int mb, i, j, stride;
  if (!kf || h->preset < 0) return;
  kp = ksp_font_preset_part(kf, h->preset);
  if (!kp) return;
  if (h->scr) script_channel_free(s, c);
  sc = calloc(1, sizeof *sc);
  if (!sc) return;
  sc->s = s; sc->chan = c; sc->preset = h->preset; sc->part = kp; sc->ngroups = kp->ngroups;
  sc->fx_only = kp->nprogs <= 0;
  mb = (sc->ngroups + 7) / 8; if (mb < 1) mb = 1;
  stride = s->max_block > 0 ? s->max_block : 1;
  sc->buf_stride = stride;
  sc->mask_bytes = mb;
  sc->group_gain = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_gain);
  sc->group_tune = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_tune);
  sc->group_pan = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_pan);
  sc->group_fc = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_fc);
  sc->group_q = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_q);
  sc->group_mod_adsr = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_mod_adsr);
  sc->group_mod_venv = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_mod_venv);
  sc->group_mod_tvol = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_mod_tvol);
  sc->group_cvpan_int = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_cvpan_int);
  sc->group_cvpan = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_cvpan);
  sc->group_cvpan_inv = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_cvpan_inv);
  sc->group_pan_tbl = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_pan_tbl);
  sc->group_cvpitch_int = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_cvpitch_int);
  sc->group_cvpitch = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_cvpitch);
  sc->group_cvpitch_inv = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_cvpitch_inv);
  sc->group_cut_mod = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_cut_mod);
  sc->group_xy_lpf = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_xy_lpf);
  sc->group_xy_hpf = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_xy_hpf);
  sc->group_att = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_att);
  sc->group_hold = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_hold);
  sc->group_dec = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_dec);
  sc->group_sus = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_sus);
  sc->group_rel = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_rel);
  sc->group_lfo_freq = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_lfo_freq);
  sc->group_lfo_depth = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_lfo_depth);
  sc->group_lfo_bypass = malloc((size_t)(sc->ngroups ? sc->ngroups : 1));
  sc->group_vel_int = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_vel_int);
  sc->group_pb_range = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->group_pb_range);
  sc->gmod_int = kp->nmod_names > 0 ? calloc((size_t)kp->nmod_names, sizeof *sc->gmod_int) : NULL;
  if (sc->gmod_int) for (i = 0; i < kp->nmod_names; i++) sc->gmod_int[i] = kp->mod_names[i].intensity;
  sc->gslot_type = calloc((size_t)((sc->ngroups ? sc->ngroups : 1) * 8), 1);
  sc->gslot_sub = calloc((size_t)((sc->ngroups ? sc->ngroups : 1) * 8), 1);
  sc->gslot_bypass = calloc((size_t)((sc->ngroups ? sc->ngroups : 1) * 8), 1);
  sc->gslot_fc = malloc((size_t)((sc->ngroups ? sc->ngroups : 1) * 8) * sizeof *sc->gslot_fc);
  sc->gslot_q = malloc((size_t)((sc->ngroups ? sc->ngroups : 1) * 8) * sizeof *sc->gslot_q);
  sc->group_stereo = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_stereo);
  sc->group_eq_gain = malloc((size_t)((sc->ngroups ? sc->ngroups : 1) * 3) * sizeof *sc->group_eq_gain);
  sc->group_eq_freq = malloc((size_t)((sc->ngroups ? sc->ngroups : 1) * 3) * sizeof *sc->group_eq_freq);
  sc->group_eq_bw = malloc((size_t)((sc->ngroups ? sc->ngroups : 1) * 3) * sizeof *sc->group_eq_bw);
  sc->group_eq_used = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), 1);
  sc->group_allow = malloc((size_t)(sc->ngroups ? sc->ngroups : 1));
  sc->group_purged = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), 1);
  sc->group_out = malloc((size_t)(sc->ngroups ? sc->ngroups : 1) * sizeof *sc->group_out);
  sc->group_phase_inv = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), 1);
  sc->group_lr_swap = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), 1);
  sc->gslot_send = calloc((size_t)(sc->ngroups ? sc->ngroups : 1) * 8 * 8, sizeof *sc->gslot_send);
  sc->gfx = calloc((size_t)(sc->ngroups ? sc->ngroups : 1), sizeof *sc->gfx);
  sc->grp_l = calloc((size_t)(sc->ngroups ? sc->ngroups : 1) * (size_t)stride, sizeof(float));
  sc->grp_r = calloc((size_t)(sc->ngroups ? sc->ngroups : 1) * (size_t)stride, sizeof(float));
  if (kp->nzones > 0) {
    int zi;
    sc->zone_ov = malloc((size_t)kp->nzones * KSP_ZP_COUNT * sizeof *sc->zone_ov);
    if (sc->zone_ov) for (zi = 0; zi < kp->nzones * KSP_ZP_COUNT; zi++) sc->zone_ov[zi] = ZONE_OV_UNSET;
    sc->loop_ov = malloc((size_t)kp->nzones * 8u * KSP_LP_NPARAMS * sizeof *sc->loop_ov);
    if (sc->loop_ov) for (zi = 0; zi < kp->nzones * 8 * KSP_LP_NPARAMS; zi++) sc->loop_ov[zi] = ZONE_OV_UNSET;
  }
  sc->masks = malloc((size_t)KSP_MAX_EV * (size_t)mb);
  sc->kfx = kspfx_new(s->rate, s->max_block);
  sc->mfx = kspfx_new(s->rate, s->max_block);
  sc->sfx = kspfx_new(s->rate, s->max_block);
  for (i = 0; i < 16; i++) sc->bfx[i] = kspfx_new(s->rate, s->max_block);
  sc->bus_l = calloc((size_t)stride, sizeof(float));
  sc->bus_r = calloc((size_t)stride, sizeof(float));
  sc->send_l = calloc((size_t)stride, sizeof(float));
  sc->send_r = calloc((size_t)stride, sizeof(float));
  sc->byp_l = calloc((size_t)stride, sizeof(float));
  sc->byp_r = calloc((size_t)stride, sizeof(float));
  sc->vox_l = calloc((size_t)stride, sizeof(float));
  sc->vox_r = calloc((size_t)stride, sizeof(float));
  sc->ibus_l = calloc((size_t)16 * (size_t)stride, sizeof(float));
  sc->ibus_r = calloc((size_t)16 * (size_t)stride, sizeof(float));
  sc->dir_l = calloc((size_t)NOUT * (size_t)stride, sizeof(float));
  sc->dir_r = calloc((size_t)NOUT * (size_t)stride, sizeof(float));
  sc->sndin_l = calloc((size_t)8 * (size_t)stride, sizeof(float));
  sc->sndin_r = calloc((size_t)8 * (size_t)stride, sizeof(float));
  if (sc->sfx) {
    /* Send slots are silent until a script sets their output gain: no default reverb or delay. */
    for (i = 0; i < 8; i++) {
      kspfx_set_param(sc->sfx, i, KSP_EP_SEND_DRY_LEVEL, 0);
      kspfx_set_param(sc->sfx, i, KSP_EP_SEND_OUTPUT_GAIN, 0);
    }
  }
  if (!sc->group_gain || !sc->group_tune || !sc->group_pan || !sc->group_fc || !sc->group_q ||
      !sc->group_mod_adsr || !sc->group_mod_venv || !sc->group_mod_tvol ||
      !sc->group_cvpan_int || !sc->group_cvpan || !sc->group_cvpan_inv || !sc->group_pan_tbl ||
      !sc->group_cvpitch_int || !sc->group_cvpitch || !sc->group_cvpitch_inv || !sc->group_cut_mod ||
      !sc->group_xy_lpf || !sc->group_xy_hpf ||
      !sc->group_att || !sc->group_hold || !sc->group_dec || !sc->group_sus || !sc->group_rel ||
      !sc->group_lfo_freq || !sc->group_lfo_depth || !sc->group_lfo_bypass ||
      !sc->group_vel_int || !sc->group_pb_range || (kp->nmod_names > 0 && !sc->gmod_int) ||
      !sc->gslot_type || !sc->gslot_sub || !sc->gslot_bypass || !sc->gslot_fc || !sc->gslot_q ||
      !sc->gslot_send || !sc->gfx || !sc->grp_l || !sc->grp_r ||
      !sc->group_out || !sc->group_phase_inv || !sc->group_lr_swap ||
      (kp->nzones > 0 && (!sc->zone_ov || !sc->loop_ov)) ||
      !sc->group_stereo || !sc->group_eq_gain || !sc->group_eq_freq || !sc->group_eq_bw || !sc->group_eq_used ||
      !sc->kfx || !sc->mfx || !sc->sfx || !sc->bus_l || !sc->bus_r || !sc->send_l || !sc->send_r ||
      !sc->byp_l || !sc->byp_r || !sc->vox_l || !sc->vox_r ||
      !sc->ibus_l || !sc->ibus_r || !sc->dir_l || !sc->dir_r || !sc->sndin_l || !sc->sndin_r ||
      !sc->group_allow || !sc->group_purged || !sc->masks) {
    script_ctx_dispose(sc);
    return;
  }
  for (i = 0; i < 16; i++) {
    if (!sc->bfx[i]) { script_ctx_dispose(sc); return; }
    sc->bus_gain[i] = 1; sc->bus_pan[i] = 0; sc->bus_out[i] = -1;
    sc->bus_phase_inv[i] = 0; sc->bus_lr_swap[i] = 0;
  }
  for (i = 0; i < sc->ngroups; i++) {
    int j;
    sc->group_gain[i] = 1; sc->group_tune[i] = 0; sc->group_pan[i] = 0; sc->group_out[i] = -1;
    sc->group_fc[i] = 1000000.0f; sc->group_q[i] = 0; sc->group_allow[i] = 1;
    sc->group_stereo[i] = 500000.0f;
    for (j = 0; j < 3; j++) {
      sc->group_eq_gain[i * 3 + j] = 500000.0f;
      sc->group_eq_freq[i * 3 + j] = 500000.0f;
      sc->group_eq_bw[i * 3 + j] = 500000.0f;
    }
    sc->group_att[i] = sc->group_hold[i] = sc->group_dec[i] = sc->group_sus[i] = sc->group_rel[i] = -1;
    sc->group_lfo_freq[i] = 4.59826f; sc->group_lfo_depth[i] = 0; sc->group_lfo_bypass[i] = 1;
    sc->group_vel_int[i] = -1;
    for (j = 0; j < 8; j++) {
      sc->gslot_fc[i * 8 + j] = 1000000.0f; sc->gslot_q[i * 8 + j] = 0;
    }
  }
  /* Instrument insert slots start empty (KSP_EFX_NONE), as in Kontakt. A script that wants an effect puts its
     type in the slot with ENGINE_PAR_EFFECT_TYPE; merely mentioning effect parameters, or touching parameters
     of a send slot, must not switch a default delay or reverb onto every note. */
  sc->global_fc = 1000000.0f; sc->global_q = 0;
  sc->master_gain = 1.0f; sc->master_pan = 0; sc->master_tune = 0;
  for (i = 0; i < KSP_MAX_EV; i++) { sc->ev[i].mask = sc->masks + (size_t)i * mb; sc->ev[i].voice_count = 0; }
  sc->next_id = 1; sc->nslots = 0;
  h->scr = sc;
  script_host_init(sc);
  sc->cur_slot = 0;
  for (i = 0; i < kp->ninit_eps; i++) {
    const KspEpInit *e = &kp->init_eps[i];
    if (e->ir) host_load_ir(sc, e->ir, e->slot, e->bus);
    else host_set_engine_par(sc, e->par, e->val, e->group, e->slot, e->bus);
  }
  for (i = 0; i < kp->nprogs && i < KSP_MAX_SCRIPT_SLOTS; i++) {
    KspState *st;
    sc->cur_slot = i;
    st = ksp_state_new_shared(kp->progs[i], &sc->host, sc->nst > 0 ? sc->sts[0] : NULL);
    if (!st) { h->scr = NULL; script_ctx_dispose(sc); return; }
    sc->sts[sc->nst++] = st;
    ksp_state_set_midi_channel(st, c);
    for (j = 0; j < kp->nui_cc; j++)
      if (kp->ui_cc[j].slot == i)
        ksp_state_bind_ui_cc(st, kp->ui_cc[j].kind, kp->ui_cc[j].index, kp->ui_cc[j].cc);
    for (j = 0; j < 128; j++) ksp_state_set_cc(st, j, h->c.cc[j]);
    ksp_state_set_cc(st, 128, h->c.bend - 8192);
    ksp_state_set_cc(st, 129, h->c.pressure);
    ksp_font_apply_preset(kf, h->preset, i, st);
    ksp_state_tick(st, script_now_us(sc));
    ksp_state_run_persist(st);
  }
  for (j = 0; j < sc->nst; j++) { sc->cur_slot = j; ksp_state_pgs_changed(sc->sts[j]); }
  for (j = 0; j < sc->nst; j++) { sc->cur_slot = j; ksp_state_tick(sc->sts[j], script_now_us(sc) + 1.0); }
  ksp_ui_apply_cfg_overrides(s, sc);
  s->kui_dirty = 1;
  script_finalize_events(s, c);
}
static void script_channel_free(SmpSynth *s, int c) {
  Chan *h = &s->ch[c]; ScriptCtx *sc = h->scr; int i;
  if (!sc) return;
  for (i = 0; i < MAXV; i++) {
    Slot *t = &s->sl[i];
    if (t->st != V_FREE && t->script && t->script_ctx == sc) kill_voice(s, i, 0);
  }
  h->scr = NULL;
  script_ctx_dispose(sc);
  s->kui_dirty = 1;
}
static void script_channel_flush(SmpSynth *s, int c) {
  ScriptCtx *sc = s->ch[c].scr; int i, j;
  if (!sc) return;
  for (i = 0; i < KSP_MAX_EV; i++) {
    sc->ev[i].active = 0; sc->ev[i].started = 0; sc->ev[i].stopped = 0; sc->ev[i].voice_count = 0;
  }
  sc->nslots = 0;
  memset(sc->auto_ev, 0, sizeof sc->auto_ev);
  memset(sc->xev, 0, sizeof sc->xev);
  memset(sc->note_ev_id, 0, sizeof sc->note_ev_id);
  if (sc->kfx) kspfx_clear(sc->kfx);
  if (sc->mfx) kspfx_clear(sc->mfx);
  if (sc->sfx) kspfx_clear(sc->sfx);
  if (sc->gfx) for (i = 0; i < sc->ngroups; i++) if (sc->gfx[i]) kspfx_clear(sc->gfx[i]);
  for (i = 0; i < 16; i++) if (sc->bfx[i]) kspfx_clear(sc->bfx[i]);
  for (j = 0; j < sc->nst; j++)
    for (i = 0; i < 128; i++) ksp_state_key_down(sc->sts[j], i, 0);
}
static void script_note(SmpSynth *s, int c, int on, int key, int vel) {
  ScriptCtx *sc = s->ch[c].scr; int eid, prev_eid, prev_ign, i;
  int prev_key = sc ? sc->note_key : 0, prev_vel = sc ? sc->note_vel : 0;
  double prev_vol = sc ? sc->note_vol_gain : 1, prev_tune = sc ? sc->note_tune_semi : 0;
  double prev_pan = sc ? sc->note_pan_sf2 : 0;
  ExtEvent *xe = NULL;
  if (!sc || !sc->nst) return;
  if (key < 0 || key > 127) return;
  if (on) {
    eid = (int)(++s->ext_event + 1000000);
    xe = xev_new(sc, eid, key, vel);
    sc->note_ev_id[key] = eid;
  } else {
    eid = sc->note_ev_id[key];
    if (eid) {
      sc->note_ev_id[key] = 0;
      xe = xev_find(sc, eid);
      if (xe) { xe->active = 1; xe->rel_vel = vel; }
    } else {
      eid = (int)(++s->ext_event + 1000000);
      xe = xev_new(sc, eid, key, vel);
      if (xe) xe->rel_vel = vel;
    }
  }
  prev_eid = sc->note_eid; prev_ign = sc->note_ignored;
  sc->note_eid = eid; sc->note_ignored = 0;
  sc->note_key = key; sc->note_vel = vel;
  sc->note_vol_gain = 1; sc->note_tune_semi = 0; sc->note_pan_sf2 = 0;
  for (i = 0; i < sc->nst; i++) {
    sc->cur_slot = i;
    ksp_state_tick(sc->sts[i], script_now_us(sc));
    ksp_state_note(sc->sts[i], on, key, vel, eid);
  }
  if (on) {
    if (!sc->note_ignored) {
      int aid = host_play_note(sc, sc->note_key, sc->note_vel, 0, -1);
      if (aid) {
        int ei = script_ev_find(sc, aid);
        if (ei >= 0) {
          /* the default auto-play event has the same id the script saw for the incoming note */
          sc->ev[ei].id = eid;
          sc->ev[ei].tune_semi = sc->note_tune_semi;
          sc->ev[ei].vol_gain = sc->note_vol_gain;
          sc->ev[ei].pan_sf2 = sc->note_pan_sf2;
          if (xe) { memcpy(sc->ev[ei].custom, xe->custom, sizeof xe->custom); sc->ev[ei].marks = xe->marks; }
          sc->auto_ev[key] = eid;
        }
      }
    }
  } else if (!sc->note_ignored) {
    int aid = sc->auto_ev[key];
    if (aid) { sc->auto_ev[key] = 0; host_note_off(sc, aid); }
  }
  script_finalize_events(s, c);
  if (!on && xe) xe->active = 0;
  sc->note_eid = prev_eid; sc->note_ignored = prev_ign;
  sc->note_key = prev_key; sc->note_vel = prev_vel;
  sc->note_vol_gain = prev_vol; sc->note_tune_semi = prev_tune; sc->note_pan_sf2 = prev_pan;
}
static void script_control(SmpSynth *s, int c, int cc, int val) {
  ScriptCtx *sc = s->ch[c].scr; int i;
  if (!sc || !sc->nst) return;
  for (i = 0; i < sc->nst; i++) {
    sc->cur_slot = i;
    ksp_state_tick(sc->sts[i], script_now_us(sc));
    ksp_state_controller(sc->sts[i], cc, val);
  }
  script_finalize_events(s, c);
}
static int script_controller_ignored(ScriptCtx *sc) {
  int i;
  if (!sc) return 0;
  for (i = 0; i < sc->nst; i++) if (ksp_state_controller_ignored(sc->sts[i])) return 1;
  return 0;
}
static void script_poly_at(SmpSynth *s, int c, int note, int val) {
  ScriptCtx *sc = s->ch[c].scr; int i;
  if (!sc || !sc->nst) return;
  for (i = 0; i < sc->nst; i++) {
    sc->cur_slot = i;
    ksp_state_tick(sc->sts[i], script_now_us(sc));
    ksp_state_poly_at(sc->sts[i], note, val);
  }
  script_finalize_events(s, c);
}
static void script_rpn(SmpSynth *s, int c, int is_nrpn, int addr, int val) {
  ScriptCtx *sc = s->ch[c].scr; int i;
  if (!sc || !sc->nst) return;
  for (i = 0; i < sc->nst; i++) {
    sc->cur_slot = i;
    ksp_state_tick(sc->sts[i], script_now_us(sc));
    ksp_state_rpn(sc->sts[i], is_nrpn, addr, val);
  }
  script_finalize_events(s, c);
}
static void script_block_tick(SmpSynth *s) {
  int c, i, j;
  s->now = s->clock;
  for (c = 0; c < NCH; c++) {
    ScriptCtx *sc = s->ch[c].scr;
    if (!sc || !sc->nst) continue;
    for (j = 0; j < sc->nst; j++) { sc->cur_slot = j; ksp_state_tick(sc->sts[j], script_now_us(sc)); }
    for (i = 0; i < sc->nslots; i++) {
      int at = sc->slots[i]; Slot *t = &s->sl[at];
      if (t->script_group < 0 || t->script_group >= sc->ngroups) continue;
      if (fabs((double)(script_lfo_factor(sc, t->script_group) - t->script_lfo_applied)) > 0.0005 ||
          fabs(script_cc_gain(sc, t->script_group) - t->script_cc_factor) > 0.0005)
        script_update_slot_gain(sc, at);
    }
    script_finalize_events(s, c);
  }
}

/* SFZ's polyphony and note_polyphony, before region r starts on channel c: while the channel already has that
   many voices of r's group sounding (not released or fading), or that many of r's group on this key, the oldest
   of them stops (stop_by_mode). A stereo pair counts once (its follower isn't counted) and stops together; voices
   the current note event started are never counted or stopped, so a layered or stereo note keeps every voice. */
static void poly_limit(SmpSynth *s, int c, int key, const SmpSfRegion *r) {
  int pass;
  for (pass = 0; pass < 2; pass++) {
    int lim = pass ? r->cond.note_polyphony : r->cond.polyphony;
    if (!lim) continue;
    for (;;) {
      int i, n = 0, old = -1, pk;
      for (i = 0; i < MAXV; i++) {
        Slot *t = &s->sl[i];
        if (t->st == V_FREE || t->chan != c || !t->reg || t->reg->cond.group != r->cond.group) continue;
        if (t->reg->cond.pair || t->ev == s->serial) continue;
        if (pass && t->key != key) continue;
        if (t->st == V_LIVE && (s->v[i].released || s->v[i].killing)) continue;
        n++;
        if (old < 0 || t->age < s->sl[old].age) old = i;
      }
      if (n < lim || old < 0) break;
      pk = partner_of(s, old);
      stop_by_mode(s, old);
      if (pk >= 0) stop_by_mode(s, pk);
    }
  }
}

/* held: a release trigger's seconds held (it starts with its key up), else negative. Returns the slot, or -1 */
static int start_region(SmpSynth *s, int c, int key, int vel, const SmpSfRegion *r, double held) {
  int i; Slot *t;
  if (r->cond.polyphony || r->cond.note_polyphony) poly_limit(s, c, key, r);
  i = free_slot(s);
  if (i < 0) return -1;
  t = &s->sl[i];
  memset(t, 0, sizeof *t);
  t->chan = c; t->key = key; t->vel = vel; t->keydown = held < 0; t->reg = r; t->excl = r->gen[G_EXCL];
  t->rt = held >= 0; t->held = held;
  t->vid = ++s->vid; t->ev = s->serial; t->partner = -1;
  t->kslot = s->nks ? kslot_of(s, s->ch[c].preset) : -1;
  t->keydelta = s->ch[c].prev_key >= 0 ? key - s->ch[c].prev_key : 0;   /* before note_on moves prev_key on */
  {
    ScriptCtx *fxc = s->ch[c].scr;
    if (fxc && fxc->fx_only && fxc->part && s->cur && s->cur->regions && s->cur->rstart && r >= s->cur->regions) {
      int pi = s->ch[c].preset;
      if (pi >= 0 && pi < s->cur->nphdr) {
        int k = (int)(r - s->cur->regions) - s->cur->rstart[pi];
        if (k >= 0 && k < fxc->part->nregions && fxc->part->region_group)
          t->script_group = fxc->part->region_group[k];
      }
    }
  }
  /* a stereo pair's follower links with its leader, the region just before it, started by this same event */
  if (r->cond.pair && s->last_reg == r - 1 && s->last_slot >= 0 && s->last_slot != i && s->sl[s->last_slot].vid == s->last_vid &&
      s->sl[s->last_slot].st != V_FREE) {
    t->partner = s->last_slot; t->partner_vid = s->last_vid;
    s->sl[s->last_slot].partner = i; s->sl[s->last_slot].partner_vid = t->vid;
  }
  s->last_reg = r; s->last_slot = i; s->last_vid = t->vid;
  t->st = V_PENDING;
  t->since = GetTickCount64();
  s->ch[c].c.keypan = smp_key_pan_on() && !s->ch[c].drum;
  if (try_start(s, i)) return i;
  /* not loaded yet (the font is still loading): the loader fetches or decodes this sample next, ahead of the rest,
     so a note played while a big instrument loads sounds a moment late instead of not at all */
  smp_sf_hint(s->cur, r->sample);
  if (s->offline || s->render_offline) {   /* an offline render waits, so the note starts on its frame: its sample
                                              first, for as long as the loader keeps making progress */
    smp_sf_wait_loaded(s->cur, r->sample);
    if (try_start(s, i)) return i;
  }
  /* pending: it starts on the first block its sample is there (late, from the beginning) */
  return i;
}

/* stop the ambient voices on channel c (a preset change or a mode change) */
static void stop_ambient(SmpSynth *s, int c) {
  int i;
  for (i = 0; i < MAXV; i++)
    if (s->sl[i].st != V_FREE && s->sl[i].chan == c && s->sl[i].ambient) kill_voice(s, i, KILL_MS);
}

/* start the ambient (trigger=ambient) regions of channel c's preset: the room noise bed plays key 120, velocity 2
   like the script's play_note(120, 2, 0, 0), and loops without a note keeping it alive */
static void start_ambient(SmpSynth *s, int c, int preset) {
  const SmpSfRegion *regs = NULL; int n, i;
  if (!s->cur || preset < 0) return;
  n = smp_sf_regions(s->cur, preset, &regs);
  for (i = 0; i < n; i++) {
    const SmpSfRegion *r = &regs[i]; int at;
    if (r->cond.trigger != SMP_TRIG_AMBIENT) continue;
    s->last_reg = NULL; s->last_slot = -1;
    at = start_region(s, c, 120, 2, r, -1);
    if (at >= 0) { s->sl[at].ambient = 1; s->sl[at].keydown = 0; }
  }
}

/* one ambient bed per distinct preset in use: started on the lowest channel playing it, stopped when that preset
   changes or no channel plays it any more. A flush starts them again on the next block. */
static void reconcile_ambient(SmpSynth *s) {
  int c, j;
  for (c = 0; c < NCH; c++) {
    Chan *h = &s->ch[c]; int owner = h->preset >= 0;
    if (owner) for (j = 0; j < c; j++) if (s->ch[j].preset == h->preset) { owner = 0; break; }
    if (!owner) {
      if (h->amb_started >= 0) { stop_ambient(s, c); h->amb_started = -1; }
      continue;
    }
    if (h->amb_started != h->preset) {
      stop_ambient(s, c);
      h->amb_started = h->preset;
      start_ambient(s, c, h->preset);
    }
  }
}

static int sustained(const Chan *h) { return h->c.cc[64] >= 64; }
static int sostenuto(const Chan *h) { return h->c.cc[66] >= 64; }

/* ---- region conditions (see the top) ---- */

static int bit(const uint8_t *m, int key) { return m && key >= 0 && key < 128 && (m[key >> 3] >> (key & 7) & 1); }

/* the random draw, in [0, 1): xorshift32's top 24 bits */
static float draw(SmpSynth *s) {
  uint32_t x = s->rng;
  x ^= x << 13; x ^= x >> 17; x ^= x << 5;
  s->rng = x;
  return (float)((x >> 8) * (1.0 / 16777216.0));
}

/* Round-robin and random start-criteria conditions shared by normal and script-triggered notes. The round-robin
   set advances once per event (serial), so it must be called for every region of the event. */
static int region_seq_random_ok(SmpSynth *s, int c, const SmpSfRegion *r, float rnd) {
  const SmpSfCond *d = &r->cond;
  if (rnd < d->lorand || (rnd >= d->hirand && d->hirand < 1)) return 0;
  if (d->seq_len && r->rr_set >= 0) {
    Seq *q = s->sq; uint32_t *cnt; int seq_random = 0;
    if (!q || r->rr_set >= q->n) return d->seq_pos == 1;
    if (s->cur && s->cur->rr_random && s->cur->regions &&
        r >= s->cur->regions && r < s->cur->regions + s->cur->nregions) {
      int idx = (int)(r - s->cur->regions);
      if (idx >= 0 && idx < s->cur->nregions) seq_random = s->cur->rr_random[idx];
    }
    if (seq_random) {
      uint32_t *pick = &q->seq[(size_t)c * q->n + r->rr_set];
      uint32_t *last = &q->last[(size_t)c * q->n + r->rr_set];
      if (q->stamp[r->rr_set] != s->serial) {
        uint32_t j = 1 + (uint32_t)(draw(s) * (double)d->seq_len);
        if (j > d->seq_len) j = d->seq_len;
        if (*last && j == *last) j = j <= 1 ? 2 : j - 1;
        if (j > d->seq_len) j = 1;
        *last = j; *pick = j;
        q->stamp[r->rr_set] = s->serial;
      }
      if ((int)*pick != d->seq_pos) return 0;
    } else {
      cnt = &q->seq[(size_t)c * q->n + r->rr_set];
      if (q->stamp[r->rr_set] != s->serial) { q->stamp[r->rr_set] = s->serial; (*cnt)++; }
      if ((int)((*cnt - 1) % d->seq_len) + 1 != d->seq_pos) return 0;
    }
  }
  return 1;
}

/* 1 when region r plays for this note event on channel c: a note-on (release 0; others is how many other keys are
   down) or a note-off's release triggers (release 1). Its round-robin set advances here, once per event (serial),
   when everything else holds, so call this for every region of the event, in any order, as often as needed. */
static int cond_ok(SmpSynth *s, int c, const SmpSfRegion *r, int key, int vel, int release, float rnd, int others) {
  Chan *h = &s->ch[c]; const SmpSfCond *d = &r->cond; int i;
  if (key < r->lokey || key > r->hikey || vel < r->lovel || vel > r->hivel) return 0;
  if (release) { if (d->trigger != SMP_TRIG_RELEASE) return 0; }
  else switch (d->trigger) {
    case SMP_TRIG_ATTACK: break;
    case SMP_TRIG_FIRST: if (others) return 0; break;
    case SMP_TRIG_LEGATO: if (!others) return 0; break;
    default: return 0;
  }
  if (d->sw_lokey >= 0 && key >= d->sw_lokey && key <= d->sw_hikey && bit(sf_preset_swmask(s->cur, h->preset), key)) return 0;
  if (d->sw_last >= 0 && (h->sw_last >= 0 ? h->sw_last : d->sw_default) != d->sw_last) return 0;
  if (d->sw_down >= 0 && !h->held[d->sw_down]) return 0;
  if (d->sw_up >= 0 && h->held[d->sw_up]) return 0;
  if (d->sw_previous >= 0 && h->prev_key != d->sw_previous) return 0;
  for (i = 0; i < d->locc_n && i < 4; i++)
    if (h->c.cc[d->locc[i].cc & 127] < d->locc[i].lo || h->c.cc[d->locc[i].cc & 127] > d->locc[i].hi) return 0;
  if (!region_seq_random_ok(s, c, r, rnd)) return 0;
  return 1;
}

/* before region r starts on channel c: its exclusive class (SF2) ends the channel's voices of that class (5 ms),
   and its group stops the channel's voices whose off_by is that group, each by its own off_mode */
static void make_room(SmpSynth *s, int c, const SmpSfRegion *r) {
  int i, ex = r->gen[G_EXCL]; uint32_t g = r->cond.group;
  for (i = 0; i < MAXV; i++) {
    Slot *t = &s->sl[i];
    if (t->st == V_FREE || t->chan != c) continue;
    if (ex && t->excl == ex) kill_voice(s, i, KILL_MS);
    else if (g && t->reg && t->reg->cond.off_by == g) {
      if (t->reg->cond.off_mode == 1) stop_voice(s, i); else kill_voice(s, i, KILL_MS);
    }
  }
}

/* the regions of one note event (only those covering its key, by the font's key index; regs, idx and n from
   sf_key_regions): first what they stop (exclusive classes, off_by), then they start. That first pass runs only
   for a preset with regions that can stop others, and then only on those regions. A region whose crossfades put
   the note at 0 starts no voice. */
static void start_event(SmpSynth *s, int c, int key, int vel, int release, float rnd, int others, double held,
                        const SmpSfRegion *regs, const uint32_t *idx, int n, int flags) {
  int k;
  s->serial++;
  s->last_reg = NULL; s->last_slot = -1;
  if (flags & SF_PF_ROOM)
    for (k = 0; k < n; k++) {
      const SmpSfRegion *r = &regs[idx ? idx[k] : k];
      if (!r->gen[G_EXCL] && !r->cond.group) continue;
      if (cond_ok(s, c, r, key, vel, release, rnd, others)) make_room(s, c, r);
    }
  s->protect = s->age + 1;                      /* the voices this event starts are never its victims */
  {
    int ks = s->nks ? kslot_of(s, s->ch[c].preset) : -1;
    for (k = 0; k < n; k++) {
      const SmpSfRegion *r = &regs[idx ? idx[k] : k];
      if (!cond_ok(s, c, r, key, vel, release, rnd, others) || smp_sfv_xf_silent(r, key, vel)) continue;
      /* a layer a knob has at 0 (Decent Sampler) starts no voice either; raising it later doesn't add one */
      if (ks >= 0 && r->cond.layer && r->cond.layer <= KLAYERS && s->lgain[ks][r->cond.layer] <= 0) continue;
      start_region(s, c, key, vel, r, held);
    }
  }
  s->protect = 0;
}

/* a key's release triggers, now: at the note-on's velocity and draw, held for the time since the note-on. Nothing
   to do (not even a look at the regions) for a preset with no release regions. */
static void release_triggers(SmpSynth *s, int c, int key) {
  Chan *h = &s->ch[c]; const SmpSfRegion *regs; const uint32_t *idx; int n, flags;
  if (!listens(s, c) || !s->cur || h->preset < 0) return;
  n = sf_key_regions(s->cur, h->preset, key, &regs, &idx, &flags);
  if (!(flags & SF_PF_RELEASE) || bit(sf_preset_swmask(s->cur, h->preset), key)) return;   /* or a keyswitch key */
  start_event(s, c, key, h->on_vel[key], 1, h->rnd[key], 0, (double)(s->now - h->on_at[key]) / s->rate,
              regs, idx, n, flags);
}

static void note_off(SmpSynth *s, int c, int key) {
  Chan *h = &s->ch[c]; int i;
  if (h->scr && !h->scr->fx_only) {
    int v = h->on_vel[key] ? h->on_vel[key] : 1;
    h->held[key] = 0;
    script_note(s, c, 0, key, v);
    return;
  }
  for (i = 0; i < MAXV; i++) {
    Slot *t = &s->sl[i];
    if (t->st == V_FREE || t->chan != c || t->key != key || !t->keydown || t->ambient) continue;
    t->keydown = 0;
    if (sustained(h) || (t->sost && sostenuto(h))) continue;   /* the pedals hold it */
    release_voice(s, i);
  }
  if (h->held[key]) {
    h->held[key] = 0;
    if (sustained(h) || (h->ksost[key] && sostenuto(h))) h->rel_wait[key] = 1;   /* at the pedal's let-go */
    else release_triggers(s, c, key);
  }
}

static void note_on(SmpSynth *s, int c, int key, int vel) {
  Chan *h = &s->ch[c]; const uint8_t *mask; const SmpSfRegion *regs; const uint32_t *idx; int i, n, flags, others = 0;
  if (!listens(s, c) || !s->cur || h->preset < 0) return;
  if (h->scr && !h->scr->fx_only) {
    h->held[key] = 1; h->ksost[key] = 0; h->rel_wait[key] = 0;
    h->on_vel[key] = (uint8_t)vel; h->on_at[key] = s->now; h->rnd[key] = draw(s);
    script_note(s, c, 1, key, vel);
    h->prev_key = key;
    return;
  }
  mask = sf_preset_swmask(s->cur, h->preset);
  for (i = 0; i < 128; i++) if (i != key && h->held[i] && !bit(mask, i)) others++;
  h->held[key] = 1; h->ksost[key] = 0;
  h->rel_wait[key] = 0;                         /* struck again: a release still waiting for the pedal is dropped */
  if (bit(mask, key)) {                         /* a keyswitch: it never sounds */
    h->sw_last = key;
    h->prev_key = key;
    return;
  }
  h->on_vel[key] = (uint8_t)vel; h->on_at[key] = s->now; h->rnd[key] = draw(s);
  /* the same key again: the earlier voices of that key are released (as FluidSynth does); release triggers
     play on */
  for (i = 0; i < MAXV; i++) {
    Slot *t = &s->sl[i];
    if (t->st == V_FREE || t->chan != c || t->key != key || t->rt || t->ambient || t->script) continue;
    t->keydown = 0; t->sost = 0;
    release_voice(s, i);
  }
  n = sf_key_regions(s->cur, h->preset, key, &regs, &idx, &flags);
  start_event(s, c, key, vel, 0, h->rnd[key], others, -1, regs, idx, n, flags);
  h->prev_key = key;
}

/* the voices of channel c whose keys are up and whose pedals have let go are released, and the release triggers
   that waited for the pedals play */
static void let_go(SmpSynth *s, int c) {
  Chan *h = &s->ch[c]; int i;
  for (i = 0; i < MAXV; i++) {
    Slot *t = &s->sl[i];
    if (t->st == V_FREE || t->chan != c || t->keydown || t->rt || t->ambient || t->script) continue;
    if (t->sost && !sostenuto(h)) t->sost = 0;
    if (sustained(h) || t->sost) continue;
    release_voice(s, i);
  }
  for (i = 0; i < 128; i++) {
    if (!h->rel_wait[i] || h->held[i] || sustained(h) || (h->ksost[i] && sostenuto(h))) continue;
    h->rel_wait[i] = 0;
    release_triggers(s, c, i);
  }
}

static void update_chan(SmpSynth *s, int c) {
  int i;
  for (i = 0; i < MAXV; i++) if (s->sl[i].st == V_LIVE && s->sl[i].chan == c) smp_sfv_update(&s->v[i], &s->ch[c].c);
}

static void all_notes_off(SmpSynth *s, int c) {   /* CC123: every key up, the pedals still respected; no release
                                                     triggers (a stop shouldn't burst into release samples) */
  int i;
  for (i = 0; i < MAXV; i++) if (s->sl[i].st != V_FREE && s->sl[i].chan == c) s->sl[i].keydown = 0;
  memset(s->ch[c].held, 0, sizeof s->ch[c].held);
  memset(s->ch[c].rel_wait, 0, sizeof s->ch[c].rel_wait);
  let_go(s, c);
}

static void sound_off(SmpSynth *s, int c) {       /* CC120, and resets (c < 0: every channel) */
  int i;
  for (i = 0; i < MAXV; i++) if (s->sl[i].st != V_FREE && (c < 0 || s->sl[i].chan == c)) kill_voice(s, i, KILL_MS);
  for (i = 0; i < NCH; i++) if (c < 0 || i == c) memset(s->ch[i].rel_wait, 0, sizeof s->ch[i].rel_wait);
}

static void tuning(Chan *h) {
  h->c.bend_range_cents = h->range_semis * 100 + h->range_cents;
  h->c.fine_cents = (int)floor((h->fine14 - 8192) * 100.0 / 8192.0 + 0.5);
}

/* data entry: CC6 (msb 1) or CC38 (msb 0) for the selected RPN; NRPN values are tracked for scripts */
static void data_entry(Chan *h, int msb, int v) {
  if (h->nrpn) {
    if (msb) h->nrpn_val = (h->nrpn_val & 127) | (v << 7);
    else h->nrpn_val = (h->nrpn_val & ~127) | v;
    return;
  }
  if (msb) h->rpn_val = (h->rpn_val & 127) | (v << 7);
  else h->rpn_val = (h->rpn_val & ~127) | v;
  if (h->rpn_msb != 0) return;
  switch (h->rpn_lsb) {
    case 0: if (msb) h->range_semis = v; else h->range_cents = v; break;               /* bend range */
    case 1: h->fine14 = msb ? (v << 7 | (h->fine14 & 127)) : ((h->fine14 & ~127) | v); break;   /* fine */
    case 2: if (msb) h->c.coarse_semis = v - 64; break;                              /* coarse tuning */
    default: return;
  }
  tuning(h);
}

static void control(SmpSynth *s, int c, int n, int v) {
  Chan *h = &s->ch[c];
  int was_sus = sustained(h), was_sost = sostenuto(h);
  uint8_t oldcc = (uint8_t)h->c.cc[n], oldset = h->cc_set[n];
  if (n >= 120) {
    if (n == 120) sound_off(s, c);
    else if (n == 121) { chan_controllers(h); font_ccs(s, h); tuning(h); let_go(s, c); update_chan(s, c); }
    else if (n >= 123) all_notes_off(s, c);    /* 123, and the mode messages 124..127 that imply it */
    /* 122, Local Control, has nothing to do in a synth without a keyboard */
    return;
  }
  h->c.cc[n] = (uint8_t)v;
  h->cc_set[n] = 1;
  if (s->cur && s->cur->cc_route[n]) {
    h->c.cc[s->cur->cc_route[n] - 1] = (uint8_t)v;   /* samplosis_cc_route */
    h->cc_set[s->cur->cc_route[n] - 1] = 1;
  }
  if (s->nks && knob_cc(s, h->preset, n, v)) { s->kseen = s->kgen; knob_apply(s); }   /* a knob's CC: at once */
  switch (n) {
    case 0: h->msb = v; break;
    case 32: h->lsb = v; break;
    case 6: data_entry(h, 1, v); break;
    case 38: data_entry(h, 0, v); break;
    case 98: h->nrpn = 1; h->nrpn_lsb = v; break;
    case 99: h->nrpn = 1; h->nrpn_msb = v; break;
    case 100: h->rpn_lsb = v; h->nrpn = 0; break;
    case 101: h->rpn_msb = v; h->nrpn = 0; break;
    case 64: if (was_sus && !sustained(h)) let_go(s, c); break;
    case 66:
      if (!was_sost && sostenuto(h)) {         /* catches the notes down right now */
        int i;
        for (i = 0; i < MAXV; i++) if (s->sl[i].st != V_FREE && s->sl[i].chan == c && s->sl[i].keydown) s->sl[i].sost = 1;
        for (i = 0; i < 128; i++) h->ksost[i] = h->held[i];
      } else if (was_sost && !sostenuto(h)) {
        let_go(s, c);
        memset(h->ksost, 0, sizeof h->ksost);
      }
      break;
  }
  if (h->scr && !h->scr->fx_only) {
    script_control(s, c, n, v);
    if (script_controller_ignored(h->scr)) { h->c.cc[n] = oldcc; h->cc_set[n] = oldset; }
    if (n == 6 || n == 38) {
      if (h->nrpn) script_rpn(s, c, 1, (h->nrpn_msb << 7) | h->nrpn_lsb, h->nrpn_val);
      else script_rpn(s, c, 0, (h->rpn_msb << 7) | h->rpn_lsb, h->rpn_val);
    }
  }
  update_chan(s, c);
}

static void program(SmpSynth *s, int c, int p) {
  Chan *h = &s->ch[c];
  /* CC0 is the bank; CC32 counts only when CC0 is 0 and the font has that bank (XG style) */
  h->bank = h->msb;
  if (h->msb == 0 && h->lsb != 0 && s->cur && has_bank(s->cur, h->lsb)) h->bank = h->lsb;
  h->program = p;
  resolve(s, c);
}

static void system_reset(SmpSynth *s) {           /* GM, GS and XG reset: every channel back to power-on */
  int c;
  sound_off(s, -1);
  for (c = 0; c < NCH; c++) { script_channel_free(s, c); chan_defaults(&s->ch[c]); font_ccs(s, &s->ch[c]); }
  seq_clear(s, -1);
  resolve_all(s);
  for (c = 0; c < NCH; c++) {
    Chan *h = &s->ch[c];
    if (!h->scr && h->preset >= 0 && s->cur && s->cur->ksp && ksp_font_preset_part((KspFont *)s->cur->ksp, h->preset))
      script_channel_configure(s, c);
  }
}

/* ---- sf_used presets ---- */
static void used_release(SmpSynth *s, LONG who) {   /* releases them if held; who is U_MAIN or U_AUDIO */
  int i;
  if (InterlockedCompareExchange(&s->used_state, who, U_HELD) != U_HELD) return;
  for (i = 0; i < s->nused; i++) smp_sf_use(s->used_font, s->used[i], -1);
  InterlockedExchange(&s->used_state, U_NONE);
}

static void used_drop_main(SmpSynth *s) {
  used_release(s, U_MAIN);
  while (s->used_state == U_AUDIO) Sleep(0);       /* the audio thread is releasing them: a moment */
}

static void used_set(SmpSynth *s, SmpFont *f, const int *list, int n) {
  int i;
  used_drop_main(s);
  if (!f || n <= 0) return;
  s->used_font = f; s->nused = n;
  for (i = 0; i < n; i++) { s->used[i] = list[i]; smp_sf_use(f, list[i], 1); }
  InterlockedExchange(&s->used_left, (LONG)(HOLD_SECONDS * s->rate));
  InterlockedExchange(&s->used_armed, 0);
  InterlockedExchange(&s->used_state, U_HELD);
}

/* ---- life cycle ---- */
SMP_API SmpSynth *smp_synth_new(double rate, int max_block) {
  SmpSynth *s; int i;
  if (!(rate > 0) || max_block <= 0) return NULL;
  s = (SmpSynth *)calloc(1, sizeof *s);
  if (!s) return NULL;
  s->rate = rate; s->max_block = max_block;
  s->v = (SmpSfVoice *)calloc(MAXV, sizeof *s->v);
  s->sl = (Slot *)calloc(MAXV, sizeof *s->sl);
  s->rev = (float *)calloc((size_t)max_block, sizeof(float));
  s->cho = (float *)calloc((size_t)max_block, sizeof(float));
  s->fx = smp_sffx_new(rate);
  {
    int bad = !s->v || !s->sl || !s->rev || !s->cho || !s->fx;
    for (i = 0; i < KSLOTS; i++) {
      s->bus[i][0] = (float *)calloc((size_t)max_block, sizeof(float));
      s->bus[i][1] = (float *)calloc((size_t)max_block, sizeof(float));
      bad |= !s->bus[i][0] || !s->bus[i][1];
    }
    s->kui_q = calloc(KUI_Q, sizeof *s->kui_q);
    bad |= !s->kui_q;
    if (bad) {
      for (i = 0; i < KSLOTS; i++) { free(s->bus[i][0]); free(s->bus[i][1]); }
      free(s->kui_q);
      free(s->v); free(s->sl); free(s->rev); free(s->cho); smp_sffx_free(s->fx); free(s); return NULL;
    }
  }
  s->bpm = bits_of(120.0);
  s->transport_running = 0; s->song_pos_ticks = 0; s->song_pos_frame = 0; s->bar_start_ticks = 0;
  s->sig_num = 4; s->sig_den = 4; s->transport_edge = 0;
  for (i = SMP_NPARAMS; i < SMP_NALLPARAMS; i++) s->p[i - SMP_NPARAMS] = bits_of(smp_param_info(i)->def);
  s->rng = 0x9E3779B9u;                        /* the same draws in every new synth */
  for (i = 0; i < NCH; i++) { s->ch[i].preset = -1; chan_defaults(&s->ch[i]); s->chan_preset[i] = -1; }
  cfg_default(&s->mcfg); cfg_default(&s->cfg);
  cfg_publish(s); s->cfg_seen = s->cfg_seq;
  s->gain = 1; s->test_wait = 1;
  return s;
}

static void chains_free(Chains *c) {
  int i;
  if (!c) return;
  for (i = 0; i < KSLOTS; i++) sf_chain_free(c->c[i]);
  free(c);
}

/* main thread: font f's chains (NULL when none of its knobbed presets has effects); *oom set when memory ran out */
static Chains *chains_new(const SmpSynth *s, const SmpFont *f, int *oom) {
  int pub[KSLOTS], n, sl, any = 0;
  const SfKnobs *kk[KSLOTS];
  Chains *c;
  *oom = 0;
  n = knob_slots(f, pub, kk);
  for (sl = 0; sl < n; sl++) any |= kk[sl]->nfx > 0;
  if (!any) return NULL;
  if (!(c = (Chains *)calloc(1, sizeof *c))) { *oom = 1; return NULL; }
  c->f = f;
  for (sl = 0; sl < n; sl++)
    if (kk[sl]->nfx > 0 && !(c->c[sl] = sf_chain_new(kk[sl]->fx, kk[sl]->nfx, s->rate, s->max_block))) {
      chains_free(c); *oom = 1; return NULL;
    }
  return c;
}

static void chains_clear(SmpSynth *s) {
  int i;
  if (s->chs) for (i = 0; i < KSLOTS; i++) sf_chain_clear(s->chs->c[i]);
}

/* the audio side lets go of its font: every voice ends at once and every use count is dropped */
static void drop_font(SmpSynth *s) {
  int i;
  for (i = 0; i < MAXV; i++) { if (s->sl[i].st == V_LIVE) smp_sfv_kill(&s->v[i], 0); s->sl[i].st = V_FREE; }
  for (i = 0; i < NCH; i++) {
    script_channel_free(s, i);
    if (s->ch[i].preset >= 0 && s->cur) smp_sf_use(s->cur, s->ch[i].preset, -1);
    s->ch[i].preset = -1;
    InterlockedExchange(&s->chan_preset[i], -1);
    s->ch[i].amb_started = -1;
    chan_cond_reset(&s->ch[i]);
  }
}

SMP_API void smp_synth_free(SmpSynth *s) {
  int i;
  if (!s) return;
  drop_font(s);
  sfs_free(s->st);                             /* every voice has ended: the streamer releases its holds and stops */
  s->st = NULL;
  used_drop_main(s);
  if (s->font) smp_sf_close(s->font);
  for (i = 0; i < s->nret; i++) smp_sf_close(s->ret[i].f);
  for (i = 0; i < s->nsq; i++) free(s->sq_all[i]);
  free(s->sq_all);
  for (i = 0; i < s->nchret; i++) if (s->chret[i] != s->chs_want) chains_free(s->chret[i]);
  chains_free(s->chs_want);
  free(s->chret);
  for (i = 0; i < KSLOTS; i++) { free(s->bus[i][0]); free(s->bus[i][1]); }
  ksp_ui_main_free(s);
  free(s->ret); free(s->v); free(s->sl); free(s->rev); free(s->cho);
  smp_sffx_free(s->fx);
  free(s);
}

SMP_API int smp_synth_collect(SmpSynth *s) {
  int i = 0, synced = 0;
  if (!s) return 0;
  while (i < s->nchret) {                      /* chains the audio thread has let go of (it takes the newest) */
    if (s->epoch >= s->chret[i]->a0 + 2 && s->chs != s->chret[i]) {
      chains_free(s->chret[i]);
      s->chret[i] = s->chret[--s->nchret];
      continue;
    }
    i++;
  }
  i = 0;
  while (i < s->nkuiret) {
    if (s->epoch >= s->kuiret[i].a0 + 2 && s->kuiover_pub != s->kuiret[i].p) {
      free(s->kuiret[i].p); s->kuiret[i] = s->kuiret[--s->nkuiret]; continue;
    }
    i++;
  }
  i = 0;
  while (i < s->nret) {
    SmpFont *f = s->ret[i].f;
    if (s->epoch >= s->ret[i].a0 + 2 && (s->cur != f || f == s->font)) {
      /* the audio thread has let go of f and ended its voices; the streamer lets go once it has dropped their records
         (sfs_release_sync: no top-up asked for, so a busy streamer on a slow disk doesn't hold this up) */
      if (s->st && !synced) {
        if (!sfs_release_sync(s->st, COLLECT_WAIT_MS)) break;   /* a slow disk: closed on a later call */
        synced = 1;
      }
      if (s->used_font == f && f != s->font) used_drop_main(s);
      smp_sf_close(f);
      s->ret[i] = s->ret[--s->nret];
      continue;
    }
    i++;
  }
  return s->nret;
}

SMP_API SmpFont *smp_synth_font(const SmpSynth *s) { return s ? s->font : NULL; }

SMP_API int smp_synth_load(SmpSynth *s, const char *path, char *err, int cap) {
  SmpFont *f;
  if (err && cap > 0) err[0] = 0;
  if (!s || !path) { if (err && cap > 0) snprintf(err, (size_t)cap, "no player or no path"); return 0; }
  if (strlen(path) >= sizeof s->path) { if (err && cap > 0) snprintf(err, (size_t)cap, "the path is too long"); return 0; }
  f = smp_sf_open(path, err, cap);
  if (!f) return 0;
  return smp_synth_load_font(s, f, path, err, cap);
}

static int grow_chret(SmpSynth *s) {
  int c = s->cchret ? s->cchret * 2 : 4;
  Chains **n = (Chains **)realloc(s->chret, sizeof *n * (size_t)c);
  if (!n) return 0;
  s->chret = n; s->cchret = c;
  return 1;
}

SMP_API int smp_synth_load_font(SmpSynth *s, SmpFont *f, const char *path, char *err, int cap) {
  SmpFont *old;
  if (!s || !f) { if (f) smp_sf_close(f); if (err && cap > 0) snprintf(err, (size_t)cap, "no player or no font"); return 0; }
  if (!path) path = f->path;
  if (strlen(path) >= sizeof s->path) { smp_sf_close(f); if (err && cap > 0) snprintf(err, (size_t)cap, "the path is too long"); return 0; }
  if (f->has_long && !s->st) {                 /* long samples stream: the streamer starts now, before any note */
    SfStream *st = sfs_new(MAXV);
    if (!st) { smp_sf_close(f); if (err && cap > 0) snprintf(err, (size_t)cap, "out of memory"); return 0; }
    InterlockedExchangePointer((PVOID volatile *)&s->st, st);
  }
  if (s->nret == s->cret) {                    /* room on the retired list first, so nothing can fail later */
    int c = s->cret ? s->cret * 2 : 4;
    Retired *n = (Retired *)realloc(s->ret, sizeof *n * (size_t)c);
    if (!n) { smp_sf_close(f); if (err && cap > 0) snprintf(err, (size_t)cap, "out of memory"); return 0; }
    s->ret = n; s->cret = c;
  }
  if (f->max_sets > 0 && (!s->sq_want || s->sq_want->n < f->max_sets)) {   /* round-robin counters that fit */
    size_t nn = (size_t)f->max_sets;
    Seq **all = (Seq **)realloc(s->sq_all, sizeof *all * (size_t)(s->nsq + 1)), *q;
    if (all) s->sq_all = all;
    q = all ? (Seq *)calloc(1, sizeof(Seq) + sizeof(uint32_t) * (nn * NCH * 2 + nn)) : NULL;
    if (!q) { smp_sf_close(f); if (err && cap > 0) snprintf(err, (size_t)cap, "out of memory"); return 0; }
    q->n = f->max_sets; q->stamp = q->seq + nn * NCH; q->last = q->stamp + nn;
    s->sq_all[s->nsq++] = q;
    InterlockedExchangePointer((PVOID volatile *)&s->sq_want, q);   /* before the font, which it must fit */
  }
  {                                             /* its effects chains, and room to retire the ones before */
    int oom;
    Chains *nc = chains_new(s, f, &oom), *oc = s->chs_want;
    if (oom || (oc && s->nchret == s->cchret && !grow_chret(s))) {
      chains_free(nc); smp_sf_close(f); if (err && cap > 0) snprintf(err, (size_t)cap, "out of memory"); return 0;
    }
    InterlockedExchangePointer((PVOID volatile *)&s->chs_want, nc);   /* before the font, which takes it */
    if (oc) { oc->a0 = s->epoch; s->chret[s->nchret++] = oc; }
  }
  if (s->used_font != f) used_drop_main(s);    /* the old font's sf_used presets mean nothing now */
  ksp_ui_over_reset(s);
  ksp_ui_main_invalidate(s);
  old = s->font;
  s->font = f;
  snprintf(s->path, sizeof s->path, "%s", path);
  InterlockedExchangePointer((PVOID volatile *)&s->want, f);
  {                                             /* the knobs start at the new font's values (after want: see kval) */
    int pub[KSLOTS], n, sl, k;
    const SfKnobs *kk[KSLOTS];
    n = knob_slots(f, pub, kk);
    for (sl = 0; sl < n; sl++) for (k = 0; k < kk[sl]->nknob; k++) kput(s, sl, k, kk[sl]->knob[k].value);
    InterlockedIncrement(&s->kgen);
  }
  if (old) { s->ret[s->nret].f = old; s->ret[s->nret].a0 = s->epoch; s->nret++; }
  smp_synth_collect(s);
  return 1;
}

/* ---- the knobs, for the window and the state (main thread) ---- */

typedef struct { int slot, knob, pub; const SfKnob *n; } Shown;

/* the knobs shown, in order: One preset mode the chosen preset's, All channels every knobbed preset's */
static int knobs_shown(const SmpSynth *s, Shown *out) {
  int pub[KSLOTS], n, sl, k, m = 0, one = -1;
  const SfKnobs *kk[KSLOTS];
  if (!s->font) return 0;
  n = knob_slots(s->font, pub, kk);
  if (s->mcfg.mode == MODE_ONE) one = lookup(s->font, s->mcfg.bank, s->mcfg.program, s->mcfg.bank >= 128);
  for (sl = 0; sl < n; sl++) {
    if (one >= 0 && pub[sl] != one) continue;
    for (k = 0; k < kk[sl]->nknob && m < KSHOWN; k++) {
      out[m].slot = sl; out[m].knob = k; out[m].pub = pub[sl]; out[m].n = &kk[sl]->knob[k];
      m++;
    }
  }
  return m;
}

SMP_API int smp_synth_knob_count(SmpSynth *s) { Shown sh[KSHOWN]; return s ? knobs_shown(s, sh) : 0; }

SMP_API int smp_synth_knob_info(SmpSynth *s, int i, SmpKnobInfo *out) {
  Shown sh[KSHOWN];
  int n, pub[KSLOTS];
  const SfKnobs *kk[KSLOTS];
  if (!s || !out || i < 0 || i >= (n = knobs_shown(s, sh))) return 0;
  memset(out, 0, sizeof *out);
  if (s->mcfg.mode == MODE_ALL && knob_slots(s->font, pub, kk) > 1) {
    char pn[32];
    smp_sf_preset_info(s->font, sh[i].pub, NULL, NULL, pn, sizeof pn);
    snprintf(out->label, sizeof out->label, "%s: %s", pn, sh[i].n->label);
  } else snprintf(out->label, sizeof out->label, "%s", sh[i].n->label);
  out->preset = sh[i].pub; out->knob = sh[i].knob;
  out->vtype = sh[i].n->vtype; out->words = sh[i].n->words;
  out->lo = sh[i].n->lo; out->hi = sh[i].n->hi; out->value = sh[i].n->value;
  return 1;
}

SMP_API double smp_synth_knob_get(SmpSynth *s, int i) {
  Shown sh[KSHOWN];
  if (!s || i < 0 || i >= knobs_shown(s, sh)) return 0;
  return kget(s, sh[i].slot, sh[i].knob);
}

SMP_API void smp_synth_knob_set(SmpSynth *s, int i, double v) {
  Shown sh[KSHOWN];
  if (!s || v != v || i < 0 || i >= knobs_shown(s, sh)) return;
  kput(s, sh[i].slot, sh[i].knob, kvalue(sh[i].n, v));
}

SMP_API int smp_synth_knob_by_preset(SmpSynth *s, int preset, int knob, double *v, int set) {
  int pub[KSLOTS], n, sl;
  const SfKnobs *kk[KSLOTS];
  if (!s || !v || !s->font) return 0;
  n = knob_slots(s->font, pub, kk);
  for (sl = 0; sl < n; sl++) {
    if (pub[sl] != preset) continue;
    if (knob < 0 || knob >= kk[sl]->nknob) return 0;
    if (set) { if (*v != *v) return 0; kput(s, sl, knob, kvalue(&kk[sl]->knob[knob], *v)); }
    else *v = kget(s, sl, knob);
    return 1;
  }
  return 0;
}

/* ---- KSP UI controls ---- */

static int ksp_ui_channel(const SmpSynth *s) {
  int c;
  if (!s) return -1;
  if (s->ch[0].scr && !s->ch[0].scr->fx_only) return 0;
  for (c = 1; c < NCH; c++) if (s->ch[c].scr && !s->ch[c].scr->fx_only) return c;
  return -1;
}

static KspUiSnap *ksp_ui_snap_alloc_empty(const SmpFont *font, int chan, int preset) {
  KspUiSnap *snap = (KspUiSnap *)calloc(1, sizeof *snap);
  if (!snap) return NULL;
  snap->font = font; snap->chan = chan; snap->preset = preset;
  return snap;
}

static void ksp_ui_snap_free(KspUiSnap *snap) {
  if (!snap) return;
  free(snap->ctl); free(snap->item); free(snap);
}

static void ksp_ui_trim_copy(char *dst, size_t cap, const char *src) {
  if (!cap) return;
  if (!src) { dst[0] = 0; return; }
  while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
  size_t n = strlen(src);
  while (n && (src[n - 1] == ' ' || src[n - 1] == '\t' || src[n - 1] == '\r' || src[n - 1] == '\n')) n--;
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n); dst[n] = 0;
}

static int ksp_ui_item_readable(const char *s) {
  for (; *s; s++) if (isalnum((unsigned char)*s)) return 1;
  return 0;
}

/* append a menu item to a derived menu label, collapsing its white space; sep puts " / " before it */
static void ksp_ui_item_append(char *dst, size_t cap, const char *src, int sep) {
  size_t n = strlen(dst);
  int space = 0;
  if (sep && n && n + 3 < cap) {
    dst[n++] = ' '; dst[n++] = '/'; dst[n++] = ' ';
    dst[n] = 0;
  }
  for (; *src && n + 1 < cap; src++) {
    unsigned char ch = (unsigned char)*src;
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') { space = 1; continue; }
    if (space && n && n + 2 < cap) { dst[n++] = ' '; dst[n] = 0; }
    space = 0;
    dst[n++] = (char)ch; dst[n] = 0;
  }
}

/* audio or main thread: build a snapshot from states (no host side effects beyond what init already did) */
static KspUiSnap *ksp_ui_snap_build(KspFont *kf, KspState **sts, int nst, const SmpFont *font, int chan, int preset) {
  int sl, sym, nctl = 0, nitem = 0;
  const KspPart *kp;
  if (!kf || !sts) return ksp_ui_snap_alloc_empty(font, chan, preset);
  kp = ksp_font_preset_part(kf, preset);
  if (!kp) return ksp_ui_snap_alloc_empty(font, chan, preset);
  if (nst > kp->nprogs) nst = kp->nprogs;
  if (nst > KSP_MAX_SCRIPT_SLOTS) nst = KSP_MAX_SCRIPT_SLOTS;
  for (sl = 0; sl < nst; sl++) {
    KspState *st = sts[sl];
    if (!st) continue;
    KspProg *prog = kp->progs[sl];
    int nv = ksp_prog_var_count(prog);
    for (sym = 0; sym < nv; sym++) {
      const char *name = NULL; int type = 0, is_int = 0, kind = KSP_UI_NONE;
      if (!ksp_prog_var_info(prog, sym, &name, &type, &is_int, &kind, NULL, NULL, NULL)) continue;
      if (kind == KSP_UI_BUTTON) kind = KSP_UI_SWITCH;
      if (kind != KSP_UI_SLIDER && kind != KSP_UI_KNOB && kind != KSP_UI_SWITCH && kind != KSP_UI_MENU &&
          kind != KSP_UI_LEVEL_METER)
        continue;
      nctl++;
      if (kind == KSP_UI_MENU) nitem += ksp_state_ui_item_count(st, sym);
    }
  }
  KspUiSnap *snap = ksp_ui_snap_alloc_empty(font, chan, preset);
  if (!snap) return NULL;
  snap->nctl = nctl; snap->nitem = nitem;
  if (nctl) { snap->ctl = (KspUiCtlSnap *)calloc((size_t)nctl, sizeof *snap->ctl); if (!snap->ctl) { ksp_ui_snap_free(snap); return NULL; } }
  if (nitem) { snap->item = (KspUiItemSnap *)calloc((size_t)nitem, sizeof *snap->item); if (!snap->item) { ksp_ui_snap_free(snap); return NULL; } }
  int ci = 0, ii = 0;
  for (sl = 0; sl < nst; sl++) {
    KspState *st = sts[sl];
    if (!st) continue;
    KspProg *prog = kp->progs[sl];
    int nv = ksp_prog_var_count(prog);
    char title[96];
    ksp_ui_trim_copy(title, sizeof title, ksp_state_ui_title(st));
    if (!title[0]) snprintf(title, sizeof title, "Script %d", sl + 1);
    for (sym = 0; sym < nv; sym++) {
      const char *name = NULL; int type = 0, is_int = 0, kind = KSP_UI_NONE; double lo = 0, hi = 0, step = 1;
      if (!ksp_prog_var_info(prog, sym, &name, &type, &is_int, &kind, &lo, &hi, &step)) continue;
      if (kind == KSP_UI_BUTTON) kind = KSP_UI_SWITCH;
      if (kind != KSP_UI_SLIDER && kind != KSP_UI_KNOB && kind != KSP_UI_SWITCH && kind != KSP_UI_MENU &&
          kind != KSP_UI_LEVEL_METER)
        continue;
      KspUiCtlSnap *c = &snap->ctl[ci++];
      char lab[128], help[128], nm[64], dlab[128] = "";
      int base_vis = (ksp_state_ui_hide(st, sym) & 16) == 0, has_items = 0, show, nitem_lab = 0;
      snprintf(c->name, sizeof c->name, "%s", name ? name : "");
      snprintf(c->script_title, sizeof c->script_title, "%s", title);
      ksp_ui_trim_copy(lab, sizeof lab, ksp_state_ui_label(st, sym));
      ksp_ui_trim_copy(help, sizeof help, ksp_state_ui_help(st, sym));
      /* KSP control variables are often obfuscated; a control with no label or help is shown only when its
         variable name looks like a name (starts uppercase), or it is a menu with readable items. */
      c->label[0] = 0;
      if (lab[0] && !(kind == KSP_UI_SWITCH &&
                      (!_stricmp(lab, "on") || !_stricmp(lab, "off") || !_stricmp(lab, "yes") || !_stricmp(lab, "no"))))
        snprintf(c->label, sizeof c->label, "%s", lab);
      else if (help[0]) snprintf(c->label, sizeof c->label, "%s", help);
      ksp_ui_trim_copy(nm, sizeof nm, name ? name : "");
      if (!c->label[0] && nm[0] && strchr("$~%?@!", nm[0]) && isupper((unsigned char)nm[1]))
        snprintf(c->label, sizeof c->label, "%s", nm + 1);
      c->kind = kind; c->script = sl; c->sym = sym;
      c->is_int = (is_int || kind == KSP_UI_SWITCH || kind == KSP_UI_MENU || kind == KSP_UI_LEVEL_METER);
      if (kind == KSP_UI_SWITCH) { lo = 0; hi = 1; step = 1; }
      else if (kind == KSP_UI_MENU) { lo = hi = 0; step = 1; }
      else if (kind == KSP_UI_LEVEL_METER) { lo = hi = 0; step = 1; }
      c->lo = lo; c->hi = hi; c->step = step;
      c->value = ksp_state_ui_value(st, sym);
      c->item_start = ii; c->item_count = 0;
      if (kind == KSP_UI_MENU) {
        int ni = ksp_state_ui_item_count(st, sym), k;
        for (k = 0; k < ni && ii < nitem; k++) {
          const char *il = ""; double iv = 0; int vis = 1;
          if (!ksp_state_ui_item_at(st, sym, k, &il, &iv, &vis)) continue;
          ksp_ui_trim_copy(snap->item[ii].label, sizeof snap->item[ii].label, il);
          snap->item[ii].value = iv; snap->item[ii].visible = vis;
          if (vis && ksp_ui_item_readable(snap->item[ii].label)) {
            has_items = 1;
            if (nitem_lab < 3) {
              ksp_ui_item_append(dlab, sizeof dlab, snap->item[ii].label, nitem_lab > 0);
              nitem_lab++;
            }
          }
          ii++; c->item_count++;
        }
      }
      /* an unlabeled menu is named after its first few readable items (room A / room B ...) */
      if (kind == KSP_UI_MENU && !c->label[0] && dlab[0])
        snprintf(c->label, sizeof c->label, "%s", dlab);
      show = base_vis && (kind == KSP_UI_MENU ? has_items : c->label[0] != 0);
      c->visible = show;
      if (base_vis && !show) snap->nunlabeled++;
      (void)type;
    }
  }
  /* controls with the same label in one script are told apart by number */
  if (snap->nctl > 1) {
    int *cnt = (int *)calloc((size_t)snap->nctl, sizeof *cnt);
    int *ord = (int *)calloc((size_t)snap->nctl, sizeof *ord);
    if (cnt && ord) {
      int i, j;
      for (i = 0; i < snap->nctl; i++) {
        KspUiCtlSnap *a = &snap->ctl[i];
        if (!a->visible) continue;
        for (j = 0; j < snap->nctl; j++) {
          KspUiCtlSnap *b = &snap->ctl[j];
          if (!b->visible || b->script != a->script || strcmp(b->label, a->label)) continue;
          cnt[i]++;
          if (j < i) ord[i]++;
        }
      }
      for (i = 0; i < snap->nctl; i++) {
        KspUiCtlSnap *a = &snap->ctl[i];
        if (cnt[i] > 1) {
          char b[sizeof a->label];
          snprintf(b, sizeof b, "%s (%d)", a->label, ord[i] + 1);
          memcpy(a->label, b, sizeof a->label);
        }
      }
    }
    free(cnt); free(ord);
  }
  return snap;
}

/* audio thread: apply values restored from the project state to a freshly configured script channel */
static void ksp_ui_apply_cfg_overrides(SmpSynth *s, ScriptCtx *sc) {
  const KspUiOverSnap *ov = s->cfg.uiover;
  const KspPart *kp = sc ? sc->part : NULL;
  int i;
  if (!ov || !kp) return;
  for (i = 0; i < ov->n; i++) {
    const KspUiOverEntry *e = &ov->e[i];
    if (e->slot < 0 || e->slot >= sc->nst || e->slot >= kp->nprogs) continue;
    KspProg *prog = kp->progs[e->slot];
    int sym = ksp_prog_find_var(prog, e->name);
    if (sym < 0) continue;
    const char *nm = NULL; int type = 0, is_int = 0, kind = KSP_UI_NONE;
    if (!ksp_prog_var_info(prog, sym, &nm, &type, &is_int, &kind, NULL, NULL, NULL)) continue;
    if (kind != KSP_UI_SLIDER && kind != KSP_UI_KNOB && kind != KSP_UI_SWITCH && kind != KSP_UI_MENU)
      continue;
    KspState *st = sc->sts[e->slot];
    if (!st) continue;
    if (ksp_state_ui_value(st, sym) != e->value) {
      sc->cur_slot = e->slot;
      ksp_state_ui_set_value(st, sym, e->value, 1);
    }
  }
}

static void ksp_ui_queue(SmpSynth *s, int chan, int slot, int sym, const char *name, double value) {
  if (!s || !s->kui_q) return;
  LONG wr = s->kui_wr, rd = s->kui_rd;
  if (wr - rd >= KUI_Q) return;
  KspUiReq *r = &s->kui_q[(unsigned)wr % KUI_Q];
  r->chan = chan; r->slot = slot; r->sym = sym; r->value = value;
  snprintf(r->name, sizeof r->name, "%s", name ? name : "");
  MemoryBarrier();
  s->kui_wr = wr + 1;
}

/* audio thread: live UI changes from the window, applied between blocks */
static int ksp_ui_apply_requests(SmpSynth *s) {
  int any = 0;
  if (!s || !s->kui_q) return 0;
  for (;;) {
    LONG rd = s->kui_rd, wr = s->kui_wr;
    const KspPart *kp;
    KspProg *prog;
    KspState *st;
    int sym = -1;
    const char *nm = NULL; int kind = KSP_UI_NONE;
    if (rd == wr) break;
    MemoryBarrier();
    KspUiReq r = s->kui_q[(unsigned)rd % KUI_Q];
    MemoryBarrier();
    s->kui_rd = rd + 1;
    ScriptCtx *sc = (r.chan >= 0 && r.chan < NCH) ? s->ch[r.chan].scr : NULL;
    if (!sc) { int c = ksp_ui_channel(s); sc = c >= 0 ? s->ch[c].scr : NULL; }
    if (!sc) continue;
    kp = sc->part;
    if (!kp || r.slot < 0 || r.slot >= sc->nst || r.slot >= kp->nprogs) continue;
    prog = kp->progs[r.slot];
    if (r.name[0]) sym = ksp_prog_find_var(prog, r.name);
    if (sym < 0 && r.sym >= 0 && r.sym < ksp_prog_var_count(prog)) {
      if (ksp_prog_var_info(prog, r.sym, &nm, NULL, NULL, NULL, NULL, NULL, NULL) && nm && !strcmp(nm, r.name))
        sym = r.sym;
    }
    if (sym < 0) continue;
    if (!ksp_prog_var_info(prog, sym, &nm, NULL, NULL, &kind, NULL, NULL, NULL)) continue;
    if (kind != KSP_UI_SLIDER && kind != KSP_UI_KNOB && kind != KSP_UI_SWITCH && kind != KSP_UI_MENU)
      continue;
    st = sc->sts[r.slot];
    if (!st) continue;
    if (ksp_state_ui_value(st, sym) != r.value) {
      sc->cur_slot = r.slot;
      ksp_state_ui_set_value(st, sym, r.value, 1);
      any = 1; s->kui_dirty = 1;
    }
  }
  return any;
}

/* audio thread: publish a snapshot if any script's UI metadata, visibility or values changed */
static void ksp_ui_flush(SmpSynth *s) {
  int dirty = s->kui_dirty, c, i, j;
  KspUiSnap *snap;
  if (!s) return;
  s->kui_dirty = 0;
  for (c = 0; c < NCH; c++) if (s->ch[c].scr) {
    ScriptCtx *sc = s->ch[c].scr;
    for (i = 0; i < sc->nst; i++) if (ksp_state_take_ui_dirty(sc->sts[i])) dirty = 1;
  }
  if (!dirty) return;
  c = ksp_ui_channel(s);
  if (c >= 0 && s->ch[c].scr && s->ch[c].scr->nst > 0 && s->cur && s->cur->ksp) {
    ScriptCtx *sc = s->ch[c].scr;
    snap = ksp_ui_snap_build((KspFont *)s->cur->ksp, sc->sts, sc->nst, s->cur, c, sc->preset);
  } else snap = ksp_ui_snap_alloc_empty(s->cur, -1, -1);
  if (!snap) return;
  snap->next = NULL;
  for (;;) {
    KspUiSnap *old = s->kui_pub;
    snap->next = old;
    if (InterlockedCompareExchangePointer((PVOID volatile *)&s->kui_pub, snap, old) == old) break;
  }
}

/* main thread: overrides saved with the project */
static KspUiOverEntry *kuiover_find(SmpSynth *s, int slot, const char *name) {
  int i;
  for (i = 0; i < s->kuiover.n; i++)
    if (s->kuiover.e[i].slot == slot && !strcmp(s->kuiover.e[i].name, name)) return &s->kuiover.e[i];
  return NULL;
}
static int kui_list_put(KspUiOverList *l, int slot, const char *name, double value) {
  int i;
  for (i = 0; i < l->n; i++)
    if (l->e[i].slot == slot && !strcmp(l->e[i].name, name)) { l->e[i].value = value; return 1; }
  if (l->n >= l->cap) {
    int nc = l->cap ? l->cap * 2 : 16;
    KspUiOverEntry *ne = (KspUiOverEntry *)realloc(l->e, sizeof *ne * (size_t)nc);
    if (!ne) return 0;
    l->e = ne; l->cap = nc;
  }
  memset(&l->e[l->n], 0, sizeof l->e[l->n]);
  l->e[l->n].slot = slot; snprintf(l->e[l->n].name, sizeof l->e[l->n].name, "%s", name ? name : "");
  l->e[l->n].value = value;
  l->n++;
  return 1;
}
static void kuiover_set(SmpSynth *s, int slot, const char *name, double value) {
  kui_list_put(&s->kuiover, slot, name, value);
}
static void ksp_ui_over_sync(SmpSynth *s, int publish_cfg) {
  int n = s ? s->kuiover.n : 0, i;
  KspUiOverSnap *ns;
  if (!s) return;
  for (i = 0; i < s->nkuiret; ) {
    if (s->epoch >= s->kuiret[i].a0 + 2 && s->kuiover_pub != s->kuiret[i].p) {
      free(s->kuiret[i].p); s->kuiret[i] = s->kuiret[--s->nkuiret]; continue;
    }
    i++;
  }
  ns = (KspUiOverSnap *)calloc(1, sizeof *ns + (size_t)(n > 1 ? n - 1 : 0) * sizeof(KspUiOverEntry));
  if (!ns) return;
  ns->n = n;
  for (i = 0; i < n; i++) ns->e[i] = s->kuiover.e[i];
  if (s->kuiover_pub) {
    if (s->nkuiret >= s->ckuiret) {
      int nc = s->ckuiret ? s->ckuiret * 2 : 8;
      KspUiRet *nr = (KspUiRet *)realloc(s->kuiret, sizeof *nr * (size_t)nc);
      if (nr) { s->kuiret = nr; s->ckuiret = nc; }
    }
    if (s->nkuiret < s->ckuiret) { s->kuiret[s->nkuiret].p = s->kuiover_pub; s->kuiret[s->nkuiret].a0 = s->epoch; s->nkuiret++; }
  }
  s->kuiover_pub = ns;
  if (publish_cfg) { s->mcfg.uiover = ns; cfg_publish(s); }
}
static void ksp_ui_over_reset(SmpSynth *s) {
  if (!s) return;
  s->kuiover.n = 0;
  ksp_ui_over_sync(s, 1);
}
static void ksp_ui_main_invalidate(SmpSynth *s) {
  if (!s) return;
  ksp_ui_snap_free(s->kui_cur);
  s->kui_cur = NULL;
}
static void ksp_ui_main_free(SmpSynth *s) {
  int i;
  KspUiSnap *p;
  if (!s) return;
  if (s->kui_pub) {
    p = InterlockedExchangePointer((PVOID volatile *)&s->kui_pub, NULL);
    while (p) { KspUiSnap *n = p->next; ksp_ui_snap_free(p); p = n; }
  }
  ksp_ui_snap_free(s->kui_cur); s->kui_cur = NULL;
  for (i = 0; i < s->nkuiret; i++) free(s->kuiret[i].p);
  free(s->kuiret); free(s->kuiover_pub); free(s->kuiover.e); free(s->kui_q);
  s->kuiret = NULL; s->kuiover_pub = NULL; s->kuiover.e = NULL; s->kui_q = NULL;
}

/* main thread: build the controls before the audio thread has configured the script channel (preview) */
static KspUiSnap *ksp_ui_preview_build(SmpSynth *s) {
  KspFont *kf = s && s->font && s->font->ksp ? (KspFont *)s->font->ksp : NULL;
  const KspPart *kp;
  int preset = -1, nst, sl;
  KspState *sts[KSP_MAX_SCRIPT_SLOTS];
  KspUiSnap *snap;
  if (!kf || !s || !s->font) return ksp_ui_snap_alloc_empty(s ? s->font : NULL, -1, -1);
  if (s->mcfg.mode == MODE_ONE) {
    preset = lookup(s->font, s->mcfg.bank, s->mcfg.program, s->mcfg.bank >= 127);
  } else {
    if (s->mcfg.pin[0] >= 0) preset = lookup(s->font, pin_bank(s->mcfg.pin[0]), pin_program(s->mcfg.pin[0]), pin_bank(s->mcfg.pin[0]) >= 127);
    else preset = lookup(s->font, 0, 0, 0);
  }
  if (preset < 0 || preset >= kf->npresets) return ksp_ui_snap_alloc_empty(s->font, -1, -1);
  kp = ksp_font_preset_part(kf, preset);
  if (!kp || kp->nprogs <= 0) return ksp_ui_snap_alloc_empty(s->font, -1, -1);
  nst = kp->nprogs < KSP_MAX_SCRIPT_SLOTS ? kp->nprogs : KSP_MAX_SCRIPT_SLOTS;
  memset(sts, 0, sizeof sts);
  for (sl = 0; sl < nst; sl++) {
    sts[sl] = ksp_state_new(kp->progs[sl], NULL);
    if (!sts[sl]) break;
    ksp_font_apply_preset(kf, preset, sl, sts[sl]);
    ksp_state_run_persist(sts[sl]);
    ksp_state_pgs_changed(sts[sl]);
    {
      int i;
      for (i = 0; i < s->kuiover.n; i++) {
        if (s->kuiover.e[i].slot != sl) continue;
        int sym = ksp_prog_find_var(kp->progs[sl], s->kuiover.e[i].name);
        if (sym >= 0) ksp_state_ui_set_value(sts[sl], sym, s->kuiover.e[i].value, 0);
      }
    }
  }
  snap = ksp_ui_snap_build(kf, sts, sl, s->font, -1, preset);
  for (sl = 0; sl < nst; sl++) if (sts[sl]) ksp_state_free(sts[sl]);
  return snap;
}

static KspUiSnap *ksp_ui_snapshot(SmpSynth *s, int adopt) {
  if (!s) return NULL;
  if (adopt) {
    KspUiSnap *head = InterlockedExchangePointer((PVOID volatile *)&s->kui_pub, NULL);
    if (head) {
      KspUiSnap *p = head->next;
      head->next = NULL;
      while (p) { KspUiSnap *n = p->next; ksp_ui_snap_free(p); p = n; }
      ksp_ui_snap_free(s->kui_cur);
      s->kui_cur = head;
    }
    if (!s->kui_cur || s->kui_cur->font != s->font) {
      ksp_ui_snap_free(s->kui_cur);
      s->kui_cur = ksp_ui_preview_build(s);
    }
  }
  return s->kui_cur;
}

static int ksp_ui_visible_count(const KspUiSnap *snap) {
  int i, n = 0;
  if (!snap) return 0;
  for (i = 0; i < snap->nctl; i++) if (snap->ctl[i].visible) n++;
  return n;
}
static KspUiCtlSnap *ksp_ui_visible_at(KspUiSnap *snap, int index) {
  int i, k = 0;
  if (!snap || index < 0) return NULL;
  for (i = 0; i < snap->nctl; i++) if (snap->ctl[i].visible) {
    if (k == index) return &snap->ctl[i];
    k++;
  }
  return NULL;
}
static int ksp_ui_menu_visible_count(const KspUiSnap *snap, const KspUiCtlSnap *c) {
  int i, n = 0;
  if (!snap || !c) return 0;
  for (i = 0; i < c->item_count && c->item_start + i < snap->nitem; i++)
    if (snap->item[c->item_start + i].visible) n++;
  return n;
}
static KspUiItemSnap *ksp_ui_menu_visible_at(KspUiSnap *snap, KspUiCtlSnap *c, int index) {
  int i, k = 0;
  if (!snap || !c || !snap->item || index < 0) return NULL;
  for (i = 0; i < c->item_count && c->item_start + i < snap->nitem; i++) {
    KspUiItemSnap *it = &snap->item[c->item_start + i];
    if (!it->visible) continue;
    if (k == index) return it;
    k++;
  }
  return NULL;
}

SMP_API int smp_synth_ksp_ui_count(SmpSynth *s) {
  KspUiSnap *snap = ksp_ui_snapshot(s, 1);
  return ksp_ui_visible_count(snap);
}

SMP_API int smp_synth_ksp_ui_unlabeled(SmpSynth *s) {
  KspUiSnap *snap = ksp_ui_snapshot(s, 1);
  return snap ? snap->nunlabeled : 0;
}

SMP_API int smp_synth_ksp_ui_info(SmpSynth *s, int i, SmpKspUiInfo *out) {
  KspUiSnap *snap = s && s->kui_cur ? s->kui_cur : ksp_ui_snapshot(s, 1);
  KspUiCtlSnap *c = ksp_ui_visible_at(snap, i);
  if (!c || !out) return 0;
  memset(out, 0, sizeof *out);
  snprintf(out->label, sizeof out->label, "%s", c->label);
  snprintf(out->name, sizeof out->name, "%s", c->name);
  snprintf(out->script_title, sizeof out->script_title, "%s", c->script_title);
  out->kind = c->kind == KSP_UI_SWITCH ? SMP_KSP_UI_SWITCH :
              c->kind == KSP_UI_MENU ? SMP_KSP_UI_MENU :
              c->kind == KSP_UI_LEVEL_METER ? SMP_KSP_UI_METER : SMP_KSP_UI_SLIDER;
  out->script = c->script; out->is_int = c->is_int;
  out->lo = c->lo; out->hi = c->hi; out->value = c->value;
  return 1;
}

SMP_API int smp_synth_ksp_ui_menu_count(SmpSynth *s, int i) {
  KspUiSnap *snap = s && s->kui_cur ? s->kui_cur : ksp_ui_snapshot(s, 1);
  KspUiCtlSnap *c = ksp_ui_visible_at(snap, i);
  if (!c || c->kind != KSP_UI_MENU) return 0;
  return ksp_ui_menu_visible_count(snap, c);
}

SMP_API int smp_synth_ksp_ui_menu_item(SmpSynth *s, int i, int k, char *label, int cap, double *value) {
  KspUiSnap *snap = s && s->kui_cur ? s->kui_cur : ksp_ui_snapshot(s, 1);
  KspUiCtlSnap *c = ksp_ui_visible_at(snap, i);
  KspUiItemSnap *it;
  if (!c || c->kind != KSP_UI_MENU) return 0;
  it = ksp_ui_menu_visible_at(snap, c, k);
  if (!it) return 0;
  if (label && cap > 0) snprintf(label, (size_t)cap, "%s", it->label);
  if (value) *value = it->value;
  return 1;
}

SMP_API double smp_synth_ksp_ui_get(SmpSynth *s, int i) {
  KspUiSnap *snap = s && s->kui_cur ? s->kui_cur : ksp_ui_snapshot(s, 1);
  KspUiCtlSnap *c = ksp_ui_visible_at(snap, i);
  return c ? c->value : 0;
}

SMP_API void smp_synth_ksp_ui_set(SmpSynth *s, int i, double v) {
  KspUiSnap *snap = s && s->kui_cur ? s->kui_cur : ksp_ui_snapshot(s, 1);
  KspUiCtlSnap *c = ksp_ui_visible_at(snap, i);
  if (!c || v != v) return;
  if (c->kind == KSP_UI_SWITCH) v = v != 0 ? 1 : 0;
  else if (c->kind == KSP_UI_SLIDER || c->kind == KSP_UI_KNOB) {
    if (v < c->lo) v = c->lo;
    if (v > c->hi) v = c->hi;
    if (c->is_int) v = v >= 0 ? floor(v + 0.5) : -floor(-v + 0.5);
  } else if (c->kind == KSP_UI_MENU) {
    if (c->item_count > 0) {
      int k, found = 0; double best = v, bd = 0;
      for (k = 0; k < c->item_count && c->item_start + k < snap->nitem; k++) {
        KspUiItemSnap *it = &snap->item[c->item_start + k];
        if (!it->visible) continue;
        double d = fabs(it->value - v);
        if (!found || d < bd) { best = it->value; bd = d; found = 1; }
        if (d < 1e-9) { best = it->value; break; }
      }
      if (found) v = best;
    }
    if (c->is_int) v = v >= 0 ? floor(v + 0.5) : -floor(-v + 0.5);
  }
  c->value = v;
  kuiover_set(s, c->script, c->name, v);
  ksp_ui_over_sync(s, 1);
  ksp_ui_queue(s, snap->chan, c->script, c->sym, c->name, v);
}

/* ---- events ---- */
static int is_reset_sysex(const uint8_t *m, int len) {
  if (len == 6 && m[1] == 0x7E && m[3] == 0x09 && m[4] == 0x01 && m[5] == 0xF7) return 1;          /* GM */
  if (len == 11 && m[1] == 0x41 && m[3] == 0x42 && m[4] == 0x12 && m[5] == 0x40 && m[6] == 0x00 &&
      m[7] == 0x7F && m[8] == 0x00 && m[9] == 0x41 && m[10] == 0xF7) return 1;                     /* GS */
  if (len == 9 && m[1] == 0x43 && (m[2] & 0xF0) == 0x10 && m[3] == 0x4C && m[4] == 0 && m[5] == 0 &&
      m[6] == 0x7E && m[7] == 0 && m[8] == 0xF7) return 1;                                         /* XG */
  return 0;
}

static void push(SmpSynth *s, int kind, const uint8_t *b, int at) {
  Ev *e;
  if (s->nev >= MAXEV) return;
  e = &s->ev[s->nev++];
  e->kind = kind; e->at = at < 0 ? 0 : at;
  e->b[0] = b ? b[0] : 0; e->b[1] = b ? b[1] : 0; e->b[2] = b ? b[2] : 0;
  e->x = e->y = e->z = 0; e->ekind = NE_NONE; e->eval = 0;
}

static void push_note_ctrl(SmpSynth *s, int channel, int controller, int note, int value, int at) {
  Ev *e;
  if (!s || s->nev >= MAXEV) return;
  e = &s->ev[s->nev++];
  e->kind = EV_NOTE_CTRL; e->at = at < 0 ? 0 : at;
  e->b[0] = (uint8_t)(channel & 15); e->b[1] = e->b[2] = 0;
  e->x = controller; e->y = note; e->z = value;
  e->ekind = NE_NONE; e->eval = 0;
}

static void push_note_expr(SmpSynth *s, int channel, int controller, int note, int value,
                           int ekind, double eval, int at) {
  Ev *e;
  if (!s || s->nev >= MAXEV) return;
  e = &s->ev[s->nev++];
  e->kind = EV_NOTE_CTRL; e->at = at < 0 ? 0 : at;
  e->b[0] = (uint8_t)(channel & 15); e->b[1] = e->b[2] = 0;
  e->x = controller; e->y = note; e->z = value;
  e->ekind = ekind; e->eval = eval;
}

SMP_API void smp_synth_note_controller(SmpSynth *s, int channel, int controller, int note, int value, int at) {
  if (!s || channel < 0 || channel > 15 || note < 0 || note > 127) return;
  push_note_ctrl(s, channel, controller, note, value, at);
}

SMP_API void smp_synth_note_expression(SmpSynth *s, int channel, int note, int expression, double value, int at) {
  int v;
  if (!s || note < 0 || note > 127 || value != value) return;
  if (channel < 0 || channel > 15) channel = 0;
  switch (expression) {
    case 0: /* CLAP volume: amplitude factor 0..4 */
      {
        double a = value < 0 ? 0 : value > 4 ? 4 : value;
        double db = a <= 1e-6 ? -144.0 : 20.0 * log10(a);
        v = (int)(floor(sqrt(a) * 63.5 + 0.5));
        if (v < 0) v = 0; if (v > 127) v = 127;
        push_note_expr(s, channel, 7, note, v, NE_VOL_DB, db, at);
      }
      break;
    case 1: { /* pan 0..1, 0.5 centre -> SF2 pan offset -500..500 */
      double x = value < 0 ? 0 : value > 1 ? 1 : value;
      v = (int)(floor(x * 127.0 + 0.5));
      push_note_expr(s, channel, 10, note, v, NE_PAN, (x - 0.5) * 1000.0, at);
      break;
    }
    case 2: { /* tuning in semitones, -120..+120 */
      double semis = value < -120 ? -120 : value > 120 ? 120 : value;
      double f = semis / 2.0 * 8192.0;
      v = (int)(f < -8192 ? -8192 : f > 8191 ? 8191 : (f >= 0 ? f + 0.5 : f - 0.5));
      push_note_expr(s, channel, 512, note, v, NE_TUNE_CENTS, semis * 100.0, at);
      break;
    }
    case 3: case 4: case 5: {
      double x = value < 0 ? 0 : value > 1 ? 1 : value;
      int ctrl = expression == 3 ? 1 : expression == 4 ? 11 : 74;
      int ek = expression == 3 ? NE_VIBRATO : expression == 4 ? NE_EXPRESSION : NE_BRIGHTNESS;
      v = (int)(floor(x * 127.0 + 0.5));
      push_note_expr(s, channel, ctrl, note, v, ek, ek == NE_BRIGHTNESS ? x * 4800.0 : x, at);
      break;
    }
    case 6: /* pressure: polyphonic aftertouch path */
      v = (int)(floor((value < 0 ? 0 : value > 1 ? 1 : value) * 127.0 + 0.5));
      {
        uint8_t m[3]; m[0] = (uint8_t)(0xA0 | channel); m[1] = (uint8_t)note; m[2] = (uint8_t)v;
        smp_synth_midi(s, m, 3, at);
      }
      break;
  }
}

static void ump_midi1(SmpSynth *s, int status, int d1, int d2, int at) {
  uint8_t m[3];
  m[0] = (uint8_t)status; m[1] = (uint8_t)(d1 & 127); m[2] = (uint8_t)(d2 & 127);
  smp_synth_midi(s, m, 3, at);
}

SMP_API void smp_synth_ump(SmpSynth *s, const uint32_t *words, int nwords, int at) {
  int i = 0;
  if (!s || !words) return;
  while (i < nwords) {
    uint32_t w = words[i], mt = w >> 28;
    if (mt == 0x2) {                              /* MIDI 1.0 channel voice in UMP */
      int status = (int)((w >> 16) & 0xFF);
      if (status >= 0x80 && status <= 0xEF) ump_midi1(s, status, (int)((w >> 8) & 0x7F), (int)(w & 0x7F), at);
      i++;
    } else if (mt == 0x4) {                       /* MIDI 2.0 channel voice */
      int status, ch, d1, d2; uint32_t val;
      if (i + 1 >= nwords) break;
      status = (int)((w >> 20) & 0xF); ch = (int)((w >> 16) & 0xF);
      d1 = (int)((w >> 8) & 0xFF); d2 = (int)(w & 0xFF);
      val = words[i + 1];
      switch (status) {
        case 0x8: ump_midi1(s, 0x80 | ch, d1 & 127, 0, at); break;
        case 0x9: {
          int note = d1 & 127, vel = (int)(val >> 25);
          if (note >= 0 && note <= 127)
            ump_midi1(s, (vel ? 0x90 : 0x80) | ch, note, vel, at);
          break;
        }
        case 0xA: ump_midi1(s, 0xA0 | ch, d1 & 127, (int)(val >> 25), at); break;
        case 0xB: ump_midi1(s, 0xB0 | ch, d1 & 127, (int)(val >> 25), at); break;
        case 0xC: {
          int program = (int)((val >> 24) & 0x7F);
          if (w & 1) {                              /* bank select valid */
            ump_midi1(s, 0xB0 | ch, 0, (int)((val >> 8) & 0x7F), at);
            ump_midi1(s, 0xB0 | ch, 32, (int)(val & 0x7F), at);
          }
          ump_midi1(s, 0xC0 | ch, program, 0, at);
          break;
        }
        case 0xD: ump_midi1(s, 0xD0 | ch, (int)(val >> 25), 0, at); break;
        case 0xE: {
          unsigned v14 = (unsigned)(val >> 18);
          ump_midi1(s, 0xE0 | ch, (int)(v14 & 0x7F), (int)((v14 >> 7) & 0x7F), at);
          break;
        }
        case 0x0: /* registered per-note controller */
          if ((d1 & 127) <= 127) push_note_ctrl(s, ch, d2, d1 & 127, (int)(val >> 25), at);
          break;
        case 0x1: /* assignable per-note controller (KSP 256..511) */
          if ((d1 & 127) <= 127) push_note_ctrl(s, ch, 256 + d2, d1 & 127, (int)(val >> 25), at);
          break;
        case 0x6: { /* per-note pitch bend: 32-bit around 0x80000000 -> -8192..8191 */
          int64_t d = (int64_t)val - 0x80000000LL;
          int v = (int)(d >> 18);
          if (v < -8192) v = -8192; if (v > 8191) v = 8191;
          push_note_ctrl(s, ch, 512, d1 & 127, v, at);
          break;
        }
        case 0xF: /* per-note management: only note detach affects active notes; ignored for controller state */
          break;
        case 0x2: case 0x3: { /* registered/assignable controller -> RPN/NRPN CC stream for on rpn/on nrpn */
          int nn = status == 0x3;
          int addr = ((d1 & 0x7F) << 7) | (d2 & 0x7F);
          int v14 = (int)(val >> 18);
          ump_midi1(s, 0xB0 | ch, nn ? 99 : 101, (addr >> 7) & 0x7F, at);
          ump_midi1(s, 0xB0 | ch, nn ? 98 : 100, addr & 0x7F, at);
          ump_midi1(s, 0xB0 | ch, 6, (v14 >> 7) & 0x7F, at);
          ump_midi1(s, 0xB0 | ch, 38, v14 & 0x7F, at);
          break;
        }
      }
      i += 2;
    } else {
      /* other UMP message types have no channel-voice meaning here */
      uint32_t sz = mt == 0 ? 1 : mt == 1 ? 1 : mt == 2 ? 1 : mt == 3 ? 2 : mt == 4 ? 2 : 4;
      if (mt == 0x0 || mt == 0x1 || mt == 0x2) sz = 1;
      i += (int)sz;
    }
  }
}

SMP_API void smp_synth_midi(SmpSynth *s, const uint8_t *msg, int len, int at) {
  uint8_t b[3] = {0, 0, 0}; int need, st;
  if (!s || !msg || len < 1) return;
  if (msg[0] == 0xF0) { if (is_reset_sysex(msg, len)) push(s, EV_SYSRESET, NULL, at); return; }
  st = msg[0] & 0xF0;
  if (st < 0x80 || st == 0xF0) return;
  need = (st == 0xC0 || st == 0xD0) ? 2 : 3;
  if (len < need) return;
  b[0] = msg[0]; b[1] = msg[1] & 127; b[2] = need == 3 ? (msg[2] & 127) : 0;
  push(s, EV_MSG, b, at);
}

static void reset_now(SmpSynth *s);

/* per-note controllers/expressions that shape the played voices themselves, in addition to reaching scripts */
static void apply_note_engine(SmpSynth *s, int c, int note, int ekind, double eval) {
  Chan *h = &s->ch[c]; int i;
  if (note < 0) note = 0; if (note > 127) note = 127;
  switch (ekind) {
    case NE_VOL_DB: h->c.note_vol_db[note] = (float)clampd(eval, -144.0, 24.0); break;
    case NE_PAN: h->c.note_pan[note] = (float)clampd(eval, -500.0, 500.0); break;
    case NE_TUNE_CENTS: h->c.note_tune[note] = (float)clampd(eval, -12000.0, 12000.0); break;
    case NE_VIBRATO: h->c.note_vib[note] = (float)clampd(eval, 0.0, 1.0); break;
    case NE_EXPRESSION: h->c.note_expr[note] = (float)clampd(eval, 0.0, 1.0); break;
    case NE_BRIGHTNESS: h->c.note_bright[note] = (float)clampd(eval, -12000.0, 12000.0); break;
    default: return;
  }
  for (i = 0; i < MAXV; i++)
    if (s->sl[i].st == V_LIVE && s->sl[i].chan == c && s->sl[i].key == note)
      smp_sfv_update(&s->v[i], &h->c);
}

static void handle(SmpSynth *s, const Ev *e) {
  int c = e->b[0] & 15, d1 = e->b[1], d2 = e->b[2];
  Chan *h = &s->ch[c];
  if (e->kind == EV_SYSRESET) { system_reset(s); return; }
  if (e->kind == EV_RESET) { reset_now(s); return; }
  if (e->kind == EV_NOTE_CTRL) {
    ScriptCtx *sc = s->ch[c].scr; int j, ekind = e->ekind; double eval = e->eval;
    if (!ekind) {
      int v = e->z;
      switch (e->x) {
        case 512: ekind = NE_TUNE_CENTS; eval = clampd((double)v, -8192.0, 8191.0) * 200.0 / 8192.0; break;
        case 7: ekind = NE_VOL_DB;
          eval = v <= 0 ? -144.0 : 20.0 * log10(clampd((double)v, 1.0, 127.0) / 127.0); break;
        case 10: ekind = NE_PAN; eval = (clampd((double)v, 0.0, 127.0) / 127.0 - 0.5) * 1000.0; break;
        case 11: ekind = NE_EXPRESSION; eval = clampd((double)v / 127.0, 0.0, 1.0); break;
        case 1: ekind = NE_VIBRATO; eval = clampd((double)v / 127.0, 0.0, 1.0); break;
        case 74: ekind = NE_BRIGHTNESS; eval = clampd((double)v / 127.0, 0.0, 1.0) * 4800.0; break;
      }
    }
    if (ekind) apply_note_engine(s, c, e->y, ekind, eval);
    if (sc && !sc->fx_only)
      for (j = 0; j < sc->nst; j++) ksp_state_note_controller(sc->sts[j], e->x, e->y, e->z);
    return;
  }
  switch (e->b[0] & 0xF0) {
    case 0x80: note_off(s, c, d1); break;
    case 0x90:
      if (!d2) { note_off(s, c, d1); break; }
      if (s->used_state == U_HELD && !s->used_armed) InterlockedExchange(&s->used_armed, 1);   /* the hold's 10 s start */
      note_on(s, c, d1, d2);
      break;
    case 0xA0: h->c.poly[d1] = d2; if (h->scr && !h->scr->fx_only) script_poly_at(s, c, d1, d2); update_chan(s, c); break;
    case 0xB0: control(s, c, d1, d2); break;
    case 0xC0: program(s, c, d1); break;
    case 0xD0: {
      int old = h->c.pressure;
      h->c.pressure = d1; update_chan(s, c);
      if (h->scr && !h->scr->fx_only) {
        script_control(s, c, 129, d1);
        if (script_controller_ignored(h->scr)) { h->c.pressure = old; update_chan(s, c); }
      }
      break;
    }
    case 0xE0: {
      int old = h->c.bend, bend = d1 | d2 << 7;
      h->c.bend = bend; update_chan(s, c);
      if (h->scr && !h->scr->fx_only) {
        script_control(s, c, 128, bend - 8192);
        if (script_controller_ignored(h->scr)) { h->c.bend = old; update_chan(s, c); }
      }
      break;
    }
  }
}

/* every voice off and the reverb and chorus tails gone (at once, or faded: voices over 5 ms, tails over 10 ms, so
   a stop, seek or loop doesn't click), controllers reset; the sf_used presets stay */
static void flush_now(SmpSynth *s, int now) {
  int c, i;
  if (now) {
    for (i = 0; i < MAXV; i++) {
      if (s->sl[i].st == V_LIVE) smp_sfv_kill(&s->v[i], 0);
      if (s->sl[i].st != V_FREE) slot_free(s, i);
    }
  } else sound_off(s, -1);
  for (c = 0; c < NCH; c++) {
    chan_controllers(&s->ch[c]); font_ccs(s, &s->ch[c]); tuning(&s->ch[c]);
    /* no key is down any more; the keyswitch, the previous note and the round-robin counters stay */
    memset(s->ch[c].held, 0, sizeof s->ch[c].held);
    memset(s->ch[c].rel_wait, 0, sizeof s->ch[c].rel_wait);
    memset(s->ch[c].ksost, 0, sizeof s->ch[c].ksost);
    s->ch[c].amb_started = -1;               /* the next block starts the ambient bed again */
    script_channel_flush(s, c);
  }
  if (now) smp_sffx_clear(s->fx); else smp_sffx_fade_out(s->fx);
  chains_clear(s);                             /* a preset's own delay and reverb tails go too */
}

/* the flush, and the sf_used presets let go */
static void reset_now(SmpSynth *s) {
  flush_now(s, 0);
  used_release(s, U_AUDIO);                    /* the song's own program changes have settled by now */
}

/* ---- script routing: group sends, instrument buses, outputs and send-effect returns ---- */
static void script_apply_pan_gain(float *l, float *r, int n, float gain, float pan) {
  int i;
  float gl, gr;
  if (gain == 1.0f && pan == 0.0f) return;
  gl = gain * (pan > 0 ? 1.0f - pan : 1.0f);
  gr = gain * (pan < 0 ? 1.0f + pan : 1.0f);
  for (i = 0; i < n; i++) { l[i] *= gl; r[i] *= gr; }
}
static void script_apply_phase_swap(float *l, float *r, int n, int inv, int swap) {
  int i;
  if (!inv && !swap) return;
  for (i = 0; i < n; i++) {
    float a = l[i], b = r[i];
    if (swap) { float t = a; a = b; b = t; }
    if (inv) { a = -a; b = -b; }
    l[i] = a; r[i] = b;
  }
}
static void script_add_plane(float *dl, float *dr, const float *sl, const float *sr, int n) {
  int i;
  for (i = 0; i < n; i++) { dl[i] += sl[i]; dr[i] += sr[i]; }
}
static void script_tap_group_sends(ScriptCtx *sc, int group, const float *l, const float *r, int n, int off) {
  int slot, k, i, stride = sc->buf_stride;
  if (!sc->gslot_type || !sc->gslot_send || group < 0 || group >= sc->ngroups) return;
  for (slot = 0; slot < 8; slot++) {
    int idx = group * 8 + slot;
    if (sc->gslot_type[idx] != KSP_EFX_SEND_LEVELS || sc->gslot_bypass[idx]) continue;
    for (k = 0; k < 8; k++) {
      double lv = sc->gslot_send[(size_t)idx * 8 + (size_t)k] / 1000000.0;
      float *dl, *dr;
      if (lv <= 0) continue;
      if (lv > 1) lv = 1;
      dl = sc->sndin_l + (size_t)k * (size_t)stride + off;
      dr = sc->sndin_r + (size_t)k * (size_t)stride + off;
      for (i = 0; i < n; i++) {
        dl[i] += (float)(l[i] * lv);
        dr[i] += (float)(r[i] * lv);
      }
    }
  }
}
static void script_route_group_dest(ScriptCtx *sc, int group, float *l, float *r, int off, int n) {
  int route = -1, stride, i;
  float *dl, *dr;
  if (!sc || !sc->bus_l) return;
  stride = sc->buf_stride;
  if (group >= 0 && group < sc->ngroups) route = sc->group_out ? sc->group_out[group] : -1;
  if (route >= KSP_NI_BUS_OFFSET && route < KSP_NI_BUS_OFFSET + 16) {
    int b = route - KSP_NI_BUS_OFFSET;
    dl = sc->ibus_l + (size_t)b * (size_t)stride + off;
    dr = sc->ibus_r + (size_t)b * (size_t)stride + off;
  } else if (route == -2) {
    dl = sc->byp_l + off; dr = sc->byp_r + off;
  } else if (route >= 0) {
    int o = route >= NOUT ? NOUT - 1 : route;
    dl = sc->dir_l + (size_t)o * (size_t)stride + off;
    dr = sc->dir_r + (size_t)o * (size_t)stride + off;
  } else {
    dl = sc->bus_l + off; dr = sc->bus_r + off;
  }
  for (i = 0; i < n; i++) { dl[i] += l[i]; dr[i] += r[i]; }
}
static void script_route_voice(ScriptCtx *sc, int group, float *l, float *r, int off, int n) {
  int stride;
  if (!sc || !sc->bus_l) return;
  stride = sc->buf_stride;
  if (group >= 0 && group < sc->ngroups) {
    int inv = sc->group_phase_inv && sc->group_phase_inv[group];
    int swap = sc->group_lr_swap && sc->group_lr_swap[group];
    if (inv || swap) script_apply_phase_swap(l, r, n, inv, swap);
    if (script_group_fx_active(sc, group)) {
      float *gl = sc->grp_l + (size_t)group * (size_t)stride + off;
      float *gr = sc->grp_r + (size_t)group * (size_t)stride + off;
      int i;
      for (i = 0; i < n; i++) { gl[i] += l[i]; gr[i] += r[i]; }
      return;
    }
    script_tap_group_sends(sc, group, l, r, n, off);
  }
  script_route_group_dest(sc, group, l, r, off, n);
}
static void script_zero_buffers(ScriptCtx *sc, int len) {
  int k, stride = sc->buf_stride;
  size_t nb = sizeof(float) * (size_t)len;
  if (!sc->bus_l || !sc->ibus_l) return;
  memset(sc->bus_l, 0, nb); memset(sc->bus_r, 0, nb);
  memset(sc->byp_l, 0, nb); memset(sc->byp_r, 0, nb);
  for (k = 0; k < 16; k++) {
    memset(sc->ibus_l + (size_t)k * (size_t)stride, 0, nb);
    memset(sc->ibus_r + (size_t)k * (size_t)stride, 0, nb);
  }
  for (k = 0; k < NOUT; k++) {
    memset(sc->dir_l + (size_t)k * (size_t)stride, 0, nb);
    memset(sc->dir_r + (size_t)k * (size_t)stride, 0, nb);
  }
  for (k = 0; k < 8; k++) {
    memset(sc->sndin_l + (size_t)k * (size_t)stride, 0, nb);
    memset(sc->sndin_r + (size_t)k * (size_t)stride, 0, nb);
  }
  for (k = 0; k < sc->ngroups; k++) {
    memset(sc->grp_l + (size_t)k * (size_t)stride, 0, nb);
    memset(sc->grp_r + (size_t)k * (size_t)stride, 0, nb);
  }
}
static void script_mix_script(SmpSynth *s, int c, int base, int len, double bpm, float *const *outs) {
  ScriptCtx *sc = s->ch[c].scr;
  int j, k, o, stride;
  float *ol, *orr;
  if (!sc || !sc->bus_l) return;
  stride = sc->buf_stride;
  /* polyphonic group insert effects process each group's summed voices before routing to its destination */
  for (k = 0; k < sc->ngroups; k++) {
    float *gl, *gr;
    if (!script_group_fx_active(sc, k)) continue;
    gl = sc->grp_l + (size_t)k * (size_t)stride;
    gr = sc->grp_r + (size_t)k * (size_t)stride;
    script_group_fx_sync_sends(sc, k);
    kspfx_process_tap(sc->gfx[k], gl, gr, len, bpm, sc->sndin_l, sc->sndin_r, stride, 0);
    script_route_group_dest(sc, k, gl, gr, 0, len);
  }
  /* instrument buses: insert chain, amp/phase, then route to instrument, bypass, direct output or another bus */
  for (k = 0; k < 16; k++) {
    float *bl = sc->ibus_l + (size_t)k * (size_t)stride;
    float *br = sc->ibus_r + (size_t)k * (size_t)stride;
    if (sc->bfx[k] && kspfx_active(sc->bfx[k]))
      kspfx_process_tap(sc->bfx[k], bl, br, len, bpm, sc->sndin_l, sc->sndin_r, stride, 0);
    script_apply_phase_swap(bl, br, len, sc->bus_phase_inv[k], sc->bus_lr_swap[k]);
    script_apply_pan_gain(bl, br, len, sc->bus_gain[k], sc->bus_pan[k]);
    o = sc->bus_out[k];
    if (o == -2) {
      script_add_plane(sc->byp_l, sc->byp_r, bl, br, len);
    } else if (o >= 0 && o <= 63) {
      int oi = o >= NOUT ? NOUT - 1 : o;
      script_add_plane(sc->dir_l + (size_t)oi * (size_t)stride, sc->dir_r + (size_t)oi * (size_t)stride,
                       bl, br, len);
    } else {
      script_add_plane(sc->bus_l, sc->bus_r, bl, br, len);
    }
  }
  script_apply_pan_gain(sc->bus_l, sc->bus_r, len, sc->master_gain, sc->master_pan);
  script_apply_pan_gain(sc->byp_l, sc->byp_r, len, sc->master_gain, sc->master_pan);
  for (k = 0; k < NOUT; k++)
    script_apply_pan_gain(sc->dir_l + (size_t)k * (size_t)stride, sc->dir_r + (size_t)k * (size_t)stride,
                          len, sc->master_gain, sc->master_pan);
  if (sc->kfx && kspfx_active(sc->kfx))
    kspfx_process_tap(sc->kfx, sc->bus_l, sc->bus_r, len, bpm, sc->sndin_l, sc->sndin_r, stride, 0);
  script_add_plane(sc->bus_l, sc->bus_r, sc->byp_l, sc->byp_r, len);
  if (sc->sfx && kspfx_active(sc->sfx)) {
    if (sc->explicit_sends) {
      kspfx_process_sends(sc->sfx, sc->bus_l, sc->bus_r, len, bpm,
                          sc->sndin_l, sc->sndin_r, stride, 0, sc->send_l, sc->send_r);
    } else {
      memcpy(sc->sndin_l, sc->bus_l, sizeof(float) * (size_t)len);
      memcpy(sc->sndin_r, sc->bus_r, sizeof(float) * (size_t)len);
      kspfx_process_sends(sc->sfx, sc->bus_l, sc->bus_r, len, bpm,
                          sc->sndin_l, sc->sndin_r, 0, 0, sc->send_l, sc->send_r);
    }
  }
  if (sc->mfx && kspfx_active(sc->mfx)) kspfx_process(sc->mfx, sc->bus_l, sc->bus_r, len, bpm);
  o = out_of(s, c);
  if (!outs[2 * o] || !outs[2 * o + 1]) o = 0;
  ol = outs[2 * o] + base; orr = outs[2 * o + 1] + base;
  for (j = 0; j < len; j++) { ol[j] += sc->bus_l[j]; orr[j] += sc->bus_r[j]; }
  for (k = 0; k < NOUT; k++) {
    float *dl = sc->dir_l + (size_t)k * (size_t)stride;
    float *dr = sc->dir_r + (size_t)k * (size_t)stride;
    if (!outs[2 * k] || !outs[2 * k + 1]) continue;
    ol = outs[2 * k] + base; orr = outs[2 * k + 1] + base;
    for (j = 0; j < len; j++) { ol[j] += dl[j]; orr[j] += dr[j]; }
  }
}

/* ---- process ---- */
static void render_voices(SmpSynth *s, float *const *outs, int a, int b, int base) {
  int i;
  for (i = 0; i < MAXV; i++) {
    int o; float *l, *r;
    Slot *t = &s->sl[i];
    if (t->st != V_LIVE) continue;
    /* a KSP script voice renders into scratch, taps group sends, then routes to its group's destination */
    if (t->script && t->script_ctx) {
      ScriptCtx *sc = t->script_ctx;
      int off = a - base, len = b - a, alive;
      if (!sc->vox_l || !sc->vox_r) continue;
      memset(sc->vox_l, 0, sizeof(float) * (size_t)len);
      memset(sc->vox_r, 0, sizeof(float) * (size_t)len);
      alive = smp_sfv_render(&s->v[i], sc->vox_l, sc->vox_r, NULL, NULL, len);
      script_route_voice(sc, t->script_group, sc->vox_l, sc->vox_r, off, len);
      if (!alive) slot_free(s, i);
      continue;
    }
    {
      ScriptCtx *fx = s->ch[t->chan].scr;
      if (fx && fx->fx_only) {
        int off = a - base, len = b - a, alive;
        if (!fx->vox_l || !fx->vox_r) continue;
        memset(fx->vox_l, 0, sizeof(float) * (size_t)len);
        memset(fx->vox_r, 0, sizeof(float) * (size_t)len);
        alive = smp_sfv_render(&s->v[i], fx->vox_l, fx->vox_r, NULL, NULL, len);
        script_route_voice(fx, t->script_group, fx->vox_l, fx->vox_r, off, len);
        if (!alive) slot_free(s, i);
        continue;
      }
    }
    o = out_of(s, t->chan);
    if (!outs[2 * o] || !outs[2 * o + 1]) o = 0;
    l = outs[2 * o] + a; r = outs[2 * o + 1] + a;
    /* a Decent Sampler preset with effects plays into its own bus, which its chain then adds to output 1 */
    if (o == 0 && s->chs && t->kslot >= 0 && s->chs->c[t->kslot]) {
      l = s->bus[t->kslot][0] + (a - base); r = s->bus[t->kslot][1] + (a - base);
    }
    /* effect sends only from output 1: separated channels stay dry */
    if (!smp_sfv_render(&s->v[i], l, r, o == 0 ? s->rev + (a - base) : NULL,
                        o == 0 ? s->cho + (a - base) : NULL, b - a))
      slot_free(s, i);
  }
}

static int any_streaming(const SmpSynth *s) {
  int i;
  for (i = 0; i < MAXV; i++) if (s->sl[i].st == V_LIVE && s->v[i].ss) return 1;
  return 0;
}

static int any_ring_low(SmpSynth *s) {
  int i;
  for (i = 0; i < MAXV; i++) if (s->sl[i].st == V_LIVE && smp_sfv_ring_low(&s->v[i])) return 1;
  return 0;
}

/* frames a step may play: the fastest streaming voice (with room for its pitch to rise in the step) must not go
   through more than a quarter ring, so that and the voice's look-ahead (another quarter at most) fit in the half
   ring a ring holds ahead of it after a top-up */
static int offline_step(const SmpSynth *s) {
  int i; double rmax = 1, n;
  for (i = 0; i < MAXV; i++) {
    if (s->sl[i].st != V_LIVE || !s->v[i].ss) continue;
    if (!s->v[i].primed) return SMP_SFV_CTL;    /* a new voice: its pitch is known after its first stretch */
    if (s->v[i].ratio > rmax) rmax = s->v[i].ratio;
  }
  n = (SF_RING / 4 - 64) / (rmax * 1.5);
  return n >= OFFLINE_STEP ? OFFLINE_STEP : n < 1 ? 1 : (int)n;
}

/* Offline, voices that stream are played a step at a time (offline_step), and before a step in which any ring holds
   less than half a ring ahead of its voice the streamer tops every ring up, so the render is exact at any pitch.
   The steps change nothing else: every voice carries its state. */
static void render(SmpSynth *s, float *const *outs, int a, int b, int base) {
  if ((s->offline || s->render_offline) && s->st && any_streaming(s)) {
    while (a < b) {
      int step = offline_step(s), e = b - a > step ? a + step : b;
      if (any_ring_low(s)) sfs_sync(s->st);
      render_voices(s, outs, a, e, base);
      a = e;
    }
    return;
  }
  render_voices(s, outs, a, b, base);
}

/* the start of a block: configuration, the font, the sf_used countdown (once a note-on armed it), pending voices */
static void block_start(SmpSynth *s, int n) {
  SmpFont *w = s->want; int i, changed = cfg_take(s);
  s->now = s->clock;
  if (w != s->cur) {
    drop_font(s);
    s->sq = s->sq_want;                         /* published before the font, so it fits w */
    seq_clear(s, -1);
    InterlockedExchangePointer((PVOID volatile *)&s->cur, w);
    for (i = 0; i < NCH; i++) font_ccs(s, &s->ch[i]);
    s->nks = knob_slots(w, s->kpub, s->kk);
    s->kseen = s->kgen - 1;                     /* the new font's knobs are worked out below */
    changed = 1;
  }
  {                                             /* the chains made for the font playing (a reload makes new ones) */
    Chains *c = s->chs_want;
    if (c != s->chs && (!c || c->f == s->cur)) {
      InterlockedExchangePointer((PVOID volatile *)&s->chs, c);
      s->kseen = s->kgen - 1;                   /* their effects take the knobs' values below */
    } else if (s->chs && s->chs->f != s->cur) InterlockedExchangePointer((PVOID volatile *)&s->chs, NULL);
  }
  if (s->nks && s->kseen != s->kgen) { s->kseen = s->kgen; knob_apply(s); }   /* the window or the state moved one */
  if (s->dormant) {                             /* only what the channels would play, without using it */
    if (changed) { int dz; for (i = 0; i < NCH; i++) InterlockedExchange(&s->chan_preset[i], want_preset(s, i, &dz)); }
  } else {
    if (changed) resolve_all(s);
    reconcile_ambient(s);
    ksp_ui_apply_requests(s);
    script_block_tick(s);
    if (s->transport_edge) {
      int edge = (int)s->transport_edge, cc, jj;
      s->transport_edge = 0;
      for (cc = 0; cc < NCH; cc++) {
        ScriptCtx *sc = s->ch[cc].scr;
        if (!sc || !sc->nst) continue;
        for (jj = 0; jj < sc->nst; jj++) {
          sc->cur_slot = jj;
          ksp_state_listener(sc->sts[jj], edge == 1 ? 3 : 4, 0);
        }
      }
    }
  }
  if (s->used_state == U_HELD && s->used_armed && InterlockedExchangeAdd(&s->used_left, -n) - n <= 0)
    used_release(s, U_AUDIO);
  if ((s->offline || s->render_offline) && s->cur) {   /* offline: pending voices' samples are loaded first */
    for (i = 0; i < MAXV; i++) if (s->sl[i].st == V_PENDING && s->sl[i].reg) smp_sf_hint(s->cur, s->sl[i].reg->sample);
  }
  for (i = 0; i < MAXV; i++) {
    Slot *t = &s->sl[i];
    if (t->st != V_PENDING) continue;
    if (try_start(s, i)) continue;
    if ((s->offline || s->render_offline) && s->cur && t->reg) {   /* offline: waited for, and started now */
      smp_sf_wait_loaded(s->cur, t->reg->sample);
      if (try_start(s, i)) continue;
    }
    /* waiting longer than PENDING_MS of real time: dropped. Timed in real time, not in frames, so a render that
       runs faster than real time without telling us (no clap.render) still gets its late notes; an offline
       render never drops one (it waits for the loader, and a missing file must not lose later notes either) */
    if (!s->offline && !s->render_offline && GetTickCount64() - t->since > PENDING_MS) slot_free(s, i);
  }
  limit(s, -1);                                 /* sf_voices may have been lowered */
}

SMP_API void smp_synth_process(SmpSynth *s, float *const *outs, int n) {
  int i, j, k = 0, base;
  double g0, g1, vol, bpm;
  LONG64 bb;
  if (!s || !outs || n <= 0 || !outs[0] || !outs[1]) { if (s) s->nev = 0; return; }
  for (i = 0; i < 2 * NOUT; i++) if (outs[i]) memset(outs[i], 0, sizeof(float) * (size_t)n);
  if (s->dormant) {                             /* playing again: the channels' presets are used again */
    block_start(s, n);
    s->dormant = 0;
    resolve_all(s);
    reconcile_ambient(s);
  } else {
    block_start(s, n);                          /* offline, pending voices wait for their samples in there */
  }
  for (i = 1; i < s->nev; i++) {               /* stable sort by offset */
    Ev x = s->ev[i];
    for (j = i - 1; j >= 0 && s->ev[j].at > x.at; j--) s->ev[j + 1] = s->ev[j];
    s->ev[j + 1] = x;
  }
  bb = s->bpm; memcpy(&bpm, &bb, 8);
  for (base = 0; base < n; base += s->max_block) {   /* the send buffers hold max_block frames */
    int end = n - base < s->max_block ? n : base + s->max_block, pos = base, len = end - base;
    memset(s->rev, 0, sizeof(float) * (size_t)len);
    memset(s->cho, 0, sizeof(float) * (size_t)len);
    for (i = 0; i < NCH; i++) if (s->ch[i].scr) script_zero_buffers(s->ch[i].scr, len);
    if (s->chs) for (i = 0; i < KSLOTS; i++) if (s->chs->c[i]) {
      memset(s->bus[i][0], 0, sizeof(float) * (size_t)len);
      memset(s->bus[i][1], 0, sizeof(float) * (size_t)len);
    }
    for (; k < s->nev; k++) {
      int at = s->ev[k].at >= n ? n - 1 : s->ev[k].at;
      if (at >= end) break;
      if (at > pos) { render(s, outs, pos, at, base); pos = at; }
      s->now = s->clock + (uint64_t)at;
      handle(s, &s->ev[k]);
    }
    render(s, outs, pos, end, base);
    for (i = 0; i < NCH; i++)                    /* scripts run buses, inserts, sends, main and routing */
      if (s->ch[i].scr) script_mix_script(s, i, base, len, bpm, outs);
    if (s->chs) {                               /* the presets' chains, each on its bus, into output 1 */
      int on = param(s, SMP_P_SF_EFFECTS) >= 0.5;
      for (i = 0; i < KSLOTS; i++) {
        float *bl = s->bus[i][0], *br = s->bus[i][1], *ol = outs[0] + base, *orr = outs[1] + base;
        if (!s->chs->c[i]) continue;
        sf_chain_process(s->chs->c[i], bl, br, len, bpm, on);
        for (j = 0; j < len; j++) { ol[j] += bl[j]; orr[j] += br[j]; }
      }
    }
    /* the effects add to output 1 here, before sf_volume below, so their return gets the same gain and ramp */
    smp_sffx_enable(s->fx, param(s, SMP_P_SF_EFFECTS) >= 0.5);
    smp_sffx_process(s->fx, s->rev, s->cho, outs[0] + base, outs[1] + base, len);
  }
  s->nev = 0;
  /* sf_volume, stepped over the block */
  vol = param(s, SMP_P_SF_VOLUME);
  g1 = vol <= -60 ? 0 : pow(10.0, vol / 20.0);
  g0 = s->gain;
  if (g0 != 1 || g1 != 1) {
    for (i = 0; i < 2 * NOUT; i++) {
      float *o = outs[i];
      if (!o) continue;
      for (j = 0; j < n; j++) o[j] *= (float)(g0 + (g1 - g0) * (j + 1) / n);
    }
  }
  s->gain = g1;
  if (s->st) {                                  /* underruns counted, and the streamer woken when voices stream */
    int any = 0;
    for (i = 0; i < MAXV; i++) {
      if (s->v[i].underrun) {
        if (s->v[i].underrun == 2) InterlockedIncrement(&s->underruns_onset);
        s->v[i].underrun = 0;
        InterlockedIncrement(&s->underruns);
      }
      if (s->v[i].live && s->v[i].ss) any = 1;
    }
    if (any) sfs_wake(s->st);
  }
  ksp_ui_flush(s);
  s->clock += (uint64_t)n;
  InterlockedIncrement64(&s->epoch);
}

SMP_API void smp_synth_reset(SmpSynth *s) {
  if (!s) return;
  reset_now(s);
  s->nev = 0;
}

SMP_API void smp_synth_flush(SmpSynth *s, int now) {
  if (!s) return;
  flush_now(s, now);
  s->nev = 0;
}

SMP_API int smp_synth_voices(const SmpSynth *s, int *peak) {
  int i, n = 0;
  if (peak) *peak = s ? s->peak : 0;
  if (!s) return 0;
  for (i = 0; i < MAXV; i++) if (sounding(s, i)) n++;
  return n;
}

SMP_API long smp_synth_underruns(const SmpSynth *s) { return s ? s->underruns : 0; }
SMP_API long smp_synth_underruns_onset(const SmpSynth *s) { return s ? s->underruns_onset : 0; }

SMP_API void smp_synth_test_stream_pause(SmpSynth *s, int on) { if (s && s->st) sfs_pause(s->st, on); }

SMP_API int smp_synth_test_voice(const SmpSynth *s, int i, int *chan, int *key, int *released) {
  if (!s || i < 0 || i >= MAXV || !sounding(s, i)) return 0;
  if (chan) *chan = s->sl[i].chan;
  if (key) *key = s->sl[i].key;
  if (released) *released = s->v[i].released;
  return 1;
}

SMP_API int smp_synth_wait_loaded(SmpSynth *s, int timeout_ms) {
  return s && s->font ? smp_sf_wait_idle(s->font, timeout_ms) : 0;
}

SMP_API void smp_synth_test_offline(SmpSynth *s, int wait) { if (s) s->test_wait = wait ? 1 : 0; }

SMP_API void smp_synth_test_seed(SmpSynth *s, unsigned seed) { if (s) s->rng = seed ? seed : 0x9E3779B9u; }

/* ---- for the plugin ---- */
SMP_API int smp_synth_unload(SmpSynth *s) {
  if (!s || !s->font) return 1;
  if (s->nret == s->cret) {
    int c = s->cret ? s->cret * 2 : 4;
    Retired *n = (Retired *)realloc(s->ret, sizeof *n * (size_t)c);
    if (!n) return 0;
    s->ret = n; s->cret = c;
  }
  used_drop_main(s);
  s->ret[s->nret].f = s->font; s->ret[s->nret].a0 = s->epoch; s->nret++;
  s->font = NULL; s->path[0] = 0;
  InterlockedExchangePointer((PVOID volatile *)&s->want, NULL);
  smp_synth_collect(s);
  return 1;
}

SMP_API void smp_synth_collect_now(SmpSynth *s) {
  if (!s) return;
  block_start(s, 0);                           /* nothing processes: do the audio thread's switch here */
  InterlockedExchangeAdd64(&s->epoch, 2);
  smp_synth_collect(s);
}

SMP_API void smp_synth_set_offline(SmpSynth *s, int on) { if (s) InterlockedExchange(&s->render_offline, on ? 1 : 0); }

SMP_API void smp_synth_skip(SmpSynth *s, int n) {
  int i;
  if (!s) return;
  s->nev = 0;
  block_start(s, n < 0 ? 0 : n);
  for (i = 0; i < MAXV; i++) { if (s->sl[i].st == V_LIVE) smp_sfv_kill(&s->v[i], 0); s->sl[i].st = V_FREE; }
  if (!s->dormant) {                           /* not playing: let the channels' presets and the sf_used ones go */
    for (i = 0; i < NCH; i++) {
      if (s->ch[i].preset >= 0 && s->cur) smp_sf_use(s->cur, s->ch[i].preset, -1);
      s->ch[i].preset = -1;                    /* chan_preset keeps what the channel would play */
      s->ch[i].amb_started = -1;
    }
    s->dormant = 1;
  }
  used_release(s, U_AUDIO);                    /* also a state loaded while dormant: nothing would arm its hold */
  InterlockedIncrement64(&s->epoch);
}

SMP_API int smp_synth_loading(const SmpSynth *s) {
  SmpFont *f = s ? s->font : NULL; int i, k, n = 0, np;
  if (!f || InterlockedCompareExchange(&f->done_gen, 0, 0) == InterlockedCompareExchange(&f->use_gen, 0, 0)) return 0;
  np = smp_sf_preset_count(f);
  for (i = 0; i < np; i++) {
    const SmpSfRegion *r; int nr;
    if (InterlockedCompareExchange(&f->users[i], 0, 0) <= 0) continue;
    nr = smp_sf_regions(f, i, &r);
    for (k = 0; k < nr; k++) {
      int sm = r[k].sample;
      /* not there yet and not broken (the loader's state byte: a stale read only delays the count) */
      if (sm >= 0 && sm < f->nshdr && !f->pcm[sm] && f->state[sm] != SF_ST_BROKEN) { n++; break; }
    }
  }
  return n;
}

SMP_API int smp_synth_channel_preset(const SmpSynth *s, int ch, int *bank, int *program) {
  LONG p;
  if (!s || !s->font || ch < 1 || ch > NCH || s->cur != s->font) return 0;
  p = s->chan_preset[ch - 1];
  return p >= 0 && smp_sf_preset_info(s->font, (int)p, bank, program, NULL, 0);
}

/* ---- state lines ---- */
typedef struct { char *out; int cap; int n; } Out;

static void put(Out *o, const char *str) {
  size_t l = strlen(str);
  if (o->out && o->cap > 0 && (size_t)o->n < (size_t)o->cap) {
    size_t room = (size_t)o->cap - 1 - (size_t)o->n, c = l < room ? l : room;
    memcpy(o->out + o->n, str, c);
    o->out[o->n + (int)c] = 0;
  }
  o->n += (int)l;
}

SMP_API int smp_synth_script_write(const SmpSynth *s, char *out, int cap) {
  Out o = {out, cap, 0};
  char line[1200]; const Cfg *c; int i;
  if (out && cap > 0) out[0] = 0;
  if (!s) return 0;
  c = &s->mcfg;
  if (s->font) { snprintf(line, sizeof line, "soundfont \"%s\"\n", s->path); put(&o, line); }
  put(&o, c->mode == MODE_ONE ? "sf_mode one\n" : "sf_mode all\n");
  snprintf(line, sizeof line, "sf_preset %d %d\n", c->bank, c->program); put(&o, line);
  if (c->channel) snprintf(line, sizeof line, "sf_channel %d\n", c->channel);
  else snprintf(line, sizeof line, "sf_channel all\n");
  put(&o, line);
  for (i = 0; i < NCH; i++)
    if (c->pin[i] >= 0) { snprintf(line, sizeof line, "sf_channel_preset %d %d %d\n", i + 1, pin_bank(c->pin[i]), pin_program(c->pin[i])); put(&o, line); }
  for (i = 0; i < NCH; i++)
    if (c->out[i]) { snprintf(line, sizeof line, "sf_output %d %d\n", i + 1, c->out[i] + 1); put(&o, line); }
  if (s->font) {                                /* the presets in use: the channels' and the held sf_used ones */
    int n = smp_sf_preset_count(s->font), any = 0;
    char *mark = n > 0 ? (char *)calloc((size_t)n, 1) : NULL;
    if (mark) {
      if (s->cur == s->font)
        for (i = 0; i < NCH; i++) { LONG p = s->chan_preset[i]; if (p >= 0 && p < n) mark[p] = 1; }
      if (s->used_state == U_HELD && s->used_font == s->font)
        for (i = 0; i < s->nused; i++) if (s->used[i] >= 0 && s->used[i] < n) mark[s->used[i]] = 1;
      for (i = 0; i < n; i++) {
        int b, p;
        if (!mark[i] || !smp_sf_preset_info(s->font, i, &b, &p, NULL, 0)) continue;
        snprintf(line, sizeof line, "%s%d:%d", any ? " " : "sf_used ", b, p);
        put(&o, line); any = 1;
      }
      if (any) put(&o, "\n");
      free(mark);
    }
  }
  if (s->font) {                                /* knobs away from their presets' values (Decent Sampler) */
    int pub[KSLOTS], n, sl, k;
    const SfKnobs *kk[KSLOTS];
    n = knob_slots(s->font, pub, kk);
    for (sl = 0; sl < n; sl++)
      for (k = 0; k < kk[sl]->nknob; k++) {
        double v = kget(s, sl, k);
        if (v == kk[sl]->knob[k].value) continue;
        snprintf(line, sizeof line, "sf_knob %d %d %.9g\n", pub[sl] + 1, k + 1, v);
        put(&o, line);
      }
  }
  for (i = 0; i < s->kuiover.n; i++) {          /* KSP UI control values changed in the window (or loaded) */
    snprintf(line, sizeof line, "sf_ksp_ui %d %s %.9g\n", s->kuiover.e[i].slot + 1, s->kuiover.e[i].name,
             s->kuiover.e[i].value);
    put(&o, line);
  }
  for (i = SMP_NPARAMS; i < SMP_NALLPARAMS; i++) {
    char v[64];
    smp_value_text(i, param(s, i), v, sizeof v);
    snprintf(line, sizeof line, "%s %s\n", smp_param_info(i)->name, v);
    put(&o, line);
  }
  return o.n;
}

static void fail(char *err, int cap, int line, const char *msg) {
  if (err && cap > 0) snprintf(err, (size_t)cap, "line %d: %s", line, msg);
}

/* reads n whole numbers from str into v, each within [lo, hi]; 1 ok */
static int ints(const char *str, int n, int *v, const int *lo, const int *hi) {
  int i;
  for (i = 0; i < n; i++) {
    char *e; long x;
    while (isspace((unsigned char)*str)) str++;
    if (!isdigit((unsigned char)*str)) return 0;
    x = strtol(str, &e, 10);
    if (e == str || (*e && !isspace((unsigned char)*e)) || x < lo[i] || x > hi[i]) return 0;
    v[i] = (int)x; str = e;
  }
  while (isspace((unsigned char)*str)) str++;
  return *str == 0;
}

static int is_cfg_line(const char *name) {
  return !strcmp(name, "sf_mode") || !strcmp(name, "sf_preset") || !strcmp(name, "sf_channel") ||
         !strcmp(name, "sf_channel_preset") || !strcmp(name, "sf_output");
}

/* cfg_only: only the configuration lines are read and applied; the font, sf_used and the parameters stay */
static int script_apply(SmpSynth *s, const char *text, char *err, int cap, int cfg_only) {
  Cfg c; double val[NPAR]; char have[NPAR] = {0};
  char path[1024] = ""; int has_path = 0, path_line = 0;
  int ub[MAXUSED], up[MAXUSED], nu = 0, has_used = 0;
  int kp[KSLOTS * SF_KNOB_MAX], kn[KSLOTS * SF_KNOB_MAX], nk = 0; double kv[KSLOTS * SF_KNOB_MAX];
  KspUiOverList parsed = {0};
  const char *p = text; int lineno = 0, i;
  char m[1400];
  if (err && cap > 0) err[0] = 0;
  if (!s || !text) { if (err && cap > 0) snprintf(err, (size_t)cap, "no player or no text"); return 1; }
  cfg_default(&c);
  c.uiover = s->mcfg.uiover;
  while (*p) {
    const char *eol = p; char buf[1100]; size_t len; char *str, *name, *rest;
    while (*eol && *eol != '\n') eol++;
    len = (size_t)(eol - p);
    lineno++;
    if (len >= sizeof buf) {                   /* a long line is somebody else's unless it is ours */
      const char *q = p;
      while (q < eol && isspace((unsigned char)*q)) q++;
      if (!strncmp(q, "sf_", 3) || !strncmp(q, "soundfont", 9)) { fail(err, cap, lineno, "the line is too long"); return 1; }
      p = *eol ? eol + 1 : eol; continue;
    }
    memcpy(buf, p, len); buf[len] = 0;
    p = *eol ? eol + 1 : eol;
    str = buf;
    while (isspace((unsigned char)*str)) str++;
    len = strlen(str);
    while (len && isspace((unsigned char)str[len - 1])) str[--len] = 0;
    name = rest = str;
    while (*rest && !isspace((unsigned char)*rest)) rest++;
    if (*rest) { *rest++ = 0; while (isspace((unsigned char)*rest)) rest++; }
    if (cfg_only && !is_cfg_line(name)) continue;
    if (!strcmp(name, "soundfont")) {
      char *q, *end;
      if (*rest != '"') { fail(err, cap, lineno, "soundfont needs the path in quotes, like soundfont \"D:\\fonts\\GM.sf2\""); return 1; }
      q = rest + 1;
      end = strchr(q, '"');
      if (!end) { fail(err, cap, lineno, "soundfont: the closing quote is missing"); return 1; }
      *end = 0;
      if (!*q) { fail(err, cap, lineno, "soundfont: the path is empty"); return 1; }
      if (end[1]) { snprintf(m, sizeof m, "soundfont: unexpected '%s' after the path", end + 1); fail(err, cap, lineno, m); return 1; }
      if (strlen(q) >= sizeof path) { fail(err, cap, lineno, "soundfont: the path is too long"); return 1; }
      snprintf(path, sizeof path, "%s", q); has_path = 1; path_line = lineno;
      continue;
    }
    if (strncmp(name, "sf_", 3)) continue;     /* the sampler's lines, plays, comments: not ours */
    if (!*rest) { snprintf(m, sizeof m, "%s needs a value", name); fail(err, cap, lineno, m); return 1; }
    if (!strcmp(name, "sf_mode")) {
      if (!strcmp(rest, "one")) c.mode = MODE_ONE;
      else if (!strcmp(rest, "all")) c.mode = MODE_ALL;
      else { snprintf(m, sizeof m, "sf_mode is one or all, not '%s'", rest); fail(err, cap, lineno, m); return 1; }
    } else if (!strcmp(name, "sf_preset")) {
      int v[2], lo[2] = {0, 0}, hi[2] = {16383, 65535};
      if (!ints(rest, 2, v, lo, hi)) { snprintf(m, sizeof m, "sf_preset needs a bank (0 to 16383) and a program (0 to 65535), not '%s'", rest); fail(err, cap, lineno, m); return 1; }
      c.bank = v[0]; c.program = v[1];
    } else if (!strcmp(name, "sf_channel")) {
      int v[1], lo[1] = {1}, hi[1] = {16};
      if (!strcmp(rest, "all")) c.channel = 0;
      else if (ints(rest, 1, v, lo, hi)) c.channel = v[0];
      else { snprintf(m, sizeof m, "sf_channel is all or 1 to 16, not '%s'", rest); fail(err, cap, lineno, m); return 1; }
    } else if (!strcmp(name, "sf_channel_preset")) {
      int v[3], lo[3] = {1, 0, 0}, hi[3] = {16, 16383, 65535};
      if (!ints(rest, 3, v, lo, hi)) { snprintf(m, sizeof m, "sf_channel_preset needs a channel (1 to 16), a bank (0 to 16383) and a program (0 to 65535), not '%s'", rest); fail(err, cap, lineno, m); return 1; }
      c.pin[v[0] - 1] = pin_pack(v[1], v[2]);
    } else if (!strcmp(name, "sf_output")) {
      int v[2], lo[2] = {1, 1}, hi[2] = {16, 16};
      if (!ints(rest, 2, v, lo, hi)) { snprintf(m, sizeof m, "sf_output needs a channel and an output, 1 to 16 each, not '%s'", rest); fail(err, cap, lineno, m); return 1; }
      c.out[v[0] - 1] = v[1] - 1;
    } else if (!strcmp(name, "sf_used")) {
      const char *q = rest;
      has_used = 1; nu = 0;
      while (*q) {
        char *e; long b, pr;
        if (!isdigit((unsigned char)*q)) goto bad_used;
        b = strtol(q, &e, 10);
        if (*e != ':' || !isdigit((unsigned char)e[1])) goto bad_used;
        q = e + 1;
        pr = strtol(q, &e, 10);
        if ((*e && !isspace((unsigned char)*e)) || b > 16383 || pr > 65535) goto bad_used;
        if (nu < MAXUSED) { ub[nu] = (int)b; up[nu] = (int)pr; nu++; }
        q = e;
        while (isspace((unsigned char)*q)) q++;
      }
      continue;
    bad_used:
      snprintf(m, sizeof m, "sf_used lists presets as bank:program, like 0:25 128:0, not '%s'", rest);
      fail(err, cap, lineno, m); return 1;
    } else if (!strcmp(name, "sf_knob")) {     /* a Decent Sampler knob: preset and knob (from 1), its value */
      int a, b, used = 0; double v;
      if (sscanf(rest, "%d %d %lf%n", &a, &b, &v, &used) != 3 || rest[used] || a < 1 || b < 1 || v != v) {
        snprintf(m, sizeof m, "sf_knob needs a preset and a knob (from 1) and a value, like sf_knob 1 4 0.5, not '%s'", rest);
        fail(err, cap, lineno, m); return 1;
      }
      if (nk < KSLOTS * SF_KNOB_MAX) { kp[nk] = a - 1; kn[nk] = b - 1; kv[nk] = v; nk++; }
    } else if (!strcmp(name, "sf_ksp_ui")) {   /* parsed in the validation pass below */
      continue;
    } else {
      int id = -1;
      for (i = SMP_NPARAMS; i < SMP_NALLPARAMS; i++) if (!strcmp(name, smp_param_info(i)->name)) id = i;
      if (id < 0) { snprintf(m, sizeof m, "unknown setting '%s'", name); fail(err, cap, lineno, m); return 1; }
      if (!smp_value_parse(id, rest, &val[id - SMP_NPARAMS])) {
        snprintf(m, sizeof m, "%s: can't read '%s'", name, rest); fail(err, cap, lineno, m); return 1;
      }
      have[id - SMP_NPARAMS] = 1;
    }
  }
  if (cfg_only) { s->mcfg = c; cfg_publish(s); return 0; }
  /* KSP UI values: validate every line now, before anything changes */
  {
    const char *q = text; int ln = 0;
    while (q && *q) {
      const char *eol = strchr(q, '\n'); char buf[1200], *s2, *rest2;
      size_t len = eol ? (size_t)(eol - q) : strlen(q);
      ln++;
      if (len < sizeof buf) {
        memcpy(buf, q, len); buf[len] = 0;
        while (len && isspace((unsigned char)buf[len - 1])) buf[--len] = 0;
        s2 = buf;
        while (*s2 == ' ' || *s2 == '\t') s2++;
        rest2 = s2;
        while (*rest2 && !isspace((unsigned char)*rest2)) rest2++;
        if (*rest2) { *rest2++ = 0; while (*rest2 == ' ' || *rest2 == '\t') rest2++; }
        if (!strcmp(s2, "sf_ksp_ui")) {
          int slot, used = 0, ok = 1; char cname[64]; double v;
          if (sscanf(rest2, "%d %63s %lf%n", &slot, cname, &v, &used) != 3 || rest2[used] || v != v ||
              slot < 1 || slot > KSP_MAX_SCRIPT_SLOTS ||
              !(cname[0] == '$' || cname[0] == '~' || cname[0] == '%' || cname[0] == '?' ||
                cname[0] == '@' || cname[0] == '!')) ok = 0;
          if (!ok) {
            snprintf(m, sizeof m, "sf_ksp_ui needs a script slot (1 to %d), a control name and a value, like "
                     "sf_ksp_ui 1 $gain 500000, not '%s'", KSP_MAX_SCRIPT_SLOTS, rest2);
            fail(err, cap, ln, m); free(parsed.e);
            return 1;
          }
          if (!kui_list_put(&parsed, slot - 1, cname, v)) {
            fail(err, cap, ln, "out of memory"); free(parsed.e); return 1;
          }
        }
      }
      q = eol ? eol + 1 : NULL;
    }
  }
  /* every line is good; the font is the last thing that can fail, so load it before changing anything */
  if (has_path && !(s->font && !_stricmp(path, s->path))) {
    char why[600] = "";
    if (!smp_synth_load(s, path, why, sizeof why)) {
      snprintf(m, sizeof m, "can't load the SoundFont \"%s\": %s", path, why[0] ? why : "it didn't open");
      fail(err, cap, path_line, m);
      free(parsed.e);
      return 1;
    }
  }
  s->mcfg = c;
  /* replace the saved KSP UI overrides, keeping only controls the loaded script actually has */
  s->kuiover.n = 0;
  {
    KspFont *kf = s->font && s->font->ksp ? (KspFont *)s->font->ksp : NULL;
    const KspPart *kpv = NULL;
    if (kf && s->font) {
      int preset;
      if (c.mode == MODE_ONE) preset = lookup(s->font, c.bank, c.program, c.bank >= 127);
      else if (c.pin[0] >= 0) preset = lookup(s->font, pin_bank(c.pin[0]), pin_program(c.pin[0]), pin_bank(c.pin[0]) >= 127);
      else preset = lookup(s->font, 0, 0, 0);
      if (preset >= 0) kpv = ksp_font_preset_part(kf, preset);
    }
    for (i = 0; i < parsed.n; i++) {
      int slot = parsed.e[i].slot, ok = 1;
      if (s->font) {
        if (!kpv || slot < 0 || slot >= kpv->nprogs) ok = 0;
        else {
          int sym = ksp_prog_find_var(kpv->progs[slot], parsed.e[i].name), kind = KSP_UI_NONE;
          if (sym < 0 || !ksp_prog_var_info(kpv->progs[slot], sym, NULL, NULL, NULL, &kind, NULL, NULL, NULL) ||
              (kind != KSP_UI_SLIDER && kind != KSP_UI_KNOB && kind != KSP_UI_SWITCH && kind != KSP_UI_MENU))
            ok = 0;
        }
      }
      if (ok) kui_list_put(&s->kuiover, slot, parsed.e[i].name, parsed.e[i].value);
    }
    free(parsed.e);
  }
  ksp_ui_over_sync(s, 1);
  for (i = 0; i < s->kuiover.n; i++)
    ksp_ui_queue(s, -1, s->kuiover.e[i].slot, -1, s->kuiover.e[i].name, s->kuiover.e[i].value);
  ksp_ui_main_invalidate(s);
  for (i = SMP_NPARAMS; i < SMP_NALLPARAMS; i++)
    smp_synth_set_param(s, i, have[i - SMP_NPARAMS] ? val[i - SMP_NPARAMS] : smp_param_info(i)->def);
  if (s->font) {                                /* the knobs: their presets' values, then the state's (a knob the
                                                   font no longer has is passed over) */
    int pub[KSLOTS], n, sl, k;
    const SfKnobs *kk[KSLOTS];
    n = knob_slots(s->font, pub, kk);
    for (sl = 0; sl < n; sl++) for (k = 0; k < kk[sl]->nknob; k++) kput(s, sl, k, kk[sl]->knob[k].value);
    for (k = 0; k < nk; k++) smp_synth_knob_by_preset(s, kp[k], kn[k], &kv[k], 1);
  }
  {
    int list[MAXUSED], n = 0, k;
    if (has_used && s->font)
      for (k = 0; k < nu; k++) {
        int q = smp_sf_find_preset(s->font, ub[k], up[k]), d;
        for (d = 0; d < n && q >= 0; d++) if (list[d] == q) q = -1;
        if (q >= 0) list[n++] = q;
      }
    used_set(s, s->font, list, n);
  }
  smp_synth_collect(s);
  return 0;
}

SMP_API int smp_synth_script_apply(SmpSynth *s, const char *text, char *err, int cap) {
  return script_apply(s, text, err, cap, 0);
}

SMP_API int smp_synth_script_cfg(SmpSynth *s, const char *text, char *err, int cap) {
  return script_apply(s, text, err, cap, 1);
}

/* ---- the test render ---- */
typedef struct { long frame; int kind, len; uint8_t b[32]; int expr, note; double val; } TEv;

static void wav_header(FILE *f, uint32_t frames, double rate, int ch) {
  uint32_t data = frames * 4 * (uint32_t)ch, riff = 36 + data, sr = (uint32_t)(rate + 0.5), br = sr * 4 * (uint32_t)ch, fmt = 16;
  uint16_t tag = 3, nch = (uint16_t)ch, align = (uint16_t)(4 * ch), bits = 32;
  fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fmt, 4, 1, f);
  fwrite(&tag, 2, 1, f); fwrite(&nch, 2, 1, f); fwrite(&sr, 4, 1, f); fwrite(&br, 4, 1, f);
  fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
}

SMP_API int smp_synth_render_test(SmpSynth *s, const char *events, long frames, int block, const char *wav_out,
                                  int all_outputs) {
  TEv *ev = NULL; int nev = 0, cap = 0, k = 0, nch = all_outputs ? 2 * NOUT : 2, i;
  const char *p = events; float *buf = NULL, *il = NULL; float *outs[2 * NOUT];
  FILE *f; wchar_t w[2048]; long b; LARGE_INTEGER freq, t0;
  if (!s || !wav_out || frames < 0 || block <= 0) return 1;
  while (p && *p) {                            /* "midi <byte> ... <frame>" and "reset <frame>" */
    TEv t; char word[16]; int used = 0; const char *nl = strchr(p, '\n');
    const char *lend = nl ? nl : p + strlen(p);
    memset(&t, 0, sizeof t);
    if (sscanf(p, "%15s%n", word, &used) == 1 && p + used <= lend) {
      unsigned long nums[40]; int nn = 0; const char *q = p + used;
      while (q < lend && nn < 40) {
        char *e; unsigned long x;
        while (q < lend && isspace((unsigned char)*q)) q++;
        if (q >= lend) break;
        x = strtoul(q, &e, 10);
        if (e == q) { free(ev); return 2; }
        nums[nn++] = x; q = e;
      }
      if (!strcmp(word, "midi") && nn >= 2 && nn - 1 <= 32) {
        t.kind = EV_MSG; t.len = nn - 1; t.frame = (long)nums[nn - 1];
        for (i = 0; i < t.len; i++) t.b[i] = (uint8_t)nums[i];
      } else if (!strcmp(word, "ump") && nn >= 3 && nn - 1 <= 8) {
        t.kind = 1; t.len = nn - 1; t.frame = (long)nums[nn - 1];
        for (i = 0; i < t.len; i++) { uint32_t v = (uint32_t)nums[i]; memcpy(t.b + i * 4, &v, 4); }
      } else if (!strcmp(word, "expr") && nn == 4) {
        t.kind = 3; t.expr = (int)nums[0]; t.note = (int)nums[1];
        t.val = (double)nums[2] / 1000000.0; t.frame = (long)nums[3];
      } else if (!strcmp(word, "reset") && nn == 1) {
        t.kind = EV_RESET; t.frame = nums[0];
      } else { free(ev); return 2; }
      if (nev == cap) { TEv *n2; cap = cap ? cap * 2 : 64; n2 = (TEv *)realloc(ev, sizeof *ev * (size_t)cap); if (!n2) { free(ev); return 3; } ev = n2; }
      ev[nev++] = t;
    }
    p = nl ? nl + 1 : NULL;
  }
  for (i = 1; i < nev; i++) {                  /* stable sort by frame */
    TEv x = ev[i]; int j;
    for (j = i - 1; j >= 0 && ev[j].frame > x.frame; j--) ev[j + 1] = ev[j];
    ev[j + 1] = x;
  }
  if (!MultiByteToWideChar(CP_UTF8, 0, wav_out, -1, w, 2048) || !(f = _wfopen(w, L"wb"))) { free(ev); return 4; }
  buf = (float *)malloc(sizeof(float) * (size_t)block * 2 * NOUT);
  il = (float *)malloc(sizeof(float) * (size_t)block * (size_t)nch);
  if (!buf || !il) { free(buf); free(il); free(ev); fclose(f); return 3; }
  for (i = 0; i < 2 * NOUT; i++) outs[i] = buf + (size_t)i * (size_t)block;
  wav_header(f, (uint32_t)frames, s->rate, nch);
  /* every render starts from silence, with every channel at power-on */
  block_start(s, 0);
  s->dormant = 0;
  for (i = 0; i < MAXV; i++) { if (s->sl[i].st == V_LIVE) smp_sfv_kill(&s->v[i], 0); s->sl[i].st = V_FREE; }
  for (i = 0; i < NCH; i++) { script_channel_free(s, i); chan_defaults(&s->ch[i]); font_ccs(s, &s->ch[i]); }
  seq_clear(s, -1);
  resolve_all(s);
  for (i = 0; i < NCH; i++) {
    Chan *h = &s->ch[i];
    if (!h->scr && h->preset >= 0 && s->cur && s->cur->ksp && ksp_font_preset_part((KspFont *)s->cur->ksp, h->preset))
      script_channel_configure(s, i);
  }
  s->nev = 0; s->peak = 0;
  smp_sffx_clear(s->fx);
  chains_clear(s);
  s->offline = s->test_wait;
  QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&t0);
  for (b = 0; b < frames; b += block) {
    int n = (int)(frames - b < block ? frames - b : block), j;
    if (s->offline && s->font) smp_sf_wait_loaded(s->font, -1);   /* no fixed cap while the loader progresses */
    for (; k < nev && ev[k].frame < b + n; k++) {
      int at = (int)(ev[k].frame - b);
      if (at < 0) at = 0;
      if (ev[k].kind == EV_RESET) push(s, EV_RESET, NULL, at);   /* smp_synth_reset, at its frame */
      else if (ev[k].kind == 1) {
        uint32_t w[8]; memcpy(w, ev[k].b, sizeof w);
        smp_synth_ump(s, w, ev[k].len, at);
      } else if (ev[k].kind == 3) smp_synth_note_expression(s, 0, ev[k].note, ev[k].expr, ev[k].val, at);
      else smp_synth_midi(s, ev[k].b, ev[k].len, at);
    }
    smp_synth_process(s, outs, n);
    for (j = 0; j < n; j++) for (i = 0; i < nch; i++) il[(size_t)j * (size_t)nch + (size_t)i] = outs[i][j];
    fwrite(il, sizeof(float) * (size_t)nch, (size_t)n, f);
    if (!s->offline) {                          /* real time: never faster than the audio would play */
      LARGE_INTEGER now; double due = (double)(b + n) / s->rate;
      for (;;) {
        QueryPerformanceCounter(&now);
        if ((double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart >= due) break;
        Sleep(1);
      }
    }
  }
  s->offline = 0;
  free(buf); free(il); free(ev);
  return fclose(f) ? 5 : 0;
}
