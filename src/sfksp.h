/* sfksp.h: the KSP (Kontakt Script Processor) compiler and small runtime, used for script-driven NKI instruments
   and snapshots. A script source is parsed into variable declarations, callbacks and functions once; a KspState
   runs those callbacks against a KspHost (the sampler's engine) and keeps the script's persistent variables.
   UI-only declarations and calls are kept as plain variables/stubs so script logic that reads controls works. */
#ifndef SFKSP_H
#define SFKSP_H
#include <stdint.h>
#include "samplosis.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KspProg KspProg;
typedef struct KspState KspState;

/* Engine parameters, control parameters and synthetic event parameters the VM understands. Values are private
   to Samplosis (scripts only pass them back to us, or compare them with each other). */
enum {
  KSP_EP_VOLUME = 1000, KSP_EP_PAN, KSP_EP_STEREO_PAN, KSP_EP_TUNE, KSP_EP_CUTOFF, KSP_EP_RESONANCE,
  KSP_EP_ATTACK, KSP_EP_HOLD, KSP_EP_DECAY, KSP_EP_SUSTAIN, KSP_EP_RELEASE,
  KSP_EP_SEND_OUTPUT_GAIN, KSP_EP_SEND_DRY_LEVEL, KSP_EP_SEND_BYPASS, KSP_EP_EFFECT_BYPASS,
  KSP_EP_MOD_INTENSITY, KSP_EP_MOD_INVERT, KSP_EP_MOD_BYPASS, KSP_EP_MOD_FREQUENCY,
  KSP_EP_MOD_FREQ_UNIT,
  /* effects/sends: slot types, filters, stereo width, delay and reverb parameters */
  KSP_EP_EFFECT_TYPE, KSP_EP_EFFECT_SUBTYPE, KSP_EP_SEND_TYPE, KSP_EP_STEREO,
  KSP_EP_INSERT_OUTPUT_GAIN,
  KSP_EP_SENDLEVEL0, KSP_EP_SENDLEVEL1, KSP_EP_SENDLEVEL2, KSP_EP_SENDLEVEL3,
  KSP_EP_SENDLEVEL4, KSP_EP_SENDLEVEL5, KSP_EP_SENDLEVEL6, KSP_EP_SENDLEVEL7,
  KSP_EP_RDL_TYPE, KSP_EP_RDL_TIME, KSP_EP_RDL_TIME_UNIT, KSP_EP_RDL_FEEDBACK, KSP_EP_RDL_LOWCUT,
  KSP_EP_RDL_HIGHCUT, KSP_EP_RDL_PINGPONG, KSP_EP_RDL_STEREO, KSP_EP_RDL_DEPTH, KSP_EP_RDL_RATE,
  KSP_EP_RDL_SATURATION,
  KSP_EP_IRC_PREDELAY, KSP_EP_IRC_LEN_ER, KSP_EP_IRC_LP_ER, KSP_EP_IRC_HP_ER,
  KSP_EP_IRC_LEN_LR, KSP_EP_IRC_LP_LR, KSP_EP_IRC_HP_LR,
  KSP_EP_RV2_TIME, KSP_EP_RV2_SIZE, KSP_EP_RV2_DAMPING, KSP_EP_RV2_PREDELAY, KSP_EP_RV2_HIGHCUT,
  KSP_EP_RV2_LOWSHELF, KSP_EP_RV2_STEREO,
  KSP_EP_DL_TIME, KSP_EP_DL_TIME_UNIT, KSP_EP_DL_DAMPING, KSP_EP_DL_PAN, KSP_EP_DL_FEEDBACK,
  KSP_EP_CH_DEPTH, KSP_EP_CH_SPEED, KSP_EP_CH_PHASE,
  /* EQ / filter gain, legacy modulation and extra reverb controls */
  KSP_EP_GAIN1, KSP_EP_GAIN2, KSP_EP_GAIN3,
  KSP_EP_FREQ1, KSP_EP_BW1, KSP_EP_FREQ2, KSP_EP_BW2, KSP_EP_FREQ3, KSP_EP_BW3,
  KSP_EP_SEQ_LF_GAIN, KSP_EP_SEQ_HF_GAIN, KSP_EP_SEQ_LF_FREQ, KSP_EP_SEQ_HF_FREQ,
  KSP_EP_TP_GAIN, KSP_EP_TP_WARMTH, KSP_EP_TP_QUALITY, KSP_EP_TP_HF,
  KSP_EP_LIM_IN_GAIN, KSP_EP_LIM_RELEASE,
  KSP_EP_FILTER_GAIN, KSP_EP_GN_GAIN,
  KSP_EP_FL_DEPTH, KSP_EP_FL_SPEED, KSP_EP_FL_SPEED_UNIT, KSP_EP_FL_PHASE, KSP_EP_FL_FEEDBACK,
  KSP_EP_FL_COLOR,
  KSP_EP_PH_DEPTH, KSP_EP_PH_SPEED, KSP_EP_PH_SPEED_UNIT, KSP_EP_PH_PHASE, KSP_EP_PH_FEEDBACK,
  KSP_EP_CH_SPEED_UNIT,
  KSP_EP_RV_COLOUR, KSP_EP_RV_STEREO,
  KSP_EP_RV2_TYPE, KSP_EP_RV2_MOD, KSP_EP_RV2_DIFF,
  KSP_EP_IRC_ER_LR_BOUNDARY, KSP_EP_IRC_AUTO_GAIN, KSP_EP_IRC_REVERSE,
  KSP_EP_OUTPUT_CHANNEL, KSP_EP_PHASE_INVERT, KSP_EP_LR_SWAP,
  /* extended delay / modulation / dynamics parameters */
  KSP_EP_RDL_MODULATION, KSP_EP_RDL_PAN, KSP_EP_RDL_WIDTH, KSP_EP_RDL_LR_OFFSET,
  KSP_EP_RDL_FEEL, KSP_EP_RDL_ACCENT, KSP_EP_RDL_TAPEAGE, KSP_EP_RDL_BBDTYPE,
  KSP_EP_RDL_FLUTTER, KSP_EP_RDL_NOISE, KSP_EP_RDL_DENSE, KSP_EP_RDL_QUALITY,
  KSP_EP_RDL_PINGPONG_FLIP,
  KSP_EP_COMP_THRESHOLD, KSP_EP_COMP_RATIO, KSP_EP_COMP_ATTACK, KSP_EP_COMP_RELEASE,
  KSP_EP_COMP_MAKEUP, KSP_EP_COMP_MIX, KSP_EP_COMP_LINK, KSP_EP_COMP_TYPE,
  KSP_EP_COMP_INPUT, KSP_EP_COMP_HQ,
  KSP_EP_CH_FEEDBACK, KSP_EP_CH_MIX, KSP_EP_CH_DELAY, KSP_EP_CH_WIDTH,
  KSP_EP_CH_MODE, KSP_EP_CH_VOICES, KSP_EP_CH_SCATTER, KSP_EP_CH_INVERT,
  KSP_EP_FL_MIX, KSP_EP_FL_DAMPING,
  KSP_EP_PH_MIX, KSP_EP_PH_CENTER, KSP_EP_PH_NOTCHES, KSP_EP_PH_SPREAD,
  KSP_EP_LIM_THRESHOLD,
  KSP_EP_SEQ_LMF_GAIN, KSP_EP_SEQ_LMF_FREQ, KSP_EP_SEQ_LMF_Q,
  KSP_EP_SEQ_HMF_GAIN, KSP_EP_SEQ_HMF_FREQ, KSP_EP_SEQ_HMF_Q,
  KSP_EP_SEQ_LF_BELL, KSP_EP_SEQ_HF_BELL,
  KSP_EP_FILTER_TYPE, KSP_EP_ATTACK_CURVE, KSP_EP_RELEASE_TRIGGER,
  KSP_EP_SPEED, KSP_EP_FREQUENCY, KSP_EP_LOFI_BITS, KSP_EP_DRIVE,
  KSP_EP_SHAPE, KSP_EP_SHAPE_TYPE,
  KSP_EP_AMP_BASS, KSP_EP_AMP_MID, KSP_EP_AMP_TREBLE, KSP_EP_AMP_PRESENCE,
  KSP_EP_AMP_DRIVE, KSP_EP_AMP_GAIN, KSP_EP_AMP_MASTER, KSP_EP_AMP_MIX,
  KSP_EP_AMP_MONO, KSP_EP_AMP_NOISE, KSP_EP_AMP_NOISECOLOR,
  KSP_EP_AMP_TREMDEPTH, KSP_EP_AMP_TREMSPEED, KSP_EP_AMP_CAB_SIZE,
  KSP_EP_AMP_CAB_AIR, KSP_EP_AMP_TONE, KSP_EP_AMP_FILTER,
  KSP_EP_AMP_SHAPE, KSP_EP_AMP_SHAPE_TYPE,
  KSP_EP_TR_ATTACK, KSP_EP_TR_SUSTAIN, KSP_EP_TR_INPUT, KSP_EP_TR_SMOOTH,
  KSP_EP_OTHER = 4000
};
/* effect type values (the ones scripts compare and set; 0 is an empty slot) */
enum {
  KSP_EFX_NONE = 0, KSP_EFX_FILTER, KSP_EFX_STEREO, KSP_EFX_REPLIKA, KSP_EFX_DELAY, KSP_EFX_IRC,
  KSP_EFX_REVERB, KSP_EFX_REVERB2, KSP_EFX_CHORUS, KSP_EFX_FLANGER, KSP_EFX_PHASER, KSP_EFX_GAINER,
  KSP_EFX_INVERTER, KSP_EFX_SEND_LEVELS, KSP_EFX_COMPRESSOR, KSP_EFX_LIMITER, KSP_EFX_SOLID_GEQ,
  KSP_EFX_LOFI, KSP_EFX_DISTORTION, KSP_EFX_DSTORTION, KSP_EFX_SKREAMER, KSP_EFX_TAPE_SAT,
  KSP_EFX_PLATEREVERB, KSP_EFX_RAUM, KSP_EFX_TRANS_MASTER, KSP_EFX_LIMITER_TC, KSP_EFX_OTHER = 100
};
/* KSP bus selector values (the fifth argument of set_engine_par). The offset is private to Samplosis and kept
   above the host output-channel range so group/bus output routing can distinguish the two. */
