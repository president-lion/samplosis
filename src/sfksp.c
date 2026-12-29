/* sfksp.c: a small KSP (Kontakt Script Processor) interpreter used for script-driven NKI instruments and snapshots.
   The script source in an NKI is real KSP text. This parses the declarations, functions and callbacks, compiles
   statements to a tiny jump/instruction list, and runs callbacks with the script's persistent variables restored
   from the snapshot. Engine calls go through a KspHost. UI-only calls become harmless stubs, and calls this build
   doesn't know are counted as ignored rather than turning into silence. */
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sfksp.h"

#define KSP_MAX_ARGS 12
#define KSP_MAX_FRAMES 64
#define KSP_MAX_TASKS 32

typedef struct { uint8_t *d; size_t n, cap; } Buf;

static int buf_need(Buf *b, size_t add) {
  if (b->n + add <= b->cap) return 1;
  size_t nc = b->cap ? b->cap : 256;
  while (nc < b->n + add) nc *= 2;
  uint8_t *nd = realloc(b->d, nc);
  if (!nd) return 0;
  b->d = nd; b->cap = nc; return 1;
}
static int buf_add(Buf *b, const void *p, size_t n) {
  if (!buf_need(b, n + 1)) return 0;
  memcpy(b->d + b->n, p, n); b->n += n; b->d[b->n] = 0; return 1;
}
static int buf_ch(Buf *b, char c) { return buf_add(b, &c, 1); }
static int buf_str(Buf *b, const char *s) { return buf_add(b, s, strlen(s)); }

/* arena for AST/expressions/instructions, freed with the program */
typedef struct ArenaBlk { struct ArenaBlk *next; size_t used, cap; uint8_t data[1]; } ArenaBlk;
typedef struct { ArenaBlk *head; } Arena;
static void *arena_alloc(Arena *a, size_t n) {
  n = (n + 7) & ~(size_t)7;
  ArenaBlk *b = a->head;
  if (!b || b->used + n > b->cap) {
    size_t cap = 64 * 1024; if (n > cap) cap = n;
    b = malloc(sizeof *b + cap);
    if (!b) return NULL;
    b->next = a->head; b->used = 0; b->cap = cap; a->head = b;
  }
  void *p = b->data + b->used; b->used += n; memset(p, 0, n); return p;
}
static void arena_free(Arena *a) { while (a->head) { ArenaBlk *n = a->head->next; free(a->head); a->head = n; } }

enum {
  V_INT, V_IARR, V_REAL, V_RARR, V_STR, V_SARR
};

typedef struct {
  char *name;      /* with sigil */
  char sig;
  int type, size;
  int base;        /* offset in its kind's array: ints (V_INT/V_IARR), reals (V_REAL/V_RARR), strings */
  int is_const, is_ui;
  int ui_kind;     /* KSP_UI_* for a declared UI control */
  double ui_lo, ui_hi, ui_step; int ui_range;
  char *ui_args;   /* text inside a ui_slider/ui_knob declaration's parentheses, evaluated later */
  char *size_expr, *init_expr;
  int has_const; double const_val;
  int *def_ints; double *def_reals; char *def_str;
} Var;

enum {
  EX_INT, EX_REAL, EX_STR, EX_VAR, EX_EXT, EX_BIN, EX_UN, EX_CALL, EX_IDENT
};

/* binary/unary operators */
enum {
  OP_ADD = 1, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
  OP_AND, OP_OR, OP_CONCAT, OP_NEG, OP_NOT, OP_POS, OP_IDIV, OP_BAND, OP_BOR, OP_BNOT
};

/* builtin function ids; BI_UNKNOWN is a no-op returning 0 (counted as ignored) */
enum {
  BI_UNKNOWN = 0,
  BI_GET_UI_ID, BI_INC, BI_DEC, BI_ABS, BI_FLOOR, BI_CEIL, BI_ROUND, BI_POW, BI_SQRT, BI_SIN, BI_COS,
  BI_LOG, BI_INT_TO_REAL, BI_REAL_TO_INT, BI_RANDOM, BI_IN_RANGE, BI_SEARCH, BI_NUM_ELEMENTS, BI_SORT,
  BI_PLAY_NOTE, BI_NOTE_OFF, BI_IGNORE_EVENT, BI_CHANGE_TUNE, BI_CHANGE_NOTE, BI_CHANGE_VOL, BI_CHANGE_PAN,
  BI_FADE_IN, BI_FADE_OUT, BI_ALLOW_GROUP, BI_DISALLOW_GROUP, BI_PURGE_GROUP, BI_SET_EVENT_PAR,
  BI_SET_EVENT_PAR_ARR, BI_GET_EVENT_PAR, BI_SET_ENGINE_PAR, BI_GET_ENGINE_PAR, BI_FIND_MOD,
  BI_GET_SAMPLE_LENGTH, BI_ZONE_SLICE_START, BI_GET_CC, BI_SET_CONTROLLER, BI_SET_KEY_PRESSED,
  BI_SET_KEY_COLOR, BI_GET_CONTROL_PAR, BI_GET_CONTROL_PAR_ARR, BI_SET_CONTROL_PAR, BI_SET_CONTROL_PAR_ARR,
  BI_SET_CONTROL_PAR_STR, BI_SET_CONTROL_PAR_STR_ARR, BI_SET_UI_WF_PROPERTY, BI_SET_TABLE_STEPS_SHOWN,
  BI_SET_TEXT, BI_ADD_MENU_ITEM, BI_SET_MENU_ITEM_VISIBILITY, BI_SET_MENU_ITEM_STR, BI_MOVE_CONTROL_PX,
  BI_SET_LISTENER, BI_CHANGE_LISTENER_PAR, BI_MAKE_PERSISTENT, BI_READ_PERSISTENT_VAR, BI_MESSAGE,
  BI_SET_SCRIPT_TITLE, BI_SET_UI_HEIGHT_PX, BI_SET_UI_WIDTH_PX, BI_SET_SKIN_OFFSET, BI_SET_KEY_PRESSED_SUPPORT,
  BI_MAKE_PERFVIEW, BI_ATTACH_ZONE, BI_LOAD_IR_SAMPLE, BI_LOAD_ARRAY, BI_LOAD_ARRAY_STR, BI_SAVE_ARRAY,
  BI_SAVE_ARRAY_STR, BI_WAIT_ASYNC, BI_GET_FOLDER, BI_MS_TO_TICKS, BI_TICKS_TO_MS, BI_MF_INSERT_EVENT,
  BI_MF_RESET, BI_MF_SET_BUFFER_SIZE, BI_MF_SET_EXPORT_AREA, BI_SET_CONTROLLER_SEQ, BI_SET_TEXT_ARRAY,
  BI_GET_FONT_ID, BI_CURVE_GUI, BI_NUM_SLICES_ZONE, BI_GET_ENGINE_PAR_DISP,
  BI_FIND_GROUP, BI_PGS_CREATE_KEY, BI_PGS_GET_KEY_VAL, BI_PGS_SET_KEY_VAL,
  BI_PGS_CREATE_STR_KEY, BI_PGS_GET_STR_KEY_VAL, BI_PGS_SET_STR_KEY_VAL,
  BI_SET_CONTROL_HELP, BI_HIDE_PART, BI_SET_KNOB_LABEL, BI_SET_KNOB_DEFVAL, BI_SET_KNOB_UNIT,
  BI_MOVE_CONTROL, BI_SHOW_LIBRARY_TAB,
  BI_INT, BI_REAL, BI_MSB, BI_LSB, BI_SH_LEFT, BI_SH_RIGHT, BI_ARRAY_EQUAL,
  BI_CHANGE_VELO, BI_EVENT_STATUS, BI_GET_EVENT_IDS, BI_GET_EVENT_PAR_ARR,
  BI_BY_MARKS, BI_SET_EVENT_MARK, BI_DELETE_EVENT_MARK, BI_GET_EVENT_MARK,
  BI_STOP_WAIT, BI_GET_PURGE_STATE, BI_GROUP_NAME, BI_GET_GROUP_IDX, BI_PGS_KEY_EXISTS,
  BI_GET_MOD_IDX, BI_GET_TARGET_IDX, BI_SET_MENU_ITEM_VALUE, BI_GET_MENU_ITEM_STR,
  BI_GET_ENGINE_PAR_DISP_EXT, BI_SET_UI_HEIGHT, BI_SET_CONDITION, BI_ADD_TEXT_LINE,
  BI_SET_KEY_TYPE, BI_ATTACH_LEVEL_METER, BI_LOAD_PERFORMANCE_VIEW, BI_SET_SNAPSHOT_TYPE,
  BI_RESET_RLS_TRIG, BI_GET_CONTROL_PAR_STR_ARR,
  BI_GET_UI_WF_PROPERTY, BI_GET_KEY_COLOR, BI_GET_KEY_TYPE, BI_SET_NOTE_CONTROLLER,
  BI_OUTPUT_CHANNEL_NAME
};

typedef struct Expr Expr;
typedef struct { int bi; Expr *args[KSP_MAX_ARGS]; int nargs; int sym; } Call;
struct Expr {
  uint8_t kind, op, is_real;
  union {
    int i; double r;
    struct { char *s; } str;
    struct { int sym; Expr *idx; } var;
    struct { char *name; Expr *idx; } ext;
    struct { Expr *a, *b; } bin;
    struct { Expr *a; } un;
    Call call;
  } u;
};

typedef struct LV { int sym; Expr *idx; } LV;

enum { ST_ASSIGN, ST_EXPR, ST_IF, ST_WHILE, ST_SELECT, ST_CALL, ST_WAIT, ST_EXIT, ST_CONTINUE };
typedef struct CasePart { Expr *lo, *hi; struct Stmt *body; struct CasePart *next; } CasePart;
typedef struct Stmt {
  int kind;
  LV lv; Expr *e;              /* ST_ASSIGN, ST_EXPR, ST_IF, ST_WHILE, ST_WAIT */
  struct Stmt *body, *alt;     /* ST_IF, ST_WHILE */
  int fn;                      /* ST_CALL */
  CasePart *cases; Expr *sel;  /* ST_SELECT */
  struct Stmt *next;
} Stmt;

enum { I_ASSIGN, I_EVAL, I_JMP, I_JZ, I_CALL, I_RET, I_WAIT, I_EXIT };
typedef struct { uint8_t op; int a, fn; Expr *e, *idx; } Ins;

typedef struct {
  char *name;
  int entry, end;
  int is_callback, cb_kind, cb_arg_sym;
} Func;

typedef struct KspProg {
  Var *vars; int nvars, capvars;
  int nint, nreal, nstr;          /* slots in the value arrays */
  int *def_int; double *def_real; char **def_str;
  Func *funcs; int nfuncs, capfuncs;
  int cb_init, cb_note, cb_release, cb_ctrl, cb_listener, cb_persist, cb_async, cb_timer, cb_pgs;
  int cb_poly, cb_rpn, cb_nrpn, cb_note_ctrl;
  int *cb_ui;                     /* per variable: code entry of on ui_control($var), or -1 */
  Ins *code; int ncode, ccode;
  int timer_ms_us, timer_beat_ticks;
  int rng;
  int ignored_calls;
  int loop_top[32], loop_depth;
  int cb_ui_all, cb_ui_update;
  char err[256];
  /* source line pointers during compilation */
  char **lines; int nlines, caplines, line_cap;
  int *line_no;
  /* parser context */
  int *cur_pc; int cur_fn;
  Arena ast; Arena code_arena; /* code_arena for Expr/Call args */
  int compiling;
} KspProg;

typedef struct Task {
  int active;
  int pc;
  int sp;
  struct { int ret_pc; } fr[KSP_MAX_FRAMES];
  double wake_us;
  int event_note, event_vel, event_id;
  int cc, cc_val;
  int signal, async_id, async_status;
  int is_timer;
  int cc_num;
  int poly_note, rpn_kind, rpn_addr, rpn_val;
  int nc_num, nc_note, nc_val;
  int callback_id, control_idx;
} Task;

typedef struct {
  char *label, *help;
  int hide;
  double def; int has_def;
  char **item_label; double *item_value; uint8_t *item_vis;
  int nitems, capitems;
} KspUiCtl;

typedef struct { int sym, prop, idx; double val; } KspWfProp;
#define KSP_MAX_WF_PROPS 64

struct KspState {
  KspProg *p;
  KspHost host;
  int *iv; double *rv; char **sv;
  KspUiCtl *ui;                   /* dynamic UI metadata per variable (p->nvars) */
  char *ui_title;
  int ui_dirty;
  uint8_t keydown[128];
  uint8_t cc[128];
  uint8_t poly[128];
  int note_held;
  double now_us;
  Task tasks[KSP_MAX_TASKS];
  double next_ms_timer, next_beat_timer;
  int timer_ms_set, timer_beat_set;
  int note_counter;
  int transport_running;
  long song_pos;
  int in_callback;
  int event_note, event_vel, event_id;
  int ev_signal, ev_cc_num, ev_async_id, ev_async_status;
  int ev_poly_num, ev_rpn_addr, ev_rpn_value, ev_nrpn_addr, ev_nrpn_value;
  int ev_nc_num, ev_nc_note, ev_nc_val;
  int timer_ms_us, timer_beat_ticks;
  Task *cur_task;
  int next_callback_id;
  int cur_control_idx;
  int pending_control_idx;
  int async_seq;
  int key_color[128], key_type[128];
  int *wf_zone, *wf_flags;            /* per variable: attached zone and waveform flags */
  KspWfProp wf[KSP_MAX_WF_PROPS]; int nwf;
  int sync_async;                      /* on init: load/save results are available synchronously */
  int pend_id[32], pend_status[32], npend;   /* async completions waiting for the next tick / wait_async */
};

/* ---------------- utility ---------------- */
static int grow(void **p, int *cap, int need, size_t each) {
  if (need <= *cap) return 1;
  int c = *cap ? *cap : 64;
  while (c < need) c *= 2;
  void *q = realloc(*p, (size_t)c * each);
  if (!q) return 0;
  *p = q; *cap = c; return 1;
}
static char *dupstr(const char *s) {
  if (!s) s = "";
  size_t n = strlen(s) + 1; char *p = malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}
static char *dupn(const char *s, size_t n) {
  char *p = malloc(n + 1);
  if (p) { memcpy(p, s, n); p[n] = 0; }
  return p;
}

/* ---------------- external constants and variables ---------------- */
typedef struct { const char *name; int val; } NamedConst;
static const NamedConst g_consts[] = {
  {"$ENGINE_PAR_VOLUME", KSP_EP_VOLUME}, {"$ENGINE_PAR_PAN", KSP_EP_PAN},
  {"$ENGINE_PAR_STEREO_PAN", KSP_EP_STEREO_PAN}, {"$ENGINE_PAR_TUNE", KSP_EP_TUNE},
  {"$ENGINE_PAR_CUTOFF", KSP_EP_CUTOFF}, {"$ENGINE_PAR_RESONANCE", KSP_EP_RESONANCE},
  {"$ENGINE_PAR_ATTACK", KSP_EP_ATTACK}, {"$ENGINE_PAR_HOLD", KSP_EP_HOLD},
  {"$ENGINE_PAR_DECAY", KSP_EP_DECAY}, {"$ENGINE_PAR_SUSTAIN", KSP_EP_SUSTAIN},
  {"$ENGINE_PAR_RELEASE", KSP_EP_RELEASE},
  {"$ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN", KSP_EP_SEND_OUTPUT_GAIN},
  {"$ENGINE_PAR_SEND_EFFECT_DRY_LEVEL", KSP_EP_SEND_DRY_LEVEL},
  {"$ENGINE_PAR_SEND_EFFECT_BYPASS", KSP_EP_SEND_BYPASS},
  {"$ENGINE_PAR_EFFECT_BYPASS", KSP_EP_EFFECT_BYPASS},
  {"$ENGINE_PAR_MOD_TARGET_INTENSITY", KSP_EP_MOD_INTENSITY},
  {"$MOD_TARGET_INVERT_SOURCE", KSP_EP_MOD_INVERT},
  {"$ENGINE_PAR_INTMOD_BYPASS", KSP_EP_MOD_BYPASS},
  {"$ENGINE_PAR_INTMOD_FREQUENCY", KSP_EP_MOD_FREQUENCY},
  {"$ENGINE_PAR_INTMOD_FREQUENCY_UNIT", KSP_EP_MOD_FREQ_UNIT},
  {"$ENGINE_PAR_EFFECT_TYPE", KSP_EP_EFFECT_TYPE}, {"$ENGINE_PAR_EFFECT_SUBTYPE", KSP_EP_EFFECT_SUBTYPE},
  {"$ENGINE_PAR_SEND_EFFECT_TYPE", KSP_EP_SEND_TYPE}, {"$ENGINE_PAR_STEREO", KSP_EP_STEREO},
  {"$ENGINE_PAR_INSERT_EFFECT_OUTPUT_GAIN", KSP_EP_INSERT_OUTPUT_GAIN},
  {"$ENGINE_PAR_SENDLEVEL_0", KSP_EP_SENDLEVEL0},
  {"$ENGINE_PAR_SENDLEVEL_1", KSP_EP_SENDLEVEL0 + 1}, {"$ENGINE_PAR_SENDLEVEL_2", KSP_EP_SENDLEVEL0 + 2},
  {"$ENGINE_PAR_SENDLEVEL_3", KSP_EP_SENDLEVEL0 + 3}, {"$ENGINE_PAR_SENDLEVEL_4", KSP_EP_SENDLEVEL0 + 4},
  {"$ENGINE_PAR_SENDLEVEL_5", KSP_EP_SENDLEVEL0 + 5}, {"$ENGINE_PAR_SENDLEVEL_6", KSP_EP_SENDLEVEL0 + 6},
  {"$ENGINE_PAR_SENDLEVEL_7", KSP_EP_SENDLEVEL0 + 7},
  {"$ENGINE_PAR_RDL_TYPE", KSP_EP_RDL_TYPE}, {"$ENGINE_PAR_RDL_TIME", KSP_EP_RDL_TIME},
  {"$ENGINE_PAR_RDL_TIME_UNIT", KSP_EP_RDL_TIME_UNIT}, {"$ENGINE_PAR_RDL_FEEDBACK", KSP_EP_RDL_FEEDBACK},
  {"$ENGINE_PAR_RDL_LOWCUT", KSP_EP_RDL_LOWCUT}, {"$ENGINE_PAR_RDL_HIGHCUT", KSP_EP_RDL_HIGHCUT},
  {"$ENGINE_PAR_RDL_PINGPONG", KSP_EP_RDL_PINGPONG}, {"$ENGINE_PAR_RDL_STEREO", KSP_EP_RDL_STEREO},
  {"$ENGINE_PAR_RDL_DEPTH", KSP_EP_RDL_DEPTH}, {"$ENGINE_PAR_RDL_RATE", KSP_EP_RDL_RATE},
  {"$ENGINE_PAR_RDL_SATURATION", KSP_EP_RDL_SATURATION},
  {"$ENGINE_PAR_RDL_MODULATION", KSP_EP_RDL_MODULATION}, {"$ENGINE_PAR_RDL_PAN", KSP_EP_RDL_PAN},
  {"$ENGINE_PAR_RDL_WIDTH", KSP_EP_RDL_WIDTH}, {"$ENGINE_PAR_RDL_LR_OFFSET", KSP_EP_RDL_LR_OFFSET},
  {"$ENGINE_PAR_RDL_FEEL", KSP_EP_RDL_FEEL}, {"$ENGINE_PAR_RDL_ACCENT", KSP_EP_RDL_ACCENT},
  {"$ENGINE_PAR_RDL_TAPEAGE", KSP_EP_RDL_TAPEAGE}, {"$ENGINE_PAR_RDL_BBDTYPE", KSP_EP_RDL_BBDTYPE},
  {"$ENGINE_PAR_RDL_FLUTTER", KSP_EP_RDL_FLUTTER}, {"$ENGINE_PAR_RDL_NOISE", KSP_EP_RDL_NOISE},
  {"$ENGINE_PAR_RDL_DENSE", KSP_EP_RDL_DENSE}, {"$ENGINE_PAR_RDL_QUALITY", KSP_EP_RDL_QUALITY},
  {"$ENGINE_PAR_RDL_PINGPONG_FLIP", KSP_EP_RDL_PINGPONG_FLIP},
  {"$ENGINE_PAR_IRC_PREDELAY", KSP_EP_IRC_PREDELAY}, {"$ENGINE_PAR_IRC_LENGTH_RATIO_ER", KSP_EP_IRC_LEN_ER},
  {"$ENGINE_PAR_IRC_FREQ_LOWPASS_ER", KSP_EP_IRC_LP_ER}, {"$ENGINE_PAR_IRC_FREQ_HIGHPASS_ER", KSP_EP_IRC_HP_ER},
  {"$ENGINE_PAR_IRC_LENGTH_RATIO_LR", KSP_EP_IRC_LEN_LR}, {"$ENGINE_PAR_IRC_FREQ_LOWPASS_LR", KSP_EP_IRC_LP_LR},
  {"$ENGINE_PAR_IRC_FREQ_HIGHPASS_LR", KSP_EP_IRC_HP_LR},
  {"$ENGINE_PAR_RV2_TIME", KSP_EP_RV2_TIME}, {"$ENGINE_PAR_RV2_SIZE", KSP_EP_RV2_SIZE},
  {"$ENGINE_PAR_RV2_DAMPING", KSP_EP_RV2_DAMPING}, {"$ENGINE_PAR_RV2_PREDELAY", KSP_EP_RV2_PREDELAY},
  {"$ENGINE_PAR_RV2_HIGHCUT", KSP_EP_RV2_HIGHCUT}, {"$ENGINE_PAR_RV2_LOWSHELF", KSP_EP_RV2_LOWSHELF},
  {"$ENGINE_PAR_RV2_STEREO", KSP_EP_RV2_STEREO},
  {"$ENGINE_PAR_RV_PREDELAY", KSP_EP_RV2_PREDELAY}, {"$ENGINE_PAR_RV_SIZE", KSP_EP_RV2_SIZE},
  {"$ENGINE_PAR_RV_DAMPING", KSP_EP_RV2_DAMPING}, {"$ENGINE_PAR_RV_HIGHCUT", KSP_EP_RV2_HIGHCUT},
  {"$ENGINE_PAR_RV_LOWSHELF", KSP_EP_RV2_LOWSHELF},
  {"$ENGINE_PAR_DL_TIME", KSP_EP_DL_TIME}, {"$ENGINE_PAR_DL_TIME_UNIT", KSP_EP_DL_TIME_UNIT},
  {"$ENGINE_PAR_DL_DAMPING", KSP_EP_DL_DAMPING}, {"$ENGINE_PAR_DL_PAN", KSP_EP_DL_PAN},
  {"$ENGINE_PAR_DL_FEEDBACK", KSP_EP_DL_FEEDBACK},
  {"$ENGINE_PAR_CH_DEPTH", KSP_EP_CH_DEPTH}, {"$ENGINE_PAR_CH_SPEED", KSP_EP_CH_SPEED},
  {"$ENGINE_PAR_CH_PHASE", KSP_EP_CH_PHASE}, {"$ENGINE_PAR_CH_SPEED_UNIT", KSP_EP_CH_SPEED_UNIT},
  {"$ENGINE_PAR_GAIN1", KSP_EP_GAIN1}, {"$ENGINE_PAR_GAIN2", KSP_EP_GAIN2},
  {"$ENGINE_PAR_GAIN3", KSP_EP_GAIN3}, {"$ENGINE_PAR_FREQ1", KSP_EP_FREQ1},
  {"$ENGINE_PAR_BW1", KSP_EP_BW1}, {"$ENGINE_PAR_FREQ2", KSP_EP_FREQ2}, {"$ENGINE_PAR_BW2", KSP_EP_BW2},
  {"$ENGINE_PAR_FREQ3", KSP_EP_FREQ3}, {"$ENGINE_PAR_BW3", KSP_EP_BW3},
  {"$ENGINE_PAR_SEQ_LF_GAIN", KSP_EP_SEQ_LF_GAIN}, {"$ENGINE_PAR_SEQ_HF_GAIN", KSP_EP_SEQ_HF_GAIN},
  {"$ENGINE_PAR_SEQ_LF_FREQ", KSP_EP_SEQ_LF_FREQ}, {"$ENGINE_PAR_SEQ_HF_FREQ", KSP_EP_SEQ_HF_FREQ},
  {"$ENGINE_PAR_TP_GAIN", KSP_EP_TP_GAIN}, {"$ENGINE_PAR_TP_WARMTH", KSP_EP_TP_WARMTH},
  {"$ENGINE_PAR_TP_QUALITY", KSP_EP_TP_QUALITY}, {"$ENGINE_PAR_TP_HF_ROLLOFF", KSP_EP_TP_HF},
  {"$ENGINE_PAR_LIM_IN_GAIN", KSP_EP_LIM_IN_GAIN}, {"$ENGINE_PAR_LIM_RELEASE", KSP_EP_LIM_RELEASE},
  {"$ENGINE_PAR_THRESHOLD", KSP_EP_COMP_THRESHOLD}, {"$ENGINE_PAR_RATIO", KSP_EP_COMP_RATIO},
  {"$ENGINE_PAR_COMP_ATTACK", KSP_EP_COMP_ATTACK}, {"$ENGINE_PAR_COMP_DECAY", KSP_EP_COMP_RELEASE},
  {"$ENGINE_PAR_COMP_LINK", KSP_EP_COMP_LINK}, {"$ENGINE_PAR_COMP_TYPE", KSP_EP_COMP_TYPE},
  {"$ENGINE_PAR_SCOMP_THRESHOLD", KSP_EP_COMP_THRESHOLD}, {"$ENGINE_PAR_SCOMP_RATIO", KSP_EP_COMP_RATIO},
  {"$ENGINE_PAR_SCOMP_ATTACK", KSP_EP_COMP_ATTACK}, {"$ENGINE_PAR_SCOMP_RELEASE", KSP_EP_COMP_RELEASE},
  {"$ENGINE_PAR_SCOMP_MAKEUP", KSP_EP_COMP_MAKEUP}, {"$ENGINE_PAR_SCOMP_MIX", KSP_EP_COMP_MIX},
  {"$ENGINE_PAR_SCOMP_LINK", KSP_EP_COMP_LINK},
  {"$ENGINE_PAR_FCOMP_INPUT", KSP_EP_COMP_THRESHOLD}, {"$ENGINE_PAR_FCOMP_RATIO", KSP_EP_COMP_RATIO},
  {"$ENGINE_PAR_FCOMP_ATTACK", KSP_EP_COMP_ATTACK}, {"$ENGINE_PAR_FCOMP_RELEASE", KSP_EP_COMP_RELEASE},
  {"$ENGINE_PAR_FCOMP_MAKEUP", KSP_EP_COMP_MAKEUP}, {"$ENGINE_PAR_FCOMP_MIX", KSP_EP_COMP_MIX},
  {"$ENGINE_PAR_FCOMP_LINK", KSP_EP_COMP_LINK}, {"$ENGINE_PAR_FCOMP_HQ_MODE", KSP_EP_COMP_HQ},
  {"$ENGINE_PAR_TRANSLIM_THRESHOLD", KSP_EP_LIM_THRESHOLD},
  {"$ENGINE_PAR_PSYDL_FEEDBACK", KSP_EP_RDL_FEEDBACK}, {"$ENGINE_PAR_PSYDL_TIME", KSP_EP_RDL_TIME},
  {"$ENGINE_PAR_PSYDL_TIME_UNIT", KSP_EP_RDL_TIME_UNIT},
  {"$ENGINE_PAR_CH_MIX", KSP_EP_CH_MIX}, {"$ENGINE_PAR_CH_VOICES", KSP_EP_CH_VOICES},
  {"$ENGINE_PAR_CH_FEEDBACK", KSP_EP_CH_FEEDBACK}, {"$ENGINE_PAR_CH_DELAY", KSP_EP_CH_DELAY},
  {"$ENGINE_PAR_CH_WIDTH", KSP_EP_CH_WIDTH}, {"$ENGINE_PAR_CH_MODE", KSP_EP_CH_MODE},
  {"$ENGINE_PAR_CH_SCATTER", KSP_EP_CH_SCATTER}, {"$ENGINE_PAR_CH_INVERT", KSP_EP_CH_INVERT},
  {"$ENGINE_PAR_PH_MIX", KSP_EP_PH_MIX}, {"$ENGINE_PAR_PH_CENTER", KSP_EP_PH_CENTER},
  {"$ENGINE_PAR_PH_NOTCHES", KSP_EP_PH_NOTCHES}, {"$ENGINE_PAR_PH_SPREAD", KSP_EP_PH_SPREAD},
  {"$ENGINE_PAR_FL_MIX", KSP_EP_FL_MIX}, {"$ENGINE_PAR_FL_DAMPING", KSP_EP_FL_DAMPING},
  {"$ENGINE_PAR_CHORAL_AMOUNT", KSP_EP_CH_DEPTH}, {"$ENGINE_PAR_CHORAL_RATE", KSP_EP_CH_SPEED},
  {"$ENGINE_PAR_CHORAL_FEEDBACK", KSP_EP_CH_FEEDBACK}, {"$ENGINE_PAR_CHORAL_MIX", KSP_EP_CH_MIX},
  {"$ENGINE_PAR_CHORAL_DELAY", KSP_EP_CH_DELAY}, {"$ENGINE_PAR_CHORAL_WIDTH", KSP_EP_CH_WIDTH},
  {"$ENGINE_PAR_CHORAL_MODE", KSP_EP_CH_MODE}, {"$ENGINE_PAR_CHORAL_VOICES", KSP_EP_CH_VOICES},
  {"$ENGINE_PAR_CHORAL_SCATTER", KSP_EP_CH_SCATTER}, {"$ENGINE_PAR_CHORAL_INVERT_PHASE", KSP_EP_CH_INVERT},
  {"$ENGINE_PAR_PHASIS_AMOUNT", KSP_EP_PH_DEPTH}, {"$ENGINE_PAR_PHASIS_RATE", KSP_EP_PH_SPEED},
  {"$ENGINE_PAR_PHASIS_RATE_UNIT", KSP_EP_PH_SPEED_UNIT},
  {"$ENGINE_PAR_PHASIS_FEEDBACK", KSP_EP_PH_FEEDBACK}, {"$ENGINE_PAR_PHASIS_MIX", KSP_EP_PH_MIX},
  {"$ENGINE_PAR_PHASIS_CENTER", KSP_EP_PH_CENTER}, {"$ENGINE_PAR_PHASIS_NOTCHES", KSP_EP_PH_NOTCHES},
  {"$ENGINE_PAR_PHASIS_SPREAD", KSP_EP_PH_SPREAD},
  {"$ENGINE_PAR_FLAIR_AMOUNT", KSP_EP_FL_DEPTH}, {"$ENGINE_PAR_FLAIR_RATE", KSP_EP_FL_SPEED},
  {"$ENGINE_PAR_FLAIR_RATE_UNIT", KSP_EP_FL_SPEED_UNIT}, {"$ENGINE_PAR_FLAIR_FEEDBACK", KSP_EP_FL_FEEDBACK},
  {"$ENGINE_PAR_FLAIR_DAMPING", KSP_EP_FL_DAMPING}, {"$ENGINE_PAR_FLAIR_MIX", KSP_EP_FL_MIX},
  {"$ENGINE_PAR_FILTER_GAIN", KSP_EP_FILTER_GAIN}, {"$ENGINE_PAR_GN_GAIN", KSP_EP_GN_GAIN},
  {"$ENGINE_PAR_FL_DEPTH", KSP_EP_FL_DEPTH}, {"$ENGINE_PAR_FL_SPEED", KSP_EP_FL_SPEED},
  {"$ENGINE_PAR_FL_SPEED_UNIT", KSP_EP_FL_SPEED_UNIT}, {"$ENGINE_PAR_FL_PHASE", KSP_EP_FL_PHASE},
  {"$ENGINE_PAR_FL_FEEDBACK", KSP_EP_FL_FEEDBACK}, {"$ENGINE_PAR_FL_COLOR", KSP_EP_FL_COLOR},
  {"$ENGINE_PAR_PH_DEPTH", KSP_EP_PH_DEPTH}, {"$ENGINE_PAR_PH_SPEED", KSP_EP_PH_SPEED},
  {"$ENGINE_PAR_PH_SPEED_UNIT", KSP_EP_PH_SPEED_UNIT}, {"$ENGINE_PAR_PH_PHASE", KSP_EP_PH_PHASE},
  {"$ENGINE_PAR_PH_FEEDBACK", KSP_EP_PH_FEEDBACK},
  {"$ENGINE_PAR_RV_COLOUR", KSP_EP_RV_COLOUR}, {"$ENGINE_PAR_RV_STEREO", KSP_EP_RV_STEREO},
  {"$ENGINE_PAR_RV2_TYPE", KSP_EP_RV2_TYPE}, {"$ENGINE_PAR_RV2_MOD", KSP_EP_RV2_MOD},
  {"$ENGINE_PAR_RV2_DIFF", KSP_EP_RV2_DIFF},
  {"$ENGINE_PAR_IRC_ER_LR_BOUNDARY", KSP_EP_IRC_ER_LR_BOUNDARY},
  {"$ENGINE_PAR_IRC_AUTO_GAIN", KSP_EP_IRC_AUTO_GAIN},
  {"$ENGINE_PAR_IRC_REVERSE", KSP_EP_IRC_REVERSE},
  {"$ENGINE_PAR_OUTPUT_CHANNEL", KSP_EP_OUTPUT_CHANNEL},
  {"$ENGINE_PAR_PHASE_INVERT", KSP_EP_PHASE_INVERT}, {"$ENGINE_PAR_LR_SWAP", KSP_EP_LR_SWAP},
  {"$NI_NOT_FOUND", -1}, {"$ALL_EVENTS", -1},
  {"$EVENT_STATUS_INACTIVE", 0}, {"$EVENT_STATUS_NOTE_QUEUE", 1},
  {"$EVENT_STATUS_MIDI_QUEUE", 2},
  {"$EVENT_PAR_0", 0}, {"$EVENT_PAR_1", 1},
  {"$EVENT_PAR_2", 2}, {"$EVENT_PAR_3", 3},
  {"$EVENT_PAR_NOTE", KSP_EVP_NOTE}, {"$EVENT_PAR_VELOCITY", KSP_EVP_VELOCITY},
  {"$EVENT_PAR_REL_VELOCITY", KSP_EVP_REL_VELOCITY},
  {"$EVENT_PAR_MIDI_CHANNEL", KSP_EVP_MIDI_CHANNEL}, {"$EVENT_PAR_ZONE_ID", KSP_EVP_ZONE_ID},
  {"$EVENT_PAR_CUSTOM", KSP_EVP_CUSTOM}, {"$EVENT_PAR_OUTPUT_TYPE", KSP_EVP_OUTPUT_TYPE},
  {"$EVENT_PAR_OUTPUT_INDEX", KSP_EVP_OUTPUT_INDEX},
  {"$MARK_1", 1}, {"$MARK_2", 2}, {"$MARK_3", 4}, {"$MARK_4", 8}, {"$MARK_5", 16},
  {"$MARK_6", 32}, {"$MARK_7", 64}, {"$MARK_8", 128}, {"$MARK_9", 256}, {"$MARK_10", 512},
  {"$MARK_11", 1024}, {"$MARK_12", 2048}, {"$MARK_13", 4096}, {"$MARK_14", 8192},
  {"$MARK_15", 16384}, {"$MARK_16", 32768}, {"$MARK_17", 65536}, {"$MARK_18", 131072},
  {"$MARK_19", 262144}, {"$MARK_20", 524288}, {"$MARK_21", 1048576}, {"$MARK_22", 2097152},
  {"$MARK_23", 4194304}, {"$MARK_24", 8388608}, {"$MARK_25", 16777216},
  {"$MARK_26", 33554432}, {"$MARK_27", 67108864}, {"$MARK_28", 134217728},
  {"$KNOB_UNIT_NONE", 0}, {"$KNOB_UNIT_DB", 1}, {"$KNOB_UNIT_HZ", 2},
  {"$KNOB_UNIT_PERCENT", 3}, {"$KNOB_UNIT_MS", 4}, {"$KNOB_UNIT_SEC", 5},
  {"$KNOB_UNIT_ST", 6}, {"$KNOB_UNIT_OCT", 7}, {"$KNOB_UNIT_TUNE", 8},
  {"$KNOB_UNIT_BPM", 9}, {"$KNOB_UNIT_DEG", 10}, {"$KNOB_UNIT_CC", 11},
  {"$NI_KEY_TYPE_DEFAULT", 0}, {"$NI_KEY_TYPE_CONTROL", 1}, {"$NI_KEY_TYPE_NONE", 2},
  {"$NUM_OUTPUT_CHANNELS", KSP_NUM_OUTPUT_CHANNELS},
  {"$GET_FOLDER_LIBRARY_DIR", 1}, {"$GET_FOLDER_FACTORY_DIR", 2},
  {"$GET_FOLDER_PATCH_DIR", 3}, {"$GET_FOLDER_RC_DIR", 4},
  {"$VNC_PITCH_BEND", 512},
  {"$KEY_COLOR_NONE", 0}, {"$KEY_COLOR_DEFAULT", 1}, {"$KEY_COLOR_INACTIVE", 2},
  {"$KEY_COLOR_WHITE", 3}, {"$KEY_COLOR_RED", 4}, {"$KEY_COLOR_ORANGE", 5},
  {"$KEY_COLOR_LIGHT_ORANGE", 6}, {"$KEY_COLOR_WARM_YELLOW", 7}, {"$KEY_COLOR_YELLOW", 8},
  {"$KEY_COLOR_LIME", 9}, {"$KEY_COLOR_GREEN", 10}, {"$KEY_COLOR_MINT", 11},
  {"$KEY_COLOR_CYAN", 12}, {"$KEY_COLOR_TURQUOISE", 13}, {"$KEY_COLOR_BLUE", 14},
  {"$KEY_COLOR_PLUM", 15}, {"$KEY_COLOR_VIOLET", 16}, {"$KEY_COLOR_PURPLE", 17},
  {"$KEY_COLOR_MAGENTA", 18}, {"$KEY_COLOR_FUCHSIA", 19},
  {"$UI_WF_PROP_PLAY_CURSOR", 1}, {"$UI_WF_PROP_FLAGS", 2}, {"$UI_WF_PROP_TABLE_VAL", 3},
  {"$UI_WF_PROP_TABLE_IDX_HIGHLIGHT", 4}, {"$UI_WF_PROP_MIDI_DRAG_START_NOTE", 5},
  {"$UI_WAVEFORM_USE_SLICES", 1}, {"$UI_WAVEFORM_USE_TABLE", 2},
  {"$UI_WAVEFORM_TABLE_IS_BIPOLAR", 4}, {"$UI_WAVEFORM_USE_MIDI_DRAG", 8},
  {"$NI_REVERB2_TYPE_ROOM", 0}, {"$NI_REVERB2_TYPE_HALL", 1},
  {"$NI_COMP_TYPE_CLASSIC", 0}, {"$NI_COMP_TYPE_ENHANCED", 1}, {"$NI_COMP_TYPE_PRO", 2},
  {"$EFFECT_TYPE_NONE", KSP_EFX_NONE}, {"$EFFECT_TYPE_FILTER", KSP_EFX_FILTER},
  {"$EFFECT_TYPE_STEREO", KSP_EFX_STEREO}, {"$EFFECT_TYPE_REPLIKA", KSP_EFX_REPLIKA},
  {"$EFFECT_TYPE_DELAY", KSP_EFX_DELAY}, {"$EFFECT_TYPE_IRC", KSP_EFX_IRC},
  {"$EFFECT_TYPE_REVERB", KSP_EFX_REVERB}, {"$EFFECT_TYPE_REVERB2", KSP_EFX_REVERB2},
  {"$EFFECT_TYPE_CHORUS", KSP_EFX_CHORUS}, {"$EFFECT_TYPE_FLANGER", KSP_EFX_FLANGER},
  {"$EFFECT_TYPE_FLAIR", KSP_EFX_FLANGER},
  {"$EFFECT_TYPE_PHASER", KSP_EFX_PHASER}, {"$EFFECT_TYPE_GAINER", KSP_EFX_GAINER},
  {"$EFFECT_TYPE_INVERTER", KSP_EFX_INVERTER}, {"$EFFECT_TYPE_SEND_LEVELS", KSP_EFX_SEND_LEVELS},
  {"$EFFECT_TYPE_COMPRESSOR", KSP_EFX_COMPRESSOR}, {"$EFFECT_TYPE_FB_COMP", KSP_EFX_COMPRESSOR},
  {"$EFFECT_TYPE_BUS_COMP", KSP_EFX_COMPRESSOR}, {"$EFFECT_TYPE_LIMITER", KSP_EFX_LIMITER},
  {"$EFFECT_TYPE_TRANSLIM", KSP_EFX_LIMITER_TC},
  {"$EFFECT_TYPE_SOLID_GEQ", KSP_EFX_SOLID_GEQ}, {"$EFFECT_TYPE_LOFI", KSP_EFX_LOFI},
  {"$EFFECT_TYPE_DISTORTION", KSP_EFX_DISTORTION}, {"$EFFECT_TYPE_DSTORTION", KSP_EFX_DSTORTION},
  {"$EFFECT_TYPE_SKREAMER", KSP_EFX_SKREAMER}, {"$EFFECT_TYPE_TAPE_SAT", KSP_EFX_TAPE_SAT},
  {"$EFFECT_TYPE_PLATEREVERB", KSP_EFX_PLATEREVERB}, {"$EFFECT_TYPE_RAUM", KSP_EFX_RAUM},
  {"$EFFECT_TYPE_TRANS_MASTER", KSP_EFX_TRANS_MASTER},
  {"$EFFECT_TYPE_PSYCHEDELAY", KSP_EFX_REPLIKA}, {"$EFFECT_TYPE_CHORAL", KSP_EFX_CHORUS},
  {"$EFFECT_TYPE_PHASIS", KSP_EFX_PHASER}, {"$EFFECT_TYPE_CABINET", KSP_EFX_OTHER},
  {"$EFFECT_TYPE_ACBOX", KSP_EFX_OTHER}, {"$EFFECT_TYPE_CAT", KSP_EFX_OTHER},
  {"$EFFECT_TYPE_CRYWAH", KSP_EFX_OTHER}, {"$EFFECT_TYPE_HOTSOLO", KSP_EFX_OTHER},
  {"$EFFECT_TYPE_JUMP", KSP_EFX_OTHER}, {"$EFFECT_TYPE_SHAPER", KSP_EFX_OTHER},
  {"$EFFECT_TYPE_TWANG", KSP_EFX_OTHER}, {"$EFFECT_TYPE_VAN", KSP_EFX_OTHER},
  {"$ALL_GROUPS", -1},
  {"$NI_SEND_BUS", KSP_NI_SEND_BUS}, {"$NI_INSERT_BUS", KSP_NI_INSERT_BUS},
  {"$NI_MAIN_BUS", KSP_NI_MAIN_BUS}, {"$NI_BUS_OFFSET", KSP_NI_BUS_OFFSET},
  {"$NI_SYNC_UNIT_ABS", KSP_SYNC_ABS}, {"$NI_SYNC_UNIT_WHOLE", KSP_SYNC_WHOLE},
  {"$NI_SYNC_UNIT_WHOLE_TRIPLET", KSP_SYNC_WHOLE_TRIPLET}, {"$NI_SYNC_UNIT_WHOLE_DOTTED", KSP_SYNC_WHOLE_DOTTED},
  {"$NI_SYNC_UNIT_HALF", KSP_SYNC_HALF}, {"$NI_SYNC_UNIT_HALF_TRIPLET", KSP_SYNC_HALF_TRIPLET},
  {"$NI_SYNC_UNIT_HALF_DOTTED", KSP_SYNC_HALF_DOTTED}, {"$NI_SYNC_UNIT_QUARTER", KSP_SYNC_QUARTER},
  {"$NI_SYNC_UNIT_QUARTER_TRIPLET", KSP_SYNC_QUARTER_TRIPLET},
  {"$NI_SYNC_UNIT_QUARTER_DOTTED", KSP_SYNC_QUARTER_DOTTED},
  {"$NI_SYNC_UNIT_8TH", KSP_SYNC_8TH}, {"$NI_SYNC_UNIT_8TH_TRIPLET", KSP_SYNC_8TH_TRIPLET},
  {"$NI_SYNC_UNIT_8TH_DOTTED", KSP_SYNC_8TH_DOTTED},
  {"$NI_SYNC_UNIT_16TH", KSP_SYNC_16TH}, {"$NI_SYNC_UNIT_16TH_TRIPLET", KSP_SYNC_16TH_TRIPLET},
  {"$NI_SYNC_UNIT_16TH_DOTTED", KSP_SYNC_16TH_DOTTED},
  {"$NI_SYNC_UNIT_32ND", KSP_SYNC_32ND}, {"$NI_SYNC_UNIT_32ND_TRIPLET", KSP_SYNC_32ND_TRIPLET},
  {"$NI_SYNC_UNIT_32ND_DOTTED", KSP_SYNC_32ND_DOTTED},
  {"$NI_SYNC_UNIT_64TH", KSP_SYNC_64TH}, {"$NI_SYNC_UNIT_64TH_TRIPLET", KSP_SYNC_64TH_TRIPLET},
  {"$NI_SYNC_UNIT_64TH_DOTTED", KSP_SYNC_64TH_DOTTED},
  {"$NI_REPLIKA_TYPE_MODERN", 0}, {"$NI_REPLIKA_TYPE_TAPE", 1},
  {"$NI_REPLIKA_TYPE_VINTAGE", 2}, {"$NI_REPLIKA_TYPE_DIFFUSION", 3},
  {"$NI_REPLIKA_TYPE_ANALOGUE", 4},
  {"$EVENT_PAR_PLAY_POS", KSP_EVP_PLAY_POS}, {"$EVENT_PAR_SOURCE", KSP_EVP_SOURCE},
  {"$EVENT_PAR_ALLOW_GROUP", KSP_EVP_ALLOW_GROUP}, {"$EVENT_PAR_VOLUME", KSP_EVP_VOLUME},
  {"$EVENT_PAR_PAN", KSP_EVP_PAN}, {"$EVENT_PAR_TUNE", KSP_EVP_TUNE},
  {"$EVENT_PAR_OFFSET", KSP_EVP_OFFSET}, {"$EVENT_PAR_LENGTH", KSP_EVP_LENGTH},
  {"$CONTROL_PAR_VALUE", KSP_CP_VALUE}, {"$CONTROL_PAR_LABEL", KSP_CP_LABEL},
  {"$CONTROL_PAR_TEXT", KSP_CP_TEXT}, {"$CONTROL_PAR_PICTURE", KSP_CP_PICTURE},
  {"$CONTROL_PAR_HIDE", KSP_CP_HIDE}, {"$CONTROL_PAR_MIN", KSP_CP_MIN},
  {"$CONTROL_PAR_MAX", KSP_CP_MAX}, {"$CONTROL_PAR_DEFAULT_VALUE", KSP_CP_DEFAULT_VALUE},
  {"$CONTROL_PAR_POS_X", KSP_CP_POS_X}, {"$CONTROL_PAR_POS_Y", KSP_CP_POS_Y},
  {"$CONTROL_PAR_WIDTH", KSP_CP_WIDTH}, {"$CONTROL_PAR_HEIGHT", KSP_CP_HEIGHT},
  {"$HIDE_PART_NOTHING", 0}, {"$HIDE_WHOLE_CONTROL", 16},
  {"$HIDE_PART_BG", 1}, {"$HIDE_PART_VALUE", 2}, {"$HIDE_PART_LABEL", 8},
  {"$NI_SIGNAL_TIMER_MS", 1}, {"$NI_SIGNAL_TIMER_BEAT", 2},
  {"$NI_SIGNAL_TRANSP_START", 3}, {"$NI_SIGNAL_TRANSP_STOP", 4},
  {"$NI_SIGNAL_TYPE", 5}, {"$NI_SIGNAL_RUN", 6},
  {"$FILTER_TYPE_SV_LP1", 10}, {"$FILTER_TYPE_SV_HP1", 11}, {"$FILTER_TYPE_SV_LP2", 12},
  {"$FILTER_TYPE_SV_HP2", 13}, {"$FILTER_TYPE_SV_LP4", 14}, {"$FILTER_TYPE_SV_HP4", 15},
  {"$FILTER_TYPE_EQ3BAND", 16},
  {NULL, 0}
};
static int const_lookup(const char *name) {
  int i;
  for (i = 0; g_consts[i].name; i++) if (!strcmp(g_consts[i].name, name)) return g_consts[i].val;
  /* stable arbitrary id for the many engine/UI enum constants that are only handed back to stubs */
  if (!strncmp(name, "$ENGINE_PAR_", 12)) return 40000 + (int)(strlen(name) * 37 + (unsigned char)name[12] * 3);
  if (!strncmp(name, "$CONTROL_PAR_", 13)) return 30000 + (int)(strlen(name) * 31 + (unsigned char)name[13] * 5);
  if (!strncmp(name, "$EVENT_PAR_", 11)) return 35000 + (int)(strlen(name) * 29 + (unsigned char)name[11] * 7);
  if (!strncmp(name, "$NI_", 4)) return 20000 + (int)(strlen(name) * 41 + (unsigned char)name[4] * 11);
  if (!strncmp(name, "$EFFECT_TYPE_", 13)) return 50000 + (int)(strlen(name) * 17 + (unsigned char)name[13] * 2);
  if (!strncmp(name, "$DURATION_", 10)) return 60000 + (int)(strlen(name) * 19 + (unsigned char)name[10]);
  return 70000 + (int)(strlen(name) * 53 + (unsigned char)name[1] * 13 + (unsigned char)name[2] * 7);
}
static int ext_var_kind(const char *name) {
  if (!strcmp(name, "$ENGINE_UPTIME")) return 1;
  if (!strcmp(name, "$EVENT_ID")) return 2;
  if (!strcmp(name, "$EVENT_NOTE")) return 3;
  if (!strcmp(name, "$EVENT_VELOCITY")) return 4;
  if (!strcmp(name, "$CC_NUM")) return 5;
  if (!strcmp(name, "$NOTE_HELD")) return 6;
  if (!strcmp(name, "$NUM_GROUPS")) return 7;
  if (!strcmp(name, "$PLAYED_VOICES_INST")) return 8;
  if (!strcmp(name, "$NI_ASYNC_ID")) return 9;
  if (!strcmp(name, "$NI_ASYNC_EXIT_STATUS")) return 10;
  if (!strcmp(name, "$NI_TRANSPORT_RUNNING")) return 11;
  if (!strcmp(name, "$NI_SONG_POSITION")) return 12;
  if (!strcmp(name, "$NI_SIGNAL_TYPE")) return 13;
  if (!strcmp(name, "$NI_CALLBACK_ID")) return 14;
  if (!strcmp(name, "$NI_CONTROL_PAR_IDX")) return 15;
  if (!strcmp(name, "$POLY_AT_NUM")) return 16;
  if (!strcmp(name, "$RPN_ADDRESS")) return 17;
  if (!strcmp(name, "$RPN_VALUE")) return 18;
  if (!strcmp(name, "$NRPN_ADDRESS")) return 19;
  if (!strcmp(name, "$NRPN_VALUE")) return 20;
  if (!strcmp(name, "$NC_NUM")) return 21;
  if (!strcmp(name, "$NC_NOTE")) return 22;
  if (!strcmp(name, "$NC_VALUE")) return 23;
  return 0;
}