enum { KSP_NI_SEND_BUS = 0, KSP_NI_INSERT_BUS = 1, KSP_NI_MAIN_BUS = 2, KSP_NI_BUS_OFFSET = 1000 };
enum { KSP_NUM_OUTPUT_CHANNELS = 16 };
/* sync unit ids (absolute and tempo-synced note values) */
enum {
  KSP_SYNC_ABS = 0, KSP_SYNC_WHOLE, KSP_SYNC_WHOLE_TRIPLET, KSP_SYNC_WHOLE_DOTTED,
  KSP_SYNC_HALF, KSP_SYNC_HALF_TRIPLET, KSP_SYNC_HALF_DOTTED,
  KSP_SYNC_QUARTER, KSP_SYNC_QUARTER_TRIPLET, KSP_SYNC_QUARTER_DOTTED,
  KSP_SYNC_8TH, KSP_SYNC_8TH_TRIPLET, KSP_SYNC_8TH_DOTTED,
  KSP_SYNC_16TH, KSP_SYNC_16TH_TRIPLET, KSP_SYNC_16TH_DOTTED,
  KSP_SYNC_32ND, KSP_SYNC_32ND_TRIPLET, KSP_SYNC_32ND_DOTTED,
  KSP_SYNC_64TH, KSP_SYNC_64TH_TRIPLET, KSP_SYNC_64TH_DOTTED
};
enum {
  KSP_EVP_PLAY_POS = 2000, KSP_EVP_SOURCE, KSP_EVP_ALLOW_GROUP, KSP_EVP_VOLUME, KSP_EVP_PAN, KSP_EVP_TUNE,
  KSP_EVP_OFFSET, KSP_EVP_LENGTH,
  KSP_EVP_PAR0, KSP_EVP_PAR1, KSP_EVP_PAR2, KSP_EVP_PAR3,
  KSP_EVP_NOTE, KSP_EVP_VELOCITY, KSP_EVP_REL_VELOCITY, KSP_EVP_MIDI_CHANNEL, KSP_EVP_ZONE_ID,
  KSP_EVP_CUSTOM, KSP_EVP_OUTPUT_TYPE, KSP_EVP_OUTPUT_INDEX,
  KSP_EVP_OTHER = 5000
};
enum {
  KSP_CP_VALUE = 3000, KSP_CP_LABEL, KSP_CP_TEXT, KSP_CP_PICTURE, KSP_CP_HIDE, KSP_CP_MIN, KSP_CP_MAX,
  KSP_CP_DEFAULT_VALUE, KSP_CP_POS_X, KSP_CP_POS_Y, KSP_CP_WIDTH, KSP_CP_HEIGHT,
  KSP_CP_CUSTOM_ID, KSP_CP_TYPE, KSP_CP_NUM_ITEMS, KSP_CP_SELECTED_ITEM_IDX, KSP_CP_OTHER = 6000
};
/* get_sample_length and zone_slice_start ... */
enum { KSP_ZONE_SLICE_START = 0, KSP_ZONE_SLICE_LENGTH = 1 };
/* declared UI control kinds */
enum { KSP_UI_NONE = 0, KSP_UI_SLIDER, KSP_UI_KNOB, KSP_UI_SWITCH, KSP_UI_MENU,
       KSP_UI_LABEL, KSP_UI_BUTTON, KSP_UI_TABLE, KSP_UI_VALUE_EDIT,
       KSP_UI_WAVEFORM, KSP_UI_WAVETABLE, KSP_UI_XY, KSP_UI_LEVEL_METER, KSP_UI_MOUSE_AREA, KSP_UI_PANEL,
       KSP_UI_OTHER };