/* ---------------- tokenizer / expression parser ---------------- */
typedef struct { const char *s; size_t i; KspProg *p; int line; int err; } Lex;

static void skipws(Lex *l) { while (l->s[l->i] == ' ' || l->s[l->i] == '\t' || l->s[l->i] == '\r') l->i++; }
static int ident0(int c) { return isalpha(c) || c == '_'; }
static int identc(int c) { return isalnum(c) || c == '_'; }

static int kw_at(Lex *l, const char *w) {
  size_t n = strlen(w);
  if (_strnicmp(l->s + l->i, w, n)) return 0;
  if (identc((unsigned char)l->s[l->i + n])) return 0;
  return 1;
}
static int take_kw(Lex *l, const char *w) {
  skipws(l);
  if (!kw_at(l, w)) return 0;
  l->i += strlen(w); return 1;
}

static Expr *new_expr(KspProg *p, int kind) {
  Expr *e = arena_alloc(&p->code_arena, sizeof *e);
  if (e) e->kind = (uint8_t)kind;
  return e;
}
static int builtin_id(const char *name) {
  static const struct { const char *n; int id; } T[] = {
    {"get_ui_id", BI_GET_UI_ID}, {"inc", BI_INC}, {"dec", BI_DEC}, {"abs", BI_ABS}, {"floor", BI_FLOOR},
    {"ceil", BI_CEIL}, {"round", BI_ROUND}, {"pow", BI_POW}, {"sqrt", BI_SQRT}, {"sin", BI_SIN},
    {"cos", BI_COS}, {"log", BI_LOG}, {"int_to_real", BI_INT_TO_REAL}, {"real_to_int", BI_REAL_TO_INT},
    {"random", BI_RANDOM}, {"in_range", BI_IN_RANGE}, {"search", BI_SEARCH}, {"num_elements", BI_NUM_ELEMENTS},
    {"sort", BI_SORT}, {"play_note", BI_PLAY_NOTE}, {"note_off", BI_NOTE_OFF}, {"ignore_event", BI_IGNORE_EVENT},
    {"change_tune", BI_CHANGE_TUNE}, {"change_note", BI_CHANGE_NOTE}, {"change_vol", BI_CHANGE_VOL},
    {"change_pan", BI_CHANGE_PAN}, {"fade_in", BI_FADE_IN}, {"fade_out", BI_FADE_OUT},
    {"allow_group", BI_ALLOW_GROUP}, {"disallow_group", BI_DISALLOW_GROUP}, {"purge_group", BI_PURGE_GROUP},
    {"set_event_par", BI_SET_EVENT_PAR}, {"set_event_par_arr", BI_SET_EVENT_PAR_ARR},
    {"get_event_par", BI_GET_EVENT_PAR}, {"set_engine_par", BI_SET_ENGINE_PAR},
    {"get_engine_par", BI_GET_ENGINE_PAR}, {"get_engine_par_disp", BI_GET_ENGINE_PAR_DISP},
    {"find_mod", BI_FIND_MOD}, {"get_sample_length", BI_GET_SAMPLE_LENGTH},
    {"zone_slice_start", BI_ZONE_SLICE_START}, {"num_slices_zone", BI_NUM_SLICES_ZONE},
    {"get_cc", BI_GET_CC}, {"set_controller", BI_SET_CONTROLLER}, {"set_key_pressed", BI_SET_KEY_PRESSED},
    {"set_key_color", BI_SET_KEY_COLOR}, {"get_key_color", BI_GET_KEY_COLOR},
    {"get_key_type", BI_GET_KEY_TYPE}, {"get_control_par", BI_GET_CONTROL_PAR},
    {"get_control_par_arr", BI_GET_CONTROL_PAR_ARR}, {"set_control_par", BI_SET_CONTROL_PAR},
    {"set_control_par_arr", BI_SET_CONTROL_PAR_ARR}, {"set_control_par_str", BI_SET_CONTROL_PAR_STR},
    {"set_control_par_str_arr", BI_SET_CONTROL_PAR_STR_ARR}, {"set_ui_wf_property", BI_SET_UI_WF_PROPERTY},
    {"get_ui_wf_property", BI_GET_UI_WF_PROPERTY},
    {"set_table_steps_shown", BI_SET_TABLE_STEPS_SHOWN}, {"set_text", BI_SET_TEXT},
    {"add_menu_item", BI_ADD_MENU_ITEM}, {"set_menu_item_visibility", BI_SET_MENU_ITEM_VISIBILITY},
    {"set_menu_item_str", BI_SET_MENU_ITEM_STR}, {"move_control_px", BI_MOVE_CONTROL_PX},
    {"move_control", BI_MOVE_CONTROL}, {"set_control_help", BI_SET_CONTROL_HELP}, {"hide_part", BI_HIDE_PART},
    {"set_knob_label", BI_SET_KNOB_LABEL}, {"set_knob_defval", BI_SET_KNOB_DEFVAL},
    {"set_knob_unit", BI_SET_KNOB_UNIT}, {"show_library_tab", BI_SHOW_LIBRARY_TAB},
    {"set_listener", BI_SET_LISTENER}, {"change_listener_par", BI_CHANGE_LISTENER_PAR},
    {"set_note_controller", BI_SET_NOTE_CONTROLLER},
    {"make_persistent", BI_MAKE_PERSISTENT}, {"read_persistent_var", BI_READ_PERSISTENT_VAR},
    {"message", BI_MESSAGE}, {"set_script_title", BI_SET_SCRIPT_TITLE},
    {"set_ui_height_px", BI_SET_UI_HEIGHT_PX}, {"set_ui_width_px", BI_SET_UI_WIDTH_PX},
    {"set_skin_offset", BI_SET_SKIN_OFFSET}, {"set_key_pressed_support", BI_SET_KEY_PRESSED_SUPPORT},
    {"make_perfview", BI_MAKE_PERFVIEW}, {"attach_zone", BI_ATTACH_ZONE},
    {"load_ir_sample", BI_LOAD_IR_SAMPLE}, {"load_array", BI_LOAD_ARRAY},
    {"load_array_str", BI_LOAD_ARRAY_STR}, {"save_array", BI_SAVE_ARRAY},
    {"save_array_str", BI_SAVE_ARRAY_STR}, {"wait_async", BI_WAIT_ASYNC}, {"get_folder", BI_GET_FOLDER},
    {"ms_to_ticks", BI_MS_TO_TICKS}, {"ticks_to_ms", BI_TICKS_TO_MS}, {"mf_insert_event", BI_MF_INSERT_EVENT},
    {"mf_reset", BI_MF_RESET}, {"mf_set_buffer_size", BI_MF_SET_BUFFER_SIZE},
    {"mf_set_export_area", BI_MF_SET_EXPORT_AREA}, {"set_controller_seq", BI_SET_CONTROLLER_SEQ},
    {"set_text_array", BI_SET_TEXT_ARRAY}, {"get_font_id", BI_GET_FONT_ID}, {"curve_gui", BI_CURVE_GUI},
    {"find_group", BI_FIND_GROUP}, {"pgs_create_key", BI_PGS_CREATE_KEY},
    {"pgs_get_key_val", BI_PGS_GET_KEY_VAL}, {"pgs_set_key_val", BI_PGS_SET_KEY_VAL},
    {"pgs_create_str_key", BI_PGS_CREATE_STR_KEY}, {"pgs_get_str_key_val", BI_PGS_GET_STR_KEY_VAL},
    {"pgs_set_str_key_val", BI_PGS_SET_STR_KEY_VAL},
    /* old underscore spellings still found in KSP 5 instruments */
    {"_set_engine_par", BI_SET_ENGINE_PAR}, {"_get_engine_par", BI_GET_ENGINE_PAR},
    {"_get_engine_par_disp", BI_GET_ENGINE_PAR_DISP},
    {"get_engine_par_disp_ext", BI_GET_ENGINE_PAR_DISP_EXT},
    {"_pgs_key_exists", BI_PGS_KEY_EXISTS}, {"_pgs_get_key_val", BI_PGS_GET_KEY_VAL},
    {"_read_persistent_var", BI_READ_PERSISTENT_VAR},
    {"int", BI_INT}, {"real", BI_REAL}, {"msb", BI_MSB}, {"lsb", BI_LSB},
    {"sh_left", BI_SH_LEFT}, {"sh_right", BI_SH_RIGHT}, {"array_equal", BI_ARRAY_EQUAL},
    {"change_velo", BI_CHANGE_VELO}, {"event_status", BI_EVENT_STATUS},
    {"get_event_ids", BI_GET_EVENT_IDS}, {"get_event_par_arr", BI_GET_EVENT_PAR_ARR},
    {"by_marks", BI_BY_MARKS}, {"set_event_mark", BI_SET_EVENT_MARK},
    {"delete_event_mark", BI_DELETE_EVENT_MARK}, {"get_event_mark", BI_GET_EVENT_MARK},
    {"stop_wait", BI_STOP_WAIT}, {"get_purge_state", BI_GET_PURGE_STATE},
    {"group_name", BI_GROUP_NAME}, {"get_group_idx", BI_GET_GROUP_IDX},
    {"pgs_key_exists", BI_PGS_KEY_EXISTS}, {"get_mod_idx", BI_GET_MOD_IDX},
    {"get_target_idx", BI_GET_TARGET_IDX}, {"set_menu_item_value", BI_SET_MENU_ITEM_VALUE},
    {"get_menu_item_str", BI_GET_MENU_ITEM_STR}, {"set_ui_height", BI_SET_UI_HEIGHT},
    {"set_condition", BI_SET_CONDITION}, {"add_text_line", BI_ADD_TEXT_LINE},
    {"set_key_type", BI_SET_KEY_TYPE}, {"attach_level_meter", BI_ATTACH_LEVEL_METER},
    {"load_performance_view", BI_LOAD_PERFORMANCE_VIEW}, {"set_snapshot_type", BI_SET_SNAPSHOT_TYPE},
    {"reset_rls_trig_counter", BI_RESET_RLS_TRIG},
    {"get_control_par_str_arr", BI_GET_CONTROL_PAR_STR_ARR},
    {"output_channel_name", BI_OUTPUT_CHANNEL_NAME},
    {NULL, 0}
  };
  int i;
  for (i = 0; T[i].n; i++) if (!strcmp(T[i].n, name)) return T[i].id;
  return BI_UNKNOWN;
}

static Expr *parse_expr(Lex *l, int minprec);
static Expr *parse_primary(Lex *l);

static int op_of_word(const char *w) {
  if (!_stricmp(w, "and")) return OP_AND;
  if (!_stricmp(w, "or")) return OP_OR;
  if (!_stricmp(w, "mod")) return OP_MOD;
  if (!_stricmp(w, "div")) return OP_IDIV;
  if (!_stricmp(w, "not")) return OP_NOT;
  return 0;
}
static int bin_prec(int op) {
  switch (op) {
    case OP_OR: case OP_BOR: return 1;
    case OP_AND: case OP_BAND: return 2;
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: return 3;
    case OP_ADD: case OP_SUB: case OP_CONCAT: return 4;
    case OP_MUL: case OP_DIV: case OP_MOD: case OP_IDIV: return 5;
    default: return 0;
  }
}
/* look at the next operator without consuming; returns op and advances on success */
static int peek_binop(Lex *l, size_t *adv) {
  skipws(l);
  const char *s = l->s + l->i;
  if (!_strnicmp(s, ".and.", 5)) { *adv = 5; return OP_BAND; }
  if (!_strnicmp(s, ".or.", 4)) { *adv = 4; return OP_BOR; }
  if (s[0] == '&') { *adv = 1; return OP_CONCAT; }
  if (s[0] == '+') { *adv = 1; return OP_ADD; }
  if (s[0] == '-') { *adv = 1; return OP_SUB; }
  if (s[0] == '*') { *adv = 1; return OP_MUL; }
  if (s[0] == '/') { *adv = 1; return OP_DIV; }
  if (s[0] == '=') { *adv = (s[1] == '=') ? 2 : 1; return OP_EQ; }
  if (s[0] == '#') { *adv = 1; return OP_NE; }
  if (s[0] == '!' && s[1] == '=') { *adv = 2; return OP_NE; }
  if (s[0] == '<' && s[1] == '>') { *adv = 2; return OP_NE; }
  if (s[0] == '<' && s[1] == '=') { *adv = 2; return OP_LE; }
  if (s[0] == '>' && s[1] == '=') { *adv = 2; return OP_GE; }
  if (s[0] == '<') { *adv = 1; return OP_LT; }
  if (s[0] == '>') { *adv = 1; return OP_GT; }
  if (!_strnicmp(s, "and", 3) && !identc((unsigned char)s[3])) { *adv = 3; return OP_AND; }
  if (!_strnicmp(s, "or", 2) && !identc((unsigned char)s[2])) { *adv = 2; return OP_OR; }
  if (!_strnicmp(s, "mod", 3) && !identc((unsigned char)s[3])) { *adv = 3; return OP_MOD; }
  if (!_strnicmp(s, "div", 3) && !identc((unsigned char)s[3])) { *adv = 3; return OP_IDIV; }
  return 0;
}

static Expr *parse_primary(Lex *l) {
  Expr *e; skipws(l);
  char c = l->s[l->i];
  if (!c) return NULL;
  if (c == '(') {
    l->i++;
    e = parse_expr(l, 1);
    skipws(l);
    if (l->s[l->i] == ')') l->i++; else l->err = 1;
    return e;
  }
  if (c == '"') {
    Buf b = {0}; l->i++;
    while (l->s[l->i] && l->s[l->i] != '"') {
      char ch = l->s[l->i++];
      if (ch == '\\' && l->s[l->i]) {
        char n = l->s[l->i++];
        if (n == 'n') ch = '\n'; else if (n == 't') ch = '\t'; else ch = n;
      }
      buf_ch(&b, ch);
    }
    if (l->s[l->i] == '"') l->i++;
    e = new_expr(l->p, EX_STR);
    if (e) e->u.str.s = b.d ? (char *)b.d : dupstr("");
    return e;
  }
  if (c == '-' || c == '+') {
    l->i++;
    Expr *a = parse_primary(l);
    e = new_expr(l->p, EX_UN);
    if (e) { e->op = (uint8_t)(c == '-' ? OP_NEG : OP_POS); e->u.un.a = a; }
    return e;
  }
  if (!_strnicmp(l->s + l->i, ".not.", 5)) {
    l->i += 5;
    Expr *a = parse_primary(l);
    e = new_expr(l->p, EX_UN);
    if (e) { e->op = OP_BNOT; e->u.un.a = a; }
    return e;
  }
  if (isdigit((unsigned char)c)) {
    size_t q = l->i;
    while (isxdigit((unsigned char)l->s[q])) q++;
    if (q > l->i && (l->s[q] == 'h' || l->s[q] == 'H')) {
      uint32_t hv = 0; size_t k;
      for (k = l->i; k < q; k++) {
        char hc = l->s[k];
        int d = hc >= '0' && hc <= '9' ? hc - '0' : (hc >= 'a' && hc <= 'f' ? hc - 'a' + 10 : hc - 'A' + 10);
        hv = (hv << 4) | (uint32_t)d;
      }
      l->i = q + 1;
      e = new_expr(l->p, EX_INT);
      if (e) e->u.i = (int)hv;
      return e;
    }
  }
  if (isdigit((unsigned char)c) || (c == '.' && isdigit((unsigned char)l->s[l->i + 1]))) {
    size_t st = l->i; int isreal = 0;
    while (isdigit((unsigned char)l->s[l->i])) l->i++;
    if (l->s[l->i] == '.') { isreal = 1; l->i++; while (isdigit((unsigned char)l->s[l->i])) l->i++; }
    if (l->s[l->i] == 'e' || l->s[l->i] == 'E') {
      size_t save = l->i; l->i++;
      if (l->s[l->i] == '+' || l->s[l->i] == '-') l->i++;
      if (isdigit((unsigned char)l->s[l->i])) { isreal = 1; while (isdigit((unsigned char)l->s[l->i])) l->i++; }
      else l->i = save;
    }
    char tmp[64]; size_t n = l->i - st; if (n >= sizeof tmp) n = sizeof tmp - 1;
    memcpy(tmp, l->s + st, n); tmp[n] = 0;
    if (isreal) { e = new_expr(l->p, EX_REAL); if (e) e->u.r = strtod(tmp, NULL); }
    else { e = new_expr(l->p, EX_INT); if (e) e->u.i = (int)strtol(tmp, NULL, 10); }
    return e;
  }
  if (isalpha((unsigned char)c) || c == '_') {
    char name[128]; size_t n = 0;
    while (identc((unsigned char)l->s[l->i]) && n + 1 < sizeof name) name[n++] = l->s[l->i++];
    name[n] = 0;
    skipws(l);
    if (l->s[l->i] == '(') {
      l->i++;
      e = new_expr(l->p, EX_CALL);
      if (!e) return NULL;
      e->u.call.bi = builtin_id(name); e->u.call.nargs = 0; e->u.call.sym = -1;
      skipws(l);
      if (l->s[l->i] != ')') {
        for (;;) {
          Expr *a = parse_expr(l, 1);
          if (!a) { l->err = 1; break; }
          if (e->u.call.nargs < KSP_MAX_ARGS) e->u.call.args[e->u.call.nargs++] = a;
          skipws(l);
          if (l->s[l->i] == ',') { l->i++; continue; }
          break;
        }
      }
      skipws(l);
      if (l->s[l->i] == ')') l->i++; else l->err = 1;
      /* get_ui_id(variable) needs the variable's identity, not its value */
      if (e->u.call.bi == BI_GET_UI_ID && e->u.call.nargs >= 1 && e->u.call.args[0]->kind == EX_VAR)
        e->u.call.sym = e->u.call.args[0]->u.var.sym;
      return e;
    }
    /* bare identifiers used as pgs key names (other bare words still evaluate to 0) */
    e = new_expr(l->p, EX_IDENT);
    if (e) e->u.str.s = dupstr(name);
    return e;
  }
  if (c == '$' || c == '%' || c == '~' || c == '?' || c == '@' || c == '!') {
    size_t st = l->i; char sig = l->s[l->i++];
    char nm[128]; size_t n = 0;
    if (sig == '!') {
      /* ! is also not-equal only when followed by '='; a string array starts with a name too */
    }
    if (!identc((unsigned char)l->s[l->i])) { l->err = 1; return NULL; }
    while (identc((unsigned char)l->s[l->i]) && n + 1 < sizeof nm) nm[n++] = l->s[l->i++];
    nm[n] = 0;
    char full[140]; full[0] = sig; strcpy(full + 1, nm);
    Expr *idx = NULL;
    if (l->s[l->i] == '[') {
      l->i++; idx = parse_expr(l, 1);
      skipws(l); if (l->s[l->i] == ']') l->i++; else l->err = 1;
    }
    (void)st;
    int si = -1, i;
    for (i = 0; i < l->p->nvars; i++) if (!strcmp(l->p->vars[i].name, full)) { si = i; break; }
    if (si >= 0) {
      e = new_expr(l->p, EX_VAR);
      if (e) { e->u.var.sym = si; e->u.var.idx = idx; e->is_real = (l->p->vars[si].type == V_REAL || l->p->vars[si].type == V_RARR); }
      return e;
    }
    e = new_expr(l->p, EX_EXT);
    if (e) { e->u.ext.name = dupstr(full); e->u.ext.idx = idx; }
    return e;
  }
  /* unary not */
  if (kw_at(l, "not")) {
    l->i += 3;
    Expr *a = parse_primary(l);
    e = new_expr(l->p, EX_UN); if (e) { e->op = OP_NOT; e->u.un.a = a; }
    return e;
  }
  l->err = 1;
  return NULL;
}

static Expr *parse_expr(Lex *l, int minprec) {
  Expr *lhs; skipws(l);
  if (kw_at(l, "not")) { l->i += 3; Expr *a = parse_expr(l, 6); Expr *e = new_expr(l->p, EX_UN); if (e) { e->op = OP_NOT; e->u.un.a = a; } lhs = e; }
  else if (!_strnicmp(l->s + l->i, ".not.", 5)) { l->i += 5; Expr *a = parse_expr(l, 6); Expr *e = new_expr(l->p, EX_UN); if (e) { e->op = OP_BNOT; e->u.un.a = a; } lhs = e; }
  else lhs = parse_primary(l);
  if (!lhs) return NULL;
  for (;;) {
    size_t adv = 0; int op = peek_binop(l, &adv);
    int pr = op ? bin_prec(op) : 0;
    if (!op || pr < minprec) break;
    l->i += adv;
    Expr *rhs = parse_expr(l, pr + 1);
    if (!rhs) { l->err = 1; return lhs; }
    Expr *e = new_expr(l->p, EX_BIN);
    if (!e) return lhs;
    e->op = (uint8_t)op; e->u.bin.a = lhs; e->u.bin.b = rhs;
    e->is_real = (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV || op == OP_NEG || op == OP_POS) &&
                 (lhs->is_real || rhs->is_real);
    lhs = e;
  }
  return lhs;
}

/* ---------------- statement parser ---------------- */
static char *trim(char *s) {
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
  char *e = s + strlen(s);
  while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
  return s;
}
static int line_is(const char *s, const char *w) {
  size_t n = strlen(w);
  return !_strnicmp(s, w, n) && (!s[n] || s[n] == ' ' || s[n] == '\t' || s[n] == '(');
}
static int is_declare_line(const char *s) {
  return !strncmp(s, "declare ", 8) || !strncmp(s, "declare\t", 8);
}

static Stmt *new_stmt(KspProg *p, int kind) {
  Stmt *s = arena_alloc(&p->ast, sizeof *s); if (s) s->kind = kind; return s;
}
static Expr *parse_whole_expr(KspProg *p, const char *text) {
  Lex l; memset(&l, 0, sizeof l); l.s = text; l.p = p;
  Expr *e = parse_expr(&l, 1);
  skipws(&l);
  if (l.err) return NULL;
  if (e && e->kind == EX_INT && e->u.i == 0 && l.s[l.i]) { /* trailing junk -> reject */ return NULL; }
  return e;
}
static Expr *parse_condition(KspProg *p, const char *line, const char *kw) {
  const char *s = line + strlen(kw);
  return parse_whole_expr(p, s);
}

static Stmt *parse_block(KspProg *p, int *ip, int end, int stop_kind);
/* stop_kind: 0 ordinary, 1 until else/end if, 2 until case/end select */

static int line_word(const char *s, char *w, int cap) {
  int n = 0;
  while ((s[n] == ' ' || s[n] == '\t') && n < 32) n++;
  int k = 0; const char *q = s + n;
  while (*q && (isalnum((unsigned char)*q) || *q == '_') && k + 1 < cap) w[k++] = *q++;
  w[k] = 0; return k;
}

static Stmt *parse_if_chain(KspProg *p, int *ip, int end, Expr *cond) {
  Stmt *s = new_stmt(p, ST_IF);
  if (!s) return NULL;
  s->e = cond;
  s->body = parse_block(p, ip, end, 1);
  if (*ip < end) {
    char *nl = trim(p->lines[*ip]);
    if (!strcmp(nl, "else")) {
      (*ip)++;
      s->alt = parse_block(p, ip, end, 1);
      if (*ip < end && !strcmp(trim(p->lines[*ip]), "end if")) (*ip)++;
    } else if (!strcmp(nl, "end if")) {
      (*ip)++;
    } else if (!strncmp(nl, "else", 4) && (nl[4] == ' ' || nl[4] == '\t')) {
      const char *rest = trim(nl + 4);
      if (line_is(rest, "if")) {
        (*ip)++;
        s->alt = parse_if_chain(p, ip, end, parse_condition(p, rest, "if"));
      }
    }
  }
  return s;
}

static Stmt *parse_one(KspProg *p, int *ip, int end) {
  if (*ip >= end) return NULL;
  char *line = p->lines[(*ip)++];
  while (!*line && *ip < end) line = p->lines[(*ip)++];
  if (!*line) return NULL;
  char w[32]; line_word(line, w, sizeof w);
  if (is_declare_line(line)) return new_stmt(p, ST_EXPR); /* declarations are pre-parsed; skip as no-op */
  if (!strcmp(w, "if")) return parse_if_chain(p, ip, end, parse_condition(p, line, "if"));
  if (!strcmp(w, "continue")) return new_stmt(p, ST_CONTINUE);
  if (!strcmp(w, "while")) {
    Stmt *s = new_stmt(p, ST_WHILE);
    s->e = parse_condition(p, line, "while");
    s->body = parse_block(p, ip, end, 3);
    /* consume end while */
    while (*ip < end) {
      char *nl = trim(p->lines[*ip]); (*ip)++;
      if (!*nl) continue;
      if (!strcmp(nl, "end while")) break;
    }
    return s;
  }
  if (!strcmp(w, "select")) {
    Stmt *s = new_stmt(p, ST_SELECT);
    const char *rest = trim(line + 6);
    s->sel = parse_whole_expr(p, rest);
    CasePart **tail = &s->cases;
    for (;;) {
      if (*ip >= end) break;
      char *nl = trim(p->lines[*ip]);
      if (!*nl) { (*ip)++; continue; }
      if (!strcmp(nl, "end select")) { (*ip)++; break; }
      if (!strncmp(nl, "case", 4) && (nl[4] == ' ' || nl[4] == '\t')) {
        (*ip)++;
        CasePart *cp = arena_alloc(&p->ast, sizeof *cp);
        const char *r = trim(nl + 4);
        char *to = NULL;
        /* find ` to ` outside parens */
        char lowbuf[256], highbuf[256];
        const char *q = r; int depth = 0;
        while (*q) {
          if (*q == '(') depth++;
          else if (*q == ')') depth--;
          else if (!depth && !_strnicmp(q, " to ", 4)) { to = (char *)q; break; }
          q++;
        }
        if (to) {
          size_t n = (size_t)(to - r); if (n >= sizeof lowbuf) n = sizeof lowbuf - 1;
          memcpy(lowbuf, r, n); lowbuf[n] = 0;
          snprintf(highbuf, sizeof highbuf, "%s", to + 4);
          cp->lo = parse_whole_expr(p, trim(lowbuf));
          cp->hi = parse_whole_expr(p, trim(highbuf));
        } else {
          cp->lo = parse_whole_expr(p, trim((char *)r));
        }
        cp->body = parse_block(p, ip, end, 2);
        *tail = cp; tail = &cp->next;
        continue;
      }
      /* stray line before case: skip */
      (*ip)++;
    }
    return s;
  }
  /* assignment? find := at depth 0 */
  const char *assign = NULL; int dep = 0; int instr = 0;
  for (const char *q = line; *q; q++) {
    if (*q == '"') instr = !instr;
    if (instr) continue;
    if (*q == '(') dep++;
    else if (*q == ')') dep--;
    else if (!dep && q[0] == ':' && q[1] == '=') { assign = q; break; }
  }
  if (assign) {
    Stmt *s = new_stmt(p, ST_ASSIGN);
    char *lhs = dupn(line, (size_t)(assign - line));
    Lex ll; memset(&ll, 0, sizeof ll); ll.s = trim(lhs); ll.p = p;
    /* parse lhs variable */
    Expr *le = parse_primary(&ll);
    if (le && le->kind == EX_VAR) {
      s->lv.sym = le->u.var.sym; s->lv.idx = le->u.var.idx;
    } else { s->lv.sym = -1; s->lv.idx = NULL; }
    free(lhs);
    s->e = parse_whole_expr(p, assign + 2);
    return s;
  }
  if (!strcmp(w, "call")) {
    char *nm = trim(line + 4);
    Stmt *s = new_stmt(p, ST_CALL);
    s->fn = -1;
    for (int i = 0; i < p->nfuncs; i++) if (!strcmp(p->funcs[i].name, nm)) { s->fn = i; break; }
    if (s->fn < 0) { s->kind = ST_EXPR; s->e = NULL; }
    return s;
  }
  if (!strcmp(w, "wait")) {
    Stmt *s = new_stmt(p, ST_WAIT);
    const char *rest = trim(line + 4);
    if (*rest == '(') {
      char tmp[512]; snprintf(tmp, sizeof tmp, "%s", rest);
      size_t n = strlen(tmp); if (n && tmp[n - 1] == ')') tmp[n - 1] = 0;
      s->e = parse_whole_expr(p, tmp + 1);
    } else s->e = parse_whole_expr(p, rest);
    return s;
  }
  if (!strcmp(w, "exit")) {
    return new_stmt(p, ST_EXIT);
  }
  {
    Stmt *s = new_stmt(p, ST_EXPR);
    s->e = parse_whole_expr(p, line);
    return s;
  }
}

static Stmt *parse_block(KspProg *p, int *ip, int end, int stop_kind) {
  Stmt *head = NULL, **tail = &head;
  while (*ip < end) {
    char *nl = trim(p->lines[*ip]);
    if (!*nl) { (*ip)++; continue; }
    if (stop_kind == 1 && (!strcmp(nl, "else") || !strcmp(nl, "end if") || (!strncmp(nl, "else", 4) && (nl[4] == ' ' || nl[4] == '\t') && line_is(trim(nl + 4), "if")))) break;
    if (stop_kind == 2 && (!strncmp(nl, "case", 4) && (nl[4] == ' ' || nl[4] == '\t') || !strcmp(nl, "end select"))) break;
    if (stop_kind == 3 && !strcmp(nl, "end while")) break;
    if (stop_kind == 0 && (!strcmp(nl, "end on") || !strcmp(nl, "end function") || !strcmp(nl, "end if") || !strcmp(nl, "end while") || !strcmp(nl, "end select") || !strcmp(nl, "else"))) break;
    Stmt *s = parse_one(p, ip, end);
    if (!s) break;
    *tail = s; tail = &s->next;
  }
  return head;
}

/* ---------------- compile statements ---------------- */
static int emit(KspProg *p, Ins in) {
  if (!grow((void **)&p->code, &p->ccode, p->ncode + 1, sizeof *p->code)) return -1;
  p->code[p->ncode] = in; return p->ncode++;
}
static int emit_jump(KspProg *p, int op, Expr *e, int target) {
  Ins in; memset(&in, 0, sizeof in); in.op = (uint8_t)op; in.e = e; in.a = target; return emit(p, in);
}
static void compile_stmt(KspProg *p, Stmt *s) {
  for (; s; s = s->next) {
    switch (s->kind) {
      case ST_ASSIGN: {
        Ins in; memset(&in, 0, sizeof in); in.op = I_ASSIGN; in.a = s->lv.sym; in.idx = s->lv.idx; in.e = s->e;
        emit(p, in);
        break;
      }
      case ST_EXPR: {
        if (s->e) { Ins in; memset(&in, 0, sizeof in); in.op = I_EVAL; in.e = s->e; emit(p, in); }
        break;
      }
      case ST_WAIT: {
        Ins in; memset(&in, 0, sizeof in); in.op = I_WAIT; in.e = s->e; emit(p, in);
        break;
      }
      case ST_CALL: {
        Ins in; memset(&in, 0, sizeof in); in.op = I_CALL; in.fn = s->fn; emit(p, in);
        break;
      }
      case ST_EXIT: {
        Ins in; memset(&in, 0, sizeof in); in.op = I_EXIT; emit(p, in);
        break;
      }
      case ST_IF: {
        int jz = emit_jump(p, I_JZ, s->e, 0);
        compile_stmt(p, s->body);
        if (s->alt) {
          int jmp = emit_jump(p, I_JMP, NULL, 0);
          if (jz >= 0) p->code[jz].a = p->ncode;
          compile_stmt(p, s->alt);
          if (jmp >= 0) p->code[jmp].a = p->ncode;
        } else if (jz >= 0) p->code[jz].a = p->ncode;
        break;
      }
      case ST_WHILE: {
        int top = p->ncode;
        int jz = emit_jump(p, I_JZ, s->e, 0);
        if (p->loop_depth < 32) p->loop_top[p->loop_depth++] = top;
        compile_stmt(p, s->body);
        if (p->loop_depth > 0) p->loop_depth--;
        emit_jump(p, I_JMP, NULL, top);
        if (jz >= 0) p->code[jz].a = p->ncode;
        break;
      }
      case ST_CONTINUE: {
        if (p->loop_depth > 0) emit_jump(p, I_JMP, NULL, p->loop_top[p->loop_depth - 1]);
        break;
      }
      case ST_SELECT: {
        int endj[128], nj = 0;
        for (CasePart *cp = s->cases; cp; cp = cp->next) {
          /* build comparison expression: sel >= lo && (hi? sel <= hi : sel == lo) */
          Expr *cond;
          Expr *c = new_expr(p, EX_BIN);
          if (!c) continue;
          c->op = (cp->hi ? OP_GE : OP_EQ); c->u.bin.a = s->sel; c->u.bin.b = cp->lo;
          cond = c;
          if (cp->hi) {
            Expr *c2 = new_expr(p, EX_BIN);
            if (c2) {
              c2->op = OP_LE; c2->u.bin.a = s->sel; c2->u.bin.b = cp->hi;
              Expr *andx = new_expr(p, EX_BIN);
              if (andx) { andx->op = OP_AND; andx->u.bin.a = cond; andx->u.bin.b = c2; cond = andx; }
            }
          }
          int jz = emit_jump(p, I_JZ, cond, 0);
          compile_stmt(p, cp->body);
          if (nj < 128) endj[nj++] = emit_jump(p, I_JMP, NULL, 0);
          if (jz >= 0) p->code[jz].a = p->ncode;
        }
        for (int k = 0; k < nj; k++) p->code[endj[k]].a = p->ncode;
        break;
      }
    }
  }
}

/* ---------------- declaration preprocessing / program compile ---------------- */
static int append_line(KspProg *p, const char *s, int ln) {
  if (!grow((void **)&p->lines, &p->caplines, p->nlines + 1, sizeof *p->lines)) return 0;
  p->lines[p->nlines] = dupstr(s);
  if (!grow((void **)&p->line_no, &p->line_cap, p->nlines + 1, sizeof *p->line_no)) return 0;
  p->line_no[p->nlines] = ln;
  p->nlines++;
  return 1;
}

/* split source into logical lines: comments removed, KSP's trailing ... and open parens joined */
static int preprocess(KspProg *p, const char *src, char *err, int errcap) {
  Buf line = {0}; int ln = 1, startln = 1, in_str = 0, in_cmt = 0, dep = 0;
  for (const char *q = src; *q; q++) {
    char c = *q;
    if (c == '\r') continue;
    if (in_cmt) {
      if (c == '}') in_cmt = 0;
      if (c == '\n') ln++;
      continue;
    }
    if (in_str) {
      buf_ch(&line, c);
      if (c == '\\' && q[1]) { q++; buf_ch(&line, *q); }
      else if (c == '"') in_str = 0;
      if (c == '\n') ln++;
      continue;
    }
    if (c == '"') { in_str = 1; buf_ch(&line, c); continue; }
    if (c == '{') { in_cmt = 1; continue; }
    if (c == '(') dep++;
    if (c == ')') { if (dep > 0) dep--; }
    if (c == '\n') {
      /* remove trailing whitespace and optional continuation ... */
      while (line.n && (line.d[line.n - 1] == ' ' || line.d[line.n - 1] == '\t')) line.n--;
      int cont = 0;
      if (line.n >= 3 && line.d[line.n - 1] == '.' && line.d[line.n - 2] == '.' && line.d[line.n - 3] == '.') {
        line.n -= 3; cont = 1;
      } else if (dep > 0) cont = 1;
      if (cont) {
        buf_ch(&line, ' ');
        ln++;
        continue;
      }
      int blank = 1;
      for (size_t k = 0; k < line.n; k++) if (line.d[k] != ' ' && line.d[k] != '\t') { blank = 0; break; }
      if (!blank) {
        buf_ch(&line, 0);
        const char *s = (const char *)line.d;
        while (*s == ' ' || *s == '\t') s++;
        append_line(p, s, startln);
      }
      line.n = 0; dep = 0; ln++; startln = ln;
      continue;
    }
    buf_ch(&line, c);
  }
  if (line.n) {
    buf_ch(&line, 0);
    const char *s = (const char *)line.d;
    while (*s == ' ' || *s == '\t') s++;
    append_line(p, s, startln);
  }
  free(line.d);
  (void)err; (void)errcap;
  return 1;
}

/* Evaluate a constant expression from text: numbers, + - * / mod, parens, declared constants and $ constants. */
typedef struct { const char *s; size_t i; int fail; int depth; } Clex;
static double cexpr(KspProg *p, Clex *l);
static double cprimary(KspProg *p, Clex *l) {
  while (l->s[l->i] == ' ' || l->s[l->i] == '\t') l->i++;
  char c = l->s[l->i];
  if (c == '(') { l->i++; double v = cexpr(p, l); if (l->s[l->i] == ')') l->i++; return v; }
  if (c == '-' || c == '+') { l->i++; double v = cprimary(p, l); return c == '-' ? -v : v; }
  if (isdigit((unsigned char)c)) {
    size_t q = l->i;
    while (isxdigit((unsigned char)l->s[q])) q++;
    if (q > l->i && (l->s[q] == 'h' || l->s[q] == 'H')) {
      uint32_t hv = 0; size_t k;
      for (k = l->i; k < q; k++) {
        char hc = l->s[k];
        int d = hc >= '0' && hc <= '9' ? hc - '0' : (hc >= 'a' && hc <= 'f' ? hc - 'a' + 10 : hc - 'A' + 10);
        hv = (hv << 4) | (uint32_t)d;
      }
      l->i = q + 1;
      return (double)(int)hv;
    }
  }
  if (isdigit((unsigned char)c) || (c == '.' && isdigit((unsigned char)l->s[l->i + 1]))) {
    char *e; double v = strtod(l->s + l->i, &e); l->i = (size_t)(e - l->s); return v;
  }
  if (c == '$' || c == '%' || c == '~') {
    size_t st = l->i++;
    if (!identc((unsigned char)l->s[l->i])) { l->fail = 1; return 0; }
    while (identc((unsigned char)l->s[l->i]) || l->s[l->i] == '%' || l->s[l->i] == '$') l->i++;
    char nm[140]; size_t n = l->i - st; if (n >= sizeof nm) n = sizeof nm - 1;
    memcpy(nm, l->s + st, n); nm[n] = 0;
    for (int k = 0; k < p->nvars; k++) if (!strcmp(p->vars[k].name, nm)) {
      if (p->vars[k].has_const) return p->vars[k].const_val;
      if ((p->vars[k].type == V_INT || p->vars[k].type == V_REAL) && p->vars[k].base >= 0 && p->def_int)
        return p->vars[k].type == V_INT ? (double)p->def_int[p->vars[k].base] : p->def_real[p->vars[k].base];
      return 0;
    }
    return (double)const_lookup(nm);
  }
  l->fail = 1; return 0;
}
static double cterm(KspProg *p, Clex *l) {
  double v = cprimary(p, l);
  for (;;) {
    while (l->s[l->i] == ' ' || l->s[l->i] == '\t') l->i++;
    char c = l->s[l->i];
    if (c == '*') { l->i++; v *= cprimary(p, l); }
    else if (c == '/') { l->i++; double d = cprimary(p, l); v = d ? v / d : 0; }
    else if (!strncmp(l->s + l->i, "mod", 3) && !identc((unsigned char)l->s[l->i + 3])) { l->i += 3; double d = cprimary(p, l); v = d ? fmod(v, d) : 0; }
    else if (!strncmp(l->s + l->i, "div", 3) && !identc((unsigned char)l->s[l->i + 3])) { l->i += 3; double d = cprimary(p, l); v = d ? trunc(v / d) : 0; }
    else break;
  }
  return v;
}
static double cexpr(KspProg *p, Clex *l) {
  double v = cterm(p, l);
  for (;;) {
    while (l->s[l->i] == ' ' || l->s[l->i] == '\t') l->i++;
    char c = l->s[l->i];
    if (c == '+') { l->i++; v += cterm(p, l); }
    else if (c == '-') { l->i++; v -= cterm(p, l); }
    else break;
  }
  return v;
}
static int ceval(KspProg *p, const char *s, double *out) {
  Clex l; memset(&l, 0, sizeof l); l.s = s;
  double v = cexpr(p, &l);
  while (l.s[l.i] == ' ' || l.s[l.i] == '\t') l.i++;
  if (l.fail || l.s[l.i]) return 0;
  *out = v; return 1;
}

static Var *find_var(KspProg *p, const char *name) {
  for (int i = 0; i < p->nvars; i++) if (!strcmp(p->vars[i].name, name)) return &p->vars[i];
  return NULL;
}
static int add_var(KspProg *p, const char *name, char sig, int is_ui, int is_const) {
  Var *v;
  if (find_var(p, name)) return 0;
  if (!grow((void **)&p->vars, &p->capvars, p->nvars + 1, sizeof *p->vars)) return 0;
  v = &p->vars[p->nvars++]; memset(v, 0, sizeof *v);
  v->name = dupstr(name); v->sig = sig;
  v->type = sig == '$' ? V_INT : sig == '%' ? V_IARR : sig == '~' ? V_REAL : sig == '?' ? V_RARR : sig == '@' ? V_STR : V_SARR;
  v->size = (sig == '$' || sig == '~' || sig == '@') ? 1 : 1;
  v->is_ui = is_ui; v->is_const = is_const; v->base = -1;
  return 1;
}

static int ui_kind_of_word(const char *w) {
  if (!_stricmp(w, "ui_slider")) return KSP_UI_SLIDER;
  if (!_stricmp(w, "ui_knob")) return KSP_UI_KNOB;
  if (!_stricmp(w, "ui_switch")) return KSP_UI_SWITCH;
  if (!_stricmp(w, "ui_menu")) return KSP_UI_MENU;
  if (!_stricmp(w, "ui_label")) return KSP_UI_LABEL;
  if (!_stricmp(w, "ui_button")) return KSP_UI_BUTTON;
  if (!_stricmp(w, "ui_table")) return KSP_UI_TABLE;
  if (!_stricmp(w, "ui_value_edit")) return KSP_UI_SLIDER;   /* numeric edit box: expose like an editable slider */
  return KSP_UI_OTHER;
}

/* scan the declarations in the logical lines; all of them sit in on init in the scripts we've seen, and we
   keep the other statements in place (declaration statements become no-ops) */
static int parse_declarations(KspProg *p) {
  int i;
  for (i = 0; i < p->nlines; i++) {
    char *s = p->lines[i];
    const char *q; char w[64]; int n, is_const = 0, is_ui = 0, uikind = KSP_UI_NONE;
    if (strncmp(s, "declare", 7) || (s[7] != ' ' && s[7] != '\t')) continue;
    q = s + 8;
    while (*q == ' ' || *q == '\t') q++;
    n = 0; while (identc((unsigned char)*q) && n + 1 < (int)sizeof w) w[n++] = *q++;
    w[n] = 0;
    if (!_stricmp(w, "polyphonic")) {
      while (*q == ' ' || *q == '\t') q++;
      n = 0; while (identc((unsigned char)*q) && n + 1 < (int)sizeof w) w[n++] = *q++; w[n] = 0;
    }
    if (!_stricmp(w, "const")) { is_const = 1; while (*q == ' ' || *q == '\t') q++;
      n = 0; while (identc((unsigned char)*q) && n + 1 < (int)sizeof w) w[n++] = *q++; w[n] = 0; }
    if (!strncmp(w, "ui_", 3)) { is_ui = 1; uikind = ui_kind_of_word(w); while (*q == ' ' || *q == '\t') q++; }
    while (*q == ' ' || *q == '\t') q++;
    if (!(*q == '$' || *q == '%' || *q == '~' || *q == '?' || *q == '@' || *q == '!')) continue;
    char sig = *q++; char full[160]; full[0] = sig; n = 0;
    while (identc((unsigned char)*q) && n + 1 < (int)sizeof full - 1) full[++n] = *q++;
    full[n + 1] = 0;
    if (!add_var(p, full, sig, is_ui, is_const)) continue;
    Var *v = &p->vars[p->nvars - 1];
    v->ui_kind = uikind;
    while (*q == ' ' || *q == '\t') q++;
    if (*q == '[') {
      const char *st = ++q; int dep = 1;
      while (*q && dep) { if (*q == '[') dep++; else if (*q == ']') dep--; if (dep) q++; }
      if (dep) continue;
      v->size_expr = dupn(st, (size_t)(q - st));
      if (*q == ']') q++;
    }
    while (*q == ' ' || *q == '\t') q++;
    if (*q == '(') {
      const char *st; int dep = 1; q++; st = q;
      while (*q && dep) { if (*q == '(') dep++; else if (*q == ')') dep--; if (dep) q++; }
      if (uikind == KSP_UI_SLIDER || uikind == KSP_UI_KNOB)
        v->ui_args = dupn(st, (size_t)(q - st));
      if (*q == ')') q++;
    }
    while (*q == ' ' || *q == '\t') q++;
    if (q[0] == ':' && q[1] == '=') { q += 2; while (*q == ' ' || *q == '\t') q++; v->init_expr = dupstr(q); }
  }
  return 1;
}

/* comma-separated constant expressions inside a UI declaration's parentheses */
static int ceval_args(KspProg *p, const char *s, double *out, int max) {
  int n = 0; const char *q = s;
  while (q && *q && n < max) {
    const char *st = q; int dep = 0;
    while (*q && (dep || *q != ',')) { if (*q == '(') dep++; else if (*q == ')') dep--; q++; }
    char tok[256]; size_t len = (size_t)(q - st);
    if (len >= sizeof tok) len = sizeof tok - 1;
    memcpy(tok, st, len); tok[len] = 0;
    double d = 0; ceval(p, trim(tok), &d); out[n++] = d;
    if (*q == ',') q++; else break;
  }
  return n;
}

/* evaluate constants, array sizes and declaration initializers into flat defaults */
static int resolve_declarations(KspProg *p) {
  int i, changed;
  /* constants first, iterating because one can mention another declared after it */
  for (changed = 1; changed; ) {
    changed = 0;
    for (i = 0; i < p->nvars; i++) {
      Var *v = &p->vars[i];
      double d;
      if (!v->is_const || v->has_const || !v->init_expr) continue;
      if (ceval(p, v->init_expr, &d)) { v->has_const = 1; v->const_val = d; changed = 1; }
    }
  }
  for (i = 0; i < p->nvars; i++) {
    Var *v = &p->vars[i];
    int arr = (v->type == V_IARR || v->type == V_RARR || v->type == V_SARR);
    if (arr) {
      double d = 0;
      if (!v->size_expr || !ceval(p, v->size_expr, &d) || d < 1) v->size = 1;
      else { if (d > 1000000) d = 1000000; v->size = (int)d; }
    } else v->size = 1;
  }
  /* scalar initializers (non-const included) */
  for (i = 0; i < p->nvars; i++) {
    Var *v = &p->vars[i];
    if ((v->type == V_INT || v->type == V_REAL) && !(v->type == V_IARR || v->type == V_RARR || v->type == V_SARR)) {
      if (v->init_expr && !v->has_const) {
        double d;
        if (ceval(p, v->init_expr, &d)) { v->has_const = 1; v->const_val = d; }
      }
    }
  }
  /* UI control ranges and steps */
  for (i = 0; i < p->nvars; i++) {
    Var *v = &p->vars[i];
    if (v->ui_kind == KSP_UI_SLIDER || v->ui_kind == KSP_UI_KNOB) {
      double a[3] = {0, 1000000, 1};
      int n = v->ui_args ? ceval_args(p, v->ui_args, a, 3) : 0;
      if (n >= 2) { v->ui_lo = a[0]; v->ui_hi = a[1]; }
      else { v->ui_lo = 0; v->ui_hi = 1000000; }
      v->ui_step = n >= 3 ? a[2] : 1;
      if (v->ui_step <= 0) v->ui_step = 1;
      if (v->ui_hi < v->ui_lo) { double t = v->ui_lo; v->ui_lo = v->ui_hi; v->ui_hi = t; }
      v->ui_range = 1;
    } else if (v->ui_kind == KSP_UI_SWITCH) {
      v->ui_lo = 0; v->ui_hi = 1; v->ui_step = 1; v->ui_range = 1;
    } else if (v->ui_kind == KSP_UI_MENU) {
      v->ui_lo = v->ui_hi = 0; v->ui_step = 1; v->ui_range = 0;
    }
  }
  /* flat offsets */
  p->nint = p->nreal = p->nstr = 0;
  for (i = 0; i < p->nvars; i++) {
    Var *v = &p->vars[i];
    if (v->type == V_INT || v->type == V_IARR) { v->base = p->nint; p->nint += v->size; }
    else if (v->type == V_REAL || v->type == V_RARR) { v->base = p->nreal; p->nreal += v->size; }
    else { v->base = p->nstr; p->nstr += v->size; }
  }
  if (p->nint) { p->def_int = calloc((size_t)p->nint, sizeof *p->def_int); if (!p->def_int) return 0; }
  if (p->nreal) { p->def_real = calloc((size_t)p->nreal, sizeof *p->def_real); if (!p->def_real) return 0; }
  if (p->nstr) { p->def_str = calloc((size_t)p->nstr, sizeof *p->def_str); if (!p->def_str) return 0; }
  for (i = 0; i < p->nvars; i++) {
    Var *v = &p->vars[i];
    if (v->type == V_INT && v->has_const) p->def_int[v->base] = (int)v->const_val;
    else if (v->type == V_REAL && v->has_const) p->def_real[v->base] = v->const_val;
    else if ((v->type == V_IARR || v->type == V_RARR) && v->init_expr && v->init_expr[0] == '(') {
      const char *q = v->init_expr + 1; int at = 0;
      while (*q) {
        while (*q == ' ' || *q == '\t' || *q == ',') q++;
        if (*q == ')') break;
        const char *st = q; int dep = 0;
        while (*q && (dep || (*q != ',' && *q != ')'))) { if (*q == '(') dep++; else if (*q == ')') dep--; q++; }
        char tok[256]; size_t n = (size_t)(q - st); if (n >= sizeof tok) n = sizeof tok - 1;
        memcpy(tok, st, n); tok[n] = 0;
        double d = 0; ceval(p, trim(tok), &d);
        if (at < v->size) {
          if (v->type == V_IARR) p->def_int[v->base + at] = (int)d;
          else p->def_real[v->base + at] = d;
        }
        at++;
      }
      /* Kontakt fills omitted trailing array entries with the last initializer */
      if (at > 0) {
        int last = at - 1; if (last >= v->size) last = v->size - 1;
        for (int k = at; k < v->size && last >= 0; k++) {
          if (v->type == V_IARR) p->def_int[v->base + k] = p->def_int[v->base + last];
          else p->def_real[v->base + k] = p->def_real[v->base + last];
        }
      }
    } else if (v->type == V_STR && v->init_expr && v->init_expr[0] == '"') {
      char *s = dupstr(v->init_expr + 1); char *e = strrchr(s, '"'); if (e) *e = 0;
      p->def_str[v->base] = s;
    } else if (v->type == V_SARR && v->init_expr && v->init_expr[0] == '(') {
      const char *q = v->init_expr + 1; int at = 0;
      while (*q) {
        const char *st; char *s; size_t ln;
        while (*q == ' ' || *q == '\t' || *q == ',' || *q == '\r' || *q == '\n') q++;
        if (!*q || *q == ')') break;
        if (*q == '"') {
          q++; st = q;
          while (*q && *q != '"') q++;
          ln = (size_t)(q - st);
          if (*q == '"') q++;
        } else {
          st = q;
          while (*q && *q != ',' && *q != ')') q++;
          ln = (size_t)(q - st);
          while (ln > 0 && (st[ln - 1] == ' ' || st[ln - 1] == '\t')) ln--;
        }
        s = dupn(st, ln);
        if (s) {
          if (at < v->size) p->def_str[v->base + at] = s;
          else free(s);
        }
        at++;
      }
      if (at > 0 && v->size > 0) {
        int last = at < v->size ? at - 1 : v->size - 1;
        for (int k = at; k < v->size; k++)
          p->def_str[v->base + k] = dupstr(p->def_str[v->base + last] ? p->def_str[v->base + last] : "");
      }
    }
  }
  return 1;
}