/* MIDI object commands, event parameters and zone/user-zone constants */
enum { KSP_MIDI_NOTE_OFF = 0x80, KSP_MIDI_NOTE_ON = 0x90, KSP_MIDI_POLY_AT = 0xA0,
       KSP_MIDI_CC = 0xB0, KSP_MIDI_PROGRAM_CHANGE = 0xC0, KSP_MIDI_MONO_AT = 0xD0,
       KSP_MIDI_PITCH_BEND = 0xE0 };
enum { KSP_MFP_COMMAND = 6000, KSP_MFP_BYTE1, KSP_MFP_BYTE2, KSP_MFP_POS,
       KSP_MFP_NOTE_LENGTH, KSP_MFP_ID, KSP_MFP_TRACK, KSP_MFP_CURRENT_EVENT };
enum { KSP_ZP_HIGH_KEY = 0, KSP_ZP_LOW_KEY, KSP_ZP_HIGH_VELO, KSP_ZP_LOW_VELO, KSP_ZP_ROOT_KEY,
       KSP_ZP_FADE_LOW_KEY, KSP_ZP_FADE_HIGH_KEY, KSP_ZP_FADE_LOW_VELO, KSP_ZP_FADE_HIGH_VELO,
       KSP_ZP_VOLUME, KSP_ZP_PAN, KSP_ZP_TUNE, KSP_ZP_GROUP, KSP_ZP_SAMPLE_START, KSP_ZP_SAMPLE_END,
       KSP_ZP_SAMPLE_MOD_RANGE, KSP_ZP_SAMPLE_RATE, KSP_ZP_SELECTED, KSP_ZP_BPM, KSP_ZP_COUNT };