/* ------------------------- expression evaluation ------------------------- */
static double eval_expr(KspState *st, const Expr *e);
static int eval_var_int(KspState *st, int sym, const Expr *idx, int *ok);
static double eval_var_real(KspState *st, int sym, const Expr *idx, int *ok);
static const char *eval_var_str(KspState *st, int sym, const Expr *idx);

static int ext_value(KspState *st, const char *name, const Expr *idx, double *outd, int *outi, const char **outs, int *isstr) {
  int kind = ext_var_kind(name);
  *isstr = 0;
  switch (kind) {
    case 1: *outd = st->now_us / 1000.0; return 1;
    case 2: *outi = st->event_id; return 1;
    case 3: *outi = st->event_note; return 1;
    case 4: *outi = st->event_vel; return 1;
    case 5: *outi = st->ev_cc_num; return 1;
    case 6: *outi = st->note_held ? 1 : 0; return 1;
    case 7: *outi = st->host.num_groups ? st->host.num_groups(st->host.ctx) : 0; return 1;
    case 8: *outi = st->host.played_voices ? st->host.played_voices(st->host.ctx) : 0; return 1;
    case 9: *outi = st->ev_async_id; return 1;
    case 10: *outi = st->ev_async_status; return 1;
    case 11: *outi = st->transport_running; return 1;
    case 12: *outi = (int)st->song_pos; return 1;
    case 13: *outi = st->ev_signal; return 1;
    case 14: *outi = st->cur_task ? st->cur_task->callback_id : 0; return 1;
    case 15: *outi = st->cur_task ? st->cur_task->control_idx : 0; return 1;
    case 16: *outi = st->ev_poly_num; return 1;
    case 17: *outi = st->ev_rpn_addr; return 1;
    case 18: *outi = st->ev_rpn_value; return 1;
    case 19: *outi = st->ev_nrpn_addr; return 1;
    case 20: *outi = st->ev_nrpn_value; return 1;
    case 21: *outi = st->ev_nc_num; return 1;
    case 22: *outi = st->ev_nc_note; return 1;
    case 23: *outi = st->ev_nc_val; return 1;
  }
  if (!strcmp(name, "%POLY_AT")) {
    int k = idx ? (int)eval_expr(st, idx) : 0;
    if (k < 0) k = 0; if (k > 127) k = 127;
    *outi = st->poly[k]; return 1;
  }
  if (!strcmp(name, "%CC") || !strcmp(name, "$CC")) {
    int cc = idx ? (int)eval_expr(st, idx) : 0;
    if (cc < 0) cc = 0; if (cc > 127) cc = 127;
    *outi = st->cc[cc]; return 1;
  }
  if (!strcmp(name, "%KEY_DOWN")) {
    int k = idx ? (int)eval_expr(st, idx) : 0;
    if (k < 0) k = 0; if (k > 127) k = 127;
    *outi = st->keydown[k] ? 1 : 0; return 1;
  }
  *outi = const_lookup(name);
  return 1;
}

static int var_index(KspState *st, int sym, const Expr *idx, int *out) {
  Var *v = &st->p->vars[sym];
  if (!idx) { if (v->type == V_INT || v->type == V_IARR) { *out = v->base; return 1; } return 0; }
  double d = eval_expr(st, idx);
  int k = (int)d;
  if (k < 0) k = 0;
  if (k >= v->size) k = v->size - 1;
  *out = v->base + k; return 1;
}
static int eval_var_int(KspState *st, int sym, const Expr *idx, int *ok) {
  Var *v = &st->p->vars[sym]; int k;
  *ok = 1;
  if (v->type == V_INT || v->type == V_IARR) {
    if (!idx || var_index(st, sym, idx, &k)) return st->iv[idx ? k : v->base];
  }
  if (v->type == V_REAL || v->type == V_RARR) return (int)floor(eval_var_real(st, sym, idx, ok) + (eval_var_real(st, sym, idx, ok) >= 0 ? 0.5 : -0.5));
  return 0;
}
static double eval_var_real(KspState *st, int sym, const Expr *idx, int *ok) {
  Var *v = &st->p->vars[sym]; int k = v->base;
  *ok = 1;
  if (v->type == V_INT || v->type == V_IARR) {
    if (idx) var_index(st, sym, idx, &k);
    return (double)st->iv[k];
  }
  if (v->type == V_REAL || v->type == V_RARR) {
    if (idx) var_index(st, sym, idx, &k);
    return st->rv[k];
  }
  return 0;
}
static const char *eval_var_str(KspState *st, int sym, const Expr *idx) {
  Var *v = &st->p->vars[sym]; int k = v->base;
  if (v->type == V_STR || v->type == V_SARR) {
    if (idx) var_index(st, sym, idx, &k);
    return st->sv[k] ? st->sv[k] : "";
  }
  return "";
}
static int to_int(double d);
static int32_t to_i32(double d);
static int ui_sym_id(KspState *st, double idv);
static int expr_is_str(const KspState *st, const Expr *e) {
  if (!e) return 0;
  if (e->kind == EX_STR) return 1;
  if (e->kind == EX_VAR) {
    int t = st->p->vars[e->u.var.sym].type;
    return t == V_STR || t == V_SARR;
  }
  if (e->kind == EX_EXT) return !strncmp(e->u.ext.name, "$GET_FOLDER_", 12) || !strcmp(e->u.ext.name, "@input");
  if (e->kind == EX_BIN && e->op == OP_CONCAT) return 1;
  if (e->kind == EX_CALL && (e->u.call.bi == BI_GET_FOLDER || e->u.call.bi == BI_PGS_GET_STR_KEY_VAL ||
                             e->u.call.bi == BI_GET_MENU_ITEM_STR || e->u.call.bi == BI_GET_ENGINE_PAR_DISP ||
                             e->u.call.bi == BI_GET_ENGINE_PAR_DISP_EXT ||
                             e->u.call.bi == BI_OUTPUT_CHANNEL_NAME)) return 1;
  return 0;
}
/* the human-readable text of an engine parameter, as get_engine_par_disp returns it */
static const char *engine_disp_str(KspState *st, const Expr *e, Buf *tmp) {
  const Call *c = &e->u.call;
  int par = c->nargs > 0 ? to_int(eval_expr(st, c->args[0])) : 0;
  int group = c->nargs > 1 ? to_int(eval_expr(st, c->args[1])) : 0;
  int slot = c->nargs > 2 ? to_int(eval_expr(st, c->args[2])) : 0;
  int bus = c->nargs > 3 ? to_int(eval_expr(st, c->args[3])) : -1;
  double v = st->host.get_engine_par ? st->host.get_engine_par(st->host.ctx, par, group, slot, bus) : 0;
  char nb[96];
  if (par == KSP_EP_VOLUME) {
    if (v <= 0) snprintf(nb, sizeof nb, "-inf");
    else snprintf(nb, sizeof nb, "%.1f", 60.0 * log10(v / 630000.0));
  } else if (par == KSP_EP_PAN || par == KSP_EP_STEREO_PAN) {
    snprintf(nb, sizeof nb, "%.0f", (v - 500000.0) / 500000.0 * 100.0);
  } else if (par == KSP_EP_TUNE) {
    snprintf(nb, sizeof nb, "%.1f", (v - 500000.0) / 500000.0 * 36.0);
  } else if (par == KSP_EP_CUTOFF || par == KSP_EP_FREQ1 || par == KSP_EP_FREQ2 || par == KSP_EP_FREQ3 ||
             par == KSP_EP_SEQ_LF_FREQ || par == KSP_EP_SEQ_HF_FREQ) {
    double hz = 20.0 * pow(1000.0, (v < 0 ? 0 : v > 1000000 ? 1000000 : v) / 1000000.0);
    snprintf(nb, sizeof nb, "%.1f", hz);
  } else if (par == KSP_EP_RESONANCE) {
    snprintf(nb, sizeof nb, "%.1f", (v < 0 ? 0 : v > 1000000 ? 1000000 : v) / 1000000.0 * 24.0);
  } else if (par == KSP_EP_GAIN1 || par == KSP_EP_GAIN2 || par == KSP_EP_GAIN3 ||
             par == KSP_EP_SEQ_LF_GAIN || par == KSP_EP_SEQ_HF_GAIN) {
    double x = v < 0 ? 0 : v > 1000000 ? 1000000 : v;
    snprintf(nb, sizeof nb, "%.1f", (x - 500000.0) / 500000.0 * 24.0);
  } else if (par == KSP_EP_BW1 || par == KSP_EP_BW2 || par == KSP_EP_BW3) {
    double x = v < 0 ? 0 : v > 1000000 ? 1000000 : v;
    snprintf(nb, sizeof nb, "%.1f", x / 1000.0);
  } else if (par == KSP_EP_SEND_OUTPUT_GAIN || par == KSP_EP_SEND_DRY_LEVEL ||
             par == KSP_EP_INSERT_OUTPUT_GAIN) {
    if (v <= 0) snprintf(nb, sizeof nb, "-inf");
    else snprintf(nb, sizeof nb, "%.1f", 60.0 * log10(v / 396851.0));
  } else if (par >= KSP_EP_SENDLEVEL0 && par <= KSP_EP_SENDLEVEL0 + 7) {
    if (v <= 0) snprintf(nb, sizeof nb, "-inf");
    else snprintf(nb, sizeof nb, "%.1f", 20.0 * log10(v / 1000000.0));
  } else if (par == KSP_EP_MOD_INTENSITY) {
    snprintf(nb, sizeof nb, "%.0f", (v < 0 ? 0 : v > 1000000 ? 1000000 : v) / 10000.0);
  } else if (par >= 0) {
    if (floor(v) == v) snprintf(nb, sizeof nb, "%d", (int)v);
    else snprintf(nb, sizeof nb, "%.3g", v);
  } else snprintf(nb, sizeof nb, "");
  if (tmp) {
    tmp->n = 0; buf_str(tmp, nb);
    return tmp->d ? (char *)tmp->d : "";
  }
  {
    static char reserve[96];
    snprintf(reserve, sizeof reserve, "%s", nb);
    return reserve;
  }
}

static const char *expr_str(KspState *st, const Expr *e, Buf *tmp) {
  if (!e) return "";
  if (e->kind == EX_STR || e->kind == EX_IDENT) return e->u.str.s ? e->u.str.s : "";
  if (e->kind == EX_VAR) return eval_var_str(st, e->u.var.sym, e->u.var.idx);
  if (e->kind == EX_CALL && (e->u.call.bi == BI_PGS_GET_STR_KEY_VAL || e->u.call.bi == BI_GET_MENU_ITEM_STR)) {
    Buf kb = {0};
    const char *key = e->u.call.nargs > 0 ? expr_str(st, e->u.call.args[0], &kb) : "";
    const char *s = "";
    if (e->u.call.bi == BI_PGS_GET_STR_KEY_VAL) {
      s = st->host.pgs_get_str ? st->host.pgs_get_str(st->host.ctx, key) : "";
    } else {
      int sym = ui_sym_id(st, e->u.call.nargs > 0 ? eval_expr(st, e->u.call.args[0]) : 0);
      int idx = e->u.call.nargs > 1 ? to_int(eval_expr(st, e->u.call.args[1])) : 0;
      if (sym >= 0 && idx >= 0 && idx < st->ui[sym].nitems && st->ui[sym].item_label[idx])
        s = st->ui[sym].item_label[idx];
    }
    free(kb.d);
    return s ? s : "";
  }
  if (e->kind == EX_CALL && e->u.call.bi == BI_GROUP_NAME) {
    int g = e->u.call.nargs > 0 ? to_int(eval_expr(st, e->u.call.args[0])) : 0;
    return st->host.group_name ? st->host.group_name(st->host.ctx, g) : "";
  }
  if (e->kind == EX_CALL && e->u.call.bi == BI_OUTPUT_CHANNEL_NAME) {
    int on = e->u.call.nargs > 0 ? to_int(eval_expr(st, e->u.call.args[0])) : 0;
    char nb[32];
    if (on < 0 || on >= KSP_NUM_OUTPUT_CHANNELS) nb[0] = 0;
    else snprintf(nb, sizeof nb, "st.%d", on + 1);
    if (tmp) { tmp->n = 0; buf_str(tmp, nb); return tmp->d ? (char *)tmp->d : ""; }
    static char output_name_reserve[32];
    snprintf(output_name_reserve, sizeof output_name_reserve, "%s", nb);
    return output_name_reserve;
  }
  if (e->kind == EX_CALL && (e->u.call.bi == BI_GET_ENGINE_PAR_DISP ||
                             e->u.call.bi == BI_GET_ENGINE_PAR_DISP_EXT))
    return engine_disp_str(st, e, tmp);
  if (e->kind == EX_BIN && e->op == OP_CONCAT) {
    Buf a = {0}, b = {0};
    const char *sa = expr_str(st, e->u.bin.a, &a), *sb = expr_str(st, e->u.bin.b, &b);
    if (tmp) {
      tmp->n = 0; buf_str(tmp, sa); buf_str(tmp, sb);
      free(a.d); free(b.d); return tmp->d ? (char *)tmp->d : "";
    }
    free(a.d); free(b.d); return "";
  }
  if (e->kind == EX_CALL && e->u.call.bi == BI_GET_FOLDER) {
    int which = e->u.call.nargs > 0 ? to_int(eval_expr(st, e->u.call.args[0])) : 0;
    const char *s = st->host.get_folder ? st->host.get_folder(st->host.ctx, which) : "";
    if (!s) s = "";
    if (tmp) { tmp->n = 0; buf_str(tmp, s); return tmp->d ? (char *)tmp->d : ""; }
    static char folder_reserve[1024];
    snprintf(folder_reserve, sizeof folder_reserve, "%s", s);
    return folder_reserve;
  }
  if (e->kind == EX_EXT && !strncmp(e->u.ext.name, "$GET_FOLDER_", 12)) {
    int which = const_lookup(e->u.ext.name);
    const char *s = st->host.get_folder ? st->host.get_folder(st->host.ctx, which) : "";
    if (!s) s = "";
    if (tmp) { tmp->n = 0; buf_str(tmp, s); return tmp->d ? (char *)tmp->d : ""; }
    static char folder_reserve2[1024];
    snprintf(folder_reserve2, sizeof folder_reserve2, "%s", s);
    return folder_reserve2;
  }
  /* numeric in string context */
  if (tmp) {
    char nb[64]; double v = eval_expr(st, e);
    if (floor(v) == v) snprintf(nb, sizeof nb, "%d", (int)v);
    else snprintf(nb, sizeof nb, "%.6g", v);
    tmp->n = 0; buf_str(tmp, nb);
    return tmp->d ? (char *)tmp->d : "";
  }
  static char numbuf[64]; double v = eval_expr(st, e);
  if (floor(v) == v) snprintf(numbuf, sizeof numbuf, "%d", (int)v);
  else snprintf(numbuf, sizeof numbuf, "%.6g", v);
  return numbuf;
}

static int truth(KspState *st, const Expr *e) {
  if (!e) return 0;
  if (expr_is_str(st, e)) {
    Buf b = {0}; const char *s = expr_str(st, e, &b); int r = s && s[0] != 0; free(b.d); return r;
  }
  return eval_expr(st, e) != 0;
}
static double call_builtin(KspState *st, const Expr *e);
static double eval_expr(KspState *st, const Expr *e) {
  if (!e) return 0;
  switch (e->kind) {
    case EX_INT: return (double)e->u.i;
    case EX_REAL: return e->u.r;
    case EX_STR: case EX_IDENT: return 0;
    case EX_VAR: {
      int sym = e->u.var.sym; Var *v = &st->p->vars[sym]; int k;
      if (v->type == V_REAL || v->type == V_RARR) {
        if (e->u.var.idx) { var_index(st, sym, e->u.var.idx, &k); return st->rv[k]; }
        return st->rv[v->base];
      }
      if (v->type == V_INT || v->type == V_IARR) {
        if (e->u.var.idx) { var_index(st, sym, e->u.var.idx, &k); return (double)st->iv[k]; }
        return (double)st->iv[v->base];
      }
      return 0;
    }
    case EX_EXT: {
      double d = 0; int iv = 0; const char *s = ""; int isstr = 0;
      ext_value(st, e->u.ext.name, e->u.ext.idx, &d, &iv, &s, &isstr);
      if (ext_var_kind(e->u.ext.name) == 1) return d;
      return (double)iv;
    }
    case EX_UN: {
      double a = eval_expr(st, e->u.un.a);
      if (e->op == OP_BNOT) {
        uint32_t u = (uint32_t)to_i32(a);
        return (double)(int32_t)~u;
      }
      return e->op == OP_NEG ? -a : e->op == OP_NOT ? (a == 0 ? 1 : 0) : a;
    }
    case EX_BIN: {
      int op = e->op;
      if (op == OP_AND) { double a = eval_expr(st, e->u.bin.a); return a ? (eval_expr(st, e->u.bin.b) != 0) : 0; }
      if (op == OP_OR) { double a = eval_expr(st, e->u.bin.a); return a ? 1 : (eval_expr(st, e->u.bin.b) != 0); }
      if (op == OP_BAND) return (double)(int32_t)((uint32_t)to_i32(eval_expr(st, e->u.bin.a)) &
                                                 (uint32_t)to_i32(eval_expr(st, e->u.bin.b)));
      if (op == OP_BOR) return (double)(int32_t)((uint32_t)to_i32(eval_expr(st, e->u.bin.a)) |
                                                (uint32_t)to_i32(eval_expr(st, e->u.bin.b)));
      if (op == OP_CONCAT) return 0;
      if (expr_is_str(st, e->u.bin.a) || expr_is_str(st, e->u.bin.b)) {
        Buf ba = {0}, bb = {0};
        const char *a = expr_str(st, e->u.bin.a, &ba), *b = expr_str(st, e->u.bin.b, &bb);
        int r = 0;
        if (op == OP_EQ) r = !strcmp(a, b);
        else if (op == OP_NE) r = strcmp(a, b) != 0;
        else if (op == OP_LT) r = strcmp(a, b) < 0;
        else if (op == OP_LE) r = strcmp(a, b) <= 0;
        else if (op == OP_GT) r = strcmp(a, b) > 0;
        else if (op == OP_GE) r = strcmp(a, b) >= 0;
        free(ba.d); free(bb.d); return (double)r;
      }
      double a = eval_expr(st, e->u.bin.a), b = eval_expr(st, e->u.bin.b);
      switch (op) {
        case OP_ADD: return a + b;
        case OP_SUB: return a - b;
        case OP_MUL: return a * b;
        case OP_DIV: return b ? a / b : 0;
        case OP_IDIV: return b ? floor(a / b) : 0;
        case OP_MOD: { double m = b ? fmod(a, b) : 0; if (m < 0 && b > 0) m += b; return m; }
        case OP_EQ: return a == b;
        case OP_NE: return a != b;
        case OP_LT: return a < b;
        case OP_LE: return a <= b;
        case OP_GT: return a > b;
        case OP_GE: return a >= b;
      }
      return 0;
    }
    case EX_CALL: return call_builtin(st, e);
  }
  return 0;
}

/* ---- .nka array files: the array's name on the first line, then one value per line ---- */
static int nka_parse_array(KspState *st, Var *v, char *buf, long sz) {
  char *p, *nl, *name;
  int ok = 0;
  if (!st || !v || !buf || sz < 0) return 0;
  if (v->type != V_IARR && v->type != V_RARR && v->type != V_SARR) return 0;
  buf[sz] = 0;
  nl = strpbrk(buf, "\r\n");
  if (!nl) return 0;
  *nl = 0;
  name = buf;
  if (nl > buf && nl[-1] == '\r') nl[-1] = 0;
  if (strcmp(name, v->name)) return 0;
  p = nl + 1;
  if (v->type == V_SARR) {
    int at = 0;
    while (at < v->size) {
      char *e = strpbrk(p, "\r\n");
      if (!e) {
        if (*p) { char *t = dupstr(p); if (!t) break; free(st->sv[v->base + at]); st->sv[v->base + at] = t; at++; }
        break;
      }
      if (e > p && e[-1] == '\r') e[-1] = 0;
      { char *t = dupn(p, (size_t)(e - p)); if (!t) break;
        free(st->sv[v->base + at]); st->sv[v->base + at] = t; at++; }
      if (*e == '\r' && e[1] == '\n') p = e + 2; else p = e + 1;
      if (!*p && at <= v->size) break;
    }
    for (; at < v->size; at++) { free(st->sv[v->base + at]); st->sv[v->base + at] = dupstr(""); }
    ok = 1;
  } else {
    int at = 0;
    for (;;) {
      char *e; double d;
      while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
      if (!*p) break;
      e = p;
      while (*e && *e != '\r' && *e != '\n' && *e != ' ' && *e != '\t') e++;
      { char save = *e; *e = 0; d = strtod(p, NULL); *e = save; }
      if (at < v->size) {
        if (v->type == V_IARR) st->iv[v->base + at] = (int)(d >= 0 ? floor(d + 0.5) : -floor(-d + 0.5));
        else st->rv[v->base + at] = d;
        at++;
      }
      p = e;
      if (*p && *p != '\r' && *p != '\n') while (*p && *p != '\r' && *p != '\n') p++;
    }
    for (; at < v->size; at++) {
      if (v->type == V_IARR) st->iv[v->base + at] = 0;
      else st->rv[v->base + at] = 0;
    }
    ok = 1;
  }
  return ok;
}
static int nka_read_array(KspState *st, Var *v, const char *path) {
  FILE *f; long sz; char *buf; int ok = 0;
  if (!st || !v || !path || !path[0]) return 0;
  if (v->type != V_IARR && v->type != V_RARR && v->type != V_SARR) return 0;
  f = fopen(path, "rb");
  if (!f) return 0;
  if (fseek(f, 0, SEEK_END) || (sz = ftell(f)) < 0 || fseek(f, 0, SEEK_SET)) { fclose(f); return 0; }
  if (sz > 64 * 1024 * 1024) { fclose(f); return 0; }
  buf = (char *)malloc((size_t)sz + 1);
  if (!buf) { fclose(f); return 0; }
  if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return 0; }
  fclose(f);
  ok = nka_parse_array(st, v, buf, sz);
  free(buf);
  return ok;
}
static int nka_read_array_bytes(KspState *st, Var *v, unsigned char *data, int len) {
  int ok = 0;
  if (!st || !v || !data || len < 0) return 0;
  if (v->type != V_IARR && v->type != V_RARR && v->type != V_SARR) return 0;
  {
    char *copy = (char *)malloc((size_t)len + 1);
    if (!copy) return 0;
    if (len) memcpy(copy, data, (size_t)len);
    ok = nka_parse_array(st, v, copy, len);
    free(copy);
  }
  return ok;
}
static int nka_write_array(KspState *st, Var *v, const char *path) {
  FILE *f; int i;
  if (!st || !v || !path || !path[0]) return 0;
  if (v->type != V_IARR && v->type != V_RARR && v->type != V_SARR) return 0;
  f = fopen(path, "wb");
  if (!f) return 0;
  fprintf(f, "%s\n", v->name);
  for (i = 0; i < v->size; i++) {
    if (v->type == V_SARR) fprintf(f, "%s\n", st->sv[v->base + i] ? st->sv[v->base + i] : "");
    else if (v->type == V_IARR) fprintf(f, "%d\n", st->iv[v->base + i]);
    else fprintf(f, "%.9g\n", st->rv[v->base + i]);
  }
  if (fclose(f) != 0) return 0;
  return 1;
}

/* ------------------------- builtin functions ------------------------- */
static void lval_get_sym(const Expr *e, int *sym, Expr **idx) {
  *sym = -1; *idx = NULL;
  if (e && e->kind == EX_VAR) { *sym = e->u.var.sym; *idx = e->u.var.idx; }
}
static int to_int(double d) { return (int)floor(d + 0.5); }
static int32_t to_i32(double d) { return (int32_t)to_int(d); }
static int var_type(KspState *st, const Expr *e) {
  if (e && e->kind == EX_VAR) return st->p->vars[e->u.var.sym].type;
  return -1;
}
static int arr_size_of(KspState *st, const Expr *e) {
  if (e && e->kind == EX_VAR) return st->p->vars[e->u.var.sym].size;
  return 0;
}

/* ---- UI control metadata and values ---- */
static int ui_supported_kind(int k) {
  return k == KSP_UI_SLIDER || k == KSP_UI_KNOB || k == KSP_UI_SWITCH || k == KSP_UI_MENU;
}
static int ui_sym_direct(KspState *st, const Expr *e) {
  if (e && e->kind == EX_VAR) {
    int sym = e->u.var.sym;
    if (sym >= 0 && sym < st->p->nvars && st->p->vars[sym].is_ui) return sym;
  }
  return -1;
}
static int ui_sym_from_expr(KspState *st, const Expr *e) {
  int sym = ui_sym_direct(st, e);
  if (sym >= 0) return sym;
  if (e) {
    int id = to_int(eval_expr(st, e));
    if (id >= 1 && id <= st->p->nvars && st->p->vars[id - 1].is_ui) return id - 1;
  }
  return -1;
}
static int ui_sym_id(KspState *st, double idv) {
  int id = to_int(idv);
  if (id >= 1 && id <= st->p->nvars && st->p->vars[id - 1].is_ui) return id - 1;
  return -1;
}
static void ui_str_set(char **dst, const char *s) {
  if (!s) s = "";
  if (*dst && !strcmp(*dst, s)) return;
  char *n = dupstr(s);
  if (!n) return;
  free(*dst); *dst = n;
}
static double ui_var_get(const KspState *st, int sym) {
  Var *v = &st->p->vars[sym];
  if (v->base < 0) return 0;
  if (v->type == V_INT || v->type == V_IARR) return (double)st->iv[v->base];
  if (v->type == V_REAL || v->type == V_RARR) return st->rv[v->base];
  return 0;
}
static void ui_var_put(KspState *st, int sym, double val) {
  Var *v = &st->p->vars[sym];
  if (v->base < 0) return;
  if (v->type == V_INT || v->type == V_IARR) {
    double r = val >= 0 ? floor(val + 0.5) : -floor(-val + 0.5);
    st->iv[v->base] = (int)r;
  } else if (v->type == V_REAL || v->type == V_RARR) st->rv[v->base] = val;
}
static double ui_clamp(const Var *v, double value) {
  if (v->ui_kind == KSP_UI_SWITCH) return value != 0 ? 1 : 0;
  if (v->ui_kind == KSP_UI_SLIDER || v->ui_kind == KSP_UI_KNOB) {
    if (v->ui_range) {
      if (value < v->ui_lo) value = v->ui_lo;
      if (value > v->ui_hi) value = v->ui_hi;
    }
    if (v->type == V_INT || v->type == V_IARR) value = value >= 0 ? floor(value + 0.5) : -floor(-value + 0.5);
  }
  return value;
}
static void ui_mark_dirty(KspState *st, int sym) {
  if (sym >= 0 && sym < st->p->nvars && ui_supported_kind(st->p->vars[sym].ui_kind)) st->ui_dirty = 1;
}
static void ui_item_add(KspState *st, int sym, const char *label, double value, int vis) {
  KspUiCtl *c = &st->ui[sym]; int i;
  if (!label) label = "";
  for (i = 0; i < c->nitems; i++)
    if (c->item_value[i] == value && !strcmp(c->item_label[i] ? c->item_label[i] : "", label)) {
      if (c->item_vis[i] != (uint8_t)(vis != 0)) { c->item_vis[i] = (uint8_t)(vis != 0); ui_mark_dirty(st, sym); }
      return;
    }
  if (c->nitems >= c->capitems) {
    int nc = c->capitems ? c->capitems * 2 : 8;
    char **nl = realloc(c->item_label, sizeof *nl * (size_t)nc);
    if (!nl) return;
    c->item_label = nl;
    double *nv = realloc(c->item_value, sizeof *nv * (size_t)nc);
    if (!nv) return;
    c->item_value = nv;
    uint8_t *nvis = realloc(c->item_vis, (size_t)nc * sizeof *nvis);
    if (!nvis) return;
    c->item_vis = nvis; c->capitems = nc;
  }
  c->item_label[c->nitems] = dupstr(label);
  if (!c->item_label[c->nitems]) return;
  c->item_value[c->nitems] = value;
  c->item_vis[c->nitems] = (uint8_t)(vis != 0);
  c->nitems++;
  ui_mark_dirty(st, sym);
}

static int async_done(KspState *st, int ok) {
  int id = ++st->async_seq;
  if (st->p->cb_async < 0) return id;
  if (st->sync_async || st->npend >= 32) { ksp_state_async(st, id, ok ? 1 : 0); return id; }
  /* outside on init an async command returns its ID first; on async_complete runs at the next tick or wait_async */
  st->pend_id[st->npend] = id;
  st->pend_status[st->npend] = ok ? 1 : 0;
  st->npend++;
  return id;
}
static double call_builtin(KspState *st, const Expr *e) {
  const Call *c = &e->u.call; int bi = c->bi, n = c->nargs;
  double a0 = n > 0 ? eval_expr(st, c->args[0]) : 0;
  double a1 = n > 1 ? eval_expr(st, c->args[1]) : 0;
  double a2 = n > 2 ? eval_expr(st, c->args[2]) : 0;
  double a3 = n > 3 ? eval_expr(st, c->args[3]) : 0;
  KspHost *h = &st->host;
  switch (bi) {
    case BI_UNKNOWN:
      st->p->ignored_calls++;
      return 0;
    case BI_GET_UI_ID:
      if (c->sym >= 0) return c->sym + 1;
      return 0;
    case BI_INC: case BI_DEC: {
      int sym; Expr *idx; lval_get_sym(c->args[0], &sym, &idx);
      if (sym < 0) return 0;
      Var *v = &st->p->vars[sym]; int k = v->base;
      if (idx) var_index(st, sym, idx, &k);
      int delta = bi == BI_INC ? 1 : -1;
      if (v->type == V_INT || v->type == V_IARR) { st->iv[k] += delta; if (v->is_ui) ui_mark_dirty(st, sym); return (double)st->iv[k]; }
      if (v->type == V_REAL || v->type == V_RARR) { st->rv[k] += delta; if (v->is_ui) ui_mark_dirty(st, sym); return st->rv[k]; }
      return 0;
    }
    case BI_ABS: return fabs(a0);
    case BI_FLOOR: return floor(a0);
    case BI_CEIL: return ceil(a0);
    case BI_ROUND: return floor(a0 + 0.5);
    case BI_POW: return pow(a0, a1);
    case BI_SQRT: return sqrt(a0);
    case BI_SIN: return sin(a0);
    case BI_COS: return cos(a0);
    case BI_LOG: return log(a0);
    case BI_INT_TO_REAL: return a0;
    case BI_REAL_TO_INT: return (double)to_int(a0);
    case BI_INT: return (double)to_int(a0);
    case BI_REAL: return a0;
    case BI_MSB: { uint32_t u = (uint32_t)to_i32(a0); return (double)((u >> 7) & 127u); }
    case BI_LSB: { uint32_t u = (uint32_t)to_i32(a0); return (double)(u & 127u); }
    case BI_SH_LEFT: {
      uint32_t u = (uint32_t)to_i32(a0); int sh = to_int(a1);
      if (sh < 0) return 0; if (sh > 31) sh = 31;
      return (double)(int32_t)(u << sh);
    }
    case BI_SH_RIGHT: {
      uint32_t u = (uint32_t)to_i32(a0); int sh = to_int(a1);
      if (sh < 0) return 0; if (sh > 31) sh = 31;
      return (double)(int32_t)(u >> sh);
    }
    case BI_ARRAY_EQUAL: {
      if (n < 2 || var_type(st, c->args[0]) < 0 || var_type(st, c->args[1]) < 0) return 0;
      Var *va = &st->p->vars[c->args[0]->u.var.sym], *vb = &st->p->vars[c->args[1]->u.var.sym];
      if (va->size != vb->size) return 0;
      if (va->type == V_IARR && vb->type == V_IARR) {
        for (int k = 0; k < va->size; k++) if (st->iv[va->base + k] != st->iv[vb->base + k]) return 0;
        return 1;
      }
      if (va->type == V_RARR && vb->type == V_RARR) {
        for (int k = 0; k < va->size; k++) if (st->rv[va->base + k] != st->rv[vb->base + k]) return 0;
        return 1;
      }
      if (va->type == V_SARR && vb->type == V_SARR) {
        for (int k = 0; k < va->size; k++) {
          const char *sa = st->sv[va->base + k] ? st->sv[va->base + k] : "";
          const char *sb = st->sv[vb->base + k] ? st->sv[vb->base + k] : "";
          if (strcmp(sa, sb)) return 0;
        }
        return 1;
      }
      return 0;
    }
    case BI_RANDOM: {
      long lo = (long)floor(a0 + 0.5), hi = (long)floor(a1 + 0.5);
      if (hi < lo) { long t = lo; lo = hi; hi = t; }
      uint32_t x = (uint32_t)st->p->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; st->p->rng = (int)x;
      return (double)(lo + (long)(x % (uint32_t)(hi - lo + 1)));
    }
    case BI_IN_RANGE: return a0 >= a1 && a0 <= a2 ? 1 : 0;
    case BI_SEARCH: {
      if (n < 2 || var_type(st, c->args[0]) < 0) return -1;
      Var *v = &st->p->vars[c->args[0]->u.var.sym];
      double val = a1;
      if (v->type == V_IARR) { for (int k = 0; k < v->size; k++) if (st->iv[v->base + k] == (int)val) return k; }
      else if (v->type == V_RARR) { for (int k = 0; k < v->size; k++) if (st->rv[v->base + k] == val) return k; }
      else if (v->type == V_SARR) {
        Buf sb = {0}; const char *needle = expr_str(st, c->args[1], &sb);
        int found = -1;
        for (int k = 0; k < v->size; k++) {
          const char *s = st->sv[v->base + k] ? st->sv[v->base + k] : "";
          if (!strcmp(s, needle)) { found = k; break; }
        }
        free(sb.d);
        return found;
      }
      return -1;
    }
    case BI_NUM_ELEMENTS: return (double)arr_size_of(st, c->args[0]);
    case BI_SORT: {
      if (n < 2 || var_type(st, c->args[0]) < 0) return 0;
      Var *v = &st->p->vars[c->args[0]->u.var.sym]; int asc = (int)a1;
      if (v->type == V_IARR) {
        for (int i = 0; i < v->size; i++) for (int j = i + 1; j < v->size; j++) {
          int *x = &st->iv[v->base + i], *y = &st->iv[v->base + j];
          if ((asc && *x > *y) || (!asc && *x < *y)) { int t = *x; *x = *y; *y = t; }
        }
      } else if (v->type == V_RARR) {
        for (int i = 0; i < v->size; i++) for (int j = i + 1; j < v->size; j++) {
          double *x = &st->rv[v->base + i], *y = &st->rv[v->base + j];
          if ((asc && *x > *y) || (!asc && *x < *y)) { double t = *x; *x = *y; *y = t; }
        }
      } else if (v->type == V_SARR) {
        for (int i = 0; i < v->size; i++) for (int j = i + 1; j < v->size; j++) {
          const char *x = st->sv[v->base + i] ? st->sv[v->base + i] : "";
          const char *y = st->sv[v->base + j] ? st->sv[v->base + j] : "";
          int cmp = strcmp(x, y);
          if ((asc && cmp > 0) || (!asc && cmp < 0)) { char *t = st->sv[v->base + i]; st->sv[v->base + i] = st->sv[v->base + j]; st->sv[v->base + j] = t; }
        }
      }
      return 0;
    }
    case BI_PLAY_NOTE:
      if (h->play_note) return h->play_note(h->ctx, to_int(a0), to_int(a1), to_int(a2), n > 3 ? to_int(a3) : 0);
      return 0;
    case BI_NOTE_OFF: if (h->note_off) h->note_off(h->ctx, to_int(a0)); return 0;
    case BI_IGNORE_EVENT: if (h->ignore_event) h->ignore_event(h->ctx, to_int(a0)); return 0;
    case BI_CHANGE_TUNE: if (h->change_tune) h->change_tune(h->ctx, to_int(a0), a1, to_int(a2)); return 0;
    case BI_CHANGE_NOTE: {
      int id = to_int(a0), note = to_int(a1);
      if (note < 0) note = 0; if (note > 127) note = 127;
      if (h->change_note) h->change_note(h->ctx, id, a1, to_int(a2));
      if (id == st->event_id || id == -1) {
        st->event_note = note;
        if (st->cur_task) st->cur_task->event_note = note;
      }
      return 0;
    }
    case BI_CHANGE_VOL: if (h->change_vol) h->change_vol(h->ctx, to_int(a0), a1, to_int(a2)); return 0;
    case BI_CHANGE_PAN: if (h->change_pan) h->change_pan(h->ctx, to_int(a0), a1, to_int(a2)); return 0;
    case BI_FADE_IN: if (h->fade_in) h->fade_in(h->ctx, to_int(a0), a1); return 0;
    case BI_FADE_OUT: if (h->fade_out) h->fade_out(h->ctx, to_int(a0), a1); return 0;
    case BI_CHANGE_VELO: {
      int id = to_int(a0), vel = to_int(a1);
      if (vel < 1) vel = 1; if (vel > 127) vel = 127;
      if (h->change_velo) h->change_velo(h->ctx, id, vel);
      if (id == st->event_id || id == -1) {
        st->event_vel = vel;
        if (st->cur_task) st->cur_task->event_vel = vel;
      }
      return 0;
    }
    case BI_EVENT_STATUS: return h->event_status ? (double)h->event_status(h->ctx, to_int(a0)) : 0;
    case BI_GET_EVENT_IDS: {
      if (n < 1 || var_type(st, c->args[0]) != V_IARR) return 0;
      Var *v = &st->p->vars[c->args[0]->u.var.sym];
      if (h->get_event_ids) h->get_event_ids(h->ctx, &st->iv[v->base], v->size);
      else for (int k = 0; k < v->size; k++) st->iv[v->base + k] = 0;
      return 0;
    }
    case BI_GET_EVENT_PAR_ARR:
      return h->get_event_par_arr ? (double)h->get_event_par_arr(h->ctx, to_int(a0), to_int(a1), to_int(a2)) : 0;
    case BI_BY_MARKS: {
      int mask = to_int(a0);
      return (double)(-mask - 2);
    }
    case BI_SET_EVENT_MARK:
      if (h->set_event_mark) h->set_event_mark(h->ctx, to_int(a0), to_int(a1));
      return 0;
    case BI_DELETE_EVENT_MARK:
      if (h->delete_event_mark) h->delete_event_mark(h->ctx, to_int(a0), to_int(a1));
      return 0;
    case BI_GET_EVENT_MARK:
      return h->get_event_mark ? (double)h->get_event_mark(h->ctx, to_int(a0), to_int(a1)) : 0;
    case BI_STOP_WAIT: {
      int id = to_int(a0), k;
      for (k = 0; k < KSP_MAX_TASKS; k++)
        if (st->tasks[k].active && st->tasks[k].callback_id == id) st->tasks[k].active = 0;
      return 0;
    }
    case BI_ALLOW_GROUP: if (h->allow_group) h->allow_group(h->ctx, -1, to_int(a0)); return 0;
    case BI_DISALLOW_GROUP: if (h->disallow_group) h->disallow_group(h->ctx, -1, to_int(a0)); return 0;
    case BI_PURGE_GROUP: if (h->purge_group) h->purge_group(h->ctx, to_int(a0), to_int(a1)); return 0;
    case BI_SET_EVENT_PAR: if (h->set_event_par) h->set_event_par(h->ctx, to_int(a0), (int)a1, a2, n > 3 ? to_int(a3) : 0); return 0;
    case BI_SET_EVENT_PAR_ARR: if (h->set_event_par) h->set_event_par(h->ctx, to_int(a0), (int)a1, a2, to_int(a3)); return 0;
    case BI_GET_EVENT_PAR: return h->get_event_par ? h->get_event_par(h->ctx, to_int(a0), (int)a1) : 0;
    case BI_SET_ENGINE_PAR:
      if (h->set_engine_par) h->set_engine_par(h->ctx, (int)a0, a1, to_int(a2), to_int(a3), n > 4 ? to_int(eval_expr(st, c->args[4])) : -1);
      return -1;   /* Kontakt's immediate set returns -1 (scripts poll while the id is not -1) */
    case BI_GET_ENGINE_PAR: return h->get_engine_par ? h->get_engine_par(h->ctx, (int)a0, to_int(a1), to_int(a2), n > 3 ? to_int(a3) : -1) : 0;
    case BI_FIND_MOD: {
      if (!h->find_mod) return -1;
      Buf b = {0}; const char *s = expr_str(st, c->args[1], &b); int r = h->find_mod(h->ctx, to_int(a0), s); free(b.d); return r;
    }
    case BI_GET_SAMPLE_LENGTH: return h->get_sample_length ? h->get_sample_length(h->ctx, to_int(a0)) : 0;
    case BI_ZONE_SLICE_START: return h->zone_slice_start ? h->zone_slice_start(h->ctx, to_int(a0), to_int(a1)) : 0;
    case BI_GET_CC: return h->get_cc ? h->get_cc(h->ctx, to_int(a0)) : (to_int(a0) >= 0 && to_int(a0) < 128 ? st->cc[to_int(a0)] : 0);
    case BI_SET_CONTROLLER: if (h->set_controller) h->set_controller(h->ctx, to_int(a0), to_int(a1)); return 0;
    case BI_SET_KEY_PRESSED: if (h->set_key_pressed) h->set_key_pressed(h->ctx, to_int(a0), to_int(a1)); return 0;
    case BI_GET_CONTROL_PAR: case BI_GET_CONTROL_PAR_ARR: {
      int sym = (int)a0 - 1; if (sym < 0 || sym >= st->p->nvars) return 0;
      int par = (int)a1;
      Var *v = &st->p->vars[sym];
      if (v->type == V_IARR || v->type == V_RARR) {
        int idx = n > 2 ? to_int(a2) : 0; if (idx < 0) idx = 0; if (idx >= v->size) idx = v->size - 1;
        if (v->type == V_IARR) return (double)st->iv[v->base + idx];
        return st->rv[v->base + idx];
      }
      if (par == KSP_CP_HIDE && v->is_ui) return (double)st->ui[sym].hide;
      if (par == KSP_CP_MIN && v->ui_range) return v->ui_lo;
      if (par == KSP_CP_MAX && v->ui_range) return v->ui_hi;
      if (par == KSP_CP_DEFAULT_VALUE && v->is_ui && st->ui[sym].has_def) return st->ui[sym].def;
      if (par == KSP_CP_VALUE && v->is_ui) return ui_var_get(st, sym);
      if (v->type == V_INT) return (double)st->iv[v->base];
      if (v->type == V_REAL) return st->rv[v->base];
      (void)par; return 0;
    }
    case BI_SET_CONTROL_PAR: case BI_SET_CONTROL_PAR_ARR: {
      int sym = (int)a0 - 1; if (sym < 0 || sym >= st->p->nvars) return 0;
      Var *v = &st->p->vars[sym];
      if (n >= 3 && (int)a1 == KSP_CP_VALUE) {
        int idx = n > 3 ? to_int(a3) : 0;
        double val = v->is_ui ? ui_clamp(v, a2) : a2;
        if (v->type == V_IARR) { if (idx >= 0 && idx < v->size) st->iv[v->base + idx] = to_int(val); }
        else if (v->type == V_RARR) { if (idx >= 0 && idx < v->size) st->rv[v->base + idx] = val; }
        else if (v->type == V_INT) st->iv[v->base] = to_int(val);
        else if (v->type == V_REAL) st->rv[v->base] = val;
        ui_mark_dirty(st, sym);
      } else if (n >= 3 && (int)a1 == KSP_CP_HIDE && v->is_ui) {
        int h = to_int(a2);
        if (st->ui[sym].hide != h) { st->ui[sym].hide = h; ui_mark_dirty(st, sym); }
      } else if (n >= 3 && (int)a1 == KSP_CP_DEFAULT_VALUE && v->is_ui) {
        st->ui[sym].def = a2; st->ui[sym].has_def = 1;
      }
      return 0;
    }
    case BI_SET_CONTROL_PAR_STR: case BI_SET_CONTROL_PAR_STR_ARR: {
      int sym = ui_sym_id(st, a0);
      if (sym >= 0 && n >= 3 && ui_supported_kind(st->p->vars[sym].ui_kind)) {
        int par = (int)a1;
        if (par == KSP_CP_TEXT || par == KSP_CP_LABEL) {
          Buf b = {0}; const char *s = expr_str(st, c->args[2], &b);
          const char *old = st->ui[sym].label ? st->ui[sym].label : "";
          if (strcmp(old, s)) { ui_str_set(&st->ui[sym].label, s); ui_mark_dirty(st, sym); }
          free(b.d);
        }
      }
      return 0;
    }
    case BI_SET_TEXT: {
      int sym = ui_sym_from_expr(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && n > 1 && ui_supported_kind(st->p->vars[sym].ui_kind)) {
        Buf b = {0}; const char *s = expr_str(st, c->args[1], &b);
        const char *old = st->ui[sym].label ? st->ui[sym].label : "";
        if (strcmp(old, s)) { ui_str_set(&st->ui[sym].label, s); ui_mark_dirty(st, sym); }
        free(b.d);
      }
      return 0;
    }
    case BI_SET_CONTROL_HELP: {
      int sym = ui_sym_from_expr(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && n > 1 && ui_supported_kind(st->p->vars[sym].ui_kind)) {
        Buf b = {0}; const char *s = expr_str(st, c->args[1], &b);
        const char *old = st->ui[sym].help ? st->ui[sym].help : "";
        if (strcmp(old, s)) { ui_str_set(&st->ui[sym].help, s); ui_mark_dirty(st, sym); }
        free(b.d);
      }
      return 0;
    }
    case BI_HIDE_PART: {
      int sym = ui_sym_from_expr(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && n > 1) {
        int h = to_int(a1);
        if (st->ui[sym].hide != h) { st->ui[sym].hide = h; ui_mark_dirty(st, sym); }
      }
      return 0;
    }
    case BI_SET_KNOB_DEFVAL: {
      int sym = ui_sym_from_expr(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && n > 1) { st->ui[sym].def = a1; st->ui[sym].has_def = 1; }
      return 0;
    }
    case BI_ADD_MENU_ITEM: {
      int sym = ui_sym_direct(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && st->p->vars[sym].ui_kind == KSP_UI_MENU && n > 2) {
        Buf b = {0}; const char *s = expr_str(st, c->args[1], &b);
        ui_item_add(st, sym, s, a2, 1);
        free(b.d);
      }
      return 0;
    }
    case BI_SET_MENU_ITEM_STR: {
      int sym = ui_sym_direct(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && st->p->vars[sym].ui_kind == KSP_UI_MENU && n > 2) {
        int idx = to_int(a1); KspUiCtl *ctl = &st->ui[sym];
        if (idx >= 0 && idx < ctl->nitems) {
          Buf b = {0}; const char *s = expr_str(st, c->args[2], &b);
          ui_str_set(&ctl->item_label[idx], s);
          free(b.d); ui_mark_dirty(st, sym);
        }
      }
      return 0;
    }
    case BI_SET_MENU_ITEM_VISIBILITY: {
      int sym = ui_sym_direct(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && st->p->vars[sym].ui_kind == KSP_UI_MENU && n > 2) {
        int idx = to_int(a1); KspUiCtl *ctl = &st->ui[sym];
        if (idx >= 0 && idx < ctl->nitems) {
          uint8_t vis = (uint8_t)(a2 != 0);
          if (ctl->item_vis[idx] != vis) { ctl->item_vis[idx] = vis; ui_mark_dirty(st, sym); }
        }
      }
      return 0;
    }
    case BI_SET_SCRIPT_TITLE: {
      if (n > 0) {
        Buf b = {0}; const char *s = expr_str(st, c->args[0], &b);
        if (!st->ui_title || strcmp(st->ui_title, s)) { ui_str_set(&st->ui_title, s); st->ui_dirty = 1; }
        free(b.d);
      }
      return 0;
    }
    case BI_SET_LISTENER: {
      int sig = (int)a0, val = to_int(a1);
      if (sig == 1) { st->timer_ms_set = val > 0; st->timer_ms_us = val; if (st->timer_ms_set) st->next_ms_timer = st->now_us + (double)val; }
      else if (sig == 2) { st->timer_beat_set = val > 0; st->timer_beat_ticks = val; }
      return 0;
    }
    case BI_CHANGE_LISTENER_PAR: {
      int sig = (int)a0, val = to_int(a1);
      if (sig == 1) { st->timer_ms_set = val > 0; if (st->timer_ms_set) { st->timer_ms_us = val; st->next_ms_timer = st->now_us + val; } }
      return 0;
    }
    case BI_WAIT_ASYNC: {
      int id = to_int(a0), i;
      for (i = 0; i < st->npend; i++) {
        if (st->pend_id[i] != id) continue;
        int status = st->pend_status[i];
        memmove(&st->pend_id[i], &st->pend_id[i + 1], sizeof st->pend_id[0] * (size_t)(st->npend - i - 1));
        memmove(&st->pend_status[i], &st->pend_status[i + 1], sizeof st->pend_status[0] * (size_t)(st->npend - i - 1));
        st->npend--;
        ksp_state_async(st, id, status);
        break;
      }
      /* an invalid or already finished ID continues at once */
      return 0;
    }
    case BI_LOAD_ARRAY_STR: case BI_SAVE_ARRAY_STR: {
      int sym = -1; int ok = 0;
      if (n > 0 && c->args[0]->kind == EX_VAR) sym = c->args[0]->u.var.sym;
      if (sym >= 0 && sym < st->p->nvars) {
        Buf b = {0}; const char *path = n > 1 ? expr_str(st, c->args[1], &b) : "";
        Var *v = &st->p->vars[sym];
        if (bi == BI_LOAD_ARRAY_STR) ok = nka_read_array(st, v, path);
        else ok = nka_write_array(st, v, path);
        if (ok && v->is_ui) ui_mark_dirty(st, sym);
        free(b.d);
      }
      return (double)async_done(st, ok);
    }
    case BI_LOAD_ARRAY: case BI_SAVE_ARRAY: {
      int sym = -1, ok = 0, is_save = bi == BI_SAVE_ARRAY;
      int mode = n > 1 ? to_int(a1) : 0;
      if (n > 0 && c->args[0]->kind == EX_VAR) sym = c->args[0]->u.var.sym;
      if (sym >= 0 && sym < st->p->nvars && mode >= 0 && mode <= 2) {
        Var *v = &st->p->vars[sym];
        const char *vn = v->name;
        const char *base = (vn[0] == '$' || vn[0] == '%' || vn[0] == '~' || vn[0] == '?' ||
                            vn[0] == '@' || vn[0] == '!') ? vn + 1 : vn;
        char fname[192];
        snprintf(fname, sizeof fname, "%s.nka", base);
        if (h->resolve_array) {
          char path[1024]; unsigned char *bytes = NULL; int blen = 0;
          int r = h->resolve_array(h->ctx, mode, is_save, fname, path, (int)sizeof path, &bytes, &blen);
          if (r == 1 && path[0]) ok = is_save ? nka_write_array(st, v, path) : nka_read_array(st, v, path);
          else if (r == 2 && bytes && !is_save) { ok = nka_read_array_bytes(st, v, bytes, blen); free(bytes); }
        }
        if (ok && v->is_ui) ui_mark_dirty(st, sym);
      }
      return (double)async_done(st, ok);
    }
    case BI_LOAD_IR_SAMPLE: {
      Buf b = {0};
      const char *name = n > 0 ? expr_str(st, c->args[0], &b) : "";
      int slot = n > 1 ? to_int(a1) : 0, bus = n > 2 ? to_int(a2) : 0;
      int ok = h->load_ir ? h->load_ir(h->ctx, name, slot, bus) : 0;
      free(b.d);
      return (double)async_done(st, ok);
    }
    case BI_ATTACH_ZONE: {
      int sym = ui_sym_from_expr(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && n > 1 && st->wf_zone) {
        st->wf_zone[sym] = to_int(a1);
        st->wf_flags[sym] = n > 2 ? to_int(a2) : 0;
      }
      return 0;
    }
    case BI_SET_UI_WF_PROPERTY: {
      int sym = ui_sym_from_expr(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && n > 3) {
        int prop = to_int(a1), idx = to_int(a2), i;
        for (i = 0; i < st->nwf; i++)
          if (st->wf[i].sym == sym && st->wf[i].prop == prop && st->wf[i].idx == idx) {
            st->wf[i].val = a3; return 0;
          }
        if (st->nwf < KSP_MAX_WF_PROPS) {
          st->wf[st->nwf].sym = sym; st->wf[st->nwf].prop = prop;
          st->wf[st->nwf].idx = idx; st->wf[st->nwf].val = a3; st->nwf++;
        }
        if (prop == const_lookup("$UI_WF_PROP_FLAGS") && st->wf_flags) st->wf_flags[sym] = to_int(a3);
      }
      return 0;
    }
    case BI_GET_UI_WF_PROPERTY: {
      int sym = ui_sym_from_expr(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && n > 2) {
        int prop = to_int(a1), idx = to_int(a2), i;
        for (i = 0; i < st->nwf; i++)
          if (st->wf[i].sym == sym && st->wf[i].prop == prop && st->wf[i].idx == idx)
            return st->wf[i].val;
        if (prop == const_lookup("$UI_WF_PROP_FLAGS") && st->wf_flags) return (double)st->wf_flags[sym];
      }
      return 0;
    }
    case BI_SET_KEY_COLOR: {
      int key = to_int(a0);
      if (key >= 0 && key < 128) st->key_color[key] = to_int(a1);
      return 0;
    }
    case BI_GET_KEY_COLOR: {
      int key = to_int(a0);
      return key >= 0 && key < 128 ? (double)st->key_color[key] : 0;
    }
    case BI_SET_KEY_TYPE: {
      int key = to_int(a0);
      if (key >= 0 && key < 128) st->key_type[key] = to_int(a1);
      return 0;
    }
    case BI_GET_KEY_TYPE: {
      int key = to_int(a0);
      return key >= 0 && key < 128 ? (double)st->key_type[key] : 0;
    }
    case BI_SET_NOTE_CONTROLLER:
      if (h->set_note_controller) h->set_note_controller(h->ctx, to_int(a0), to_int(a1), to_int(a2));
      return 0;
    case BI_READ_PERSISTENT_VAR:
      if (n > 0 && c->args[0]->kind == EX_VAR && h->persist_get) {
        Var *v = &st->p->vars[c->args[0]->u.var.sym];
        const char *rec = h->persist_get(h->ctx, v->name);
        if (rec) ksp_state_apply_record(st, rec, (int)strlen(rec));
      }
      return 0;
    case BI_GET_FOLDER: return 0;
    case BI_OUTPUT_CHANNEL_NAME: return 0;
    case BI_FIND_GROUP: case BI_GET_GROUP_IDX: {
      Buf kb = {0};
      const char *nm = n > 0 ? expr_str(st, c->args[0], &kb) : "";
      int r = h->find_group ? h->find_group(h->ctx, nm) : -1;
      free(kb.d);
      return (double)r;
    }
    case BI_GROUP_NAME: return 0;
    case BI_GET_PURGE_STATE:
      return h->get_purge_state ? (double)h->get_purge_state(h->ctx, to_int(a0)) : 1.0;
    case BI_GET_MOD_IDX: {
      Buf kb = {0};
      const char *nm = n > 1 ? expr_str(st, c->args[1], &kb) : "";
      int r = h->find_mod ? h->find_mod(h->ctx, to_int(a0), nm) : -1;
      free(kb.d);
      return (double)r;
    }
    case BI_GET_TARGET_IDX: return -1;
    case BI_PGS_KEY_EXISTS: {
      Buf kb = {0};
      const char *key = n > 0 ? expr_str(st, c->args[0], &kb) : "";
      int r = h->pgs_exists ? h->pgs_exists(h->ctx, key) : 0;
      free(kb.d);
      return (double)r;
    }
    case BI_SET_MENU_ITEM_VALUE: {
      int sym = ui_sym_from_expr(st, n > 0 ? c->args[0] : NULL);
      if (sym >= 0 && st->p->vars[sym].ui_kind == KSP_UI_MENU && n > 2) {
        int idx = to_int(a1);
        if (idx >= 0 && idx < st->ui[sym].nitems) {
          st->ui[sym].item_value[idx] = a2;
          ui_mark_dirty(st, sym);
        }
      }
      return 0;
    }
    case BI_PGS_CREATE_KEY: case BI_PGS_CREATE_STR_KEY: case BI_PGS_GET_KEY_VAL:
    case BI_PGS_SET_KEY_VAL: case BI_PGS_SET_STR_KEY_VAL: {
      Buf kb = {0};
      const char *key = n > 0 ? expr_str(st, c->args[0], &kb) : "";
      if (bi == BI_PGS_CREATE_KEY) {
        if (h->pgs_create) h->pgs_create(h->ctx, key, n > 1 ? to_int(a1) : 1, 0);
      } else if (bi == BI_PGS_CREATE_STR_KEY) {
        if (h->pgs_create) h->pgs_create(h->ctx, key, 1, 1);
      } else if (bi == BI_PGS_GET_KEY_VAL) {
        double r = h->pgs_get ? (double)h->pgs_get(h->ctx, key, n > 1 ? to_int(a1) : 0) : 0;
        free(kb.d);
        return r;
      } else if (bi == BI_PGS_SET_KEY_VAL) {
        if (h->pgs_set) h->pgs_set(h->ctx, key, n > 1 ? to_int(a1) : 0, n > 2 ? a2 : 0);
      } else {
        Buf vb = {0};
        const char *val = n > 1 ? expr_str(st, c->args[1], &vb) : "";
        if (h->pgs_set_str) h->pgs_set_str(h->ctx, key, val);
        free(vb.d);
      }
      free(kb.d);
      return 0;
    }
    case BI_PGS_GET_STR_KEY_VAL: return 0;
    case BI_MS_TO_TICKS: return a0 * 0.00192; /* 960 ticks per quarter at 120 bpm, and the input is microseconds */
    case BI_TICKS_TO_MS: return a0 / 0.00192;
    case BI_GET_ENGINE_PAR_DISP: case BI_GET_ENGINE_PAR_DISP_EXT: return 0;
    case BI_SET_TABLE_STEPS_SHOWN: case BI_MOVE_CONTROL_PX:
    case BI_MAKE_PERSISTENT: case BI_SET_KNOB_LABEL: case BI_SET_KNOB_UNIT: case BI_MOVE_CONTROL:
    case BI_SHOW_LIBRARY_TAB:
    case BI_MESSAGE: case BI_SET_UI_HEIGHT_PX: case BI_SET_UI_WIDTH_PX: case BI_SET_UI_HEIGHT:
    case BI_SET_SKIN_OFFSET: case BI_SET_KEY_PRESSED_SUPPORT: case BI_MAKE_PERFVIEW:
    case BI_MF_INSERT_EVENT: case BI_MF_RESET: case BI_MF_SET_BUFFER_SIZE:
    case BI_MF_SET_EXPORT_AREA: case BI_SET_CONTROLLER_SEQ: case BI_SET_TEXT_ARRAY: case BI_GET_FONT_ID:
    case BI_CURVE_GUI: case BI_NUM_SLICES_ZONE: case BI_SET_CONDITION: case BI_ADD_TEXT_LINE:
    case BI_ATTACH_LEVEL_METER: case BI_LOAD_PERFORMANCE_VIEW:
    case BI_SET_SNAPSHOT_TYPE: case BI_RESET_RLS_TRIG: case BI_GET_CONTROL_PAR_STR_ARR:
      return 0;
  }
  return 0;
}