enum { KSP_LP_MODE = 0, KSP_LP_START, KSP_LP_LENGTH, KSP_LP_XFADE, KSP_LP_COUNT, KSP_LP_TUNING,
       KSP_LP_NPARAMS };
enum { KSP_ZS_EMPTY = 0, KSP_ZS_LOADED, KSP_ZS_PURGED, KSP_ZS_IGNORED };
enum { KSP_FILE_NAME = 0, KSP_FILE_FULL_PATH, KSP_FILE_FULL_PATH_OS, KSP_FILE_EXTENSION };
enum { KSP_USER_ZONE_BASE = 100000 };

typedef struct KspHost {
  void *ctx;
  double rate;
  /* engine time in microseconds and the transport state */
  double (*now_us)(void *ctx);
  int (*num_groups)(void *ctx);
  int (*played_voices)(void *ctx);
  /* event actions */
  int (*play_note)(void *ctx, int note, int vel, int offset_us, int length_us);
  void (*ignore_event)(void *ctx, int event_id);
  void (*note_off)(void *ctx, int event_id);
  void (*change_tune)(void *ctx, int event_id, double amount, int relative);
  void (*change_note)(void *ctx, int event_id, double semitones, int relative);
  void (*change_vol)(void *ctx, int event_id, double amount, int relative);
  void (*change_pan)(void *ctx, int event_id, double amount, int relative);
  void (*fade_in)(void *ctx, int event_id, double microseconds);
  void (*fade_out)(void *ctx, int event_id, double microseconds);
  void (*allow_group)(void *ctx, int event_id, int group);
  void (*disallow_group)(void *ctx, int event_id, int group);
  void (*set_event_par)(void *ctx, int event_id, int par, double value, int relative);
  double (*get_event_par)(void *ctx, int event_id, int par);
  void (*set_engine_par)(void *ctx, int par, double value, int group, int slot, int bus);
  double (*get_engine_par)(void *ctx, int par, int group, int slot, int bus);
  int (*get_sample_length)(void *ctx, int zone);
  int (*zone_slice_start)(void *ctx, int zone, int state);
  int (*find_mod)(void *ctx, int zone, const char *name);
  void (*set_controller)(void *ctx, int dest, int value);
  void (*purge_group)(void *ctx, int group, int mode);
  void (*set_key_pressed)(void *ctx, int key, int down);
  int (*get_cc)(void *ctx, int cc);
  /* transport query */
  int (*transport_running)(void *ctx);
  long (*song_position)(void *ctx);
  /* perform a path load for a script's load_array_str/load_array (return 0 ok, nonzero failure), or NULL */
  int (*load_array)(void *ctx, const char *path, int is_str, void *var_placeholder, int var_size);
  /* NKI group lookup by name and Program Global Storage shared between script slots */
  int (*find_group)(void *ctx, const char *name);
  int (*pgs_create)(void *ctx, const char *name, int size, int is_str);
  int (*pgs_get)(void *ctx, const char *name, int index);
  void (*pgs_set)(void *ctx, const char *name, int index, double value);
  const char *(*pgs_get_str)(void *ctx, const char *name);
  void (*pgs_set_str)(void *ctx, const char *name, const char *value);
  const char *(*persist_get)(void *ctx, const char *name);
  /* event velocity, marks, event lists and group metadata */
  void (*change_velo)(void *ctx, int id, int vel);
  int (*get_event_ids)(void *ctx, int *out, int max);
  int (*event_status)(void *ctx, int id);
  int (*get_event_par_arr)(void *ctx, int id, int par, int index);
  void (*set_event_mark)(void *ctx, int id, int mask);
  void (*delete_event_mark)(void *ctx, int id, int mask);
  int (*get_event_mark)(void *ctx, int id, int mask);
  int (*get_purge_state)(void *ctx, int group);
  const char *(*group_name)(void *ctx, int group);
  int (*pgs_exists)(void *ctx, const char *name);
  /* folders for get_folder(); resolve_array fills a path (return 1) or extracts container bytes (return 2); load_ir
     loads an impulse response into an effect slot; set_note_controller sends a MIDI 2.0 per-note controller */
  const char *(*get_folder)(void *ctx, int which);
  int (*resolve_array)(void *ctx, int mode, int is_save, const char *name, char *path, int cap,
                       unsigned char **bytes, int *len);
  void (*set_note_controller)(void *ctx, int controller, int note, int value);
  int (*load_ir)(void *ctx, const char *name, int slot, int bus);
  /* normal-zone metadata and editing (user zones live in the VM's shared zone store) */
  int (*num_zones)(void *ctx);
  int (*zone_get_par)(void *ctx, int zone, int par);
  void (*zone_set_par)(void *ctx, int zone, int par, int value);
  const char *(*zone_sample)(void *ctx, int zone, int which);
  int (*find_zone)(void *ctx, const char *name);
  int (*zone_get_loop)(void *ctx, int zone, int loop, int par);
  void (*zone_set_loop)(void *ctx, int zone, int loop, int par, int value);
  int (*num_slices)(void *ctx, int zone);
  int (*zone_slice_length)(void *ctx, int zone, int slice);
  int (*zone_slice_loop)(void *ctx, int zone, int loop, int which);
  /* host tempo and transport state for timing variables, wait_ticks and tempo-synced effects */
  double (*tempo)(void *ctx);
  int (*signature_num)(void *ctx);
  int (*signature_den)(void *ctx);
  long (*bar_start_position)(void *ctx);
  /* script-generated MIDI events that reach the engine and the other script slots */
  void (*set_poly_at)(void *ctx, int note, int value);
  void (*send_rpn)(void *ctx, int is_nrpn, int address, int value);
  int (*current_slot)(void *ctx);   /* zero-based script slot of the running callback */
} KspHost;