/* ------------------------- statement/runtime ------------------------- */
static int task_run(KspState *st, Task *t, double now_us);

static void set_var_from_expr(KspState *st, int sym, const Expr *idx, const Expr *rhs) {
  if (sym < 0 || sym >= st->p->nvars) return;
  Var *v = &st->p->vars[sym]; int k = v->base;
  if (idx) var_index(st, sym, idx, &k);
  if (v->type == V_INT || v->type == V_IARR) {
    double d = eval_expr(st, rhs);
    if (v->is_ui) d = ui_clamp(v, d);
    st->iv[k] = (int)d;
  } else if (v->type == V_REAL || v->type == V_RARR) {
    double d = eval_expr(st, rhs);
    if (v->is_ui) d = ui_clamp(v, d);
    st->rv[k] = d;
  } else if (v->type == V_STR || v->type == V_SARR) {
    Buf tmp = {0};
    const char *str = expr_str(st, rhs, &tmp);
    char *s = dupstr(str);
    free(tmp.d);
    free(st->sv[k]); st->sv[k] = s;
  }
  if (v->is_ui) ui_mark_dirty(st, sym);
}

static double wait_arg(KspState *st, const Expr *e) {
  double d = eval_expr(st, e);
  if (d < 0) d = 0;
  return d; /* KSP wait() takes microseconds */
}

static int task_run(KspState *st, Task *t, double now_us) {
  KspProg *p = st->p;
  Task *prev_task = st->cur_task;
  int guard = 0;
  if (!t->active) return 0;
  st->cur_task = t;
  for (;;) {
    if (t->pc < 0 || t->pc >= p->ncode) { t->active = 0; st->cur_task = prev_task; return 0; }
    Ins *in = &p->code[t->pc];
    st->event_note = t->event_note; st->event_vel = t->event_vel; st->event_id = t->event_id;
    st->cur_control_idx = t->control_idx;
    if (t->cc_num >= 0) st->ev_cc_num = t->cc_num;
    if (t->poly_note >= 0) st->ev_poly_num = t->poly_note;
    if (t->rpn_kind == 1) { st->ev_rpn_addr = t->rpn_addr; st->ev_rpn_value = t->rpn_val; }
    else if (t->rpn_kind == 2) { st->ev_nrpn_addr = t->rpn_addr; st->ev_nrpn_value = t->rpn_val; }
    if (t->nc_num >= 0) { st->ev_nc_num = t->nc_num; st->ev_nc_note = t->nc_note; st->ev_nc_val = t->nc_val; }
    if (t->signal) st->ev_signal = t->signal;
    if (t->async_id) { st->ev_async_id = t->async_id; st->ev_async_status = t->async_status; }
    if (++guard > 20000000) { t->active = 0; st->cur_task = prev_task; return 0; }
    switch (in->op) {
      case I_ASSIGN:
        set_var_from_expr(st, in->a, in->idx, in->e);
        t->pc++; break;
      case I_EVAL:
        st->event_note = t->event_note; st->event_vel = t->event_vel; st->event_id = t->event_id;
        eval_expr(st, in->e);
        t->pc++; break;
      case I_JMP:
        t->pc = in->a; break;
      case I_JZ:
        t->pc = truth(st, in->e) ? t->pc + 1 : in->a; break;
      case I_CALL: {
        if (in->fn < 0 || in->fn >= p->nfuncs) { t->pc++; break; }
        if (t->sp >= KSP_MAX_FRAMES) { t->active = 0; st->cur_task = prev_task; return 0; }
        t->fr[t->sp++].ret_pc = t->pc + 1;
        t->pc = p->funcs[in->fn].entry;
        break;
      }
      case I_RET:
        if (t->sp) t->pc = t->fr[--t->sp].ret_pc;
        else { t->active = 0; st->cur_task = prev_task; return 0; }
        break;
      case I_WAIT: {
        double us = wait_arg(st, in->e);
        t->wake_us = now_us + (us > 0 ? us : 1.0);
        t->pc++;
        st->cur_task = prev_task;
        return 1; /* suspended */
      }
      case I_EXIT:
        t->active = 0; st->cur_task = prev_task; return 0;
      default:
        t->pc++; break;
    }
  }
}

static Task *task_new(KspState *st) {
  for (int i = 0; i < KSP_MAX_TASKS; i++) if (!st->tasks[i].active) {
    memset(&st->tasks[i], 0, sizeof st->tasks[i]); st->tasks[i].active = 1; st->tasks[i].pc = -1;
    st->tasks[i].cc_num = -1; st->tasks[i].async_id = 0;
    st->tasks[i].poly_note = -1; st->tasks[i].rpn_kind = 0; st->tasks[i].nc_num = -1;
    st->tasks[i].callback_id = ++st->next_callback_id;
    return &st->tasks[i];
  }
  return NULL;
}
static void spawn_callback(KspState *st, int code, int note, int vel, int event_id, int cc, int ccval, int sig) {
  if (code < 0) return;
  Task *t = task_new(st);
  if (!t) return;
  t->pc = code; t->event_note = note; t->event_vel = vel; t->event_id = event_id; t->cc = cc; t->cc_val = ccval; t->signal = sig;
  t->cc_num = cc; t->control_idx = st->pending_control_idx;
  /* context for builtins while this runs */
  if (!st->in_callback) {
    int on = st->event_note, ov = st->event_vel, oe = st->event_id;
    st->event_note = note; st->event_vel = vel; st->event_id = event_id;
    task_run(st, t, st->now_us);
    if (!t->active) { st->event_note = on; st->event_vel = ov; st->event_id = oe; }
  }
}

/* ---------------- UI controls: runtime queries and changes ---------------- */
int ksp_prog_var_count(const KspProg *p) { return p ? p->nvars : 0; }
int ksp_prog_var_info(const KspProg *p, int sym, const char **name, int *type, int *is_int,
                      int *ui_kind, double *lo, double *hi, double *step) {
  if (!p || sym < 0 || sym >= p->nvars) return 0;
  const Var *v = &p->vars[sym];
  if (name) *name = v->name;
  if (type) *type = v->type;
  if (is_int) *is_int = (v->type == V_INT || v->type == V_IARR);
  if (ui_kind) *ui_kind = v->ui_kind;
  if (lo) *lo = v->ui_lo;
  if (hi) *hi = v->ui_hi;
  if (step) *step = v->ui_step;
  return 1;
}
int ksp_prog_find_var(const KspProg *p, const char *name) {
  if (!p || !name) return -1;
  for (int i = 0; i < p->nvars; i++) if (!strcmp(p->vars[i].name, name)) return i;
  return -1;
}
const char *ksp_state_ui_label(const KspState *st, int sym) {
  return (st && st->ui && sym >= 0 && sym < st->p->nvars) ? st->ui[sym].label : NULL;
}
const char *ksp_state_ui_help(const KspState *st, int sym) {
  return (st && st->ui && sym >= 0 && sym < st->p->nvars) ? st->ui[sym].help : NULL;
}
int ksp_state_ui_hide(const KspState *st, int sym) {
  return (st && st->ui && sym >= 0 && sym < st->p->nvars) ? st->ui[sym].hide : 0;
}
int ksp_state_ui_item_count(const KspState *st, int sym) {
  return (st && st->ui && sym >= 0 && sym < st->p->nvars) ? st->ui[sym].nitems : 0;
}
int ksp_state_ui_item_at(const KspState *st, int sym, int index, const char **label, double *value,
                         int *visible) {
  if (!st || !st->ui || sym < 0 || sym >= st->p->nvars) return 0;
  KspUiCtl *c = &st->ui[sym];
  if (index < 0 || index >= c->nitems) return 0;
  if (label) *label = c->item_label[index] ? c->item_label[index] : "";
  if (value) *value = c->item_value[index];
  if (visible) *visible = c->item_vis[index] != 0;
  return 1;
}
double ksp_state_ui_value(const KspState *st, int sym) {
  if (!st || sym < 0 || sym >= st->p->nvars) return 0;
  return ui_var_get(st, sym);
}
int ksp_state_ui_set_value(KspState *st, int sym, double value, int fire) {
  if (!st || sym < 0 || sym >= st->p->nvars) return 0;
  Var *v = &st->p->vars[sym];
  if (!ui_supported_kind(v->ui_kind)) return 0;
  if (value != value) return 0;
  double nv = ui_clamp(v, value);
  double old = ui_var_get(st, sym);
  if (nv != old || (fire && st->p->cb_ui && st->p->cb_ui[sym] >= 0)) {
    ui_var_put(st, sym, nv);
    st->ui_dirty = 1;
    if (fire) {
      st->pending_control_idx = sym + 1;
      if (st->p->cb_ui && st->p->cb_ui[sym] >= 0) {
        spawn_callback(st, st->p->cb_ui[sym], 0, 0, 0, -1, 0, 0);
      }
      if (st->p->cb_ui_all >= 0) spawn_callback(st, st->p->cb_ui_all, 0, 0, 0, -1, 0, 0);
      st->pending_control_idx = 0;
    }
  }
  return 1;
}
const char *ksp_state_ui_title(const KspState *st) {
  return (st && st->ui_title) ? st->ui_title : "";
}
int ksp_state_take_ui_dirty(KspState *st) {
  if (!st || !st->ui_dirty) return 0;
  st->ui_dirty = 0; return 1;
}

/* ---------------- public compile ---------------- */
static void free_prog(KspProg *p) {
  if (!p) return;
  for (int i = 0; i < p->nvars; i++) {
    Var *v = &p->vars[i];
    free(v->name); free(v->size_expr); free(v->init_expr); free(v->ui_args);
    free(v->def_ints); free(v->def_reals); free(v->def_str);
  }
  free(p->vars); free(p->cb_ui);
  for (int i = 0; i < p->nfuncs; i++) free(p->funcs[i].name);
  free(p->funcs);
  for (int i = 0; i < p->nlines; i++) free(p->lines[i]);
  free(p->lines); free(p->line_no);
  free(p->def_int); free(p->def_real);
  for (int i = 0; i < p->nstr; i++) free(p->def_str ? p->def_str[i] : NULL);
  free(p->def_str);
  free(p->code);
  arena_free(&p->ast); arena_free(&p->code_arena);
  free(p);
}
void ksp_prog_free(KspProg *p) { free_prog(p); }

KspProg *ksp_compile(const char *source, char *err, int errcap) {
  KspProg *p = calloc(1, sizeof *p);
  if (!p) { if (err && errcap) snprintf(err, errcap, "out of memory"); return NULL; }
  p->rng = 0x12345678;
  p->cb_init = p->cb_note = p->cb_release = p->cb_ctrl = p->cb_listener = p->cb_persist = p->cb_async = p->cb_timer = p->cb_pgs = -1;
  p->cb_poly = p->cb_rpn = p->cb_nrpn = p->cb_note_ctrl = -1;
  p->cb_ui_all = p->cb_ui_update = -1;
  if (!preprocess(p, source ? source : "", err, errcap)) { free_prog(p); return NULL; }
  if (!parse_declarations(p)) { free_prog(p); return NULL; }
  if (!resolve_declarations(p)) { free_prog(p); return NULL; }
  p->cb_ui = malloc(sizeof *p->cb_ui * (size_t)(p->nvars ? p->nvars : 1));
  if (!p->cb_ui) { free_prog(p); return NULL; }
  for (int bi = 0; bi < p->nvars; bi++) p->cb_ui[bi] = -1;
  /* register every function name first, so a callback may call a function declared later in the file */
  for (int line = 0; line < p->nlines; ) {
    char *s = p->lines[line]; char w[32]; line_word(s, w, sizeof w);
    if (!strcmp(w, "function")) {
      const char *rest = s + 8; while (*rest == ' ' || *rest == '\t') rest++;
      char nm[64]; int n = 0; while (identc((unsigned char)*rest) && n + 1 < (int)sizeof nm) nm[n++] = *rest++;
      nm[n] = 0;
      int end = line + 1;
      while (end < p->nlines) { if (!strncmp(p->lines[end], "end function", 12)) break; end++; }
      int found = 0;
      for (int k = 0; k < p->nfuncs; k++) if (!strcmp(p->funcs[k].name, nm)) { found = 1; break; }
      if (!found && *nm) {
        if (!grow((void **)&p->funcs, &p->capfuncs, p->nfuncs + 1, sizeof *p->funcs)) { free_prog(p); return NULL; }
        Func *nf = &p->funcs[p->nfuncs++];
        memset(nf, 0, sizeof *nf);
        nf->name = dupstr(nm); nf->entry = -1; nf->end = -1;
      }
      line = end + 1;
      continue;
    }
    line++;
  }
  /* collect top-level functions and callbacks, then compile each body */
  int i = 0, line;
  for (line = 0; line < p->nlines; ) {
    char *s = p->lines[line]; char w[32]; line_word(s, w, sizeof w);
    if (!strcmp(w, "on")) {
      const char *rest = s + 2; while (*rest == ' ' || *rest == '\t') rest++;
      char cb[64]; int n = 0; while (identc((unsigned char)*rest) && n + 1 < (int)sizeof cb) cb[n++] = *rest++;
      cb[n] = 0;
      int start = line + 1; int end = start;
      while (end < p->nlines) {
        char *e = p->lines[end]; if (line_is(e, "end on") && e[0] == 'e') break;
        end++;
      }
      int compile_it = !_stricmp(cb, "init") || !_stricmp(cb, "note") || !_stricmp(cb, "release") ||
                       !_stricmp(cb, "controller") || !_stricmp(cb, "listener") ||
                       !_stricmp(cb, "persistence_changed") || !_stricmp(cb, "pgs_changed") ||
                       !_stricmp(cb, "async_complete") || !_stricmp(cb, "timer") ||
                       !_stricmp(cb, "poly_at") || !_stricmp(cb, "rpn") || !_stricmp(cb, "nrpn") ||
                       !_stricmp(cb, "note_controller") ||
                       !_stricmp(cb, "ui_control") || !_stricmp(cb, "ui_controls") ||
                       !_stricmp(cb, "ui_update");
      if (compile_it) {
        int saved_n = p->nlines;
        /* temporarily hide the terminator from parse_block by passing end */
        int ip = start;
        Stmt *body = parse_block(p, &ip, end, 0);
        int entry = p->ncode;
        compile_stmt(p, body);
        Ins ret; memset(&ret, 0, sizeof ret); ret.op = I_RET; emit(p, ret);
        if (!_stricmp(cb, "init")) p->cb_init = entry;
        else if (!_stricmp(cb, "note")) p->cb_note = entry;
        else if (!_stricmp(cb, "release")) p->cb_release = entry;
        else if (!_stricmp(cb, "controller")) p->cb_ctrl = entry;
        else if (!_stricmp(cb, "listener")) p->cb_listener = entry;
        else if (!_stricmp(cb, "poly_at")) p->cb_poly = entry;
        else if (!_stricmp(cb, "rpn")) p->cb_rpn = entry;
        else if (!_stricmp(cb, "nrpn")) p->cb_nrpn = entry;
        else if (!_stricmp(cb, "note_controller")) p->cb_note_ctrl = entry;
        else if (!_stricmp(cb, "persistence_changed")) p->cb_persist = entry;
        else if (!_stricmp(cb, "pgs_changed")) p->cb_pgs = entry;
        else if (!_stricmp(cb, "async_complete")) p->cb_async = entry;
        else if (!_stricmp(cb, "timer")) p->cb_timer = entry;
        else if (!_stricmp(cb, "ui_controls")) p->cb_ui_all = entry;
        else if (!_stricmp(cb, "ui_update")) p->cb_ui_update = entry;
        else if (!_stricmp(cb, "ui_control")) {
          const char *r = rest;
          while (*r == ' ' || *r == '\t') r++;
          if (*r == '(') r++;
          while (*r == ' ' || *r == '\t') r++;
          if (*r == '$' || *r == '%' || *r == '~' || *r == '?' || *r == '@' || *r == '!') {
            char vn[160]; int vn_n = 0; vn[vn_n++] = *r++;
            while (identc((unsigned char)*r) && vn_n + 1 < (int)sizeof vn) vn[vn_n++] = *r++;
            vn[vn_n] = 0;
            Var *v = find_var(p, vn);
            if (v) p->cb_ui[v - p->vars] = entry;
          }
        }
        (void)saved_n;
      }
      line = end + 1;
      continue;
    }
    if (!strcmp(w, "function")) {
      const char *rest = s + 8; while (*rest == ' ' || *rest == '\t') rest++;
      char nm[64]; int n = 0; while (identc((unsigned char)*rest) && n + 1 < (int)sizeof nm) nm[n++] = *rest++;
      nm[n] = 0;
      int start = line + 1, end = start;
      while (end < p->nlines) { if (!strncmp(p->lines[end], "end function", 12)) break; end++; }
      int fi = -1;
      for (int k = 0; k < p->nfuncs; k++) if (!strcmp(p->funcs[k].name, nm)) { fi = k; break; }
      if (fi < 0) {
        if (!grow((void **)&p->funcs, &p->capfuncs, p->nfuncs + 1, sizeof *p->funcs)) { free_prog(p); return NULL; }
        fi = p->nfuncs++;
        memset(&p->funcs[fi], 0, sizeof p->funcs[fi]);
        p->funcs[fi].name = dupstr(nm); p->funcs[fi].entry = -1; p->funcs[fi].end = -1;
      }
      int ip = start;
      Stmt *body = parse_block(p, &ip, end, 0);
      p->funcs[fi].entry = p->ncode;
      compile_stmt(p, body);
      Ins ret; memset(&ret, 0, sizeof ret); ret.op = I_RET; emit(p, ret);
      p->funcs[fi].end = p->ncode;
      line = end + 1;
      continue;
    }
    line++;
  }
  /* default inactive callbacks */
  if (p->cb_init < 0) p->cb_init = -1;
  if (err && errcap) err[0] = 0;
  return p;
}