/* compiler ---------------------------------------------------------------- */
KspProg *ksp_compile(const char *source, char *err, int errcap);
void ksp_prog_free(KspProg *p);
int ksp_prog_has_callback(const KspProg *p, const char *name);

/* runtime ----------------------------------------------------------------- */
KspState *ksp_state_new(KspProg *p, const KspHost *host);
KspState *ksp_state_new_shared(KspProg *p, const KspHost *host, KspState *share_with);
void ksp_state_free(KspState *st);
int ksp_state_apply_record(KspState *st, const char *text, int len);
void ksp_state_clear_state(KspState *st);          /* back to declared defaults, before a snapshot is applied */
void ksp_state_run_persist(KspState *st);
void ksp_state_pgs_changed(KspState *st);
void ksp_state_note(KspState *st, int on, int note, int vel, int event_id);
void ksp_state_controller(KspState *st, int cc, int value);
void ksp_state_poly_at(KspState *st, int note, int value);
void ksp_state_note_controller(KspState *st, int controller, int note, int value);
void ksp_state_share_shared(KspState *dst, KspState *src);   /* share MIDI object and user zones between script slots */
void ksp_state_rpn(KspState *st, int is_nrpn, int address, int value);
void ksp_state_listener(KspState *st, int signal, int value);
void ksp_state_async(KspState *st, int id, int status);
void ksp_state_tick(KspState *st, double now_us);   /* resume waits and run due listener timers */
int ksp_state_busy(const KspState *st);
/* timer interval configured via set_listener($NI_SIGNAL_TIMER_MS, n), microseconds; 0 when off */
double ksp_state_timer_ms(const KspState *st);
/* note/keyboard state for scripts */
void ksp_state_key_down(KspState *st, int key, int down);
void ksp_state_set_cc(KspState *st, int cc, int value);
void ksp_state_push_event(KspState *st, int note, int vel);
void ksp_state_pop_event(KspState *st);
void ksp_state_set_slot(KspState *st, int slot);        /* zero-based script slot for $CURRENT_SCRIPT_SLOT */
int ksp_state_controller_ignored(const KspState *st);    /* the last on controller callback called ignore_controller */
/* bind a MIDI-learned CC to the index-th UI widget of a kind (0-based, declaration order), and deliver CC input */
int ksp_state_bind_ui_cc(KspState *st, int kind, int index, int cc);
void ksp_state_ui_cc(KspState *st, int cc, int value);
/* inspect variables (tests and host integration) */
void ksp_state_set_midi_channel(KspState *st, int ch);
int ksp_state_get_int(const KspState *st, const char *name, int index, int *out);
int ksp_state_get_real(const KspState *st, const char *name, int index, double *out);
int ksp_state_set_int(KspState *st, const char *name, int index, int v);
int ksp_state_set_real(KspState *st, const char *name, int index, double v);