int ksp_prog_has_callback(const KspProg *p, const char *name) {
  if (!p) return 0;
  if (!_stricmp(name, "note")) return p->cb_note >= 0;
  if (!_stricmp(name, "release")) return p->cb_release >= 0;
  if (!_stricmp(name, "controller")) return p->cb_ctrl >= 0;
  if (!_stricmp(name, "listener")) return p->cb_listener >= 0;
  if (!_stricmp(name, "poly_at")) return p->cb_poly >= 0;
  if (!_stricmp(name, "rpn")) return p->cb_rpn >= 0;
  if (!_stricmp(name, "nrpn")) return p->cb_nrpn >= 0;
  if (!_stricmp(name, "note_controller")) return p->cb_note_ctrl >= 0;
  if (!_stricmp(name, "init")) return p->cb_init >= 0;
  if (!_stricmp(name, "persistence_changed")) return p->cb_persist >= 0;
  if (!_stricmp(name, "pgs_changed")) return p->cb_pgs >= 0;
  if (!_stricmp(name, "async_complete")) return p->cb_async >= 0;
  if (!_stricmp(name, "ui_controls")) return p->cb_ui_all >= 0;
  if (!_stricmp(name, "ui_update")) return p->cb_ui_update >= 0;
  return 0;
}

/* ---------------- state ---------------- */
static void ui_state_clear(KspState *st) {
  if (st->ui) {
    for (int i = 0; i < st->p->nvars; i++) {
      KspUiCtl *c = &st->ui[i];
      free(c->label); free(c->help);
      for (int j = 0; j < c->nitems; j++) free(c->item_label[j]);
      free(c->item_label); free(c->item_value); free(c->item_vis);
    }
    memset(st->ui, 0, sizeof *st->ui * (size_t)st->p->nvars);
  }
  free(st->ui_title); st->ui_title = NULL;
  st->ui_dirty = 0;
}

KspState *ksp_state_new(KspProg *p, const KspHost *host) {
  KspState *st = calloc(1, sizeof *st);
  if (!st) return NULL;
  st->p = p;
  if (host) st->host = *host;
  if (p->nvars) {
    st->ui = calloc((size_t)p->nvars, sizeof *st->ui); if (!st->ui) goto oom;
    st->wf_zone = malloc((size_t)p->nvars * sizeof *st->wf_zone); if (!st->wf_zone) goto oom;
    st->wf_flags = calloc((size_t)p->nvars, sizeof *st->wf_flags); if (!st->wf_flags) goto oom;
    for (int wi = 0; wi < p->nvars; wi++) st->wf_zone[wi] = -1;
  }
  if (p->nint) { st->iv = malloc((size_t)p->nint * sizeof *st->iv); if (!st->iv) goto oom; memcpy(st->iv, p->def_int, (size_t)p->nint * sizeof *st->iv); }
  if (p->nreal) { st->rv = malloc((size_t)p->nreal * sizeof *st->rv); if (!st->rv) goto oom; memcpy(st->rv, p->def_real, (size_t)p->nreal * sizeof *st->rv); }
  if (p->nstr) {
    st->sv = calloc((size_t)p->nstr, sizeof *st->sv); if (!st->sv) goto oom;
    for (int i = 0; i < p->nstr; i++) st->sv[i] = dupstr(p->def_str && p->def_str[i] ? p->def_str[i] : "");
  }
  /* on init runs with the defaults before a snapshot's persistent values are applied */
  if (p->cb_init >= 0) {
    Task *t = task_new(st);
    st->sync_async = 1;
    if (t) { t->pc = p->cb_init; st->in_callback = 1; task_run(st, t, st->now_us); st->in_callback = 0; }
    st->sync_async = 0;
  }
  if (p->cb_ui_update >= 0) {
    Task *t = task_new(st); if (t) { t->pc = p->cb_ui_update; st->in_callback = 1; task_run(st, t, st->now_us); st->in_callback = 0; }
  }
  st->ui_dirty = 1;
  return st;
oom:
  ksp_state_free(st); return NULL;
}
void ksp_state_free(KspState *st) {
  if (!st) return;
  ui_state_clear(st); free(st->ui);
  free(st->wf_zone); free(st->wf_flags);
  if (st->sv) { for (int i = 0; i < st->p->nstr; i++) free(st->sv[i]); free(st->sv); }
  free(st->iv); free(st->rv); free(st);
}

void ksp_state_clear_state(KspState *st) {
  KspProg *p = st->p;
  if (p->nint) memcpy(st->iv, p->def_int, (size_t)p->nint * sizeof *st->iv);
  if (p->nreal) memcpy(st->rv, p->def_real, (size_t)p->nreal * sizeof *st->rv);
  if (p->nstr) for (int i = 0; i < p->nstr; i++) { free(st->sv[i]); st->sv[i] = dupstr(p->def_str && p->def_str[i] ? p->def_str[i] : ""); }
  ui_state_clear(st);
  memset(st->tasks, 0, sizeof st->tasks);
  memset(st->keydown, 0, sizeof st->keydown);
  memset(st->cc, 0, sizeof st->cc);
  st->note_held = 0; st->timer_ms_set = st->timer_beat_set = 0;
  if (p->cb_init >= 0) {
    Task *t = task_new(st); if (t) { t->pc = p->cb_init; st->in_callback = 1; task_run(st, t, st->now_us); st->in_callback = 0; }
  }
  if (p->cb_ui_update >= 0) {
    Task *t = task_new(st); if (t) { t->pc = p->cb_ui_update; st->in_callback = 1; task_run(st, t, st->now_us); st->in_callback = 0; }
  }
  st->ui_dirty = 1;
}

int ksp_state_apply_record(KspState *st, const char *text, int len) {
  if (!st || !text || len < 1) return 0;
  char sig = text[0]; int j = 1;
  while (j < len && (isalnum((unsigned char)text[j]) || text[j] == '_')) j++;
  if (j <= 1) return 0;
  char name[160]; if (j >= (int)sizeof name) j = sizeof name - 1;
  memcpy(name, text, (size_t)j); name[j] = 0;
  Var *v = find_var(st->p, name);
  if (!v) return 0;
  const char *val = text + j; int vl = len - j;
  while (vl > 0 && (*val == ' ' || *val == '\t')) { val++; vl--; }
  if (sig == '$' || sig == '%' || sig == '~' || sig == '?') {
    int at = 0;
    for (int i = 0; i < vl && at < v->size; ) {
      while (i < vl && (val[i] == ' ' || val[i] == '\t' || val[i] == '\n' || val[i] == '\r')) i++;
      if (i >= vl) break;
      char *ep; double d = strtod(val + i, &ep);
      if (ep == val + i) { i++; continue; }
      i = (int)(ep - val);
      if (v->type == V_INT || v->type == V_IARR) st->iv[v->base + at] = (int)d;
      else st->rv[v->base + at] = d;
      at++;
    }
    if (at == 0) return 0;
    /* KSP's snapshot writer omits trailing repeats; fill them with the last value */
    for (int k = at; k < v->size; k++) {
      if (v->type == V_INT || v->type == V_IARR) st->iv[v->base + k] = st->iv[v->base + at - 1];
      else st->rv[v->base + k] = st->rv[v->base + at - 1];
    }
    if (v->is_ui) ui_mark_dirty(st, (int)(v - st->p->vars));
    return 1;
  }
  if (sig == '!' || sig == '@') {
    /* string arrays are newline-separated; a scalar gets the whole text */
    if (v->type == V_STR) {
      char *s = dupn(val, (size_t)vl); free(st->sv[v->base]); st->sv[v->base] = s; return 1;
    }
    int at = 0;
    for (int i = 0; i < vl && at < v->size; ) {
      int j2 = i;
      while (j2 < vl && val[j2] != '\n') j2++;
      int e2 = j2;
      if (e2 > i && val[e2 - 1] == '\r') e2--;
      char *s = dupn(val + i, (size_t)(e2 - i));
      free(st->sv[v->base + at]); st->sv[v->base + at] = s;
      at++;
      i = j2 < vl ? j2 + 1 : vl;
    }
    for (int k = at; k < v->size; k++) { free(st->sv[v->base + k]); st->sv[v->base + k] = dupstr(""); }
    return 1;
  }
  return 0;
}

void ksp_state_run_persist(KspState *st) {
  if (!st || st->p->cb_persist < 0) return;
  Task *t = task_new(st); if (!t) return;
  t->pc = st->p->cb_persist; st->in_callback = 1; task_run(st, t, st->now_us); st->in_callback = 0;
}
void ksp_state_pgs_changed(KspState *st) {
  if (!st || st->p->cb_pgs < 0) return;
  Task *t = task_new(st); if (!t) return;
  t->pc = st->p->cb_pgs; st->in_callback = 1; task_run(st, t, st->now_us); st->in_callback = 0;
}

void ksp_state_note(KspState *st, int on, int note, int vel, int event_id) {
  if (!st) return;
  if (note < 0) note = 0; if (note > 127) note = 127;
  if (on) {
    st->keydown[note] = 1; st->note_held = 1;
    st->event_note = note; st->event_vel = vel; st->event_id = event_id;
    if (st->p->cb_note >= 0) spawn_callback(st, st->p->cb_note, note, vel, event_id, 0, 0, 0);
  } else {
    st->keydown[note] = 0;
    st->note_held = 0; for (int i = 0; i < 128; i++) if (st->keydown[i]) { st->note_held = 1; break; }
    st->event_note = note; st->event_vel = vel; st->event_id = event_id;
    if (st->p->cb_release >= 0) spawn_callback(st, st->p->cb_release, note, vel, event_id, 0, 0, 0);
  }
}
void ksp_state_controller(KspState *st, int cc, int value) {
  if (!st) return;
  if (cc < 0 || cc > 127) return;
  st->cc[cc] = (uint8_t)(value < 0 ? 0 : value > 127 ? 127 : value);
  st->event_note = 0; st->event_vel = 0; st->event_id = 0;
  if (st->p->cb_ctrl >= 0) spawn_callback(st, st->p->cb_ctrl, 0, 0, 0, cc, value, 0);
}
void ksp_state_poly_at(KspState *st, int note, int value) {
  Task *t;
  if (!st || note < 0 || note > 127) return;
  st->poly[note] = (uint8_t)(value < 0 ? 0 : value > 127 ? 127 : value);
  st->ev_poly_num = note;
  if (st->p->cb_poly < 0) return;
  t = task_new(st);
  if (!t) return;
  t->pc = st->p->cb_poly; t->poly_note = note;
  if (!st->in_callback) {
    st->in_callback = 1;
    task_run(st, t, st->now_us);
    st->in_callback = 0;
  }
}
void ksp_state_rpn(KspState *st, int is_nrpn, int address, int value) {
  Task *t;
  int code;
  if (!st) return;
  if (is_nrpn) { st->ev_nrpn_addr = address; st->ev_nrpn_value = value; }
  else { st->ev_rpn_addr = address; st->ev_rpn_value = value; }
  code = is_nrpn ? st->p->cb_nrpn : st->p->cb_rpn;
  if (code < 0) return;
  t = task_new(st);
  if (!t) return;
  t->pc = code; t->rpn_kind = is_nrpn ? 2 : 1; t->rpn_addr = address; t->rpn_val = value;
  if (!st->in_callback) {
    st->in_callback = 1;
    task_run(st, t, st->now_us);
    st->in_callback = 0;
  }
}
void ksp_state_note_controller(KspState *st, int controller, int note, int value) {
  Task *t;
  if (!st || note < 0 || note > 127) return;
  st->ev_nc_num = controller; st->ev_nc_note = note; st->ev_nc_val = value;
  if (st->p->cb_note_ctrl < 0) return;
  t = task_new(st);
  if (!t) return;
  t->pc = st->p->cb_note_ctrl; t->nc_num = controller; t->nc_note = note; t->nc_val = value;
  if (!st->in_callback) {
    st->in_callback = 1;
    task_run(st, t, st->now_us);
    st->in_callback = 0;
  }
}
void ksp_state_listener(KspState *st, int signal, int value) {
  if (!st) return;
  if (st->p->cb_listener >= 0) spawn_callback(st, st->p->cb_listener, 0, 0, 0, 0, value, signal);
}
void ksp_state_async(KspState *st, int id, int status) {
  if (!st) return;
  Task *t = task_new(st);
  if (!t) return;
  t->async_id = id; t->async_status = status; t->cc_num = -1;
  st->ev_async_id = id; st->ev_async_status = status;
  t->pc = st->p->cb_async;
  if (t->pc < 0) { t->active = 0; return; }
  task_run(st, t, st->now_us);
}
void ksp_state_tick(KspState *st, double now_us) {
  if (!st) return;
  st->now_us = now_us;
  if (st->npend > 0) {
    int ids[32], stats[32], n = st->npend, i;
    memcpy(ids, st->pend_id, sizeof(int) * (size_t)n);
    memcpy(stats, st->pend_status, sizeof(int) * (size_t)n);
    st->npend = 0;
    for (i = 0; i < n; i++) ksp_state_async(st, ids[i], stats[i]);
  }
  for (int i = 0; i < KSP_MAX_TASKS; i++) {
    Task *t = &st->tasks[i];
    if (!t->active) continue;
    if (now_us >= t->wake_us) {
      st->in_callback = 1;
      task_run(st, t, now_us);
      st->in_callback = 0;
    }
  }
  if (st->timer_ms_set && now_us >= st->next_ms_timer) {
    int interval = st->timer_ms_us > 0 ? st->timer_ms_us : 10000;
    /* avoid firing a huge backlog after a long block */
    while (st->next_ms_timer + interval <= now_us) st->next_ms_timer += interval;
    st->next_ms_timer += interval;
    if (st->p->cb_listener >= 0) {
      Task *t = task_new(st);
      if (t) { t->pc = st->p->cb_listener; t->signal = 1; st->in_callback = 1; task_run(st, t, now_us); st->in_callback = 0; }
    }
  }
  if (st->timer_beat_set) {
    double interval = 60.0 / 120.0 / 24.0 * 1000000.0; /* 120 bpm, 24 ticks per beat */
    if (st->next_beat_timer == 0) st->next_beat_timer = now_us + interval;
    while (now_us >= st->next_beat_timer) {
      st->next_beat_timer += interval;
      if (st->p->cb_listener >= 0) {
        Task *t = task_new(st);
        if (t) { t->pc = st->p->cb_listener; t->signal = 2; st->in_callback = 1; task_run(st, t, now_us); st->in_callback = 0; }
      }
    }
  }
}
int ksp_state_busy(const KspState *st) {
  if (!st) return 0;
  for (int i = 0; i < KSP_MAX_TASKS; i++) if (st->tasks[i].active) return 1;
  return 0;
}
double ksp_state_timer_ms(const KspState *st) {
  return (st && st->timer_ms_set) ? st->timer_ms_us / 1000.0 : 0;
}
void ksp_state_key_down(KspState *st, int key, int down) {
  if (!st || key < 0 || key > 127) return;
  st->keydown[key] = down ? 1 : 0;
  st->note_held = 0; for (int i = 0; i < 128; i++) if (st->keydown[i]) { st->note_held = 1; break; }
}
void ksp_state_set_cc(KspState *st, int cc, int value) {
  if (!st || cc < 0 || cc > 127) return;
  st->cc[cc] = (uint8_t)(value < 0 ? 0 : value > 127 ? 127 : value);
}
void ksp_state_push_event(KspState *st, int note, int vel) { if (st) { st->event_note = note; st->event_vel = vel; } }
void ksp_state_pop_event(KspState *st) { if (st) { st->event_note = 0; st->event_vel = 0; } }

int ksp_state_get_int(const KspState *st, const char *name, int index, int *out) {
  if (!st || !name) return 0;
  Var *v = find_var(st->p, name);
  if (!v) return 0;
  if (v->type == V_INT) { if (out) *out = st->iv[v->base]; return 1; }
  if (v->type == V_IARR) { if (index < 0 || index >= v->size) return 0; if (out) *out = st->iv[v->base + index]; return 1; }
  if (v->type == V_REAL) { if (out) *out = (int)st->rv[v->base]; return 1; }
  if (v->type == V_RARR) { if (index < 0 || index >= v->size) return 0; if (out) *out = (int)st->rv[v->base + index]; return 1; }
  return 0;
}
int ksp_state_get_real(const KspState *st, const char *name, int index, double *out) {
  if (!st || !name) return 0;
  Var *v = find_var(st->p, name);
  if (!v) return 0;
  if (v->type == V_REAL) { if (out) *out = st->rv[v->base]; return 1; }
  if (v->type == V_RARR) { if (index < 0 || index >= v->size) return 0; if (out) *out = st->rv[v->base + index]; return 1; }
  if (v->type == V_INT) { if (out) *out = st->iv[v->base]; return 1; }
  if (v->type == V_IARR) { if (index < 0 || index >= v->size) return 0; if (out) *out = st->iv[v->base + index]; return 1; }
  return 0;
}
int ksp_state_set_int(KspState *st, const char *name, int index, int val) {
  if (!st || !name) return 0;
  Var *v = find_var(st->p, name);
  if (!v) return 0;
  if (v->type == V_INT) { st->iv[v->base] = val; return 1; }
  if (v->type == V_IARR) { if (index < 0 || index >= v->size) return 0; st->iv[v->base + index] = val; return 1; }
  if (v->type == V_REAL) { st->rv[v->base] = val; return 1; }
  if (v->type == V_RARR) { if (index < 0 || index >= v->size) return 0; st->rv[v->base + index] = val; return 1; }
  return 0;
}
int ksp_state_set_real(KspState *st, const char *name, int index, double val) {
  if (!st || !name) return 0;
  Var *v = find_var(st->p, name);
  if (!v) return 0;
  if (v->type == V_REAL) { st->rv[v->base] = val; return 1; }
  if (v->type == V_RARR) { if (index < 0 || index >= v->size) return 0; st->rv[v->base + index] = val; return 1; }
  if (v->type == V_INT) { st->iv[v->base] = (int)val; return 1; }
  if (v->type == V_IARR) { if (index < 0 || index >= v->size) return 0; st->iv[v->base + index] = (int)val; return 1; }
  return 0;
}

/* ---------------- test hooks ---------------- */
SMP_API void *smp_ksp_compile(const char *source, char *err, int cap) { return ksp_compile(source, err, cap); }
SMP_API void smp_ksp_free(void *prog) { ksp_prog_free((KspProg *)prog); }
SMP_API void *smp_ksp_state_new(void *prog) { return ksp_state_new((KspProg *)prog, NULL); }
SMP_API void *smp_ksp_state_new_host(void *prog, void *host) { return ksp_state_new((KspProg *)prog, (const KspHost *)host); }
SMP_API void smp_ksp_state_free(void *state) { ksp_state_free((KspState *)state); }
SMP_API int smp_ksp_info(void *prog, int what) {
  KspProg *p = (KspProg *)prog; if (!p) return 0;
  switch (what) {
    case 0: return p->nvars; case 1: return p->nfuncs; case 2: return p->ncode;
    case 3: return p->ignored_calls; case 4: return p->cb_note >= 0; case 5: return p->cb_persist >= 0;
    case 6: return p->cb_release >= 0; case 7: return p->cb_ctrl >= 0; case 8: return p->cb_init >= 0;
    case 9: return p->nint; case 10: return p->nreal; case 11: return p->nstr; case 12: return p->nlines;
  }
  return 0;
}
SMP_API int smp_ksp_get_int(void *state, const char *name, int index) { int v = 0; ksp_state_get_int((KspState *)state, name, index, &v); return v; }
SMP_API double smp_ksp_get_real(void *state, const char *name, int index) { double v = 0; ksp_state_get_real((KspState *)state, name, index, &v); return v; }
SMP_API void smp_ksp_set_int(void *state, const char *name, int index, int v) { ksp_state_set_int((KspState *)state, name, index, v); }
SMP_API void smp_ksp_set_real(void *state, const char *name, int index, double v) { ksp_state_set_real((KspState *)state, name, index, v); }
SMP_API int smp_ksp_apply_record(void *state, const char *record) { return ksp_state_apply_record((KspState *)state, record, (int)strlen(record)); }
SMP_API void smp_ksp_note(void *state, int on, int key, int vel) { ksp_state_note((KspState *)state, on, key, vel, 0); }
SMP_API void smp_ksp_controller(void *state, int cc, int val) { ksp_state_controller((KspState *)state, cc, val); }
SMP_API void smp_ksp_tick(void *state, double now_us) { ksp_state_tick((KspState *)state, now_us); }
SMP_API void smp_ksp_persist(void *state) { ksp_state_run_persist((KspState *)state); }

/* ---------------- script-driven font metadata ---------------- */
void ksp_font_free(KspFont *kf) {
  int i, j;
  if (!kf) return;
  if (kf->presets) {
    for (i = 0; i < kf->npresets; i++) {
      for (j = 0; j < kf->presets[i].nrec; j++) free(kf->presets[i].recs[j]);
      free(kf->presets[i].recs); free(kf->presets[i].rec_slot);
    }
    free(kf->presets);
  }
  if (kf->progs) {
    for (i = 0; i < kf->nprogs; i++) ksp_prog_free(kf->progs[i]);
    free(kf->progs);
  }
  if (kf->group_names) {
    for (i = 0; i < kf->ngroups; i++) free(kf->group_names[i]);
    free(kf->group_names);
  }
  free(kf->group_ccvol); free(kf->group_nccvol); free(kf->cc_curves);
  free(kf->regions); free(kf->region_group); free(kf->region_zone); free(kf->zone_frames);
  free(kf->patch_dir); free(kf->library_dir); free(kf->rc_dir); free(kf->rc_file);
  free(kf);
}
int ksp_font_apply_preset(KspFont *kf, int preset, int slot, KspState *st) {
  int i, n = 0;
  if (!kf || !st || preset < 0 || preset >= kf->npresets) return 0;
  for (i = 0; i < kf->presets[preset].nrec; i++) {
    const char *r = kf->presets[preset].recs[i];
    int rs = kf->presets[preset].rec_slot ? kf->presets[preset].rec_slot[i] : 0;
    if (r && (rs < 0 || rs == slot)) n += ksp_state_apply_record(st, r, (int)strlen(r));
  }
  return n;
}
int ksp_font_is_scripted(const KspFont *kf, int preset) {
  return kf && preset >= 0 && preset < kf->npresets && kf->presets[preset].scripted;
}