/* UI controls: declarations in a program, and runtime labels/menus/visibility/values in a state */
int ksp_prog_var_count(const KspProg *p);
int ksp_prog_var_info(const KspProg *p, int sym, const char **name, int *type, int *is_int,
                      int *ui_kind, double *lo, double *hi, double *step);
int ksp_prog_find_var(const KspProg *p, const char *name);
const char *ksp_state_ui_label(const KspState *st, int sym);
const char *ksp_state_ui_help(const KspState *st, int sym);
int ksp_state_ui_hide(const KspState *st, int sym);
int ksp_state_ui_item_count(const KspState *st, int sym);
int ksp_state_ui_item_at(const KspState *st, int sym, int index, const char **label, double *value,
                         int *visible);
double ksp_state_ui_value(const KspState *st, int sym);
int ksp_state_ui_set_value(KspState *st, int sym, double value, int fire);
const char *ksp_state_ui_title(const KspState *st);
int ksp_state_take_ui_dirty(KspState *st);

/* A script-driven font: one part per scripted NKI/K4 program (a multi .nkm contributes several), each preset's
   snapshot records, and the raw NKI zones as voice templates. Created by sfnki.c after its SFZ builder has made
   the font; sfsynth.c plays it through the host. */
typedef struct {
  char **recs; int *rec_slot; int nrec;   /* persistent records of this snapshot (rec_slot -1: any slot) */
  int scripted;
  int part;                               /* index into KspFont.parts, -1 when not scripted */
} KspPresetData;
#define KSP_MAX_SCRIPT_SLOTS 5
#define KSP_MAX_GROUP_CCVOL 16
typedef struct { uint8_t cc; float depth; int curve; } KspCcVol;
typedef struct { int par, group, slot, bus; double val; char *ir; } KspEpInit;
typedef struct { int start, end; uint32_t flags; } KspSlice;
typedef struct {
  int group, low_key, high_key, low_velo, high_velo, root_key;
  int fade_low_key, fade_high_key, fade_low_velo, fade_high_velo;
  int volume, pan, tune, bpm;
  int sample_start, sample_end, sample_mod_range;
  int slice_off, nslices;
  struct { int present, mode, start, length, count, xfade, alt; float tuning; } loops[8];
} KspZoneMeta;
typedef struct {
  int par[KSP_ZP_COUNT];
  int loop[8][KSP_LP_NPARAMS];
  char *sample_path;
  int status;
  uint32_t frames;
  int rate;
  float *pcm; int pcm_channels, pcm_version;
} KspUserZone;
int ksp_state_user_zones(KspState *st, KspUserZone **out);   /* shared user zones and their count */
typedef struct KspModName {
  char name[64];
  int group, target, is_lfo;
  float intensity;
} KspModName;
enum { KSP_GMOD_VOLUME = 1, KSP_GMOD_PITCH, KSP_GMOD_CUTOFF, KSP_GMOD_PAN, KSP_GMOD_INTENSITY,
       KSP_GMOD_ADSR_ATTACK, KSP_GMOD_ADSR_HOLD, KSP_GMOD_ADSR_DECAY, KSP_GMOD_ADSR_SUSTAIN, KSP_GMOD_ADSR_RELEASE };
typedef struct { int slot, kind, index, cc; } KspUiCc;   /* saved MIDI-learn CC for a script UI widget */
typedef struct KspPart {
  KspProg **progs; int nprogs;
  int ngroups;
  char **group_names;
  KspUiCc *ui_cc; int nui_cc;              /* MIDI-learned script controls */
  KspModName *mod_names; int nmod_names;   /* named NKI modulators for find_mod / engine parameter bridge */
  KspCcVol *group_ccvol;                /* ngroups * KSP_MAX_GROUP_CCVOL controller->volume modulators */
  uint8_t *group_nccvol;                /* ngroups */
  int ncc_curves; float (*cc_curves)[128];
  int nregions;
  SmpSfRegion *regions;                 /* template regions (stereo pairs are two regions) */
  int *region_group;                    /* NKI group of each template region */
  int *region_zone;                     /* NKI zone of each template region */
  int nzones;
  uint32_t *zone_frames;                /* sample frames of each NKI zone */
  int *zone_rate;                       /* original sample rate of each zone, 0 unknown */
  int *zone_ids;                        /* Kontakt zone id of each NKI zone */
  char **zone_names;                    /* zone names (old XML name attribute), NULL when unnamed */
  int *zone_map; int zone_map_n;        /* Kontakt zone id -> internal zone index */
  KspZoneMeta *zone_meta;               /* nzones base zone parameters, slices and loops */
  KspSlice *slices; int nslices;
  KspEpInit *init_eps; int ninit_eps;   /* saved engine FX/state restored before scripts run */
} KspPart;
typedef struct KspFont {
  KspPart *parts; int nparts;
  int npresets;
  KspPresetData *presets;
  char *patch_dir;                      /* folder of the patch (.nki), slash separated, trailing slash */
  char *library_dir;                    /* library root (above Instruments), slash separated, trailing slash */
  char *rc_dir;                         /* folder containing the resource container, or NULL */
  char *rc_file;                        /* resource container monolith path, or NULL */
} KspFont;
SMP_API void ksp_font_free(KspFont *kf);
int ksp_font_apply_preset(KspFont *kf, int preset, int slot, KspState *st);
int ksp_font_is_scripted(const KspFont *kf, int preset);
const KspPart *ksp_font_preset_part(const KspFont *kf, int preset);
int ksp_const_defined(const char *name);   /* a built-in KSP constant name the VM understands */

/* test hooks (used by the test suite) */
SMP_API void *smp_ksp_compile(const char *source, char *err, int cap);
SMP_API void smp_ksp_free(void *prog);
SMP_API void *smp_ksp_state_new(void *prog);
SMP_API void *smp_ksp_state_new_host(void *prog, void *host);
SMP_API void smp_ksp_state_free(void *state);
SMP_API int smp_ksp_info(void *prog, int what); /* 0 vars, 1 funcs, 2 code, 3 ignored calls, 4 note cb, 5 persist cb */
SMP_API int smp_ksp_get_int(void *state, const char *name, int index);
SMP_API double smp_ksp_get_real(void *state, const char *name, int index);
SMP_API void smp_ksp_set_int(void *state, const char *name, int index, int v);
SMP_API void smp_ksp_set_real(void *state, const char *name, int index, double v);
SMP_API int smp_ksp_apply_record(void *state, const char *record);
SMP_API void smp_ksp_note(void *state, int on, int key, int vel);
SMP_API void smp_ksp_controller(void *state, int cc, int val);
SMP_API void smp_ksp_tick(void *state, double now_us);
SMP_API void smp_ksp_persist(void *state);

#ifdef __cplusplus
}
#endif
#endif
