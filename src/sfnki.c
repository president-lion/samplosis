/* sfnki.c: Native Instruments Kontakt instruments (.nki) read into the SoundFont model through sfsfz.c's builder.
   One .nki is normally one preset (bank 0, program 0, named after the instrument), fed as SFZ opcodes so sample
   probing, missing files, loops, envelopes and the region conditions behave as they do for SFZ. When the library
   has Snapshots/<instrument>/*.nksn, each snapshot becomes a preset instead: its script state (active articulation
   slots with their keyswitch, velocity range, key range, round-robin count, release groups, volume/pan/tuning,
   velocity table and dynamics) selects and conditions the instrument's groups, so each snapshot plays the way its
   script would. When the snapshots store only persistent script variables and no articulation slot state, the
   preset's compiled KSP source is run instead (sfksp.c): raw groups and zones become shared voice templates in the
   first preset and each snapshot restores its persistent records for the script. A .nksn file can also be opened
   directly; its instrument (.nki) is found beside it.

   Three things are read:
   - Old Kontakt 1 to 4.1 files: a header, then zlib-compressed XML (K2_Container / K2_Program / K2_Group /
     K2_Zone). A zone's Sample names its file in Kontakt's encoded path (@dNNNfolderF...file: a 'd' folder of three
     decimal digits of length, an 11-character run to skip after F, and the rest the file name; percent and
     UTF-16 escapes decoded). Groups carry volume, pan, tuning, key tracking, reverse, release trigger, voice group,
     mute/solo, start criteria (round robin, random, key switch) and modulators. The ones read are the volume AHDSR
     (envelope times in milliseconds, sustain 0..1, note-off-less mode as a one-shot), velocity to volume (Kontakt's
     level is 60*log10(v) dB, so the amplitude curve is v^(3*depth)) and pitch bend to pitch (depth in octaves).
     Zones carry keys, velocities, root, volume, pan, tuning as a frequency ratio, sample start/end, loops (until
     end, until release, one shot) and sample references. A group's voice group above 0 becomes an exclusive group.
   - Modern Kontakt 5 to 8 files: the NI container (hsin items of DSIN chunks; see below) holding an unencrypted
     preset (PRESET_CHUNK_ITEM inside a compressed SUB_TREE_ITEM expanded with FastLZ). The preset's PROGRAM has
     groups and zones; FILENAME_LIST_EX names the sample files. Group volume/pan/tune/keytracking/reverse/release/
     mute/solo/voice group, a volume AHDSR and other modulators, start criteria (round robin, random, key switch),
     zones' keys, velocities, root, volume, pan, tuning, sample start/end, loops and file list id are read.
   - Native Instruments' NCW sample files are decoded by decode.c, so samples stored as .ncw work like WAVs.

   Protected libraries: a modern NKI whose ENCRYPTION_ITEM flag is set, or a protected .nkx sample payload, needs
   local-only support; this source tree refuses it with a plain message unless that support is present. Filters,
   LFOs, effects, mono/legato/glide, key and
   velocity crossfades, alternating loops, loop tuning or crossfades, and start criteria other than round robin,
   random and key switch are not implemented for static snapshots; those parts are left out as noted and counted
   as ignored. Reversed groups play backwards (including reversed loops). For script-driven presets, the KSP runtime
   supports common note, controller, listener, wait, group, tuning, volume and pan operations, event marks and
   parameters, group and instrument insert filters, stereo width, delay/reverb and modulation send effects, and
   script UI controls, with up to five script slots sharing PGS. Unsupported engine parameters, modulators or extra
   script slots are reported as ignored.

   Finding samples: a path relative to the .nki's folder is tried, then its file name beside the .nki, then a search
   of the .nki's folder and its subfolders (six levels, 20000 folders, 2 seconds at most). An absolute path is tried
   as it is, then by its file name the same way. A sample that isn't found is reported missing by the builder
   ("Missing N samples (first: name)"). */
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>
#include "sf2.h"
#include "sfksp.h"
#include "sfnkx.h"
#define MINIZ_NO_STDIO
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ARCHIVE_WRITING_APIS
#include <miniz.h>
#include <yxml.h>

#define NKI_MAX_FILE   (64u << 20)       /* largest .nki read */
#define NKI_MAX_XML    (64u << 20)       /* largest decompressed old XML or modern subtree */
#define NKI_MAX_SAMPLES 65536
#define NKI_MAX_GROUPS  16384
#define NKI_MAX_ZONES   SF_MAX_REGIONS
#define NKI_MAX_PATHS   65536
#define NKI_MAX_SNAPS   4096
#define NKI_UP          6               /* folders deep a missing sample is searched */
#define NKI_MAX_DIRS    20000           /* folders opened by searches, all samples together */
#define NKI_MAX_INDEX   131072          /* files indexed in a package, for relocated sample paths */
#define NKI_SEARCH_MS   15000
#define NKI_WP          (MAX_PATH * 4)

typedef struct {
  char *path;                           /* where it was found (UTF-8), or as written when not */
  char *name;                           /* its file name, for messages */
  char *rel;                            /* the decoded relative path as named by the instrument */
  uint32_t frames;                      /* old XML Sample's numFrames when known, else 0 */
} NkiSample;

/* NKI group modulators translated to SFZ flex envelopes/LFOs and controller modulations */
enum { NKIM_T_VOLUME = 1, NKIM_T_PITCH, NKIM_T_CUTOFF, NKIM_T_PAN, NKIM_T_INTENSITY,
       NKIM_T_AHDSR_ATTACK, NKIM_T_AHDSR_HOLD, NKIM_T_AHDSR_DECAY, NKIM_T_AHDSR_SUSTAIN,
       NKIM_T_AHDSR_RELEASE };
enum { NKIM_S_ENV = 1, NKIM_S_LFO, NKIM_S_VELOCITY, NKIM_S_CC, NKIM_S_KEYPOS, NKIM_S_PITCHBEND,
       NKIM_S_RELEASE, NKIM_S_CONSTANT };
typedef struct {
  int target, source, env_kind;         /* env_kind: 0 AHDSR, 1 AHD, 2 DBD */
  double intensity;                     /* signed */
  double env_curve, env_attack, env_hold, env_decay, env_sustain, env_release;   /* seconds, 0..1 */
  int lfo_wave; double lfo_delay, lfo_freq, lfo_phase;
  int cc;
  int shaper;                           /* index into Nki.curves, or -1 */
} NkiMod;

#define NKI_MAX_CCVOL 16

typedef struct {
  char name[64];
  float volume, pan, tune;              /* linear volume, pan -1..1, tune as a frequency ratio */
  int keytrack, reverse, release_trigger, muted, soloed, voice_group, one_shot, index_attr;
  int start_mode;                       /* 0 always, 1 on key, 3 round robin, 4 random */
  int cycle_class, key_switch, sw_hi, sequencer_only;
  int env_valid;
  double env_attack, env_hold, env_decay, env_sustain, env_release;   /* seconds, sustain 0..1 */
  int has_velvol;
  double velvol;                        /* velocity to volume depth */
  int bend_cents;                       /* pitch bend range in cents, 0 when none */
  struct { int cc; double depth; int curve; } ccvol[NKI_MAX_CCVOL];
  int nccvol;                           /* CC->volume modulators: controller, depth, curve index (-1 linear) */
  NkiMod *mods; int nmods, capmods;     /* pitch/filter/pan/volume envelopes, LFOs and controller modulators */
  struct NkiModName { char name[64]; int target, source; double intensity; int is_lfo; } *names;
  int nnames, capnames;                 /* modulator names scripts can find with find_mod */
} NkiGroup;

typedef struct {
  int present, mode, start, length, count, xfade, alt;
  float tuning;
} NkiLoop;

typedef struct {
  int group, sample, id;                /* id: Kontakt's persistent zone id (KSP zone functions use it) */
  char name[128];                       /* zone name (old XML name attribute), empty when unnamed */
  int lokey, hikey, lovel, hivel, root;
  int fade_lok, fade_hik, fade_lov, fade_hiv;
  float volume, pan, tune;              /* zone values: linear volume, pan -1..1, tune ratio */
  int start, end;                       /* frames offset; inclusive last frame or -1 for the whole sample */
  int mod_range;                        /* sample start modulation range in frames */
  uint32_t frames;                      /* the sample's frame count as the zone header reports it (0 unknown) */
  int loop_mode;                        /* 0 none, 1 continuous, 2 sustain, 3 one-shot */
  int loop_start, loop_end;             /* inclusive; loop_end < loop_start means the whole sample */
  int loop_count;                       /* 0 infinite, otherwise number of repeats */
  int alt_loop;                         /* 1: alternating (ping-pong) loop */
  int loop_off;                         /* offset into Nki.loops: 8 NkiLoop slots, or -1 */
  int slice_off, nslices;               /* offset into Nki.slices, and how many slices this zone has */
} NkiZone;

/* a Kontakt snapshot (.nksn) and the state its base instrument's script reads when playing it. The script
   variables are the Evolution Series style articulation builder found in Chronicles - Bukhu and its siblings:
   up to six active articulations per instrument (horse fiddle, voice), each with a group range and round-robin
   count, a key range, a velocity range, a keyswitch note, volume/pan/tuning; plus the velocity curve, dynamics
   (velocity to volume depth), starting keyswitch and enabled instruments. */
typedef struct {
  int id;                               /* 0..11, separates this slot's round-robin set from the others */
  int instrument;                       /* 0 horse fiddle, 1 voice */
  int art;                              /* articulation id; 1000000 inactive */
  int start, end, rel_start, rel_end;
  int rr;
  int min_kr, max_kr;
  int ks, vmin, vmax;
  int vol, pan, pitch;                  /* KSP event volume (millidecibels), pan (-1000..1000), tune (millicents) */
} NkiSnapSlot;

/* one persistent KSP variable record from a snapshot: "$volume 500", "%samples 1 2 3", "!names a\nb" */
typedef struct { char *text; int len; int script; } NkiRec;

typedef struct {
  char name[64];                        /* preset name shown in the browser */
  int has_state;                        /* the script variables below were found */
  int inst_states[2];
  int ks_number;
  int has_dyn; double dynamics;         /* velocity to volume depth, 0..1 */
  int has_velmap; int vmap[128];        /* incoming velocity 1..127 to the velocity the instrument plays */
  int home_reverb, home_noise;          /* the snapshot's reverb send and room noise controls (0..1,000,000) */
  NkiSnapSlot slots[12]; int nslots;
  int ngcfg;                            /* per-group state blocks found in the snapshot */
  float *gvol, *gpan;
  unsigned char *gmute;
  NkiRec *recs; int nrecs, reccap;      /* every persistent KSP variable record, for script playback */
} NkiSnap;

typedef struct Nki {
  char name[64];
  NkiSample *s; int ns, caps;
  NkiGroup *g; int ng, capg;
  NkiZone *z; int nz, capz;
  float prog_volume, prog_pan, prog_tune, transpose;   /* volume, pan, tune ratio, semitones */
  int clip_lok, clip_hik, clip_lov, clip_hiv;          /* -1 when not given */
  int sw_default; int has_sw_default;
  int group_solo, is_additive;
  char fallback_name[64];
  int ig_reverse, ig_altloop, ig_xfade, ig_other_mod, ig_other_env, ig_other_start, ig_other_zone;
  int wpath_dir_set; wchar_t dir[NKI_WP];              /* the .nki's folder, with a trailing backslash */
  int dirs_left; ULONGLONG until;
  int (*cancel)(void *); void *carg;
  struct { char *base, *path; } *idx; int nidx, capidx; int idx_done, idx_dirs; ULONGLONG idx_until;
  wchar_t stem_dir[NKI_WP]; int stem_dir_tried;
  NkiSnap *snaps; int nsnaps, capsnaps;
  char **scripts; int nscripts, capscripts;   /* the KSP source texts in the preset, in script-slot order */
  int has_compiled_scripts;
  int scripted;                         /* snapshots are played by the KSP runtime, not the static slot importer */
  int ksp_failed;                       /* a script source was found but the compiler could not build it */
  KspProg **progs; int nprogs;          /* compiled script slots while building a scripted preset */
  NkiRec *script_recs; int nscript_recs, capscript_recs;  /* saved persistent values after an uncompiled script */
  float (*curves)[128]; int ncurves, capcurves;   /* custom controller response curves referenced by groups */
  int *emap; int nemap, capemap;        /* script mode: NKI group of each emitted zone, in order */
  uint8_t cc_route[128];               /* the script's set_controller(dest, %CC[src]) maps: source to dest + 1 */
  int16_t cc_init[128];                /* set_controller(dest, constant): a controller's starting value, -1 none */
  KspUiCc *ui_cc; int nui_cc, capui_cc; /* MIDI-learned script UI controls (from the program private block) */
  KspEpInit *init_eps; int ninit_eps, capinit_eps;   /* saved engine FX / rack state restored before scripts init */
  KspSlice *slices; int nslices, capslices;          /* zone slice ranges (frame start/end) */
  NkiLoop *loops; int nloops, caploops;              /* 8 loop slots per zone with a modern loop chunk */
  char **ir_paths; int nir_paths, cap_ir_paths;      /* IR sample file names from the FILENAME_LIST_EX tail */
  struct Nki *parts; int nparts;       /* multi (.nkm) programs: each part is one preset instrument */
} Nki;

static void nki_free(Nki *x);
static int nki_script_text_ok(const char *s, uint32_t n);
static void nki_add_script_rec(Nki *n, const char *s, uint32_t len, int script);
static void k5_scan_controllers(Nki *n, const uint8_t *b, size_t len);
static uint16_t le16p(const uint8_t *p);
static uint32_t le32p(const uint8_t *p);
static float lef32p(const uint8_t *p);
static int nki_xml_source_stype(const char *src);

static int nki_clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static double nki_clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }
static int nki_grow(void **p, int *cap, int need, size_t each);
static void nki_add_init_ep(Nki *n, int par, double val, int group, int slot, int bus) {
  KspEpInit *e;
  if (!n || !nki_grow((void **)&n->init_eps, &n->capinit_eps, n->ninit_eps + 1, sizeof *n->init_eps)) return;
  e = &n->init_eps[n->ninit_eps++];
  e->ir = NULL;
  e->par = par; e->val = val; e->group = group; e->slot = slot; e->bus = bus;
}
static void nki_add_init_ir(Nki *n, const char *ir, int group, int slot, int bus) {
  KspEpInit *e;
  if (!n || !ir || !ir[0]) return;
  if (!nki_grow((void **)&n->init_eps, &n->capinit_eps, n->ninit_eps + 1, sizeof *n->init_eps)) return;
  e = &n->init_eps[n->ninit_eps++];
  memset(e, 0, sizeof *e);
  e->par = -1; e->group = group; e->slot = slot; e->bus = bus;
  e->ir = _strdup(ir);
  if (!e->ir) n->ninit_eps--;
}

static int nki_grow(void **p, int *cap, int need, size_t each) {
  void *q; int c;
  if (need <= *cap) return 1;
  c = *cap ? *cap : 64;
  while (c < need) c *= 2;
  if (!(q = realloc(*p, (size_t)c * each))) return 0;
  *p = q; *cap = c;
  return 1;
}
static int nki_has_ci(const char *s, const char *sub) {
  size_t n = strlen(sub); const char *p;
  if (!s || !n) return 0;
  for (p = s; *p; p++) if (!_strnicmp(p, sub, n)) return 1;
  return 0;
}
static int nki_ascii_at(const uint8_t *b, size_t n, size_t off, char *out, size_t cap, size_t *next) {
  uint32_t L; size_t i;
  if (off > n || n - off < 4) return 0;
  L = le32p(b + off);
  if (L > n - off - 4 || L > 255) return 0;
  for (i = 0; i < L; i++) { uint8_t c = b[off + 4 + i]; if (c < 0x20 || c > 0x7E) return 0; }
  if (out && cap) {
    size_t k = L < cap - 1 ? L : cap - 1;
    if (k) memcpy(out, b + off + 4, k);
    out[k] = 0;
  }
  if (next) *next = off + 4 + L;
  return 1;
}
static int nki_mod_target(const char *t) {
  if (!t) return 0;
  if (!strcmp(t, "volume")) return NKIM_T_VOLUME;
  if (!strcmp(t, "pitch")) return NKIM_T_PITCH;
  if (!strcmp(t, "filterCutoff")) return NKIM_T_CUTOFF;
  if (!strcmp(t, "pan")) return NKIM_T_PAN;
  if (!strcmp(t, "intensity")) return NKIM_T_INTENSITY;
  if (!strcmp(t, "ahdsr_attack")) return NKIM_T_AHDSR_ATTACK;
  if (!strcmp(t, "ahdsr_hold")) return NKIM_T_AHDSR_HOLD;
  if (!strcmp(t, "ahdsr_decay")) return NKIM_T_AHDSR_DECAY;
  if (!strcmp(t, "ahdsr_sustain")) return NKIM_T_AHDSR_SUSTAIN;
  if (!strcmp(t, "ahdsr_release")) return NKIM_T_AHDSR_RELEASE;
  return 0;
}
static NkiMod *nki_add_mod(NkiGroup *g) {
  NkiMod *m;
  if (!g || g->nmods >= 128) return NULL;
  if (!nki_grow((void **)&g->mods, &g->capmods, g->nmods + 1, sizeof *g->mods)) return NULL;
  m = &g->mods[g->nmods++];
  memset(m, 0, sizeof *m);
  m->lfo_freq = 1.0;
  m->shaper = -1;
  return m;
}
static int nki_curve_add(Nki *n, const float *v) {
  int k;
  for (k = 0; k < 128; k++) if (!isfinite(v[k]) || v[k] < 0 || v[k] > 1.001f) return -1;
  for (k = 0; k < n->ncurves; k++) if (!memcmp(n->curves[k], v, 512)) return k;
  if (n->ncurves >= 150) return -1;
  if (!nki_grow((void **)&n->curves, &n->capcurves, n->ncurves + 1, sizeof *n->curves)) return -1;
  memcpy(n->curves[n->ncurves], v, 512);
  return n->ncurves++;
}
static int nki_curve_index(Nki *n, const uint8_t *cp) {
  float v[128]; int k;
  for (k = 0; k < 128; k++) { float f; memcpy(&f, cp + k * 4, 4); if (!isfinite(f) || f < 0 || f > 1.001f) return -1; v[k] = f > 1 ? 1.0f : f; }
  return nki_curve_add(n, v);
}
static int nki_add_env_mod(NkiGroup *g, int target, double intensity, const char *source_name,
                           const uint8_t *b2, size_t b2n) {
  NkiMod *m;
  int dbd = nki_has_ci(source_name, "DBD");
  int ahd;
  double curve = 0, a = 0, d = 0, h = 0, r = 0, s = 0;
  if (!b2 || intensity == 0) return 1;
  if (dbd) {
    if (b2n < 46) return 0;
    d = (lef32p(b2 + 38) == 0 ? lef32p(b2 + 34) : lef32p(b2 + 34) + lef32p(b2 + 42)) / 1000.0;
    if (!isfinite(d)) return 0;
    m = nki_add_mod(g);
    if (!m) return 0;
    m->target = target; m->source = NKIM_S_ENV; m->env_kind = 2; m->intensity = intensity;
    m->env_decay = nki_clampd(d, 0, 60);
    return 1;
  }
  if (b2n < 59) return 0;
  curve = lef32p(b2 + 34); a = lef32p(b2 + 38); d = lef32p(b2 + 42);
  h = lef32p(b2 + 46); r = lef32p(b2 + 50); s = lef32p(b2 + 54);
  if (!isfinite(a) || !isfinite(d) || !isfinite(h) || !isfinite(r) || !isfinite(s)) return 0;
  ahd = b2[58] != 0 || (nki_has_ci(source_name, "AHD") && !nki_has_ci(source_name, "AHDSR"));
  m = nki_add_mod(g);
  if (!m) return 0;
  m->target = target; m->source = NKIM_S_ENV; m->env_kind = ahd ? 1 : 0; m->intensity = intensity;
  m->env_curve = isfinite(curve) ? nki_clampd(curve, -1, 1) : 0;
  m->env_attack = nki_clampd(a / 1000.0, 0, 60); m->env_hold = nki_clampd(h / 1000.0, 0, 60);
  m->env_decay = nki_clampd(d / 1000.0, 0, 60);
  m->env_release = ahd ? 0.0 : nki_clampd(r / 1000.0, 0, 60);
  m->env_sustain = ahd ? 0.0 : nki_clampd(s, 0, 1);
  return 1;
}
static void nki_add_mod_name(NkiGroup *g, const char *name, int target, int source, double intensity, int is_lfo) {
  int i;
  if (!g || !name || !name[0] || !target) return;
  for (i = 0; i < g->nnames; i++) if (!_stricmp(g->names[i].name, name)) return;
  if (g->nnames >= 128) return;
  if (!nki_grow((void **)&g->names, &g->capnames, g->nnames + 1, sizeof *g->names)) return;
  memset(&g->names[g->nnames], 0, sizeof *g->names);
  snprintf(g->names[g->nnames].name, sizeof g->names[g->nnames].name, "%s", name);
  g->names[g->nnames].target = target;
  g->names[g->nnames].source = source;
  g->names[g->nnames].intensity = isfinite(intensity) ? intensity : 0;
  g->names[g->nnames].is_lfo = is_lfo;
  g->nnames++;
}
static int nki_add_lfo_mod(NkiGroup *g, int target, double intensity, const uint8_t *b2, size_t b2n) {
  NkiMod *m;
  int wave; float delay, freq, phase;
  if (intensity == 0) return 1;
  if (!b2 || b2n < 29) return 0;
  wave = (int)le32p(b2 + 9); delay = lef32p(b2 + 13); freq = lef32p(b2 + 17); phase = lef32p(b2 + 25);
  if (!isfinite(delay) || !isfinite(freq) || !isfinite(phase)) return 0;
  if (wave < 0 || wave > 4) return 0;          /* sine/square/triangle/saw/random */
  m = nki_add_mod(g);
  if (!m) return 0;
  m->target = target; m->source = NKIM_S_LFO; m->intensity = intensity;
  m->lfo_wave = wave; m->lfo_delay = nki_clampd(delay / 1000.0, 0, 60);
  m->lfo_freq = nki_clampd(freq, 0, 1000); m->lfo_phase = nki_clampd(phase, 0, 1);
  return 1;
}
static void nki_handle_internal_mod(Nki *n, NkiGroup *g, const char *target_s, int source_index,
                                    double intensity, int flags, const char *source_name,
                                    const uint8_t *b2, size_t b2n, const char *mod_name) {
  int target = nki_mod_target(target_s);
  int inverted = (flags & 2) != 0;
  double si = inverted ? -intensity : intensity;
  int dbd, ahd;
  if (!isfinite(intensity)) return;
  if (target) nki_add_mod_name(g, mod_name, target, source_index == 1 ? NKIM_S_LFO : NKIM_S_ENV, intensity, source_index == 1);
  if (intensity == 0) return;
  if (!target) {
    if (source_index == 0 || source_index == 2) n->ig_other_env = 1; else n->ig_other_mod = 1;
    return;
  }
  dbd = nki_has_ci(source_name, "DBD");
  ahd = dbd ? 0 : (nki_has_ci(source_name, "AHD") && !nki_has_ci(source_name, "AHDSR"));
  if (source_index == 0 || source_index == 2) {
    if (target == NKIM_T_VOLUME) {
      if (inverted) { n->ig_other_mod = 1; return; }
      if (dbd) {
        if (!b2 || b2n < 46) { n->ig_other_env = 1; return; }
        g->env_valid = 1; g->env_attack = g->env_hold = g->env_release = 0; g->env_sustain = 0;
        g->env_decay = nki_clampd((lef32p(b2 + 38) == 0 ? lef32p(b2 + 34) : lef32p(b2 + 34) + lef32p(b2 + 42)) / 1000.0, 0, 60);
      } else {
        float a, d, h, r, s;
        if (!b2 || b2n < 59) { n->ig_other_env = 1; return; }
        a = lef32p(b2 + 38); d = lef32p(b2 + 42); h = lef32p(b2 + 46);
        r = lef32p(b2 + 50); s = lef32p(b2 + 54);
        if (!isfinite(a) || !isfinite(d) || !isfinite(h) || !isfinite(r) || !isfinite(s)) { n->ig_other_env = 1; return; }
        if (b2[58] != 0) ahd = 1;
        g->env_valid = 1;
        g->env_attack = nki_clampd(a / 1000.0, 0, 60); g->env_hold = nki_clampd(h / 1000.0, 0, 60);
        g->env_decay = nki_clampd(d / 1000.0, 0, 60);
        g->env_release = nki_clampd((ahd ? d : r) / 1000.0, 0, 60);
        g->env_sustain = ahd ? 0 : nki_clampd(s, 0, 1);
      }
      return;
    }
    if (target == NKIM_T_PITCH || target == NKIM_T_CUTOFF || target == NKIM_T_PAN) {
      if (!nki_add_env_mod(g, target, si, source_name, b2, b2n)) n->ig_other_env = 1;
    } else n->ig_other_env = 1;
    return;
  }
  if (source_index == 1) {
    if (target == NKIM_T_VOLUME || target == NKIM_T_PITCH || target == NKIM_T_CUTOFF || target == NKIM_T_PAN) {
      if (!nki_add_lfo_mod(g, target, si, b2, b2n)) n->ig_other_mod = 1;
    } else n->ig_other_mod = 1;
    return;
  }
  if (source_index == 5) { n->ig_other_mod = 1; return; }   /* glide/portamento isn't a group modulator here */
  n->ig_other_mod = 1;
}
static int nki_ext_source(int stype) {
  if (stype == 0 || stype == 6) return NKIM_S_VELOCITY;
  if (stype == 1) return NKIM_S_PITCHBEND;
  if (stype == 4) return NKIM_S_CC;
  if (stype == 5) return NKIM_S_KEYPOS;
  if (stype == 8) return NKIM_S_RELEASE;
  if (stype == 9) return NKIM_S_CONSTANT;      /* Constant source (KSP drives its target intensity) */
  return 0;
}
static void nki_handle_external_mod(Nki *n, NkiGroup *g, const char *target_s, int stype, int cc,
                                    double intensity, int flags, int shaper, const char *mod_name) {
  int target = nki_mod_target(target_s);
  int src = nki_ext_source(stype);
  int inverted = (flags & 2) != 0;
  double si = inverted ? -intensity : intensity;
  NkiMod *m;
  if (!isfinite(intensity)) return;
  if (target && src) nki_add_mod_name(g, mod_name, target, src, intensity, 0);
  if (intensity == 0) return;                           /* a zero-intensity modulator does nothing */
  if (!target || !src) { n->ig_other_mod = 1; return; }
  if (src == NKIM_S_CONSTANT) {
    if (target == NKIM_T_VOLUME || target == NKIM_T_PAN || target == NKIM_T_CUTOFF) {
      m = nki_add_mod(g);
      if (!m) return;
      m->target = target; m->source = src; m->intensity = si;
    } else n->ig_other_mod = 1;
    return;
  }
  if (target == NKIM_T_VOLUME) {
    if (src == NKIM_S_VELOCITY) {
      g->has_velvol = 1; g->velvol = si > 0 ? nki_clampd(si, 0, 1) : 0;
    } else if (src == NKIM_S_CC && cc >= 0 && cc < 128) {
      int found;
      if (si <= 0) return;
      for (found = 0; found < g->nccvol; found++) if (g->ccvol[found].cc == cc) break;
      if (found >= NKI_MAX_CCVOL) { n->ig_other_mod = 1; return; }
      if (found == g->nccvol) g->nccvol++;
      g->ccvol[found].cc = cc;
      g->ccvol[found].depth = nki_clampd(si, 0, 1);
      g->ccvol[found].curve = shaper;
    } else n->ig_other_mod = 1;
    return;
  }
  if (target == NKIM_T_PITCH) {
    if (src == NKIM_S_PITCHBEND) {
      int semis = (int)floor(si * 12.0 + (si >= 0 ? 0.5 : -0.5));
      g->bend_cents = nki_clampi(semis, -48, 48) * 100;
    } else if (src == NKIM_S_VELOCITY || src == NKIM_S_CC) {
      m = nki_add_mod(g);
      if (!m) return;
      m->target = target; m->source = src; m->intensity = si; m->cc = cc;
    } else n->ig_other_mod = 1;
    return;
  }
  if (target == NKIM_T_CUTOFF) {
    if (src == NKIM_S_VELOCITY || src == NKIM_S_KEYPOS || (src == NKIM_S_CC && cc >= 0 && cc < 128)) {
      m = nki_add_mod(g);
      if (!m) return;
      m->target = target; m->source = src; m->intensity = si; m->cc = cc;
      if (shaper >= 0) m->shaper = shaper;
    } else n->ig_other_mod = 1;
    return;
  }
  if (target == NKIM_T_PAN) {
    if (src == NKIM_S_CC && cc >= 0 && cc < 128) {
      m = nki_add_mod(g);
      if (!m) return;
      m->target = target; m->source = src; m->intensity = si; m->cc = cc;
    } else n->ig_other_mod = 1;
    return;
  }
  if (target >= NKIM_T_AHDSR_ATTACK && target <= NKIM_T_AHDSR_RELEASE) {
    if (src == NKIM_S_CC || src == NKIM_S_VELOCITY || src == NKIM_S_KEYPOS) {
      m = nki_add_mod(g);
      if (!m) return;
      m->target = target; m->source = src; m->intensity = si; m->cc = cc;
      if (shaper >= 0) m->shaper = shaper;
    } else n->ig_other_mod = 1;
    return;
  }
  n->ig_other_mod = 1;
}

typedef struct { char target[64]; float intensity; int flags; } NkiModParam;

static int nki_mod_skip_shaper(const uint8_t *b, size_t n, size_t off, size_t *next) {
  if (off >= n) return 0;
  switch (b[off]) {
    case 0: *next = off + 1; return 1;
    case 1:
      if (off + 2 + 512 > n) return 0;
      *next = off + 2 + 512; return 1;
    case 2: {
      size_t cnt;
      if (off + 3 > n) return 0;
      cnt = b[off + 2];
      if (off + 3 + cnt * 12 > n) return 0;
      *next = off + 3 + cnt * 12; return 1;
    }
    default: return 0;
  }
}
static int nki_mod_params_rec(const uint8_t *b, size_t n, size_t off, int rem, size_t trailer,
                              NkiModParam *out, int max, int *nout) {
  char tn[64], desc[64];
  size_t p, dn;
  float inten;
  int flags, idx, k;
  uint16_t marker;
  if (rem == 0) return off == trailer || off + 1 == trailer;
  if (off >= n || !nki_ascii_at(b, n, off, tn, sizeof tn, &p) || p + 9 > n || p + 9 > trailer) return 0;
  inten = lef32p(b + p); marker = le16p(b + p + 4); flags = b[p + 6];
  if (marker != 0xFFFF && marker != 0x029A) return 0;
  p += 9;
  idx = *nout;
  if (idx < max) {
    memset(&out[idx], 0, sizeof out[idx]);
    snprintf(out[idx].target, sizeof out[idx].target, "%s", tn);
    out[idx].intensity = inten; out[idx].flags = flags;
  }
  (*nout)++;
  if (flags & 0x08) {
    if (nki_mod_params_rec(b, n, p + 5, rem - 1, trailer, out, max, nout)) return 1;
  } else if (p < n && nki_ascii_at(b, n, p, desc, sizeof desc, &dn)) {
    for (k = 0; k <= 2; k++) {
      size_t sh;
      if (nki_mod_skip_shaper(b, n, dn + (size_t)k, &sh) &&
          nki_mod_params_rec(b, n, sh, rem - 1, trailer, out, max, nout)) return 1;
    }
  }
  *nout = idx;
  return 0;
}
static int nki_intmod_trailer(const uint8_t *b1, size_t n1, size_t *trailer, char *source, size_t scap,
                              int *src_idx, int *bypass) {
  size_t o, next;
  for (o = 4; o + 12 <= n1; o++) {
    if (b1[o] > 1 || b1[o + 1] > 1 || b1[o + 2] > 1) continue;
    if (!nki_ascii_at(b1, n1, o + 8, source, scap, &next)) continue;
    if (next + 4 != n1) continue;
    *trailer = o; *src_idx = (int)le32p(b1 + n1 - 4); *bypass = b1[o + 1] > 0;
    return 1;
  }
  return 0;
}
static void nki_parse_internal_blocks(Nki *n, NkiGroup *g, const uint8_t *b1, size_t n1,
                                      const uint8_t *b2, size_t n2) {
  size_t trailer, at;
  char source[64] = "";
  int src_idx = -1, bypass = 0, np = 0, i;
  uint32_t count;
  NkiModParam params[16];
  if (!b1 || n1 < 4 || !nki_intmod_trailer(b1, n1, &trailer, source, sizeof source, &src_idx, &bypass)) return;
  if (bypass) return;
  count = le32p(b1);
  if (count >= 1 && count <= 64 && nki_mod_params_rec(b1, n1, 4, (int)count, trailer, params, 16, &np) && np > 0) {
    /* parsed all targets */
  } else {
    np = 0;
    if (!nki_ascii_at(b1, n1, 4, params[0].target, sizeof params[0].target, &at) || at + 9 > n1) return;
    params[0].intensity = lef32p(b1 + at);
    params[0].flags = b1[at + 6];
    np = 1;
  }
  for (i = 0; i < np && i < 16; i++)
    nki_handle_internal_mod(n, g, params[i].target, src_idx, params[i].intensity, params[i].flags, source, b2, n2, source);
}
/* After an external modulator's target, intensity and description are 0..2 unknown bytes, then the modulation
   shaper (0 none, 1 a 128-step table, 2 a curve), then 0..1 unknown byte and the source: an ASCII name, u32 1,
   u32 source type and, for a MIDI CC, its controller byte. */
typedef struct {
  char target[64];
  float intensity;
  int flags;
  const uint8_t *shaper;
  int shaper_kind, shaper_active, shaper_n;
} NkiExtTarget;

static int nki_ext_table_valid(const uint8_t *tbl) {
  int i;
  for (i = 0; i < 128; i++) {
    double v = lef32p(tbl + i * 4);
    if (!isfinite(v) || v < 0 || v > 1.001) return 0;
  }
  return 1;
}
static int nki_ext_points_valid(const uint8_t *pts, int cnt) {
  int i;
  if (cnt < 1 || cnt > 128) return 0;
  for (i = 0; i < cnt; i++) {
    double x = lef32p(pts + i * 12), y = lef32p(pts + i * 12 + 4);
    if (!isfinite(x) || !isfinite(y) || x < 0 || x > 1.001 || y < 0 || y > 1.001) return 0;
  }
  return 1;
}
static int nki_ext_shaper(const uint8_t *b, size_t n, size_t off, size_t *next, NkiExtTarget *t) {
  if (off >= n) return 0;
  switch (b[off]) {
    case 0: *next = off + 1; return 1;
    case 1:
      if (off + 2 + 512 > n) return 0;
      if (b[off + 1] && !nki_ext_table_valid(b + off + 2)) return 0;
      if (t) { t->shaper = b + off + 2; t->shaper_kind = 1; t->shaper_active = b[off + 1]; }
      *next = off + 2 + 512; return 1;
    case 2: {
      size_t cnt;
      if (off + 3 > n) return 0;
      cnt = b[off + 2];
      if (off + 3 + cnt * 12 > n) return 0;
      if (b[off + 1] && !nki_ext_points_valid(b + off + 3, (int)cnt)) return 0;
      if (t) { t->shaper = b + off + 3; t->shaper_kind = 2; t->shaper_active = b[off + 1]; t->shaper_n = (int)cnt; }
      *next = off + 3 + cnt * 12; return 1;
    }
    default: return 0;
  }
}
static int nki_parse_ext_targets(const uint8_t *blk, size_t size, size_t p, int rem,
                                 NkiExtTarget *out, int max, int *nout,
                                 char *src, size_t scap, int *stype, int *cc, int allow_extra) {
  if (rem == 0) {
    int extra;
    for (extra = 0; extra <= allow_extra; extra++) {
      size_t q = p + (size_t)extra, nx;
      uint32_t one, st;
      if (q + 10 > size) continue;
      if (!nki_ascii_at(blk, size, q, src, scap, &nx) || nx == q + 4 || nx + 8 > size) continue;
      one = le32p(blk + nx); st = le32p(blk + nx + 4);
      if (one != 1 || st > 16) continue;
      *stype = (int)st;
      *cc = st == 4 && nx + 9 <= size ? blk[nx + 8] : -1;
      return 1;
    }
    return 0;
  }
  {
    NkiExtTarget t;
    char desc[64], target[64];
    size_t q, nx;
    uint16_t marker;
    int unk;
    memset(&t, 0, sizeof t);
    t.shaper_kind = 0;
    if (p >= size || !nki_ascii_at(blk, size, p, target, sizeof target, &q) || q + 9 > size) return 0;
    snprintf(t.target, sizeof t.target, "%s", target);
    t.intensity = lef32p(blk + q);
    marker = le16p(blk + q + 4);
    t.flags = blk[q + 6];
    if (marker != 0xFFFF && marker != 0x029A && marker != 0) return 0;
    q += 9;
    if (q + 4 <= size && le32p(blk + q) == 0xFFFFFFFFu) q += 4;
    else if (!nki_ascii_at(blk, size, q, desc, sizeof desc, &q)) return 0;
    for (unk = 0; unk <= 2; unk++) {
      size_t next;
      NkiExtTarget tt = t;
      if (!nki_ext_shaper(blk, size, q + (size_t)unk, &next, &tt)) continue;
      if (nki_parse_ext_targets(blk, size, next, rem - 1, out, max, nout, src, scap, stype, cc, allow_extra)) {
        if (*nout < max) out[*nout] = tt;
        (*nout)++;
        return 1;
      }
    }
    (void)nx;
  }
  return 0;
}
static int nki_ext_shaper_curve(Nki *n, const NkiExtTarget *t) {
  float vals[128]; int i;
  if (!t->shaper || !t->shaper_active || t->shaper_kind < 1) return -1;
  if (t->shaper_kind == 1) {
    if (!nki_ext_table_valid(t->shaper)) return -1;
    for (i = 0; i < 128; i++) {
      double v = lef32p(t->shaper + i * 4);
      vals[i] = (float)nki_clampd(v, 0.0, 1.0);
    }
  } else if (t->shaper_kind == 2) {
    struct P { double x, y; } pts[128];
    int cnt = t->shaper_n, j;
    double xs, ys;
    if (!nki_ext_points_valid(t->shaper, cnt)) return -1;
    for (i = 0; i < cnt; i++) {
      double x = lef32p(t->shaper + i * 12), y = lef32p(t->shaper + i * 12 + 4);
      pts[i].x = x; pts[i].y = y;
    }
    for (i = 1; i < cnt; i++) {
      struct P pv = pts[i];
      for (j = i - 1; j >= 0 && pts[j].x > pv.x; j--) pts[j + 1] = pts[j];
      pts[j + 1] = pv;
    }
    for (i = 0; i < 128; i++) {
      double x = (double)i / 127.0, y;
      if (x <= pts[0].x) y = pts[0].y;
      else if (x >= pts[cnt - 1].x) y = pts[cnt - 1].y;
      else {
        int k = 0;
        while (k + 1 < cnt && pts[k + 1].x < x) k++;
        xs = pts[k].x; ys = pts[k].y;
        if (pts[k + 1].x > xs) y = ys + (pts[k + 1].y - ys) * (x - xs) / (pts[k + 1].x - xs);
        else y = pts[k + 1].y;
      }
      vals[i] = (float)nki_clampd(y, 0.0, 1.0);
    }
  } else return -1;
  return nki_curve_add(n, vals);
}
static void nki_parse_external_block(Nki *n, NkiGroup *g, const uint8_t *blk, size_t size) {
  NkiExtTarget ts[16];
  char src[64];
  int ntargets = 0, stype = -1, cc = -1, i, any = 0;
  uint32_t count;
  if (!blk || size < 13 || le32p(blk) < 1) return;
  count = le32p(blk);
  if (count > 16) count = 16;
  /* prefer an exact source alignment, tolerating one trailing pad byte only when nothing lines up otherwise */
  if (!nki_parse_ext_targets(blk, size, 4, (int)count, ts, 16, &ntargets, src, sizeof src, &stype, &cc, 0)) {
    ntargets = 0; stype = -1; cc = -1;
    if (!nki_parse_ext_targets(blk, size, 4, (int)count, ts, 16, &ntargets, src, sizeof src, &stype, &cc, 1)) {
      n->ig_other_mod = 1; return;
    }
  }
  for (i = 0; i < ntargets && i < 16; i++) {
    int shaper = -1;
    if (!isfinite(ts[i].intensity)) continue;
    if (ts[i].intensity != 0) shaper = nki_ext_shaper_curve(n, &ts[i]);
    nki_handle_external_mod(n, g, ts[i].target, stype, cc, ts[i].intensity, ts[i].flags, shaper, src);
    any = 1;
  }
  (void)any;
}

static char *nki_dup(const char *s) {
  size_t n = strlen(s) + 1; char *p = malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

static const char *nki_base(const char *p);
static int nki_path_has_ci(const char *path, const char *needle) {
  size_t n = strlen(needle), i;
  if (!path || !n) return 0;
  for (; *path; path++) {
    for (i = 0; i < n; i++) {
      char a = path[i], b = needle[i];
      if (!a) return 0;
      if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
      if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
      if (a != b) break;
    }
    if (i == n) return 1;
  }
  return 0;
}
static int nki_path_ends_ci(const char *path, const char *suffix) {
  size_t n = strlen(path), m = strlen(suffix), i;
  if (n < m) return 0;
  path += n - m;
  for (i = 0; i < m; i++) {
    char a = path[i], b = suffix[i];
    if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
    if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
    if (a != b) return 0;
  }
  return 1;
}
/* IR sample names from a Kontakt file list: basename only, kept in file-index order; an empty slot keeps
   indices aligned when the surrounding table also holds non-IR entries (modern FILENAME_LIST version 3) */
static int nki_add_ir_path(Nki *n, const char *path) {
  const char *base;
  char *s;
  if (!n || !path) return 1;
  base = nki_base(path);
  if (!base[0]) path = "";
  if (!nki_grow((void **)&n->ir_paths, &n->cap_ir_paths, n->nir_paths + 1, sizeof *n->ir_paths)) return 0;
  s = nki_dup(base);
  if (!s) return 0;
  n->ir_paths[n->nir_paths++] = s;
  return 1;
}
static int nki_add_ir_slot(Nki *n, const char *path, int is_ir) {
  return nki_add_ir_path(n, is_ir ? path : "");
}

static const char *nki_base(const char *p) {
  const char *b = p, *q;
  for (q = p; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') b = q + 1;
  return b;
}

static void nki_copy(char *dst, size_t cap, const char *src) {
  if (!cap) return;
  if (!src) src = "";
  strncpy(dst, src, cap - 1); dst[cap - 1] = 0;
}

static int nki_exists_w(const wchar_t *w) {
  DWORD a = GetFileAttributesW(w);
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* UTF-8 to a malloc'd UTF-16, or NULL */
static wchar_t *nki_widen(const char *s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  wchar_t *w;
  if (n <= 0 || !(w = malloc(sizeof(wchar_t) * (size_t)n))) return NULL;
  if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n)) { free(w); return NULL; }
  return w;
}

/* UTF-16 to a malloc'd UTF-8, or NULL */
static char *nki_narrow(const wchar_t *w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  char *s;
  if (n <= 0 || !(s = malloc((size_t)n))) return NULL;
  if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL)) { free(s); return NULL; }
  return s;
}

static int nki_find_in_dir(const wchar_t *dir, const wchar_t *name, int depth, Nki *n, wchar_t *out, int ocap) {
  wchar_t pat[NKI_WP]; WIN32_FIND_DATAW fd; HANDLE h;
  if (depth > NKI_UP || n->dirs_left <= 0 || GetTickCount64() > n->until) return 0;
  if (swprintf(pat, NKI_WP, L"%ls\\*", dir) < 0) return 0;
  h = FindFirstFileW(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  n->dirs_left--;
  do {
    wchar_t sub[NKI_WP];
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (depth < NKI_UP && swprintf(sub, NKI_WP, L"%ls\\%ls", dir, fd.cFileName) > 0 &&
          nki_find_in_dir(sub, name, depth + 1, n, out, ocap)) { FindClose(h); return 1; }
    } else if (!_wcsicmp(fd.cFileName, name)) {
      if (swprintf(out, (size_t)ocap, L"%ls\\%ls", dir, fd.cFileName) > 0) { FindClose(h); return 1; }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return 0;
}

/* name index of the instrument's package folder, for samples whose stored paths no longer match the folder
   layout (author's home folder, renamed sample folders, samples beside the Kontakt folder) */
static void nki_index_scan(Nki *n, const wchar_t *dir, int depth) {
  wchar_t pat[NKI_WP], sub[NKI_WP];
  WIN32_FIND_DATAW fd; HANDLE h;
  if (depth > NKI_UP || n->nidx >= NKI_MAX_INDEX || n->idx_dirs >= NKI_MAX_DIRS || GetTickCount64() > n->idx_until) return;
  if (swprintf(pat, NKI_WP, L"%ls\\*", dir) < 0) return;
  h = FindFirstFileW(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  n->idx_dirs++;
  do {
    if (n->nidx >= NKI_MAX_INDEX || n->idx_dirs >= NKI_MAX_DIRS || GetTickCount64() > n->idx_until) break;
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    if (fd.cFileName[0] == L'.') continue;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (!_wcsicmp(fd.cFileName, L"__MACOSX")) continue;
      if (depth < NKI_UP && swprintf(sub, NKI_WP, L"%ls\\%ls", dir, fd.cFileName) > 0)
        nki_index_scan(n, sub, depth + 1);
    } else if (swprintf(sub, NKI_WP, L"%ls\\%ls", dir, fd.cFileName) > 0) {
      char *p = nki_narrow(sub), *b = nki_narrow(fd.cFileName);
      if (p && b && nki_grow((void **)&n->idx, &n->capidx, n->nidx + 1, sizeof *n->idx)) {
        n->idx[n->nidx].base = b; n->idx[n->nidx].path = p; n->nidx++;
        b = NULL; p = NULL;
      }
      free(p); free(b);
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}
static int nki_find_stem_dir(const wchar_t *dir, const wchar_t *stem, int depth, Nki *n, wchar_t *out, int cap) {
  wchar_t pat[NKI_WP], sub[NKI_WP];
  WIN32_FIND_DATAW fd; HANDLE h;
  if (depth > NKI_UP || n->dirs_left <= 0 || GetTickCount64() > n->until) return 0;
  if (swprintf(pat, NKI_WP, L"%ls\\*", dir) < 0) return 0;
  h = FindFirstFileW(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  n->dirs_left--;
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    if (fd.cFileName[0] == L'.') continue;
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
    if (!_wcsicmp(fd.cFileName, stem) && swprintf(out, (size_t)cap, L"%ls\\%ls", dir, fd.cFileName) > 0) {
      FindClose(h);
      return 1;
    }
    if (depth < NKI_UP && swprintf(sub, NKI_WP, L"%ls\\%ls", dir, fd.cFileName) > 0 &&
        nki_find_stem_dir(sub, stem, depth + 1, n, out, cap)) {
      FindClose(h);
      return 1;
    }
  } while (FindNextFileW(h, &fd) && n->dirs_left > 0 && GetTickCount64() <= n->until);
  FindClose(h);
  return 0;
}
static int nki_dir_exists(const wchar_t *p) {
  DWORD a = GetFileAttributesW(p);
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static int nki_sibling_prefix_dir(const wchar_t *parent, const wchar_t *stem) {
  wchar_t pat[NKI_WP], sub[NKI_WP]; WIN32_FIND_DATAW fd; HANDLE h; size_t sl = wcslen(stem);
  if (sl < 3) return 0;
  if (swprintf(pat, NKI_WP, L"%ls\\*", parent) < 0) return 0;
  h = FindFirstFileW(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
    if (wcslen(fd.cFileName) > sl && !_wcsnicmp(fd.cFileName, stem, sl)) {
      if (swprintf(sub, NKI_WP, L"%ls\\%ls", parent, fd.cFileName) > 0 && nki_dir_exists(sub)) {
        FindClose(h);
        return 1;
      }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return 0;
}
static void nki_index_root(const wchar_t *dir, wchar_t *out, int cap) {
  wchar_t d[NKI_WP]; size_t n, cut = 0;
  wcsncpy(d, dir, NKI_WP - 1); d[NKI_WP - 1] = 0;
  n = wcslen(d); while (n > 1 && (d[n - 1] == L'\\' || d[n - 1] == L'/')) d[--n] = 0;
  for (const wchar_t *p = d; *p; ) {
    const wchar_t *st = p;
    size_t len;
    while (*p && *p != L'\\' && *p != L'/') p++;
    len = (size_t)(p - st);
    if ((len == 7 && !_wcsnicmp(st, L"Kontakt", 7)) || (len == 11 && !_wcsnicmp(st, L"Instruments", 11)))
      cut = (size_t)(st - d);
    if (*p) p++;
  }
  if (cut > 1) {
    size_t rn = cut;
    if (rn > 0 && (d[rn - 1] == L'\\' || d[rn - 1] == L'/')) rn--;
    if (rn == 0) rn = cut;
    if (rn >= (size_t)cap) rn = (size_t)cap - 1;
    memcpy(out, d, rn * sizeof(wchar_t)); out[rn] = 0;
    return;
  }
  /* a package may keep its presets in a category folder (or a converter's folder) and its samples in a
     sibling Audio/Samples folder or a similarly named sibling category; if so the package root is the parent */
  {
    wchar_t anc[NKI_WP], stem[NKI_WP], chk[NKI_WP];
    const wchar_t *base = wcsrchr(d, L'\\');
    const wchar_t *mk[4] = { L"Kontakt", L"Instruments", L"Samples", L"Audio" };
    int level, k;
    base = base ? base + 1 : d;
    wcsncpy(stem, base, NKI_WP - 1); stem[NKI_WP - 1] = 0;
    wcsncpy(anc, d, NKI_WP - 1); anc[NKI_WP - 1] = 0;
    for (level = 0; level < 4; level++) {
      wchar_t *sl = wcsrchr(anc, L'\\');
      if (!sl) sl = wcsrchr(anc, L'/');
      if (!sl || sl == anc) break;
      *sl = 0;
      if (!anc[0] || (anc[1] == L':' && !anc[2])) break;
      for (k = 0; k < 4; k++) {
        if (swprintf(chk, NKI_WP, L"%ls\\%ls", anc, mk[k]) > 0 && nki_dir_exists(chk)) {
          wcsncpy(out, anc, (size_t)cap - 1); out[cap - 1] = 0;
          return;
        }
      }
      if (nki_sibling_prefix_dir(anc, stem)) {
        wcsncpy(out, anc, (size_t)cap - 1); out[cap - 1] = 0;
        return;
      }
    }
  }
  wcsncpy(out, d, (size_t)cap - 1); out[cap - 1] = 0;
}
static char *nki_index_lookup(Nki *n, const wchar_t *base) {
  if (!n->idx_done) {
    wchar_t root[NKI_WP];
    n->idx_done = 1;
    n->idx_until = GetTickCount64() + NKI_SEARCH_MS;
    nki_index_root(n->dir, root, NKI_WP);
    if (root[0]) nki_index_scan(n, root, 0);
  }
  {
    char *b = nki_narrow(base);
    int i;
    if (!b) return NULL;
    for (i = 0; i < n->nidx; i++) if (!_stricmp(n->idx[i].base, b)) {
      char *r = nki_dup(n->idx[i].path);
      free(b);
      return r;
    }
    free(b);
  }
  return NULL;
}

/* Windows can't hold * ? < > " | : in a file name; libraries moved from another system often have those
   characters replaced by _ on disk while the NKI still names the old file. Returns 1 when anything changed. */
static int nki_sanitize_base(const wchar_t *base, wchar_t *out, size_t cap) {
  size_t i; int changed = 0;
  if (!cap) return 0;
  for (i = 0; base[i] && i < cap - 1; i++) {
    wchar_t c = base[i];
    if (c == L'*' || c == L'?' || c == L'<' || c == L'>' || c == L'"' || c == L'|' || c == L':') {
      c = L'_'; changed = 1;
    }
    out[i] = c;
  }
  out[i] = 0;
  return changed;
}

/* resolves rel (relative to the nki folder unless absolute) to a path that exists, else NULL */
static char *nki_resolve(Nki *n, const char *rel) {
  wchar_t *w = nki_widen(rel), *base, *stemw = NULL, cand[NKI_WP], found[NKI_WP];
  char *u = NULL, *dot;
  if (!w) return NULL;
  if (n->fallback_name[0]) stemw = nki_widen(n->fallback_name);
  /* a protected sample path: <archive>.nkx followed directly by the path inside it. The path as stored may
     come from the library author's machine (another drive or folder); find the .nkx archive beside the NKI,
     in Samples beside it, or up to a few folders above. */
  {
    size_t i;
    for (i = 0; w[i]; i++) if (w[i] == L'.' && !_wcsnicmp(w + i, L".nkx", 4) && w[i + 4] && w[i + 4] != L'\\' && w[i + 4] != L'/') {
      size_t alen = i + 4;
      wchar_t arch[NKI_WP], full[NKI_WP], achk[NKI_WP], basew[NKI_WP], d[NKI_WP];
      if (alen < NKI_WP) {
        const wchar_t *basep;
        memcpy(arch, w, alen * sizeof(wchar_t)); arch[alen] = 0;
        basep = wcsrchr(arch, L'\\'); { const wchar_t *b2 = wcsrchr(arch, L'/'); if (b2 && (!basep || b2 > basep)) basep = b2; }
        basep = basep ? basep + 1 : arch;
        wcsncpy(basew, basep, NKI_WP - 1); basew[NKI_WP - 1] = 0;
        if (((arch[0] && arch[1] == L':') || (arch[0] == L'\\' && arch[1] == L'\\')) && nki_exists_w(arch)) {
          if (swprintf(full, NKI_WP, L"%ls%ls", arch, w + alen) > 0) u = nki_narrow(full);
        } else if (n->dir[0]) {
          if (swprintf(achk, NKI_WP, L"%ls%ls", n->dir, arch) > 0 && nki_exists_w(achk)) {
            if (swprintf(full, NKI_WP, L"%ls%ls", achk, w + alen) > 0) u = nki_narrow(full);
          }
          if (!u && swprintf(achk, NKI_WP, L"%ls%ls", n->dir, basew) > 0 && nki_exists_w(achk)) {
            if (swprintf(full, NKI_WP, L"%ls%ls", achk, w + alen) > 0) u = nki_narrow(full);
          }
          if (!u) {
            int level;
            wcsncpy(d, n->dir, NKI_WP - 1); d[NKI_WP - 1] = 0;
            for (level = 0; level < 4 && d[0]; level++) {
              size_t dl = wcslen(d);
              while (dl > 1 && (d[dl - 1] == L'\\' || d[dl - 1] == L'/')) d[--dl] = 0;
              if (swprintf(achk, NKI_WP, L"%ls\\Samples\\%ls", d, basew) > 0 && nki_exists_w(achk)) {
                if (swprintf(full, NKI_WP, L"%ls%ls", achk, w + alen) > 0) u = nki_narrow(full);
                break;
              }
              if (swprintf(achk, NKI_WP, L"%ls\\%ls", d, basew) > 0 && nki_exists_w(achk)) {
                if (swprintf(full, NKI_WP, L"%ls%ls", achk, w + alen) > 0) u = nki_narrow(full);
                break;
              }
              {
                wchar_t *slash = wcsrchr(d, L'\\');
                if (!slash) slash = wcsrchr(d, L'/');
                if (!slash || slash == d) break;
                *slash = 0;
              }
            }
          }
        }
        if (u) goto done;
      }
      break;
    }
  }
  base = wcsrchr(w, L'\\'); { wchar_t *b2 = wcsrchr(w, L'/'); if (b2 && (!base || b2 > base)) base = b2; }
  base = base ? base + 1 : w;
  /* a Windows drive path written with forward slashes or as /Volumes is not absolute here: try both joins */
  if ((w[0] && w[1] == L':') || (w[0] == L'\\' && w[1] == L'\\')) {
    if (nki_exists_w(w)) { u = nki_narrow(w); goto done; }
  }
  if (n->dir[0]) {
    if (swprintf(cand, NKI_WP, L"%ls%ls", n->dir, w) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
    if (swprintf(cand, NKI_WP, L"%ls%ls", n->dir, base) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
    /* Kontakt 8's FILENAME_LIST_EX may write library-root-relative paths (e.g. "Content/Presets/..."), and
       instruments often sit in Instruments/ with samples in a sibling Samples/ folder: try each parent folder. */
    {
      wchar_t anc[NKI_WP]; int up;
      wcsncpy(anc, n->dir, NKI_WP - 1); anc[NKI_WP - 1] = 0;
      {
        size_t al = wcslen(anc);
        while (al > 0 && (anc[al - 1] == L'\\' || anc[al - 1] == L'/')) anc[--al] = 0;
      }
      for (up = 0; up < 6 && anc[0]; up++) {
        wchar_t *sl = wcsrchr(anc, L'\\');
        if (!sl) sl = wcsrchr(anc, L'/');
        if (!sl || sl == anc) break;
        *sl = 0;
        if (!anc[0] || (anc[1] == L':' && !anc[2])) break;
        if (w[0] != L'\\' && w[0] != L'/') {
          if (swprintf(cand, NKI_WP, L"%ls\\%ls", anc, w) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
        }
        if (swprintf(cand, NKI_WP, L"%ls\\Samples\\%ls", anc, base) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
      }
    }
    {
      wchar_t sroot[NKI_WP];
      nki_index_root(n->dir, sroot, NKI_WP);
      if (sroot[0] && stemw) {
        if (swprintf(cand, NKI_WP, L"%ls\\%ls\\%ls", sroot, stemw, base) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
        if (swprintf(cand, NKI_WP, L"%ls\\Audio\\%ls\\%ls", sroot, stemw, base) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
        if (swprintf(cand, NKI_WP, L"%ls\\Samples\\%ls\\%ls", sroot, stemw, base) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
        if (swprintf(cand, NKI_WP, L"%ls\\Audio\\%ls", sroot, base) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
      }
      if (!n->stem_dir_tried && sroot[0] && stemw && stemw[0]) {
        n->stem_dir_tried = 1;
        n->dirs_left = 2000; n->until = GetTickCount64() + NKI_SEARCH_MS;
        nki_find_stem_dir(sroot, stemw, 0, n, n->stem_dir, NKI_WP);
      }
      if (n->stem_dir[0] && swprintf(cand, NKI_WP, L"%ls\\%ls", n->stem_dir, base) > 0 && nki_exists_w(cand)) {
        u = nki_narrow(cand); goto done;
      }
    }
    n->dirs_left = NKI_MAX_DIRS; n->until = GetTickCount64() + NKI_SEARCH_MS;
    if (nki_find_in_dir(n->dir, base, 0, n, found, NKI_WP)) { u = nki_narrow(found); goto done; }
    u = nki_index_lookup(n, base);
    if (u) goto done;
    {
      wchar_t sbase[NKI_WP];
      if (nki_sanitize_base(base, sbase, NKI_WP)) {
        if (swprintf(cand, NKI_WP, L"%ls%ls", n->dir, sbase) > 0 && nki_exists_w(cand)) { u = nki_narrow(cand); goto done; }
        n->dirs_left = NKI_MAX_DIRS; n->until = GetTickCount64() + NKI_SEARCH_MS;
        if (nki_find_in_dir(n->dir, sbase, 0, n, found, NKI_WP)) { u = nki_narrow(found); goto done; }
        u = nki_index_lookup(n, sbase);
        if (u) goto done;
      }
    }
  }
done:
  free(stemw);
  free(w);
  if (u) {
    for (dot = u; *dot; dot++) if (*dot == '/') *dot = '\\';
  }
  return u;
}

static int nki_add_sample(Nki *n, const char *path, const char *name, const char *rel, uint32_t frames) {
  NkiSample *s;
  if (n->ns >= NKI_MAX_SAMPLES) return -1;
  if (!nki_grow((void **)&n->s, &n->caps, n->ns + 1, sizeof *n->s)) return -1;
  s = &n->s[n->ns];
  memset(s, 0, sizeof *s);
  s->path = path ? nki_dup(path) : NULL;
  s->name = nki_dup(name ? name : (path ? nki_base(path) : ""));
  s->rel = rel ? nki_dup(rel) : NULL;
  s->frames = frames;
  if ((path && !s->path) || !s->name || (rel && !s->rel)) { free(s->path); free(s->name); free(s->rel); return -1; }
  return n->ns++;
}

/* adds a sample named by a path as written; resolves it relative to the nki when possible */
static int nki_add_path(Nki *n, const char *as_written, uint32_t frames) {
  char *resolved = nki_resolve(n, as_written);
  const char *base = nki_base(as_written);
  int id = nki_add_sample(n, resolved, base, as_written, frames);
  free(resolved);
  return id;
}

static NkiGroup *nki_add_group(Nki *n) {
  NkiGroup *g;
  if (n->ng >= NKI_MAX_GROUPS) return NULL;
  if (!nki_grow((void **)&n->g, &n->capg, n->ng + 1, sizeof *n->g)) return NULL;
  g = &n->g[n->ng++];
  memset(g, 0, sizeof *g);
  g->volume = 1; g->pan = 0; g->tune = 1; g->keytrack = 1; g->cycle_class = 0; g->key_switch = -1;
  return g;
}

static NkiZone *nki_add_zone(Nki *n) {
  NkiZone *z;
  if (n->nz >= NKI_MAX_ZONES) return NULL;
  if (!nki_grow((void **)&n->z, &n->capz, n->nz + 1, sizeof *n->z)) return NULL;
  z = &n->z[n->nz++];
  memset(z, 0, sizeof *z);
  z->group = -1; z->sample = -1; z->id = n->nz - 1; z->hikey = 127; z->hivel = 127; z->root = 60;
  z->volume = 1; z->tune = 1; z->end = -1; z->loop_off = -1; z->slice_off = -1;
  return z;
}

/* ---- feeding the builder ---- */

static void nki_opi(SfzBuild *b, const char *name, int v) { char t[32]; snprintf(t, sizeof t, "%d", v); sfz_opcode(b, name, t); }
static void nki_opd(SfzBuild *b, const char *name, double v) { char t[64]; snprintf(t, sizeof t, "%.9g", v); sfz_opcode(b, name, t); }
/* Kontakt zone fades are fade distances inside the zone's range; SFZ xfin/xfout take absolute edges. */
static void nki_emit_zone_fades(SfzBuild *b, const NkiZone *z, int lok, int hik, int lov, int hiv) {
  int hi;
  if (!z) return;
  if (z->fade_lok > 0) {
    hi = lok + z->fade_lok; if (hi > 127) hi = 127;
    nki_opi(b, "xfin_lokey", lok); nki_opi(b, "xfin_hikey", hi);
  }
  if (z->fade_hik > 0) {
    int lo = hik - z->fade_hik; if (lo < 0) lo = 0;
    nki_opi(b, "xfout_lokey", lo); nki_opi(b, "xfout_hikey", hik);
  }
  if (z->fade_lov > 0) {
    hi = lov + z->fade_lov; if (hi > 127) hi = 127;
    nki_opi(b, "xfin_lovel", lov); nki_opi(b, "xfin_hivel", hi);
  }
  if (z->fade_hiv > 0) {
    int lo = hiv - z->fade_hiv; if (lo < 0) lo = 0;
    nki_opi(b, "xfout_lovel", lo); nki_opi(b, "xfout_hivel", hiv);
  }
}
static void nki_opf(SfzBuild *b, const char *name, double v) { char t[64]; snprintf(t, sizeof t, "%.6f", v); sfz_opcode(b, name, t); }
static double fx_gain_param(float v);
static void nki_emit_loop_extra(SfzBuild *b, const Nki *n, const NkiZone *z) {
  if (z->loop_count > 0) nki_opi(b, "loop_count", z->loop_count);
  if (z->alt_loop) nki_opi(b, "loop_alt", 1);
  if (z->loop_off >= 0 && z->loop_off < n->nloops) {
    const NkiLoop *l = &n->loops[z->loop_off];
    if (l->present) {
      if (l->xfade > 0) nki_opi(b, "loop_xfade_frames", l->xfade);
      if (l->tuning > 0 && fabs((double)l->tuning - 1.0) > 1e-6)
        nki_opd(b, "loop_tuning", 1200.0 * log((double)l->tuning) / log(2.0));
    }
  }
}

static double nki_tune_semis(double ratio) {
  if (!(ratio > 0)) return 0;
  return 12.0 * log(ratio) / log(2.0);
}

static double nki_vol_db(double ratio) {
  if (!(ratio > 0)) return -144;
  return nki_clampd(6.0 * log(ratio) / log(2.0), -144, 24);
}

/* the round-robin / random cycle length for a zone: the highest cycle class among zones in overlapping ranges
   whose group is started the same way */
static int nki_seq_len(const Nki *n, int zi, int mode) {
  const NkiZone *a = &n->z[zi];
  int j, len = 1;
  for (j = 0; j < n->nz; j++) {
    const NkiZone *b = &n->z[j];
    const NkiGroup *bg;
    int pos;
    if (b->group < 0 || b->group >= n->ng) continue;
    bg = &n->g[b->group];
    if (bg->start_mode != mode) continue;
    if (b->hikey < a->lokey || b->lokey > a->hikey || b->hivel < a->lovel || b->lovel > a->hivel) continue;
    pos = (bg->cycle_class >= 0 ? bg->cycle_class : 0) + 1;
    if (pos > len) len = pos;
  }
  return len;
}

static int nki_starts_with(const char *s, const char *p) {
  size_t n = strlen(p);
  return !_strnicmp(s, p, n);
}
static int nki_is_supported_ep(const char *t) {
  return ksp_const_defined(t);
}
static int nki_is_supported_findmod(const char *t) {
  static const char *const names[] = {
    "GLOBAL_ADSR", "VOL_ENV_TABLE", "TABLE_VOL", "ENV_AHDSR", "CV_PAN", "CV_PITCH", "LFO_SINE",
    "XY_HPF", "XY_LPF", "TABLE_PAN", "TABLE_CUTOFF", "TABLE_LFO", "VEL_VOLUME", "PB_PITCH", NULL
  };
  int i;
  for (i = 0; names[i]; i++) if (!_stricmp(t, names[i])) return 1;
  return 0;
}
static int nki_has_mod_name(const Nki *n, const char *name) {
  int gi, k;
  if (!n || !name || !name[0]) return 0;
  for (gi = 0; gi < n->ng; gi++)
    for (k = 0; k < n->g[gi].nnames; k++)
      if (!_stricmp(n->g[gi].names[k].name, name)) return 1;
  return 0;
}
/* what the runtime cannot do in a scripted preset: unsupported effect/engine parameters or modulator names */
static void nki_scan_script_support(const Nki *n, const char *src, int *fx, int *filt, int *mod) {
  const char *p;
  *fx = *filt = *mod = 0;
  if (!src) return;
  for (p = src; *p; p++) {
    if (*p == '$') {
      char tok[96]; int n = 0;
      const char *q = p;
      while (q[n] && n + 1 < (int)sizeof tok &&
             (isalnum((unsigned char)q[n]) || q[n] == '_' || q[n] == '$')) { tok[n] = q[n]; n++; }
      tok[n] = 0;
      if (nki_starts_with(tok, "$ENGINE_PAR_")) {
        if (!nki_is_supported_ep(tok)) {
          if (nki_starts_with(tok, "$ENGINE_PAR_INTMOD_") || nki_starts_with(tok, "$ENGINE_PAR_MOD_TARGET_") ||
              nki_starts_with(tok, "$ENGINE_PAR_LFO_") || nki_starts_with(tok, "$ENGINE_PAR_STEPSEQ_") ||
              nki_starts_with(tok, "$ENGINE_PAR_ENVF_") || nki_starts_with(tok, "$ENGINE_PAR_FLEXENV_"))
            *mod = 1;
          else if (nki_starts_with(tok, "$ENGINE_PAR_FILTER_") || strstr(tok, "CUTOFF") ||
                   strstr(tok, "RESONANCE"))
            *filt = 1;
          else
            *fx = 1;
        }
      } else if (nki_starts_with(tok, "$EFFECT_TYPE_")) {
        if (_stricmp(tok, "$EFFECT_TYPE_NONE") && _stricmp(tok, "$EFFECT_TYPE_FILTER") &&
            _stricmp(tok, "$EFFECT_TYPE_STEREO") && _stricmp(tok, "$EFFECT_TYPE_REPLIKA") &&
            _stricmp(tok, "$EFFECT_TYPE_DELAY") && _stricmp(tok, "$EFFECT_TYPE_IRC") &&
            _stricmp(tok, "$EFFECT_TYPE_REVERB") && _stricmp(tok, "$EFFECT_TYPE_REVERB2") &&
            _stricmp(tok, "$EFFECT_TYPE_CHORUS") && _stricmp(tok, "$EFFECT_TYPE_FLANGER") &&
            _stricmp(tok, "$EFFECT_TYPE_FLAIR") && _stricmp(tok, "$EFFECT_TYPE_PHASER") &&
            _stricmp(tok, "$EFFECT_TYPE_GAINER") && _stricmp(tok, "$EFFECT_TYPE_INVERTER") &&
            _stricmp(tok, "$EFFECT_TYPE_SEND_LEVELS") && _stricmp(tok, "$EFFECT_TYPE_SOLID_GEQ") &&
            _stricmp(tok, "$EFFECT_TYPE_PLATEREVERB") && _stricmp(tok, "$EFFECT_TYPE_RAUM") &&
            _stricmp(tok, "$EFFECT_TYPE_TAPE_SAT") && _stricmp(tok, "$EFFECT_TYPE_LIMITER") &&
            _stricmp(tok, "$EFFECT_TYPE_TRANSLIM") && _stricmp(tok, "$EFFECT_TYPE_LIMITER_TC") &&
            _stricmp(tok, "$EFFECT_TYPE_COMPRESSOR") && _stricmp(tok, "$EFFECT_TYPE_FB_COMP") &&
            _stricmp(tok, "$EFFECT_TYPE_BUS_COMP") && _stricmp(tok, "$EFFECT_TYPE_PSYCHEDELAY") &&
            _stricmp(tok, "$EFFECT_TYPE_CHORAL") && _stricmp(tok, "$EFFECT_TYPE_PHASIS") &&
            _stricmp(tok, "$EFFECT_TYPE_DISTORTION") && _stricmp(tok, "$EFFECT_TYPE_DSTORTION") &&
            _stricmp(tok, "$EFFECT_TYPE_SKREAMER") && _stricmp(tok, "$EFFECT_TYPE_LOFI") &&
            _stricmp(tok, "$EFFECT_TYPE_TRANS_MASTER") && _stricmp(tok, "$EFFECT_TYPE_CABINET") &&
            _stricmp(tok, "$EFFECT_TYPE_ACBOX") && _stricmp(tok, "$EFFECT_TYPE_CAT") &&
            _stricmp(tok, "$EFFECT_TYPE_CRYWAH") && _stricmp(tok, "$EFFECT_TYPE_HOTSOLO") &&
            _stricmp(tok, "$EFFECT_TYPE_JUMP") && _stricmp(tok, "$EFFECT_TYPE_SHAPER") &&
            _stricmp(tok, "$EFFECT_TYPE_TWANG") && _stricmp(tok, "$EFFECT_TYPE_VAN") &&
            _stricmp(tok, "$EFFECT_TYPE_VAN51"))
          *fx = 1;
      } else if (nki_starts_with(tok, "$FILTER_TYPE_")) {
        if (!ksp_const_defined(tok)) *filt = 1;
      }
    } else if (!_strnicmp(p, "find_mod", 8)) {
      const char *q = p + 8;
      while (*q == ' ' || *q == '\t') q++;
      if (*q == '(') {
        while (*q && *q != '"') q++;
        if (*q == '"') {
          char nm[48]; int nl = 0; q++;
          while (*q && *q != '"' && nl + 1 < (int)sizeof nm) nm[nl++] = *q++;
          nm[nl] = 0;
          if (nl && !nki_is_supported_findmod(nm) && !nki_has_mod_name(n, nm)) *mod = 1;
        }
      }
    }
  }
}
static void nki_report_ignored(SfzBuild *b, const Nki *n) {
  if (n->ig_other_mod) sfz_ignored(b, "unsupported modulators");
  if (n->ig_other_env) sfz_ignored(b, "pitch and filter envelopes");
  if (n->ig_other_start) sfz_ignored(b, "other start criteria");
  if (n->ig_other_zone) sfz_ignored(b, "zone settings Samplosis can't play");
  if (n->scripted) {
    int fx = 0, filt = 0, mod = 0, si;
    for (si = 0; si < n->nscripts && si < KSP_MAX_SCRIPT_SLOTS; si++) {
      int sfx = 0, sfilt = 0, smod = 0;
      nki_scan_script_support(n, n->scripts[si], &sfx, &sfilt, &smod);
      fx |= sfx; filt |= sfilt; mod |= smod;
    }
    if (n->nscripts > KSP_MAX_SCRIPT_SLOTS) sfz_ignored(b, "extra KSP script slots");
    if (filt) sfz_ignored(b, "KSP filter parameters");
    if (fx) sfz_ignored(b, "KSP effects and sends");
    if (mod) sfz_ignored(b, "KSP modulators");
  } else if (n->ksp_failed) {
    sfz_ignored(b, "KSP script logic");
  }
}

static void nki_feed_snapshot(SfzBuild *b, Nki *n, const NkiSnap *s);

/* the controller plumbing and sends a preset starts with: the script's set_controller starting values and CC
   routes, and the snapshot's reverb send (CC91) */
static void nki_emit_control(SfzBuild *b, Nki *n, int reverb) {
  int i, any = 0;
  for (i = 0; i < 128; i++) if (n->cc_init[i] >= 0) any = 1;
  for (i = 1; i < 128; i++) if (n->cc_route[i]) any = 1;
  if (reverb >= 0) any = 1;
  if (!any) return;
  sfz_header(b, "control");
  for (i = 0; i < 128; i++) if (n->cc_init[i] >= 0) {
    char nm[24]; snprintf(nm, sizeof nm, "set_cc%d", i); nki_opi(b, nm, n->cc_init[i]);
  }
  for (i = 1; i < 128; i++) if (n->cc_route[i]) {
    char v[24]; snprintf(v, sizeof v, "%d %d", i, (int)n->cc_route[i] - 1);
    sfz_opcode(b, "samplosis_cc_route", v);
  }
  if (reverb >= 0) nki_opi(b, "set_cc91", reverb);
}

static void nki_ccvol_opcode(SfzBuild *b, const NkiGroup *g) {
  int i;
  for (i = 0; i < g->nccvol; i++) {
    int cc = g->ccvol[i].cc;
    double d = g->ccvol[i].depth;
    char nm[40];
    if (cc < 0 || d <= 0) continue;
    if (g->ccvol[i].curve >= 0) {
      snprintf(nm, sizeof nm, "amplitude_curvecc%d", cc);
      nki_opi(b, nm, 100 + g->ccvol[i].curve);
    }
    snprintf(nm, sizeof nm, "amplitude_oncc%d", cc);
    nki_opd(b, nm, d * 100.0);
  }
}

/* group modulators as SFZ flex envelopes, LFOs and controller/velocity/key modulation opcodes */
static void nki_emit_mods(SfzBuild *b, const NkiGroup *g, int script) {
  int i, eg = 0, lfo = 0;
  double cgain = 1.0, cpan = 0.0, ccents = 0.0;
  char nm[64];
  if (!g) return;
  for (i = 0; i < g->nmods; i++) {
    const NkiMod *m = &g->mods[i];
    if (m->source == NKIM_S_CONSTANT) {
      if (m->target == NKIM_T_VOLUME) cgain *= nki_clampd(1.0 - m->intensity, 0.0, 4.0);
      else if (m->target == NKIM_T_PAN) cpan += nki_clampd(m->intensity, -1.0, 1.0) * 100.0;
      else if (m->target == NKIM_T_CUTOFF) ccents += nki_clampd(m->intensity * 12000.0, -12000.0, 12000.0);
      continue;
    }
    if (m->source == NKIM_S_ENV) {
      double depth, times[4], levels[4];
      int points, sustain, cv, j;
      if (m->target == NKIM_T_PITCH) depth = m->intensity * 1200.0;
      else if (m->target == NKIM_T_CUTOFF) depth = m->intensity * 12000.0;
      else if (m->target == NKIM_T_PAN) depth = m->intensity * 100.0;
      else continue;
      if (!isfinite(depth) || fabs(depth) < 1e-9 || eg >= SMP_FLEX_MAX) continue;
      eg++;
      cv = m->env_curve < -0.05 ? 4 : m->env_curve > 0.05 ? 5 : 0;
      memset(times, 0, sizeof times); memset(levels, 0, sizeof levels);
      if (m->env_kind == 2) {
        points = 2; sustain = 1;
        levels[0] = 1; times[1] = m->env_decay; levels[1] = 0;
      } else if (m->env_kind == 1) {
        points = 3; sustain = 2;
        times[0] = m->env_attack; levels[0] = 1;
        times[1] = m->env_hold; levels[1] = 1;
        times[2] = m->env_decay; levels[2] = 0;
      } else {
        points = 4; sustain = 2;
        times[0] = m->env_attack; levels[0] = 1;
        times[1] = m->env_hold; levels[1] = 1;
        times[2] = m->env_decay; levels[2] = m->env_sustain;
        times[3] = m->env_release; levels[3] = 0;
      }
      snprintf(nm, sizeof nm, "eg%d_%s", eg,
               m->target == NKIM_T_PITCH ? "pitch" : m->target == NKIM_T_CUTOFF ? "cutoff" : "pan");
      nki_opd(b, nm, depth);
      for (j = 0; j < points; j++) {
        snprintf(nm, sizeof nm, "eg%d_time%d", eg, j); nki_opd(b, nm, times[j]);
        snprintf(nm, sizeof nm, "eg%d_level%d", eg, j); nki_opd(b, nm, levels[j]);
        if (cv) { snprintf(nm, sizeof nm, "eg%d_curve%d", eg, j); nki_opi(b, nm, cv); }
      }
      snprintf(nm, sizeof nm, "eg%d_sustain", eg); nki_opi(b, nm, sustain);
    } else if (m->source == NKIM_S_LFO) {
      double depth = 0, db = 0;
      int swwave = 1;
      if (m->target == NKIM_T_PITCH) depth = m->intensity * 1200.0;
      else if (m->target == NKIM_T_CUTOFF) depth = m->intensity * 12000.0;
      else if (m->target == NKIM_T_PAN) depth = m->intensity * 100.0;
      else if (m->target == NKIM_T_VOLUME) {
        double a = fabs(m->intensity);
        if (a > 1.0) a = 1.0;
        if (a <= 0) continue;
        db = -20.0 * log10(1.0 - a);
        if (!isfinite(db) || db > 96.0) db = 96.0;
        depth = db;
      } else continue;
      if (!isfinite(m->lfo_freq) || m->lfo_freq <= 0) continue;
      if (!isfinite(depth) || fabs(depth) < 1e-9 || lfo >= SMP_FLEX_MAX) continue;
      lfo++;
      if (m->lfo_wave != 4) {
        switch (m->lfo_wave) {
          case 0: swwave = 1; break;             /* sine */
          case 1: swwave = 3; break;             /* square */
          case 2: swwave = 0; break;             /* triangle */
          case 3: swwave = 7; break;             /* sawtooth down */
          default: swwave = 1; break;
        }
      }
      snprintf(nm, sizeof nm, "lfo%d_freq", lfo); nki_opd(b, nm, m->lfo_freq);
      if (m->lfo_wave == 4) {
        snprintf(nm, sizeof nm, "lfo%d_samplosis_random", lfo); nki_opi(b, nm, 1);
      } else {
        snprintf(nm, sizeof nm, "lfo%d_wave", lfo); nki_opi(b, nm, swwave);
      }
      if (m->lfo_delay > 0) { snprintf(nm, sizeof nm, "lfo%d_delay", lfo); nki_opd(b, nm, m->lfo_delay); }
      if (m->lfo_phase > 0) { snprintf(nm, sizeof nm, "lfo%d_phase", lfo); nki_opd(b, nm, m->lfo_phase); }
      if (m->target == NKIM_T_VOLUME) {
        snprintf(nm, sizeof nm, "lfo%d_volume", lfo); nki_opd(b, nm, depth);
        snprintf(nm, sizeof nm, "lfo%d_samplosis_unipolar", lfo); nki_opi(b, nm, m->intensity < 0 ? 2 : 1);
      } else {
        const char *tg = m->target == NKIM_T_PITCH ? "pitch" : m->target == NKIM_T_CUTOFF ? "cutoff" : "pan";
        snprintf(nm, sizeof nm, "lfo%d_%s", lfo, tg); nki_opd(b, nm, depth);
      }
    } else {
      switch (m->target) {
        case NKIM_T_CUTOFF:
          if (m->shaper >= 0 && m->source == NKIM_S_CC && m->cc >= 0 && m->cc < 128) {
            char vv[64];
            snprintf(nm, sizeof nm, "samplosis_shaped_cutoff_cc%d", m->cc);
            snprintf(vv, sizeof vv, "%.9g %d", nki_clampd(m->intensity * 12000.0, -32767, 32767),
                     100 + m->shaper);
            sfz_opcode(b, nm, vv);
          } else if (m->shaper >= 0 && m->source == NKIM_S_VELOCITY) {
            char vv[64];
            snprintf(vv, sizeof vv, "%.9g %d", nki_clampd(m->intensity * 9600.0, -32767, 32767),
                     100 + m->shaper);
            sfz_opcode(b, "samplosis_shaped_cutoff_vel", vv);
          } else if (m->shaper >= 0 && m->source == NKIM_S_KEYPOS) {
            char vv[64];
            snprintf(vv, sizeof vv, "%.9g %d", nki_clampd(m->intensity * 12000.0, -32767, 32767),
                     100 + m->shaper);
            sfz_opcode(b, "samplosis_shaped_cutoff_key", vv);
          } else if (m->source == NKIM_S_CC && m->cc >= 0 && m->cc < 128) {
            snprintf(nm, sizeof nm, "cutoff_oncc%d", m->cc);
            nki_opd(b, nm, nki_clampd(m->intensity * 12000.0, -9600, 9600));
          } else if (m->source == NKIM_S_VELOCITY) {
            nki_opd(b, "fil_veltrack", nki_clampd(m->intensity * 9600.0, -9600, 9600));
          } else if (m->source == NKIM_S_KEYPOS) {
            nki_opd(b, "fil_keytrack", nki_clampd(m->intensity * 100.0, -1200, 1200));
          }
          break;
        case NKIM_T_PITCH:
          if (m->source == NKIM_S_CC && m->cc >= 0 && m->cc < 128) {
            snprintf(nm, sizeof nm, "pitch_oncc%d", m->cc);
            nki_opd(b, nm, nki_clampd(m->intensity * 1200.0, -12000, 12000));
          } else if (m->source == NKIM_S_VELOCITY) {
            nki_opd(b, "pitch_veltrack", nki_clampd(m->intensity * 1200.0, -12000, 12000));
          }
          break;
        case NKIM_T_PAN:
          if (m->source == NKIM_S_CC && m->cc >= 0 && m->cc < 128) {
            snprintf(nm, sizeof nm, "pan_oncc%d", m->cc);
            nki_opd(b, nm, nki_clampd(m->intensity * 100.0, -1000, 1000));
          }
          break;
        case NKIM_T_AHDSR_ATTACK: case NKIM_T_AHDSR_HOLD: case NKIM_T_AHDSR_DECAY:
        case NKIM_T_AHDSR_SUSTAIN: case NKIM_T_AHDSR_RELEASE: {
          const char *stg = m->target == NKIM_T_AHDSR_ATTACK ? "attack" :
                            m->target == NKIM_T_AHDSR_HOLD ? "hold" :
                            m->target == NKIM_T_AHDSR_DECAY ? "decay" :
                            m->target == NKIM_T_AHDSR_SUSTAIN ? "sustain" : "release";
          if (m->source == NKIM_S_CC && m->cc >= 0 && m->cc < 128)
            snprintf(nm, sizeof nm, "samplosis_ktime_%s_cc%d", stg, m->cc);
          else if (m->source == NKIM_S_VELOCITY)
            snprintf(nm, sizeof nm, "samplosis_ktime_%s_vel", stg);
          else if (m->source == NKIM_S_KEYPOS)
            snprintf(nm, sizeof nm, "samplosis_ktime_%s_key", stg);
          else nm[0] = 0;
          if (nm[0]) {
            if (m->shaper >= 0) {
              char vv[64];
              snprintf(vv, sizeof vv, "%.9g %d", m->intensity, 100 + m->shaper);
              sfz_opcode(b, nm, vv);
            } else nki_opd(b, nm, m->intensity);
          }
          break;
        }
        default: break;
      }
    }
  }
  if (!script) {
    if (fabs(cgain - 1.0) > 1e-9) nki_opd(b, "amplitude", nki_clampd(cgain, 0.0, 4.0) * 100.0);
    if (fabs(cpan) > 1e-9) nki_opd(b, "samplosis_const_pan", nki_clampd(cpan, -200.0, 200.0));
    if (fabs(ccents) > 1e-9) nki_opd(b, "samplosis_const_cutoff", nki_clampd(ccents, -12000.0, 12000.0));
  }
}

/* emit the raw NKI groups and zones as SFZ regions: the regular preset, or the shared template bank of a
   script-driven font (script mode keeps every group and leaves start criteria to the KSP script) */
static int nki_feed_raw(SfzBuild *b, Nki *n, int script) {
  int gi, i, sw_lo = 128, sw_hi = -1, any_solo = 0, len, pos;
  for (gi = 0; gi < n->ncurves; gi++) {
    int k; char nm[16];
    sfz_header(b, "curve");
    nki_opi(b, "curve_index", 100 + gi);
    for (k = 0; k < 128; k++) { snprintf(nm, sizeof nm, "v%d", k); nki_opf(b, nm, n->curves[gi][k]); }
  }
  for (gi = 0; gi < n->ng; gi++) {
    const NkiGroup *g = &n->g[gi];
    if (g->start_mode == 1 && g->key_switch >= 0 && g->key_switch <= 127) {
      int hi = g->sw_hi >= g->key_switch && g->sw_hi <= 127 ? g->sw_hi : g->key_switch;
      if (g->key_switch < sw_lo) sw_lo = g->key_switch;
      if (hi > sw_hi) sw_hi = hi;
    }
    if (n->group_solo && g->soloed) any_solo = 1;
  }
  for (gi = 0; gi < n->ng; gi++) {
    const NkiGroup *g = &n->g[gi];
    if (!script && g->sequencer_only) continue;
    if (!script && (n->group_solo && any_solo ? !g->soloed : g->muted)) continue;
    sfz_header(b, "group");
    if (script && gi == 0) {
      sfz_opcode(b, "samplosis_unbind_cc", "7");
      sfz_opcode(b, "samplosis_unbind_cc", "11");
    }
    if (g->env_valid) {
      nki_opd(b, "ampeg_delay", 0);
      nki_opd(b, "ampeg_attack", g->env_attack);
      nki_opd(b, "ampeg_hold", g->env_hold);
      nki_opd(b, "ampeg_decay", g->env_decay);
      nki_opf(b, "ampeg_sustain", nki_clampd(g->env_sustain, 0, 1) * 100.0);
      nki_opd(b, "ampeg_release", g->env_release);
    }
    if (g->has_velvol) {
      double e = 3.0 * nki_clampd(g->velvol, 0, 1);
      int k;
      nki_opi(b, "amp_veltrack", 100);
      for (k = 1; k < 128; k++) {
        char nm[32];
        snprintf(nm, sizeof nm, "amp_velcurve_%d", k);
        nki_opd(b, nm, pow((double)k / 127.0, e));
      }
    } else nki_opi(b, "amp_veltrack", 0);
    if (g->bend_cents) {
      int cents = nki_clampi(g->bend_cents, -4800, 4800);
      nki_opi(b, "bend_up", cents);
      nki_opi(b, "bend_down", -cents);
    }
    if (!script) nki_ccvol_opcode(b, g);
    nki_emit_mods(b, g, script);
    for (i = 0; i < n->nz; i++) {
      const NkiZone *z = &n->z[i];
      const NkiSample *s;
      double ratio, semis, voldb, pan;
      int total_cents, semi, cents, lok, hik, lov, hiv, root, len, pos;
      if (z->group != gi) continue;
      if (z->sample < 0 || z->sample >= n->ns) continue;
      if (script || n->ninit_eps > 0) {
        if (!nki_grow((void **)&n->emap, &n->capemap, n->nemap + 1, sizeof *n->emap)) return 0;
        n->emap[n->nemap++] = gi;
      }
      s = &n->s[z->sample];
      lok = nki_clampi(z->lokey, 0, 127); hik = nki_clampi(z->hikey, 0, 127);
      lov = nki_clampi(z->lovel, 0, 127); hiv = nki_clampi(z->hivel, 0, 127);
      if (n->clip_lok >= 0 && n->clip_lok > lok) lok = n->clip_lok;
      if (n->clip_hik >= 0 && n->clip_hik < hik) hik = n->clip_hik;
      if (n->clip_lov >= 0 && n->clip_lov > lov) lov = n->clip_lov;
      if (n->clip_hiv >= 0 && n->clip_hiv < hiv) hiv = n->clip_hiv;
      if (lok > hik) lok = hik; if (lov > hiv) lov = hiv;
      root = nki_clampi(z->root, 0, 127);
      sfz_header(b, "region");
      if (g->reverse) sfz_opcode(b, "direction", "reverse");
      sfz_opcode(b, "sample", s->path ? s->path : s->name);
      nki_opi(b, "pitch_keycenter", root);
      nki_opi(b, "lokey", lok); nki_opi(b, "hikey", hik);
      nki_opi(b, "lovel", lov); nki_opi(b, "hivel", hiv);
      nki_emit_zone_fades(b, z, lok, hik, lov, hiv);
      if (!g->keytrack) nki_opi(b, "pitch_keytrack", 0);
      ratio = (z->tune > 0 ? z->tune : 1) * (g->tune > 0 ? g->tune : 1) * (n->prog_tune > 0 ? n->prog_tune : 1);
      semis = nki_tune_semis(ratio) + n->transpose;
      total_cents = (int)floor(semis * 100.0 + (semis >= 0 ? 0.5 : -0.5));
      semi = total_cents / 100; cents = total_cents % 100;
      if (semi) nki_opi(b, "transpose", nki_clampi(semi, -127, 127));
      if (cents) nki_opi(b, "tune", cents);
      voldb = nki_vol_db((z->volume > 0 ? z->volume : 0) * (g->volume > 0 ? g->volume : 0) *
                         (n->prog_volume > 0 ? n->prog_volume : 0));
      if (voldb != 0) nki_opd(b, "volume", voldb);
      pan = nki_clampd(n->prog_pan + g->pan + z->pan, -1, 1) * 100.0;
      if (pan != 0) nki_opf(b, "pan", pan);
      if (z->start > 0) nki_opi(b, "offset", z->start);
      if (z->end >= 0 && z->end >= z->start) nki_opi(b, "end", z->end);
      {
        int mode = g->one_shot ? 3 : z->loop_mode;
        if (mode == 1 || mode == 2) {
          sfz_opcode(b, "loop_mode", mode == 2 ? "loop_sustain" : "loop_continuous");
          if (z->loop_end > z->loop_start) { nki_opi(b, "loop_start", z->loop_start); nki_opi(b, "loop_end", z->loop_end); }
          else sfz_loop_whole(b);
          nki_emit_loop_extra(b, n, z);
        } else if (mode == 3) sfz_opcode(b, "loop_mode", "one_shot");
        else sfz_opcode(b, "loop_mode", "no_loop");
      }
      if (!script && g->release_trigger) sfz_opcode(b, "trigger", "release");
      if (g->voice_group > 0) { nki_opi(b, "group", g->voice_group); nki_opi(b, "off_by", g->voice_group); }
      if (!script && g->start_mode == 1 && g->key_switch >= 0 && sw_hi >= sw_lo) {
        nki_opi(b, "sw_lokey", sw_lo); nki_opi(b, "sw_hikey", sw_hi); nki_opi(b, "sw_last", g->key_switch);
        if (n->has_sw_default) nki_opi(b, "sw_default", n->sw_default);
      } else if (g->start_mode == 3 || g->start_mode == 4) {
        len = nki_seq_len(n, i, g->start_mode);
        pos = (g->cycle_class >= 0 ? g->cycle_class : 0) + 1;
        if (pos > len) pos = len;
        if (g->start_mode == 3) { nki_opi(b, "seq_length", len); nki_opi(b, "seq_position", pos); }
        else { nki_opf(b, "lorand", (double)(pos - 1) / len); nki_opf(b, "hirand", (double)pos / len); }
      }
    }
  }
  return 1;
}

static int feed_nki(SfzBuild *b, void *ctx, const wchar_t *full, char *why, int wcap) {
  Nki *n = ctx;
  int i;
  (void)full; (void)why; (void)wcap;
  if (n->nparts > 0) {
    for (i = 0; i < n->nparts; i++)
      if (!feed_nki(b, &n->parts[i], full, why, wcap)) return 0;
    return 1;
  }
  if (n->scripted) {
    sfz_allow_empty(b);
    nki_emit_control(b, n, -1);
    if (n->nsnaps == 0) {
      sfz_preset(b, n->name);
      nki_report_ignored(b, n);
      return nki_feed_raw(b, n, 1);
    }
    for (i = 0; i < n->nsnaps; i++) {
      sfz_preset(b, n->snaps[i].name);
      nki_report_ignored(b, n);
      if (i == 0) { if (!nki_feed_raw(b, n, 1)) return 0; }
    }
    return 1;
  }
  if (n->nsnaps > 0) {
    int rev = -1;
    for (i = 0; i < n->nsnaps; i++) if (n->snaps[i].home_reverb > 0) {
      long long v = ((long long)n->snaps[i].home_reverb * 127 + 500000) / 1000000;
      if (v > 127) v = 127;
      if ((int)v > rev) rev = (int)v;
    }
    sfz_allow_empty(b);
    nki_emit_control(b, n, rev);
    for (i = 0; i < n->nsnaps; i++) {
      sfz_preset(b, n->snaps[i].name);
      nki_report_ignored(b, n);
      nki_feed_snapshot(b, n, &n->snaps[i]);
    }
    return 1;
  }
  sfz_preset(b, n->name);
  nki_report_ignored(b, n);
  nki_emit_control(b, n, -1);
  return nki_feed_raw(b, n, 0);
}

/* ==================== old Kontakt 1-4.1 XML ==================== */

#define K2_STACK 65536
#define K2_MAX_ELEMS 500000
#define K2_MAX_ATTRS 4000000
#define K2_MAX_DEPTH 32
#define K2_MAX_VALUE 262144

typedef struct { int name, first_attr, nattr, first_child, last_child, next; } KxEl;
typedef struct { int name, value; } KxAttr;
typedef struct {
  char *pool; size_t npool, cappool;
  KxEl *el; int nel, capel;
  KxAttr *at; int nat, capat;
  int oom;
} KxDoc;

static int kx_pool(KxDoc *d, const char *s, size_t n) {
  size_t need = d->npool + n + 1;
  if (need > d->cappool) {
    size_t c = d->cappool ? d->cappool : 8192;
    char *p;
    while (c < need) c *= 2;
    if (c > ((size_t)NKI_MAX_XML * 3 + 16) || !(p = realloc(d->pool, c))) return -1;
    d->pool = p; d->cappool = c;
  }
  memcpy(d->pool + d->npool, s, n); d->pool[d->npool + n] = 0;
  d->npool += n + 1;
  return (int)(d->npool - n - 1);
}

static int kx_parse(KxDoc *d, const char *t, size_t n) {
  yxml_t x; void *stack = NULL; char *val = NULL; int cur[K2_MAX_DEPTH], depth = 0, attr_el = -1, k, ok = 0;
  size_t vn = 0, i; int vfull = 0;
  stack = malloc(K2_STACK); val = malloc(K2_MAX_VALUE + 1);
  if (!stack || !val) goto done;
  for (k = 0; k < K2_MAX_DEPTH; k++) cur[k] = -1;
  yxml_init(&x, stack, K2_STACK);
  for (i = 0; i < n; i++) {
    yxml_ret_t r = yxml_parse(&x, (unsigned char)t[i]);
    if (r < 0) goto done;
    switch (r) {
      case YXML_ELEMSTART: {
        int parent = depth > 0 && depth <= K2_MAX_DEPTH ? cur[depth - 1] : -1, e = -1;
        if (depth < K2_MAX_DEPTH && (depth == 0 || parent >= 0) && d->nel < K2_MAX_ELEMS &&
            nki_grow((void **)&d->el, &d->capel, d->nel + 1, sizeof *d->el)) {
          int nm = kx_pool(d, x.elem, strlen(x.elem));
          if (nm < 0) { d->oom = 1; goto done; }
          e = d->nel++;
          memset(&d->el[e], 0, sizeof d->el[e]);
          d->el[e].name = nm; d->el[e].first_attr = d->nat;
          d->el[e].first_child = d->el[e].last_child = d->el[e].next = -1;
          if (parent >= 0) {
            if (d->el[parent].last_child >= 0) d->el[d->el[parent].last_child].next = e;
            else d->el[parent].first_child = e;
            d->el[parent].last_child = e;
          }
        }
        if (depth < K2_MAX_DEPTH) cur[depth] = e;
        depth++;
        attr_el = depth <= K2_MAX_DEPTH ? cur[depth - 1] : -1;
        break;
      }
      case YXML_ELEMEND:
        if (depth > 0) depth--;
        if (depth < K2_MAX_DEPTH) cur[depth] = -1;
        attr_el = -1;
        break;
      case YXML_ATTRSTART: vn = 0; vfull = 0; break;
      case YXML_ATTRVAL: {
        size_t L = strlen(x.data);
        if (!vfull && vn + L <= K2_MAX_VALUE) { memcpy(val + vn, x.data, L); vn += L; }
        else vfull = 1;
        break;
      }
      case YXML_ATTREND:
        if (attr_el >= 0 && d->nat < K2_MAX_ATTRS &&
            nki_grow((void **)&d->at, &d->capat, d->nat + 1, sizeof *d->at)) {
          int an = kx_pool(d, x.attr, strlen(x.attr)), av = an >= 0 ? kx_pool(d, val, vn) : -1;
          if (av < 0) { d->oom = 1; goto done; }
          d->at[d->nat].name = an; d->at[d->nat].value = av; d->nat++;
          d->el[attr_el].nattr++;
        }
        break;
      default: break;
    }
  }
  if (yxml_eof(&x) < 0 || !d->nel) goto done;
  ok = 1;
done:
  free(stack); free(val);
  return ok;
}

static void kx_free(KxDoc *d) { free(d->pool); free(d->el); free(d->at); memset(d, 0, sizeof *d); }
static const char *kx_ename(const KxDoc *d, int e) { return e >= 0 && e < d->nel ? d->pool + d->el[e].name : ""; }
static const char *kx_attr(const KxDoc *d, int e, const char *name) {
  int k;
  if (e < 0 || e >= d->nel) return NULL;
  for (k = 0; k < d->el[e].nattr; k++) {
    const KxAttr *a = &d->at[d->el[e].first_attr + k];
    if (!strcmp(d->pool + a->name, name)) return d->pool + a->value;
  }
  return NULL;
}
static int kx_child(const KxDoc *d, int e, const char *name) {
  int c;
  if (e < 0 || e >= d->nel) return -1;
  for (c = d->el[e].first_child; c >= 0; c = d->el[c].next)
    if (!strcmp(kx_ename(d, c), name)) return c;
  return -1;
}
static const char *kx_v(const KxDoc *d, int e, const char *name) {
  int c;
  if (e < 0 || e >= d->nel) return NULL;
  for (c = d->el[e].first_child; c >= 0; c = d->el[c].next)
    if (!strcmp(kx_ename(d, c), "V")) {
      const char *n = kx_attr(d, c, "name");
      if (n && !strcmp(n, name)) return kx_attr(d, c, "value");
    }
  return NULL;
}
static int kx_num(const char *s, double *out) {
  char *e; double v;
  if (!s || !*s) return 0;
  v = strtod(s, &e);
  if (e == s) return 0;
  while (*e == ' ' || *e == '\t' || *e == '\r' || *e == '\n') e++;
  if (*e || !isfinite(v)) return 0;
  *out = v; return 1;
}
static double kx_d(const KxDoc *d, int e, const char *name, double def) {
  double v; return kx_num(kx_v(d, e, name), &v) ? v : def;
}
static int kx_i(const KxDoc *d, int e, const char *name, int def) {
  double v; return kx_num(kx_v(d, e, name), &v) ? (int)floor(v + (v >= 0 ? 0.5 : -0.5)) : def;
}
static int kx_yes(const KxDoc *d, int e, const char *name, int def) {
  const char *v = kx_v(d, e, name);
  if (!v) return def;
  return !_stricmp(v, "yes") || !strcmp(v, "1");
}
static double kx_ad(const KxDoc *d, int e, const char *attr, double def) {
  double v; return kx_num(kx_attr(d, e, attr), &v) ? v : def;
}
static int kx_ai(const KxDoc *d, int e, const char *attr, int def) {
  double v; return kx_num(kx_attr(d, e, attr), &v) ? (int)floor(v + (v >= 0 ? 0.5 : -0.5)) : def;
}

/* a small growable string for decoded paths and names */
typedef struct { char s[2048]; size_t n; } KxBuf;
static void kx_addn(KxBuf *b, const char *s, size_t n) {
  if (b->n + n >= sizeof b->s) n = sizeof b->s - 1 - b->n;
  if (n) { memcpy(b->s + b->n, s, n); b->n += n; }
  b->s[b->n] = 0;
}
static void kx_addc(KxBuf *b, char c) { if (b->n + 1 < sizeof b->s) { b->s[b->n++] = c; b->s[b->n] = 0; } }
static void kx_addcp(KxBuf *b, unsigned cp) {
  if (cp < 0x80) kx_addc(b, (char)cp);
  else if (cp < 0x800) { kx_addc(b, (char)(0xC0 | (cp >> 6))); kx_addc(b, (char)(0x80 | (cp & 0x3F))); }
  else if (cp < 0x10000) {
    kx_addc(b, (char)(0xE0 | (cp >> 12))); kx_addc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
    kx_addc(b, (char)(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    kx_addc(b, (char)(0xF0 | (cp >> 18))); kx_addc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
    kx_addc(b, (char)(0x80 | ((cp >> 6) & 0x3F))); kx_addc(b, (char)(0x80 | (cp & 0x3F)));
  }
}
static int kx_hex4(const char *p, unsigned *out) {
  unsigned v = 0; int i;
  for (i = 0; i < 4; i++) {
    char c = p[i];
    v <<= 4;
    if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
    else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
    else return 0;
  }
  *out = v; return 1;
}
static void kx_add_decoded(KxBuf *b, const char *s) {
  while (*s) {
    unsigned cp = 0;
    if (*s == '%' && kx_hex4(s + 1, &cp)) { kx_addcp(b, cp); s += 5; }
    else { kx_addc(b, *s); s++; }
  }
}
/* K2's encoded sample path: @dNNNfolder ... F+11 chars+name. 0 when it can't be decoded */
static int k2_decode_path(const char *s, char *out, size_t cap) {
  KxBuf b; const char *p;
  b.n = 0; b.s[0] = 0;
  if (!s) return 0;
  if (s[0] != '@') {
    for (p = s; *p; p++) kx_addc(&b, *p == '/' ? '\\' : *p);
    nki_copy(out, cap, b.s);
    return 1;
  }
  p = s + 1;
  while (*p) {
    char id = *p++;
    if (id == 'v' || id == 'd') {
      int L;
      if (!isdigit((unsigned char)p[0]) || !isdigit((unsigned char)p[1]) || !isdigit((unsigned char)p[2])) return 0;
      L = (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0'); p += 3;
      if (strlen(p) < (size_t)L) return 0;
      kx_addn(&b, p, (size_t)L); p += L;
      if (id == 'v') { kx_addc(&b, '\\'); }
      else if (b.n && b.s[b.n - 1] != '\\' && b.s[b.n - 1] != '/' && b.s[b.n - 1] != ':') kx_addc(&b, '\\');
    } else if (id == 'b') {
      kx_addn(&b, "..\\", 3);
    } else if (id == 'F' || id == 'f') {
      size_t skip = id == 'F' ? 11 : 6;
      if (strlen(p) < skip) return 0;
      p += skip;
      kx_add_decoded(&b, p);
      { size_t k; for (k = 0; k < b.n; k++) if (b.s[k] == '/') b.s[k] = '\\'; }
      nki_copy(out, cap, b.s);
      return 1;
    } else if (id == 'm') {
      return 0;                                     /* a library id: its files aren't on disk by this path */
    } else return 0;
  }
  return 0;
}

static char *nki_read_file(const wchar_t *full, size_t max, size_t *len, char *why, int wcap) {
  HANDLE h; LARGE_INTEGER sz; uint8_t *b; DWORD got = 0;
  h = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                  FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) { snprintf(why, (size_t)wcap, "it can't be read"); return NULL; }
  if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || (uint64_t)sz.QuadPart > max) {
    CloseHandle(h); snprintf(why, (size_t)wcap, "it's too big to be an instrument"); return NULL;
  }
  b = malloc((size_t)sz.QuadPart + 1);
  if (!b) { CloseHandle(h); snprintf(why, (size_t)wcap, "out of memory"); return NULL; }
  if (sz.QuadPart && (!ReadFile(h, b, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart)) {
    CloseHandle(h); free(b); snprintf(why, (size_t)wcap, "it can't be read"); return NULL;
  }
  CloseHandle(h);
  b[sz.QuadPart] = 0; *len = (size_t)sz.QuadPart;
  return (char *)b;
}

/* a zlib stream in an old NKI: decompress it and check for the K2_ or K1 NiSS XML */
static char *k2_try_inflate(const uint8_t *b, size_t n, size_t *outlen) {
  size_t got = 0, i;
  void *o;
  o = tinfl_decompress_mem_to_heap(b, n, &got, TINFL_FLAG_PARSE_ZLIB_HEADER);
  if (!o) return NULL;
  if (got > 16 && got <= NKI_MAX_XML) {
    for (i = 0; i + 4 <= got; i++)
      if (!memcmp((const char *)o + i, "<K2_", 4) ||
          (i + 6 <= got && !memcmp((const char *)o + i, "<NiSS_", 6))) { *outlen = got; return (char *)o; }
  }
  mz_free(o);
  return NULL;
}

static char *k2_inflate(const uint8_t *b, size_t n, size_t *outlen) {
  size_t i;
  if (n < 4) return NULL;
  for (i = 8; i + 2 <= n && i < 4096; i++) {
    unsigned cmf = b[i], flg = b[i + 1];
    char *o;
    if ((cmf & 15) != 8 || ((cmf << 8) | flg) % 31) continue;
    o = k2_try_inflate(b + i, n - i, outlen);
    if (o) return o;
  }
  /* Kontakt 3 monoliths put the compressed XML after their embedded WAV data. Scan backwards from the end for
     the usual zlib header so random bytes in the audio do not cost many inflate calls. */
  for (i = n - 2; i > 8; i--) {
    unsigned cmf = b[i], flg = b[i + 1];
    char *o;
    if (cmf != 0x78 || (flg != 0x01 && flg != 0x5e && flg != 0x9c && flg != 0xda)) continue;
    o = k2_try_inflate(b + i, n - i, outlen);
    if (o) return o;
  }
  return NULL;
}

typedef struct { size_t off, size; } K2Wav;

static int k2_find_wavs(const uint8_t *b, size_t n, K2Wav **out, int *count) {
  K2Wav *a = NULL; int cnt = 0, cap = 0; size_t i = 0;
  *out = NULL; *count = 0;
  while (i + 20 <= n) {
    if (!memcmp(b + i, "RIFF", 4) && !memcmp(b + i + 8, "WAVE", 4) && !memcmp(b + i + 12, "fmt ", 4)) {
      uint32_t sz = (uint32_t)b[i + 4] | (uint32_t)b[i + 5] << 8 | (uint32_t)b[i + 6] << 16 | (uint32_t)b[i + 7] << 24;
      size_t total = (size_t)sz + 8;
      if (total >= 20 && total <= n - i) {
        if (!nki_grow((void **)&a, &cap, cnt + 1, sizeof *a)) { free(a); return 0; }
        a[cnt].off = i; a[cnt].size = total; cnt++;
        i += total;
        continue;
      }
    }
    i++;
  }
  *out = a; *count = cnt;
  return 1;
}

static int nki_mkdirs(const wchar_t *path) {
  wchar_t tmp[NKI_WP]; size_t n = wcslen(path), i;
  if (!n || n >= NKI_WP) return 0;
  wcscpy(tmp, path);
  for (i = 0; i < n; i++) if (tmp[i] == L'/') tmp[i] = L'\\';
  for (i = 1; i < n; i++) {
    if (tmp[i] == L'\\') {
      if (i == 2 && tmp[1] == L':') continue;
      tmp[i] = 0;
      if (!CreateDirectoryW(tmp, NULL)) {
        DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS && GetFileAttributesW(tmp) == INVALID_FILE_ATTRIBUTES) return 0;
      }
      tmp[i] = L'\\';
    }
  }
  if (!CreateDirectoryW(tmp, NULL)) {
    DWORD e = GetLastError();
    if (e != ERROR_ALREADY_EXISTS && GetFileAttributesW(tmp) == INVALID_FILE_ATTRIBUTES) return 0;
  }
  return 1;
}

static int nki_write_wav(const wchar_t *path, const uint8_t *p, size_t n) {
  WIN32_FILE_ATTRIBUTE_DATA a;
  HANDLE h; DWORD got = 0; int ok;
  if (GetFileAttributesExW(path, GetFileExInfoStandard, &a)) {
    unsigned __int64 sz = ((unsigned __int64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    if (sz == n) return 1;
  }
  h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return 0;
  ok = n <= 0xFFFFFFFFu && WriteFile(h, p, (DWORD)n, &got, NULL) && got == (DWORD)n;
  CloseHandle(h);
  return ok;
}

static unsigned __int64 nki_hash64(const char *s, size_t n) {
  unsigned __int64 h = 1469598103934665603ULL; size_t i;
  for (i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
  return h;
}

/* Kontakt 3 monoliths embed their WAV samples in the NKI and list the decoded relative paths in the trailing XML.
   Extract the embedded chunks once into the cache, in XML first-use order, and give the unresolved samples those
   paths. Repeated XML references to one sample share its chunk. */
static int k2_embedded_samples(Nki *n, const uint8_t *data, size_t len, const wchar_t *full, char *why, int wcap) {
  K2Wav *wavs = NULL; int nwavs = 0, ci = 0, i, j, missing = 0;
  SmpSettings st; wchar_t *cw = NULL, dir[NKI_WP], fp[NKI_WP]; char *fu = NULL;
  unsigned __int64 h;
  if (!k2_find_wavs(data, len, &wavs, &nwavs)) {
    snprintf(why, (size_t)wcap, "out of memory");
    return 0;
  }
  if (!nwavs) { free(wavs); return 1; }
  for (i = 0; i < n->ns; i++) if (!n->s[i].path && n->s[i].rel) missing++;
  if (!missing) { free(wavs); return 1; }
  smp_settings_get(&st);
  cw = nki_widen(st.cache_dir[0] ? st.cache_dir : ".");
  fu = nki_narrow(full);
  if (!cw || !fu) { free(cw); free(fu); free(wavs); return 1; }
  h = nki_hash64(fu, strlen(fu));
  for (i = 0; i < 8; i++) { h ^= (len >> (i * 8)) & 255; h *= 1099511628211ULL; }
  free(fu);
  {
    size_t cl = wcslen(cw);
    if (cl && cw[cl - 1] != L'\\' && cw[cl - 1] != L'/') { cw[cl] = L'\\'; cw[cl + 1] = 0; }
  }
  if (swprintf(dir, NKI_WP, L"%lski_embedded\\%016I64x", cw, (unsigned __int64)h) < 0) {
    free(cw); free(wavs); return 1;
  }
  free(cw);
  if (!nki_mkdirs(dir)) { free(wavs); return 1; }
  for (i = 0; i < n->ns; i++) {
    NkiSample *s = &n->s[i];
    if (s->path || !s->rel) continue;
    for (j = 0; j < i; j++) if (n->s[j].rel && !strcmp(n->s[j].rel, s->rel)) break;
    if (j < i) {
      if (n->s[j].path) s->path = nki_dup(n->s[j].path);
      continue;
    }
    if (ci >= nwavs) continue;
    if (swprintf(fp, NKI_WP, L"%ls\\%04d.wav", dir, ci) < 0) { ci++; continue; }
    if (nki_write_wav(fp, data + wavs[ci].off, wavs[ci].size)) s->path = nki_narrow(fp);
    ci++;
  }
  free(wavs);
  return 1;
}

static void k2_parse_target_env(Nki *n, NkiGroup *g, const KxDoc *d, int mod);
static void k2_parse_group(Nki *n, const KxDoc *d, int ge, int index_attr);
static void k2_parse_fx_rack(Nki *n, const KxDoc *d, int parent, const char *tag, int rack, int group);

static void k2_read_loop(Nki *n, NkiZone *z, const KxDoc *d, int le) {
  const char *mode = kx_v(d, le, "mode");
  int ls = kx_i(d, le, "loopStart", 0), ll = kx_i(d, le, "loopLength", 0);
  int alt = kx_yes(d, le, "alternatingLoop", 0);
  double xf = kx_d(d, le, "xfadeLength", 0);
  int idx = kx_ai(d, le, "index", -1);
  if (idx < 0) idx = kx_i(d, le, "index", 0);
  if (idx < 0 || idx >= 8) idx = 0;
  if (alt) n->ig_altloop = 1;
  if (xf > 0) n->ig_xfade = 1;
  if (!mode) return;
  if (z->loop_off < 0 && nki_grow((void **)&n->loops, &n->caploops, n->nloops + 8, sizeof *n->loops)) {
    z->loop_off = n->nloops;
    memset(&n->loops[n->nloops], 0, 8 * sizeof *n->loops);
    n->nloops += 8;
  }
  if (z->loop_off >= 0) {
    NkiLoop *l = &n->loops[z->loop_off + idx];
    l->present = 1; l->start = ls; l->length = ll; l->count = kx_i(d, le, "loopCount", 0);
    l->alt = alt; l->xfade = (int)xf; l->tuning = (float)kx_d(d, le, "loopTuning", 1.0);
    if (!strcmp(mode, "oneshot")) l->mode = 3;
    else if (!strcmp(mode, "until_release")) l->mode = 2;
    else l->mode = 1;
  }
  if (!strcmp(mode, "oneshot")) { z->loop_mode = 3; return; }
  if (!strcmp(mode, "until_release") || !strcmp(mode, "until_end")) {
    z->loop_mode = !strcmp(mode, "until_release") ? 2 : 1;
    if (idx == 0) { z->loop_count = kx_i(d, le, "loopCount", 0); z->alt_loop = alt; }
    if (ll > 0 && ls >= 0) { z->loop_start = ls; z->loop_end = ls + ll - 1; }
    else { z->loop_start = 0; z->loop_end = -1; }
  }
}

static void k2_parse_group(Nki *n, const KxDoc *d, int ge, int index_attr) {
  NkiGroup *g; const char *nm = kx_attr(d, ge, "name"); int pars, c;
  g = nki_add_group(n);
  if (!g) return;
  g->index_attr = index_attr; /* replaced below */
  if (nm) nki_copy(g->name, sizeof g->name, nm);
  pars = kx_child(d, ge, "Parameters");
  g->volume = (float)kx_d(d, pars, "volume", 1);
  g->pan = (float)kx_d(d, pars, "pan", 0);
  {
    double t = kx_d(d, pars, "tune", n->is_additive ? 0 : 1);
    g->tune = (float)(n->is_additive ? pow(2.0, t) : t);
    if (!(g->tune > 0)) g->tune = 1;
  }
  g->keytrack = kx_yes(d, pars, "keyTracking", 1);
  g->reverse = kx_yes(d, pars, "reverse", 0);
  g->release_trigger = kx_yes(d, pars, "releaseTrigger", 0);
  {
    int vg = kx_i(d, pars, "voiceGroup", -1);
    g->voice_group = vg > 0 ? vg : 0;
  }
  g->muted = kx_yes(d, pars, "muted", 0);
  g->soloed = kx_yes(d, pars, "soloed", 0);
  if (g->reverse) n->ig_reverse = 1;
  {
    int gs = kx_child(d, ge, "GroupStart");
    if (gs >= 0) {
      for (c = d->el[gs].first_child; c >= 0; c = d->el[c].next) {
        const char *mode, *seq;
        if (strcmp(kx_ename(d, c), "StartCriteria")) continue;
        mode = kx_v(d, c, "mode");
        seq = kx_v(d, c, "sequencerOnly");
        if (seq && !_stricmp(seq, "yes")) g->sequencer_only = 1;
        if (!mode) continue;
        if (!strcmp(mode, "cycle_round_robin") || !strcmp(mode, "cycle_random")) {
          if (g->start_mode == 0) {
            g->start_mode = !strcmp(mode, "cycle_random") ? 4 : 3;
            { int cc = kx_i(d, c, "cycleClass", 0); g->cycle_class = cc < 0 ? 0 : cc; }
          }
        } else if (!strcmp(mode, "on_key")) {
          if (g->key_switch < 0) {
            int kmin = kx_i(d, c, "key_min", -1), kmax = kx_i(d, c, "key_max", -1);
            if (kmin >= 0 && kmin <= 127) { g->start_mode = 1; g->key_switch = kmin; g->sw_hi = kmax >= kmin && kmax <= 127 ? kmax : kmin; }
          }
        } else if (strcmp(mode, "always")) n->ig_other_start = 1;
      }
    }
  }
  {
    int im = kx_child(d, ge, "IntModulators");
    if (im >= 0) for (c = d->el[im].first_child; c >= 0; c = d->el[c].next) {
      if (strcmp(kx_ename(d, c), "K2_IntMod")) continue;
      k2_parse_target_env(n, g, d, c);
    }
  }
  {
    int em = kx_child(d, ge, "ExtModulators");
    if (em >= 0) for (c = d->el[em].first_child; c >= 0; c = d->el[c].next) {
      const char *src; int tar, stype, cc = -1;
      if (strcmp(kx_ename(d, c), "K2_ExtMod")) continue;
      if (kx_yes(d, c, "bypass", 0)) continue;
      src = kx_v(d, c, "source");
      stype = nki_xml_source_stype(src);
      if (stype == 4) cc = kx_i(d, c, "ccNumber", -1);
      tar = kx_child(d, c, "Targets");
      if (tar >= 0) {
        int t;
        for (t = d->el[tar].first_child; t >= 0; t = d->el[t].next) {
          const char *tn;
          double in;
          if (strcmp(kx_ename(d, t), "Target")) continue;
          tn = kx_v(d, t, "target"); in = kx_d(d, t, "intensity", 1);
          if (!tn) continue;
          nki_handle_external_mod(n, g, tn, stype, cc, in, 0, -1, kx_v(d, c, "name"));
        }
      }
    }
  }
  k2_parse_fx_rack(n, d, ge, "GroupInsertFX", 3, (int)(g - n->g));
}

static void k2_parse_zone(Nki *n, const KxDoc *d, int ze, int group_pos) {
  int pars = kx_child(d, ze, "Parameters"), sample_el = kx_child(d, ze, "Sample");
  const char *file = NULL; char path[2048]; NkiZone *z; int sid = -1; uint32_t frames = 0;
  double num;
  if (group_pos < 0 || group_pos >= n->ng) return;
  if (sample_el >= 0) {
    file = kx_v(d, sample_el, "file_ex2");
    if (!file) file = kx_v(d, sample_el, "file_ex1");
    if (file) {
      num = kx_d(d, sample_el, "numFrames", 0);
      frames = num > 0 && num < 4294967295.0 ? (uint32_t)num : 0;
      if (k2_decode_path(file, path, sizeof path) && path[0]) sid = nki_add_path(n, path, frames);
      else nki_copy(path, sizeof path, file);
    }
  }
  z = nki_add_zone(n);
  if (!z) return;
  z->group = group_pos;
  z->sample = sid;
  { const char *zn = kx_attr(d, ze, "name"); if (zn) nki_copy(z->name, sizeof z->name, zn); }
  z->root = kx_i(d, pars, "rootKey", 60);
  z->lokey = kx_i(d, pars, "lowKey", 0); z->hikey = kx_i(d, pars, "highKey", 127);
  z->lovel = kx_i(d, pars, "lowVelocity", 0); z->hivel = kx_i(d, pars, "highVelocity", 127);
  z->volume = (float)kx_d(d, pars, "zoneVolume", 1);
  z->pan = (float)kx_d(d, pars, "zonePan", 0);
  { double t = kx_d(d, pars, "zoneTune", 1); z->tune = (float)(t > 0 ? t : 1); }
  {
    int start = kx_i(d, pars, "sampleStart", 0), end = kx_i(d, pars, "sampleEnd", 0);
    z->start = start > 0 ? start : 0;
    if (end > 0) z->end = end - 1;
    else if (end < 0 && frames) {
      long stop = (long)frames + end;
      z->end = stop > z->start ? (int)stop - 1 : -1;
    } else z->end = -1;
  }
  z->fade_lov = kx_i(d, pars, "fadeLowVelo", 0); z->fade_hiv = kx_i(d, pars, "fadeHighVelo", 0);
  z->fade_lok = kx_i(d, pars, "fadeLowKey", 0); z->fade_hik = kx_i(d, pars, "fadeHighKey", 0);
  z->mod_range = kx_i(d, pars, "sampleModRange", 0);
  {
    int loops = kx_child(d, ze, "Loops");
    if (loops >= 0) {
      int c;
      for (c = d->el[loops].first_child; c >= 0; c = d->el[c].next) {
        if (!strcmp(kx_ename(d, c), "Loop")) k2_read_loop(n, z, d, c);
      }
    }
  }
  {
    int sl = kx_child(d, ze, "Slices");
    if (sl >= 0) {
      struct K2SliceEnt { int idx, pos; uint32_t flags; } *ent = NULL;
      int nent = 0, capent = 0, c, i, j;
      for (c = d->el[sl].first_child; c >= 0; c = d->el[c].next) {
        int idx, pos = 0, p, pars, have_pos = 0;
        uint32_t flags = 0;
        static const char *pos_names[] = { "pos", "position", "start", "sampleStart" };
        if (strcmp(kx_ename(d, c), "Slice")) continue;
        pars = kx_child(d, c, "Parameters");
        for (p = 0; p < 4 && !have_pos; p++) {
          const char *v = kx_v(d, c, pos_names[p]);
          double dv;
          if (!v && pars >= 0) v = kx_v(d, pars, pos_names[p]);
          if (!v) v = kx_attr(d, c, pos_names[p]);
          if (kx_num(v, &dv)) { pos = (int)floor(dv + (dv >= 0 ? 0.5 : -0.5)); have_pos = 1; }
        }
        if (!have_pos) continue;
        {
          const char *fv = kx_v(d, c, "flags");
          double fvd;
          if (!fv && pars >= 0) fv = kx_v(d, pars, "flags");
          if (!fv) fv = kx_attr(d, c, "flags");
          if (fv && kx_num(fv, &fvd))
            flags = (uint32_t)(int32_t)floor(fvd + (fvd >= 0 ? 0.5 : -0.5));
        }
        idx = kx_ai(d, c, "index", -1000000);
        if (idx <= -1000000) idx = kx_i(d, c, "index", kx_i(d, pars >= 0 ? pars : c, "index", nent));
        if (!nki_grow((void **)&ent, &capent, nent + 1, sizeof *ent)) break;
        ent[nent].idx = idx; ent[nent].pos = pos; ent[nent].flags = flags; nent++;
      }
      for (i = 1; i < nent; i++) {
        struct K2SliceEnt e = ent[i];
        for (j = i - 1; j >= 0 && ent[j].idx > e.idx; j--) ent[j + 1] = ent[j];
        ent[j + 1] = e;
      }
      if (nent > 0 && nki_grow((void **)&n->slices, &n->capslices, n->nslices + nent, sizeof *n->slices)) {
        z->slice_off = n->nslices;
        for (i = 0; i < nent; i++) {
          int start = ent[i].pos;
          int end = i + 1 < nent ? ent[i + 1].pos : (frames ? (int)frames : start);
          if (end < start) end = start;
          n->slices[n->nslices].start = start;
          n->slices[n->nslices].end = end;
          n->slices[n->nslices].flags = ent[i].flags;
          n->nslices++;
        }
        z->nslices = nent;
      }
      free(ent);
    }
  }
}

static int nki_xml_source_stype(const char *src) {
  if (!src) return -1;
  if (!_stricmp(src, "velocity")) return 0;
  if (!_stricmp(src, "pitchBend") || !_stricmp(src, "pitchbend")) return 1;
  if (!_stricmp(src, "midiCC") || !_stricmp(src, "midicc")) return 4;
  if (!_stricmp(src, "keyPosition") || !_stricmp(src, "keyposition") || !_stricmp(src, "keyPos")) return 5;
  if (!_stricmp(src, "releaseTrigger") || !_stricmp(src, "releaseTriggerCounter")) return 8;
  if (!_stricmp(src, "constant")) return 9;
  return -1;
}
static int nki_xml_lfo_wave(const char *type) {
  if (!type || !_stricmp(type, "sine")) return 0;
  if (!_stricmp(type, "rectangle") || !_stricmp(type, "square")) return 1;
  if (!_stricmp(type, "triangle")) return 2;
  if (!_stricmp(type, "sawtooth") || !_stricmp(type, "sawtoothDown") || !_stricmp(type, "sawDown")) return 3;
  if (!_stricmp(type, "random")) return 4;
  return -1;
}

/* an internal modulator of an old XML group: envelopes and LFOs on volume, pitch, cutoff and pan */
static void k2_parse_target_env(Nki *n, NkiGroup *g, const KxDoc *d, int mod) {
  int targets, t, env, lfo;
  if (kx_yes(d, mod, "bypass", 0)) return;
  targets = kx_child(d, mod, "Targets");
  env = kx_child(d, mod, "Envelope");
  lfo = kx_child(d, mod, "LFO");
  if (lfo < 0) lfo = kx_child(d, mod, "Lfo");
  if (targets < 0) return;
  for (t = d->el[targets].first_child; t >= 0; t = d->el[t].next) {
    const char *tn;
    double intensity;
    int target = 0;
    if (strcmp(kx_ename(d, t), "Target")) continue;
    tn = kx_v(d, t, "target");
    if (!tn) continue;
    intensity = kx_d(d, t, "intensity", 1);
    target = nki_mod_target(tn);
    nki_add_mod_name(g, kx_v(d, mod, "name"), target, env >= 0 ? NKIM_S_ENV : lfo >= 0 ? NKIM_S_LFO : 0,
                     intensity, lfo >= 0);
    if (env >= 0) {
      const char *type = kx_attr(d, env, "type");
      double a = kx_d(d, env, "attack", 0), h = kx_d(d, env, "hold", 0), dec = kx_d(d, env, "decay", 0);
      double r = kx_d(d, env, "release", 0), s = kx_d(d, env, "sustain", 1);
      int dbd = type && !strcmp(type, "dbd");
      int ahd = type && !strcmp(type, "ahd");
      int ahdsr = !type || !strcmp(type, "ahdsr");
      if (!ahdsr && !ahd && !dbd) { n->ig_other_env = 1; continue; }
      if (target == NKIM_T_VOLUME) {
        if (intensity == 0) continue;
        if (ahdsr) {
          g->env_valid = 1;
          g->env_attack = nki_clampd(a / 1000.0, 0, 60); g->env_hold = nki_clampd(h / 1000.0, 0, 60);
          g->env_decay = nki_clampd(dec / 1000.0, 0, 60); g->env_release = nki_clampd(r / 1000.0, 0, 60);
          g->env_sustain = nki_clampd(s, 0, 1);
          if (kx_yes(d, env, "noteOffLessMode", 0)) g->one_shot = 1;
        } else if (ahd) {
          g->env_valid = 1;
          g->env_attack = nki_clampd(a / 1000.0, 0, 60); g->env_hold = nki_clampd(h / 1000.0, 0, 60);
          g->env_decay = nki_clampd(dec / 1000.0, 0, 60); g->env_release = nki_clampd(dec / 1000.0, 0, 60);
          g->env_sustain = 0;
        } else {
          double d1v = kx_d(d, env, "decay1", 0), br = kx_d(d, env, "break", 0), d2v = kx_d(d, env, "decay2", 0);
          g->env_valid = 1; g->env_attack = g->env_hold = g->env_release = 0; g->env_sustain = 0;
          g->env_decay = nki_clampd((br == 0 ? d1v : d1v + d2v) / 1000.0, 0, 60);
        }
      } else if (target == NKIM_T_PITCH || target == NKIM_T_CUTOFF || target == NKIM_T_PAN) {
        NkiMod *m;
        if (intensity == 0) continue;
        m = nki_add_mod(g);
        if (!m) return;
        m->target = target; m->source = NKIM_S_ENV; m->intensity = intensity;
        if (dbd) {
          double d1v = kx_d(d, env, "decay1", 0), br = kx_d(d, env, "break", 0), d2v = kx_d(d, env, "decay2", 0);
          m->env_kind = 2;
          m->env_decay = nki_clampd((br == 0 ? d1v : d1v + d2v) / 1000.0, 0, 60);
        } else {
          m->env_kind = ahd ? 1 : 0;
          m->env_curve = kx_d(d, env, "atkCurving", kx_d(d, env, "curve", 0));
          m->env_attack = nki_clampd(a / 1000.0, 0, 60); m->env_hold = nki_clampd(h / 1000.0, 0, 60);
          m->env_decay = nki_clampd(dec / 1000.0, 0, 60);
          m->env_release = ahd ? 0 : nki_clampd(r / 1000.0, 0, 60);
          m->env_sustain = ahd ? 0 : nki_clampd(s, 0, 1);
        }
      } else n->ig_other_mod = 1;
    } else if (lfo >= 0) {
      const char *wavetype = kx_attr(d, lfo, "type");
      const char *freqs = kx_v(d, mod, "frequency");
      double freq, delay, phase;
      int wave = nki_xml_lfo_wave(wavetype);
      NkiMod *m;
      if (intensity == 0) continue;
      if (wave < 0 || wave > 4) { n->ig_other_mod = 1; continue; }
      if (!freqs) freqs = kx_v(d, lfo, "frequency");
      if (!kx_num(freqs, &freq)) freq = kx_d(d, lfo, "frequency", -1);
      if (!(freq > 0)) continue;
      delay = kx_d(d, lfo, "delay", kx_d(d, mod, "delay", 0));
      phase = kx_d(d, lfo, "startPhase", kx_d(d, mod, "startPhase", 0));
      if (target != NKIM_T_VOLUME && target != NKIM_T_PITCH && target != NKIM_T_CUTOFF && target != NKIM_T_PAN) {
        n->ig_other_mod = 1; continue;
      }
      m = nki_add_mod(g);
      if (!m) return;
      m->target = target; m->source = NKIM_S_LFO; m->intensity = intensity;
      m->lfo_wave = wave; m->lfo_delay = nki_clampd(delay / 1000.0, 0, 60);
      m->lfo_freq = nki_clampd(freq, 0, 1000); m->lfo_phase = nki_clampd(phase, 0, 1);
    }
  }
}

/* K2-K4 XML scripts: <Scripts><Script><V name="sourceText" value="..."/> stored in slot order, with saved
   persistent variable records as <V name="persistent_var_$name" value="..."/> beside the source */
static void k2_parse_scripts(Nki *n, const KxDoc *d, int prg) {
  int scripts = kx_child(d, prg, "Scripts"), c;
  if (scripts < 0) return;
  for (c = d->el[scripts].first_child; c >= 0; c = d->el[c].next) {
    const char *src;
    int slot, v;
    if (strcmp(kx_ename(d, c), "Script")) continue;
    src = kx_v(d, c, "sourceText");
    if (!src || !*src) continue;
    if (!nki_grow((void **)&n->scripts, &n->capscripts, n->nscripts + 1, sizeof *n->scripts)) return;
    n->scripts[n->nscripts] = nki_dup(src);
    if (!n->scripts[n->nscripts]) return;
    slot = n->nscripts++;
    for (v = d->el[c].first_child; v >= 0; v = d->el[v].next) {
      const char *vn, *val;
      size_t nl, vl;
      char *rec;
      if (strcmp(kx_ename(d, v), "V")) continue;
      vn = kx_attr(d, v, "name");
      if (!vn || strncmp(vn, "persistent_var_", 15) || !strchr("$%~?!@", vn[15])) continue;
      vn += 15;
      val = kx_attr(d, v, "value");
      if (!val) continue;
      nl = strlen(vn); vl = strlen(val);
      if (!nl) continue;
      rec = malloc(nl + 1 + vl + 1);
      if (!rec) return;
      memcpy(rec, vn, nl + 1);
      rec[nl] = ' ';
      memcpy(rec + nl + 1, val, vl + 1);
      nki_add_script_rec(n, rec, (uint32_t)(nl + 1 + vl), slot);
      free(rec);
    }
  }
}

/* K2 XML saved effect racks: ProgramInsertFX/ProgramSendFX/ProgramMainFX hold K2_Effect entries. Its child
   element names the effect (SendLevels, Filter, Gainer, Compressor, ...) and its V tags carry the parameters. */
static int k2_fx_version(const KxDoc *d, int e) {
  const char *v = kx_v(d, e, "version");
  if (!v) v = kx_attr(d, e, "version");
  if (!v) return 0;
  { unsigned maj = 0, min = 0; if (sscanf(v, "%x.%x", &maj, &min) == 2) return (int)((maj << 8) | (min & 0xff)); }
  return 0;
}
static int k2_fx_bool(const KxDoc *d, int e, const char *nm, int def) {
  const char *v = kx_v(d, e, nm);
  if (!v) return def;
  return !_stricmp(v, "yes") || !_stricmp(v, "true") || atoi(v) != 0;
}
static double k2_fx_norm(const KxDoc *d, int e, const char *nm, double def) {
  double v = kx_d(d, e, nm, def);
  return nki_clampd(v, 0.0, 1.0) * 1000000.0;
}
static int k2_fx_filter_kind(const char *t) {
  if (!t) return 12;
  if (!_stricmp(t, "lp1pole")) return 10;
  if (!_stricmp(t, "hp1pole")) return 11;
  if (!_stricmp(t, "lp2pole")) return 12;
  if (!_stricmp(t, "hp2pole")) return 13;
  if (!_stricmp(t, "bp2pole")) return 18;
  if (!_stricmp(t, "lp4pole")) return 14;
  if (!_stricmp(t, "hp4pole")) return 15;
  if (!_stricmp(t, "bp4pole")) return 19;
  if (!_stricmp(t, "br4pole")) return 22;
  return 12;
}
static void k2_parse_effect(Nki *n, const KxDoc *d, int e, int rack, int defslot, int group) {
  static const char *const names[] = {
    "SendLevels", "Filter", "Gainer", "Inverter", "Stereo", "Compressor", "Limiter", "LoFi",
    "Distortion", "Skreamer", "Rotator", "Twang", "Cabinet", "Shaper", "Dyx", "Chorus", "Flanger",
    "Phaser", "Reverb", "Delay", "IRC", "SurroundPanner", NULL
  };
  int slot = kx_ai(d, e, "index", defslot);
  int cls = kx_i(d, e, "classID", -1);
  int bypass = kx_yes(d, e, "bypass", 0);
  int child = -1, kind = KSP_EFX_SEND_LEVELS, i, fi, bus_arg, out_par;
  const char *kn = NULL;
  if (slot < 0 || slot >= 8) return;
  for (i = 0; names[i]; i++) {
    int c = kx_child(d, e, names[i]);
    if (c >= 0) { child = c; kn = names[i]; break; }
  }
  if (!kn) {
    if (cls == 0) { kind = KSP_EFX_SEND_LEVELS; kn = "SendLevels"; }
    else return;
  }
  if (!strcmp(kn, "SendLevels")) kind = KSP_EFX_SEND_LEVELS;
  else if (!strcmp(kn, "Filter")) kind = KSP_EFX_FILTER;
  else if (!strcmp(kn, "Gainer")) kind = KSP_EFX_GAINER;
  else if (!strcmp(kn, "Inverter")) kind = KSP_EFX_INVERTER;
  else if (!strcmp(kn, "Stereo")) kind = KSP_EFX_STEREO;
  else if (!strcmp(kn, "Compressor")) kind = KSP_EFX_COMPRESSOR;
  else if (!strcmp(kn, "Limiter")) kind = KSP_EFX_LIMITER;
  else if (!strcmp(kn, "LoFi")) kind = KSP_EFX_LOFI;
  else if (!strcmp(kn, "Distortion")) kind = KSP_EFX_DISTORTION;
  else if (!strcmp(kn, "Skreamer")) kind = KSP_EFX_SKREAMER;
  else if (!strcmp(kn, "Chorus")) kind = KSP_EFX_CHORUS;
  else if (!strcmp(kn, "Flanger")) kind = KSP_EFX_FLANGER;
  else if (!strcmp(kn, "Phaser")) kind = KSP_EFX_PHASER;
  else if (!strcmp(kn, "Reverb")) kind = KSP_EFX_REVERB;
  else if (!strcmp(kn, "Delay")) kind = KSP_EFX_DELAY;
  else if (!strcmp(kn, "IRC")) kind = KSP_EFX_IRC;
  else kind = KSP_EFX_OTHER;

  bus_arg = rack == 0 ? KSP_NI_INSERT_BUS : rack == 1 ? KSP_NI_SEND_BUS :
            rack == 2 ? KSP_NI_MAIN_BUS : -1;
  out_par = rack == 1 ? KSP_EP_SEND_OUTPUT_GAIN : KSP_EP_INSERT_OUTPUT_GAIN;
  nki_add_init_ep(n, KSP_EP_EFFECT_TYPE, (double)kind, group, slot, bus_arg);
  nki_add_init_ep(n, KSP_EP_EFFECT_BYPASS, bypass ? 1.0 : 0.0, group, slot, bus_arg);
  nki_add_init_ep(n, out_par, fx_gain_param((float)kx_d(d, e, "outLevel", 1.0)), group, slot, bus_arg);
  nki_add_init_ep(n, KSP_EP_SEND_DRY_LEVEL, fx_gain_param((float)kx_d(d, e, "outLevelDry", 1.0)),
                  group, slot, bus_arg);
  if (child < 0) return;
  fi = k2_fx_version(d, child);
  if (kind == KSP_EFX_SEND_LEVELS) {
    for (i = 0; i < 8; i++) {
      char nm[24]; double v;
      snprintf(nm, sizeof nm, "level_%d", i);
      v = kx_d(d, child, nm, 1.0);
      nki_add_init_ep(n, KSP_EP_SENDLEVEL0 + i, nki_clampd(v, 0.0, 1.0) * 1000000.0, group, slot, bus_arg);
    }
  } else if (kind == KSP_EFX_FILTER) {
    nki_add_init_ep(n, KSP_EP_EFFECT_SUBTYPE, (double)k2_fx_filter_kind(kx_v(d, child, "type")),
                    group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_CUTOFF, k2_fx_norm(d, child, "cutoff", 1.0), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_RESONANCE, k2_fx_norm(d, child, "resonance", 0.0), group, slot, bus_arg);
  } else if (kind == KSP_EFX_GAINER) {
    nki_add_init_ep(n, KSP_EP_GN_GAIN, k2_fx_norm(d, child, "gain", 0.5), group, slot, bus_arg);
  } else if (kind == KSP_EFX_INVERTER) {
    nki_add_init_ep(n, KSP_EP_PHASE_INVERT, k2_fx_bool(d, child, "phase", 0) ? 1.0 : 0.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_LR_SWAP, k2_fx_bool(d, child, "panorama", 0) ? 1.0 : 0.0, group, slot, bus_arg);
  } else if (kind == KSP_EFX_STEREO) {
    double sp = kx_d(d, child, "spread", 0.0);
    nki_add_init_ep(n, KSP_EP_STEREO, nki_clampd(500000.0 + sp * 500000.0, 0.0, 1000000.0),
                    group, slot, bus_arg);
  } else if (kind == KSP_EFX_COMPRESSOR) {
    const char *model = kx_v(d, child, "model");
    int mt = model && !_stricmp(model, "pro") ? 2 : model && !_stricmp(model, "enhanced") ? 1 : 0;
    double th = kx_d(d, child, "threshold", 0.5), db;
    if (fi > 0 && fi < 0x70 && th > 0) db = 6.0 * log2(th); else db = th;
    nki_add_init_ep(n, KSP_EP_COMP_THRESHOLD,
                    nki_clampd((db + 60.0) / 60.0, 0.0, 1.0) * 1000000.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_COMP_RATIO, k2_fx_norm(d, child, "ratio", 0.3), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_COMP_ATTACK, k2_fx_norm(d, child, "attack", 0.3), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_COMP_RELEASE, k2_fx_norm(d, child, "release", 0.3), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_COMP_TYPE, (double)mt, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_COMP_LINK, k2_fx_bool(d, child, "stereoLink", 1) ? 1.0 : 0.0,
                    group, slot, bus_arg);
  } else if (kind == KSP_EFX_LIMITER) {
    double g = kx_d(d, child, "inGain", 0.5), db;
    if (fi > 0 && fi < 0x60 && g > 0) db = 6.0 * log2(g); else db = g;
    nki_add_init_ep(n, KSP_EP_LIM_IN_GAIN,
                    nki_clampd((db / 18.0 + 1.0) * 0.5, 0.0, 1.0) * 1000000.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_LIM_RELEASE, k2_fx_norm(d, child, "rlsTime", 0.3), group, slot, bus_arg);
  } else if (kind == KSP_EFX_LOFI) {
    nki_add_init_ep(n, KSP_EP_LOFI_BITS, k2_fx_norm(d, child, "bits", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_FREQUENCY, k2_fx_norm(d, child, "downSample", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_AMP_NOISE, k2_fx_norm(d, child, "noiseLevel", 0.0), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_AMP_NOISECOLOR, k2_fx_norm(d, child, "noiseColor", 0.0), group, slot, bus_arg);
  } else if (kind == KSP_EFX_DISTORTION) {
    const char *t = kx_v(d, child, "type");
    nki_add_init_ep(n, KSP_EP_DRIVE, k2_fx_norm(d, child, "drive", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_SHAPE, k2_fx_norm(d, child, "damping", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_SHAPE_TYPE, t && !_stricmp(t, "transistor") ? 1.0 : 0.0, group, slot, bus_arg);
  } else if (kind == KSP_EFX_SKREAMER) {
    nki_add_init_ep(n, KSP_EP_AMP_TONE, k2_fx_norm(d, child, "tone", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_AMP_DRIVE, k2_fx_norm(d, child, "drive", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_AMP_BASS, k2_fx_norm(d, child, "bass", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_AMP_TREBLE, k2_fx_norm(d, child, "bright", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_AMP_MIX, k2_fx_norm(d, child, "mix", 1.0), group, slot, bus_arg);
  } else if (kind == KSP_EFX_CHORUS) {
    nki_add_init_ep(n, KSP_EP_CH_DEPTH, k2_fx_norm(d, child, "depth", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_CH_SPEED, k2_fx_norm(d, child, "speed", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_CH_PHASE, k2_fx_norm(d, child, "phase", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_CH_SPEED_UNIT, 0.0, group, slot, bus_arg);
  } else if (kind == KSP_EFX_FLANGER) {
    nki_add_init_ep(n, KSP_EP_FL_DEPTH, k2_fx_norm(d, child, "depth", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_FL_FEEDBACK, k2_fx_norm(d, child, "feedback", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_FL_SPEED, k2_fx_norm(d, child, "speed", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_FL_PHASE, k2_fx_norm(d, child, "phase", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_FL_COLOR, k2_fx_norm(d, child, "color", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_FL_SPEED_UNIT, 0.0, group, slot, bus_arg);
  } else if (kind == KSP_EFX_PHASER) {
    nki_add_init_ep(n, KSP_EP_PH_DEPTH, k2_fx_norm(d, child, "depth", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_PH_FEEDBACK, k2_fx_norm(d, child, "feedback", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_PH_SPEED, k2_fx_norm(d, child, "speed", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_PH_PHASE, k2_fx_norm(d, child, "phase", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_PH_SPEED_UNIT, 0.0, group, slot, bus_arg);
  } else if (kind == KSP_EFX_DELAY) {
    nki_add_init_ep(n, KSP_EP_DL_TIME, nki_clampd(kx_d(d, child, "time", 0.0) * 1000.0, 0.0, 1000000.0),
                    group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_DL_TIME_UNIT, 0.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_DL_FEEDBACK, k2_fx_norm(d, child, "feedback", 0.3), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_DL_DAMPING, k2_fx_norm(d, child, "damping", 0.5), group, slot, bus_arg);
  } else if (kind == KSP_EFX_REVERB) {
    nki_add_init_ep(n, KSP_EP_RV2_PREDELAY,
                    nki_clampd(kx_d(d, child, "preDelay", 0.0) / 1000.0 / 0.25, 0.0, 1.0) * 1000000.0,
                    group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_RV2_SIZE, k2_fx_norm(d, child, "roomsize", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_RV2_TIME, k2_fx_norm(d, child, "roomsize", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_RV_STEREO, k2_fx_norm(d, child, "stereo", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_RV_COLOUR, k2_fx_norm(d, child, "color", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_RV2_DAMPING, k2_fx_norm(d, child, "filter", 0.5), group, slot, bus_arg);
  } else if (kind == KSP_EFX_IRC) {
    double pred = kx_d(d, child, "preDelay", 0.0);
    double er_len = kx_d(d, child, "lengthRatio_ER", 0.5), lr_len = kx_d(d, child, "lengthRatio_LR", 0.5);
    double hp_er = nki_clampd((kx_d(d, child, "freqHighPass_ER", 20.0) - 20.0) / 1980.0, 0.0, 1.0);
    double lp_er = kx_d(d, child, "freqLowPass_ER", 20000.0) > 0 ?
                   nki_clampd(log(kx_d(d, child, "freqLowPass_ER", 20000.0) / 500.0) / log(40.0), 0.0, 1.0) : 0.0;
    double hp_lr = nki_clampd((kx_d(d, child, "freqHighPass_LR", 20.0) - 20.0) / 1980.0, 0.0, 1.0);
    double lp_lr = kx_d(d, child, "freqLowPass_LR", 20000.0) > 0 ?
                   nki_clampd(log(kx_d(d, child, "freqLowPass_LR", 20000.0) / 200.0) / log(100.0), 0.0, 1.0) : 0.0;
    nki_add_init_ep(n, KSP_EP_IRC_PREDELAY, nki_clampd(pred / 1000.0 / 0.25, 0.0, 1.0) * 1000000.0,
                    group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_LEN_ER, nki_clampd(er_len, 0.0, 1.0) * 1000000.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_LP_ER, lp_er * 1000000.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_HP_ER, hp_er * 1000000.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_LEN_LR, nki_clampd(lr_len, 0.0, 1.0) * 1000000.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_LP_LR, lp_lr * 1000000.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_HP_LR, hp_lr * 1000000.0, group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_ER_LR_BOUNDARY,
                    k2_fx_norm(d, child, "er_lr_XPoint", 0.5), group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_REVERSE, k2_fx_bool(d, child, "reverse", 0) ? 1.0 : 0.0,
                    group, slot, bus_arg);
    nki_add_init_ep(n, KSP_EP_IRC_AUTO_GAIN, k2_fx_bool(d, child, "autoGain", 0) ? 1000000.0 : 0.0,
                    group, slot, bus_arg);
    {
      const char *ir = kx_v(d, child, "irFile");
      if (ir && *ir) nki_add_init_ir(n, ir, group, slot, bus_arg);
    }
  }
}
static void k2_parse_fx_rack(Nki *n, const KxDoc *d, int prg, const char *tag, int rack, int group) {
  int node = kx_child(d, prg, tag), c, i = 0;
  if (node < 0) return;
  for (c = d->el[node].first_child; c >= 0; c = d->el[c].next) {
    if (strcmp(kx_ename(d, c), "K2_Effect")) continue;
    k2_parse_effect(n, d, c, rack, i, group);
    i++;
  }
}

static int parse_k2(Nki *n, char *xml, size_t len, char *why, int wcap) {
  KxDoc d; int prg = -1, c, ngroups = 0, i;
  memset(&d, 0, sizeof d);
  if (!kx_parse(&d, xml, len)) {
    snprintf(why, (size_t)wcap, d.oom ? "out of memory" : "its XML is damaged");
    kx_free(&d); return 0;
  }
  for (i = 0; i < d.nel; i++)
    if (!strcmp(kx_ename(&d, i), "K2_Program")) { prg = i; break; }
  if (prg < 0) { snprintf(why, (size_t)wcap, "it has no program"); kx_free(&d); return 0; }
  {
    int gp = kx_child(&d, prg, "Parameters");
    const char *nm = kx_attr(&d, prg, "name");
    const char *ver = kx_attr(&d, prg, "version");
    double v = 0;
    n->is_additive = ver && kx_num(ver, &v) && v >= 0.8;
    nki_copy(n->name, sizeof n->name, nm ? nm : n->fallback_name);
    n->prog_volume = (float)kx_d(&d, gp, "volume", 1);
    n->prog_pan = (float)kx_d(&d, gp, "pan", 0);
    {
      double t = kx_d(&d, gp, "tune", n->is_additive ? 0 : 1);
      n->prog_tune = (float)(n->is_additive ? pow(2.0, t) : t);
      if (!(n->prog_tune > 0)) n->prog_tune = 1;
    }
    n->transpose = (float)kx_d(&d, gp, "transpose", 0);
    n->clip_lok = (int)kx_d(&d, gp, "lowKey", 0);
    n->clip_hik = (int)kx_d(&d, gp, "highKey", 127);
    n->clip_lov = (int)kx_d(&d, gp, "lowVelocity", 1);
    n->clip_hiv = (int)kx_d(&d, gp, "highVelocity", 127);
    n->group_solo = kx_yes(&d, gp, "groupSolo", 0);
    { int dk = (int)kx_d(&d, gp, "defaultKeyKeySwitch", -1); if (dk >= 0 && dk <= 127) { n->sw_default = dk; n->has_sw_default = 1; } }
  }
  {
    int groups = kx_child(&d, prg, "Groups"), zones = kx_child(&d, prg, "Zones");
    if (!n->name[0]) nki_copy(n->name, sizeof n->name, n->fallback_name);
    if (groups >= 0) {
      for (c = d.el[groups].first_child; c >= 0; c = d.el[c].next) {
        int idx;
        if (strcmp(kx_ename(&d, c), "K2_Group")) continue;
        idx = kx_ai(&d, c, "index", ngroups);
        k2_parse_group(n, &d, c, idx);
        ngroups++;
      }
    }
    if (zones >= 0) {
      for (c = d.el[zones].first_child; c >= 0; c = d.el[c].next) {
        int gi, pos = -1, v;
        if (strcmp(kx_ename(&d, c), "K2_Zone")) continue;
        gi = kx_ai(&d, c, "groupIdx", -1);
        for (v = 0; v < (int)n->ng; v++) if (n->g[v].index_attr == gi) { pos = v; break; }
        k2_parse_zone(n, &d, c, pos >= 0 ? pos : (gi >= 0 && gi < (int)n->ng ? gi : -1));
      }
    }
    if (!n->nz) { snprintf(why, (size_t)wcap, "it has no zones"); kx_free(&d); return 0; }
  }
  k2_parse_fx_rack(n, &d, prg, "ProgramInsertFX", 0, -1);
  k2_parse_fx_rack(n, &d, prg, "ProgramSendFX", 1, -1);
  k2_parse_fx_rack(n, &d, prg, "ProgramMainFX", 2, -1);
  k2_parse_fx_rack(n, &d, prg, "ProgramMasterFX", 2, -1);
  k2_parse_scripts(n, &d, prg);
  kx_free(&d);
  return 1;
}

/* ==================== old Kontakt 1 NiSS XML ==================== */

static int k1_version(const char *s) {
  unsigned maj = 0, min = 0;
  if (!s || sscanf(s, "%x.%x", &maj, &min) != 2) return 0;
  return (int)((maj << 8) | (min & 0xff));
}
static const char *k1_v(const KxDoc *d, int e, const char *name) {
  const char *v = kx_v(d, e, name);
  int p;
  if (v) return v;
  p = kx_child(d, e, "Parameters");
  return p >= 0 ? kx_v(d, p, name) : NULL;
}
static double k1_d(const KxDoc *d, int e, const char *name, double def) {
  double v;
  return kx_num(k1_v(d, e, name), &v) ? v : def;
}
static int k1_i(const KxDoc *d, int e, const char *name, int def) {
  double v;
  return kx_num(k1_v(d, e, name), &v) ? (int)floor(v + (v >= 0 ? 0.5 : -0.5)) : def;
}
static int k1_yes(const KxDoc *d, int e, const char *name, int def) {
  const char *v = k1_v(d, e, name);
  if (!v) return def;
  return !_stricmp(v, "yes") || !strcmp(v, "1");
}

static void k1_parse_start(Nki *n, NkiGroup *g, const KxDoc *d, int c) {
  const char *mode = k1_v(d, c, "mode");
  const char *seq = k1_v(d, c, "sequencerOnly");
  if (seq && !_stricmp(seq, "yes")) g->sequencer_only = 1;
  if (!mode || !*mode) return;
  if (!strcmp(mode, "cycle_round_robin") || !strcmp(mode, "cycle_random")) {
    if (g->start_mode == 0) {
      g->start_mode = !strcmp(mode, "cycle_random") ? 4 : 3;
      { int cc = k1_i(d, c, "cycleClass", 0); g->cycle_class = cc < 0 ? 0 : cc; }
    }
  } else if (!strcmp(mode, "on_key")) {
    if (g->key_switch < 0) {
      int kmin = -1, kmax = -1;
      if (k1_v(d, c, "key_min") || k1_v(d, c, "key_max")) {
        kmin = k1_i(d, c, "key_min", -1);
        kmax = k1_i(d, c, "key_max", -1);
      } else {
        kmin = k1_i(d, c, "key", -1);
        kmax = kmin;
      }
      if (kmin >= 0 && kmin <= 127) {
        g->start_mode = 1; g->key_switch = kmin;
        g->sw_hi = kmax >= kmin && kmax <= 127 ? kmax : kmin;
      }
    }
  } else if (strcmp(mode, "always")) n->ig_other_start = 1;
}

static void k1_parse_env(Nki *n, NkiGroup *g, const KxDoc *d, int env) {
  const char *type = kx_attr(d, env, "type");
  double a = k1_d(d, env, "attack", 0), h = k1_d(d, env, "hold", 0), dec = k1_d(d, env, "decay", 0);
  double r = k1_d(d, env, "release", 0), s = k1_d(d, env, "sustain", 1);
  if (!type || !strcmp(type, "ahdsr")) {
    g->env_valid = 1;
    g->env_attack = nki_clampd(a / 1000.0, 0, 60); g->env_hold = nki_clampd(h / 1000.0, 0, 60);
    g->env_decay = nki_clampd(dec / 1000.0, 0, 60); g->env_release = nki_clampd(r / 1000.0, 0, 60);
    g->env_sustain = nki_clampd(s, 0, 1);
    if (k1_yes(d, env, "noteOffLessMode", 0)) g->one_shot = 1;
  } else if (!strcmp(type, "ahd")) {
    g->env_valid = 1;
    g->env_attack = nki_clampd(a / 1000.0, 0, 60); g->env_hold = nki_clampd(h / 1000.0, 0, 60);
    g->env_decay = nki_clampd(dec / 1000.0, 0, 60); g->env_release = nki_clampd(dec / 1000.0, 0, 60);
    g->env_sustain = 0;
  } else if (!strcmp(type, "dbd")) {
    double d1 = k1_d(d, env, "decay1", 0), br = k1_d(d, env, "break", 0), d2 = k1_d(d, env, "decay2", 0);
    g->env_valid = 1; g->env_attack = g->env_hold = g->env_release = 0; g->env_sustain = 0;
    g->env_decay = nki_clampd((br == 0 ? d1 : d1 + d2) / 1000.0, 0, 60);
  } else n->ig_other_env = 1;
}

static const char *k1_target(const KxDoc *d, int mod) {
  const char *t = k1_v(d, mod, "target");
  int ts;
  if (t) return t;
  ts = kx_child(d, mod, "Targets");
  if (ts >= 0) {
    int c;
    for (c = d->el[ts].first_child; c >= 0; c = d->el[c].next) {
      if (!strcmp(kx_ename(d, c), "Target")) {
        t = kx_v(d, c, "target");
        if (t) return t;
      }
    }
  }
  return NULL;
}

static void k1_parse_intmod(Nki *n, NkiGroup *g, const KxDoc *d, int mod) {
  const char *target;
  int env, lfo, target_id;
  double inten;
  if (k1_yes(d, mod, "bypass", 0)) return;
  inten = k1_d(d, mod, "intensity", 1);
  if (inten == 0) return;
  target = k1_target(d, mod);
  if (!target) return;
  target_id = nki_mod_target(target);
  env = kx_child(d, mod, "Envelope");
  lfo = kx_child(d, mod, "LFO");
  if (lfo < 0) lfo = kx_child(d, mod, "Lfo");
  nki_add_mod_name(g, k1_v(d, mod, "name"), target_id, env >= 0 ? NKIM_S_ENV : lfo >= 0 ? NKIM_S_LFO : 0,
                   inten, lfo >= 0);
  if (env >= 0) {
    const char *type = kx_attr(d, env, "type");
    double a = k1_d(d, env, "attack", 0), h = k1_d(d, env, "hold", 0), dec = k1_d(d, env, "decay", 0);
    double r = k1_d(d, env, "release", 0), s = k1_d(d, env, "sustain", 1);
    int dbd = type && !strcmp(type, "dbd");
    int ahd = type && !strcmp(type, "ahd");
    int ahdsr = !type || !strcmp(type, "ahdsr");
    if (!ahdsr && !ahd && !dbd) { n->ig_other_env = 1; return; }
    if (target_id == NKIM_T_VOLUME) { k1_parse_env(n, g, d, env); return; }
    if (target_id == NKIM_T_PITCH || target_id == NKIM_T_CUTOFF || target_id == NKIM_T_PAN) {
      NkiMod *m = nki_add_mod(g);
      if (!m) return;
      m->target = target_id; m->source = NKIM_S_ENV; m->intensity = inten;
      if (dbd) {
        double d1 = k1_d(d, env, "decay1", 0), br = k1_d(d, env, "break", 0), d2 = k1_d(d, env, "decay2", 0);
        m->env_kind = 2;
        m->env_decay = nki_clampd((br == 0 ? d1 : d1 + d2) / 1000.0, 0, 60);
      } else {
        m->env_kind = ahd ? 1 : 0;
        m->env_curve = k1_d(d, env, "atkCurving", k1_d(d, env, "curve", 0));
        m->env_attack = nki_clampd(a / 1000.0, 0, 60); m->env_hold = nki_clampd(h / 1000.0, 0, 60);
        m->env_decay = nki_clampd(dec / 1000.0, 0, 60);
        m->env_release = ahd ? 0 : nki_clampd(r / 1000.0, 0, 60);
        m->env_sustain = ahd ? 0 : nki_clampd(s, 0, 1);
      }
    } else n->ig_other_env = 1;
    return;
  }
  if (lfo >= 0) {
    const char *type = kx_attr(d, lfo, "type");
    double freq = k1_d(d, mod, "frequency", -1), delay, phase;
    int wave = nki_xml_lfo_wave(type);
    NkiMod *m;
    if (freq <= 0) freq = k1_d(d, lfo, "frequency", -1);
    if (!(freq > 0)) return;
    if (wave < 0 || wave > 4) { n->ig_other_mod = 1; return; }
    if (target_id != NKIM_T_VOLUME && target_id != NKIM_T_PITCH && target_id != NKIM_T_CUTOFF && target_id != NKIM_T_PAN) {
      n->ig_other_mod = 1; return;
    }
    delay = k1_d(d, lfo, "delay", k1_d(d, mod, "delay", 0));
    phase = k1_d(d, lfo, "startPhase", k1_d(d, mod, "startPhase", 0));
    m = nki_add_mod(g);
    if (!m) return;
    m->target = target_id; m->source = NKIM_S_LFO; m->intensity = inten;
    m->lfo_wave = wave; m->lfo_delay = nki_clampd(delay / 1000.0, 0, 60);
    m->lfo_freq = nki_clampd(freq, 0, 1000); m->lfo_phase = nki_clampd(phase, 0, 1);
  }
}

static void k1_parse_extmod(Nki *n, NkiGroup *g, const KxDoc *d, int mod) {
  const char *src, *target;
  double inten;
  int stype, cc = -1;
  if (k1_yes(d, mod, "bypass", 0)) return;
  inten = k1_d(d, mod, "intensity", 1);
  if (inten == 0) return;
  src = k1_v(d, mod, "source");
  target = k1_target(d, mod);
  if (!src || !target) return;
  stype = nki_xml_source_stype(src);
  if (stype == 4) cc = k1_i(d, mod, "ccNumber", -1);
  nki_handle_external_mod(n, g, target, stype, cc, inten, 0, -1, k1_v(d, mod, "name"));
}

static void k1_parse_group(Nki *n, const KxDoc *d, int ge, int index_attr) {
  NkiGroup *g; const char *nm = kx_attr(d, ge, "name");
  int gver = k1_version(kx_attr(d, ge, "version")), c;
  g = nki_add_group(n);
  if (!g) return;
  g->index_attr = index_attr;
  if (nm) nki_copy(g->name, sizeof g->name, nm);
  g->volume = (float)k1_d(d, ge, "volume", 1);
  {
    double raw = k1_d(d, ge, "pan", gver < 0x70 ? 0.5 : 0.0);
    g->pan = (float)(gver < 0x70 ? raw * 2.0 - 1.0 : raw);
  }
  {
    double t = k1_d(d, ge, "tune", 1);
    g->tune = (float)(t > 0 ? t : 1);
  }
  g->keytrack = k1_yes(d, ge, "keyTracking", 1);
  g->reverse = k1_yes(d, ge, "reverse", 0);
  g->release_trigger = k1_yes(d, ge, "releaseTrigger", 0);
  {
    int vg = k1_i(d, ge, "voiceGroup", -1);
    g->voice_group = vg > 0 ? vg : 0;
  }
  g->muted = k1_yes(d, ge, "m_bMuted", k1_yes(d, ge, "muted", 0));
  g->soloed = k1_yes(d, ge, "m_bSolo", k1_yes(d, ge, "soloed", 0));
  if (g->reverse) n->ig_reverse = 1;
  {
    int gs = kx_child(d, ge, "GroupStart");
    if (gs >= 0) {
      for (c = d->el[gs].first_child; c >= 0; c = d->el[c].next)
        if (!strcmp(kx_ename(d, c), "StartCriteria")) k1_parse_start(n, g, d, c);
    } else {
      for (c = d->el[ge].first_child; c >= 0; c = d->el[c].next)
        if (!strcmp(kx_ename(d, c), "StartCriteria")) k1_parse_start(n, g, d, c);
    }
  }
  {
    int im = kx_child(d, ge, "IntModulators");
    if (im >= 0) for (c = d->el[im].first_child; c >= 0; c = d->el[c].next) {
      if (!strcmp(kx_ename(d, c), "NiSS_IntMod")) k1_parse_intmod(n, g, d, c);
    }
  }
  {
    int em = kx_child(d, ge, "ExtModulators");
    if (em >= 0) for (c = d->el[em].first_child; c >= 0; c = d->el[c].next) {
      if (!strcmp(kx_ename(d, c), "NiSS_ExtMod")) k1_parse_extmod(n, g, d, c);
    }
  }
}

static void k1_parse_zone(Nki *n, const KxDoc *d, int ze, int group_pos) {
  int pars = kx_child(d, ze, "Parameters"), sample_el = kx_child(d, ze, "Sample");
  const char *file = NULL; char path[2048]; NkiZone *z; int sid = -1, zver;
  double rawpan;
  if (group_pos < 0 || group_pos >= n->ng) return;
  zver = k1_version(kx_attr(d, ze, "version"));
  if (sample_el >= 0) {
    file = k1_v(d, sample_el, "file_ex2");
    if (!file) file = k1_v(d, sample_el, "file_ex");
    if (!file) file = k1_v(d, sample_el, "file");
    if (file) {
      if (k2_decode_path(file, path, sizeof path) && path[0]) sid = nki_add_path(n, path, 0);
      else nki_copy(path, sizeof path, file);
    }
  }
  z = nki_add_zone(n);
  if (!z) return;
  z->group = group_pos;
  z->sample = sid;
  { const char *zn = kx_attr(d, ze, "name"); if (zn) nki_copy(z->name, sizeof z->name, zn); }
  z->root = k1_i(d, ze, "rootKey", 60);
  z->lokey = k1_i(d, ze, "lowKey", 0); z->hikey = k1_i(d, ze, "highKey", 127);
  z->lovel = k1_i(d, ze, "lowVelocity", 0); z->hivel = k1_i(d, ze, "highVelocity", 127);
  z->volume = (float)k1_d(d, ze, "zoneVolume", 1);
  rawpan = k1_d(d, ze, "zonePan", zver < 0x70 ? 0.5 : 0.0);
  z->pan = (float)(zver < 0x70 ? rawpan * 2.0 - 1.0 : rawpan);
  {
    double t = k1_d(d, ze, "zoneTune", 1);
    z->tune = (float)(t > 0 ? t : 1);
  }
  {
    int start = k1_i(d, ze, "sampleStart", 0), end = k1_i(d, ze, "sampleEnd", 0);
    z->start = start > 0 ? start : 0;
    if (end > 0) z->end = end - 1;
    else z->end = -1;
  }
  z->fade_lov = k1_i(d, ze, "fadeLowVelo", 0); z->fade_hiv = k1_i(d, ze, "fadeHighVelo", 0);
  z->fade_lok = k1_i(d, ze, "fadeLowKey", 0); z->fade_hik = k1_i(d, ze, "fadeHighKey", 0);
  z->mod_range = k1_i(d, ze, "sampleModRange", 0);
  {
    int loops = kx_child(d, ze, "Loops");
    if (loops >= 0) {
      int c;
      for (c = d->el[loops].first_child; c >= 0; c = d->el[c].next) {
        if (!strcmp(kx_ename(d, c), "Loop")) k2_read_loop(n, z, d, c);
      }
    }
  }
  (void)pars;
}

static int parse_k1(Nki *n, char *xml, size_t len, char *why, int wcap) {
  KxDoc d; int prg = -1, c, i, ngroups = 0;
  memset(&d, 0, sizeof d);
  if (!kx_parse(&d, xml, len)) {
    snprintf(why, (size_t)wcap, d.oom ? "out of memory" : "its XML is damaged");
    kx_free(&d); return 0;
  }
  for (i = 0; i < d.nel; i++)
    if (!strcmp(kx_ename(&d, i), "NiSS_Program")) { prg = i; break; }
  if (prg < 0) { snprintf(why, (size_t)wcap, "it has no program"); kx_free(&d); return 0; }
  {
    int pver = k1_version(kx_attr(&d, prg, "version"));
    const char *nm = kx_attr(&d, prg, "name");
    double rawpan;
    n->is_additive = 0;
    nki_copy(n->name, sizeof n->name, nm ? nm : n->fallback_name);
    n->prog_volume = (float)k1_d(&d, prg, "masterVolume", 1);
    rawpan = k1_d(&d, prg, "masterPan", pver < 0x60 ? 0.5 : 0.0);
    n->prog_pan = (float)(pver < 0x60 ? rawpan * 2.0 - 1.0 : rawpan);
    {
      double t = k1_d(&d, prg, "masterTune", 1);
      n->prog_tune = (float)(t > 0 ? t : 1);
    }
    n->transpose = (float)k1_i(&d, prg, "transpose", 0);
    n->clip_lok = k1_i(&d, prg, "lowKey", 0);
    n->clip_hik = k1_i(&d, prg, "highKey", 127);
    n->clip_lov = k1_i(&d, prg, "lowVelocity", 1);
    n->clip_hiv = k1_i(&d, prg, "highVelocity", 127);
    n->group_solo = k1_yes(&d, prg, "groupSolo", 0);
    {
      int dk = k1_i(&d, prg, "defaultKeyKeySwitch", -1);
      if (dk >= 0 && dk <= 127) { n->sw_default = dk; n->has_sw_default = 1; }
    }
  }
  {
    int groups = kx_child(&d, prg, "Groups"), zones = kx_child(&d, prg, "Zones");
    if (groups >= 0) {
      for (c = d.el[groups].first_child; c >= 0; c = d.el[c].next) {
        int idx;
        if (strcmp(kx_ename(&d, c), "NiSS_Group")) continue;
        idx = kx_ai(&d, c, "index", ngroups);
        k1_parse_group(n, &d, c, idx);
        ngroups++;
      }
    }
    if (zones >= 0) {
      for (c = d.el[zones].first_child; c >= 0; c = d.el[c].next) {
        int gi, pos = -1, v;
        if (strcmp(kx_ename(&d, c), "NiSS_Zone")) continue;
        gi = kx_ai(&d, c, "groupIdx", -1);
        for (v = 0; v < (int)n->ng; v++) {
          if (n->g[v].index_attr == gi) { pos = v; break; }
        }
        k1_parse_zone(n, &d, c, pos >= 0 ? pos : (gi >= 0 && gi < (int)n->ng ? gi : -1));
      }
    }
    if (!n->nz) { snprintf(why, (size_t)wcap, "it has no zones"); kx_free(&d); return 0; }
  }
  kx_free(&d);
  return 1;
}

static int xml_has_niss(const char *x, size_t n) {
  size_t i;
  for (i = 0; i + 6 <= n; i++) if (!memcmp(x + i, "<NiSS_", 6)) return 1;
  return 0;
}

/* ==================== modern Kontakt 5-8 containers and presets ==================== */

typedef struct { const uint8_t *p; size_t n; } Bl;
typedef struct { const uint8_t *d; size_t n, at; } Cur;
static uint16_t le16p(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32p(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static int32_t lei32p(const uint8_t *p) { return (int32_t)le32p(p); }
static float lef32p(const uint8_t *p) { uint32_t u = le32p(p); float f; memcpy(&f, &u, 4); return f; }
static double lef64p(const uint8_t *p) { uint64_t u = 0; double d; int i; for (i = 7; i >= 0; i--) u = u << 8 | p[i]; memcpy(&d, &u, 8); return d; }
static uint64_t le64u(const uint8_t *p) { uint64_t v = 0; int i; for (i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }

static int blk64(Cur *c, Bl *out) {
  uint64_t sz = 0; int i;
  if (c->at + 8 > c->n) return 0;
  for (i = 7; i >= 0; i--) sz = sz << 8 | c->d[c->at + (size_t)i];
  if (sz < 8 || sz > c->n - c->at) return 0;
  out->p = c->d + c->at + 8; out->n = (size_t)sz - 8; c->at += (size_t)sz;
  return 1;
}

/* FastLZ level 1 and 2, decompressed into out (standard FastLZ, as used for a Kontakt preset subtree) */
static int flz_uncompress(const uint8_t *in, size_t inlen, uint8_t *out, size_t outcap, size_t *outlen) {
  int level; size_t ip = 1, op = 0; uint32_t ctrl;
  if (inlen < 1) return 0;
  level = (in[0] >> 5) + 1;
  if (level < 1 || level > 2) return 0;
  ctrl = in[0] & 31;
  for (;;) {
    if (ctrl >= 32) {
      size_t len = ctrl >> 5, ofs = (ctrl & 31) << 8, ref;
      len--;
      if (len == 6) {
        if (level == 1) {
          if (ip >= inlen) return 0;
          len += in[ip++];
        } else {
          uint8_t code;
          do { if (ip >= inlen) return 0; code = in[ip++]; len += code; } while (code == 255);
        }
      }
      if (level == 1) {
        if (ip >= inlen) return 0;
        ref = op - ofs - in[ip++];
      } else {
        uint8_t code;
        if (ip >= inlen) return 0;
        code = in[ip++];
        ref = op - ofs - code;
        if (code == 255 && ofs == (31u << 8)) {
          if (ip + 1 >= inlen) return 0;
          ofs = (size_t)in[ip] << 8; ofs += in[ip + 1]; ip += 2;
          ref = op - ofs - 8191;
        }
      }
      if (ref > op || op + len + 3 > outcap) return 0;
      if (ref == op) {
        uint8_t b; size_t k;
        if (!op) return 0;
        b = out[op - 1];
        for (k = 0; k < len + 3; k++) out[op++] = b;
      } else {
        size_t k;
        if (ref == 0) return 0;
        ref--;
        for (k = 0; k < len + 3; k++) out[op++] = out[ref++];
      }
    } else {
      size_t len = ctrl + 1;
      if (ip + len > inlen || op + len > outcap) return 0;
      memcpy(out + op, in + ip, len); ip += len; op += len;
    }
    if (ip >= inlen) break;
    ctrl = in[ip++];
  }
  *outlen = op;
  return 1;
}

/* ==================== Kontakt 4.2 compact NKIs ==================== */

typedef struct { const uint8_t *p; size_t n, at; } K4Cur;

static int k4_take(K4Cur *c, size_t n) {
  return c->at <= c->n && n <= c->n - c->at;
}
static int k4_u8(K4Cur *c, uint32_t *v) {
  if (!k4_take(c, 1)) return 0;
  *v = c->p[c->at++]; return 1;
}
static int k4_u16(K4Cur *c, uint32_t *v) {
  if (!k4_take(c, 2)) return 0;
  *v = le16p(c->p + c->at); c->at += 2; return 1;
}
static int k4_u32(K4Cur *c, uint32_t *v) {
  if (!k4_take(c, 4)) return 0;
  *v = le32p(c->p + c->at); c->at += 4; return 1;
}
static int k4_f32(K4Cur *c, float *v) {
  if (!k4_take(c, 4)) return 0;
  *v = lef32p(c->p + c->at); c->at += 4; return 1;
}
static int k4_skip(K4Cur *c, size_t n) {
  if (!k4_take(c, n)) return 0;
  c->at += n; return 1;
}

static size_t k4_put_utf8(char *out, size_t cap, size_t o, unsigned cp) {
  if (cp < 0x80) {
    if (o + 1 < cap) out[o++] = (char)cp;
  } else if (cp < 0x800) {
    if (o + 2 < cap) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
  } else if (cp < 0x10000) {
    if (o + 3 < cap) {
      out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      out[o++] = (char)(0x80 | (cp & 0x3F));
    }
  } else if (cp <= 0x10FFFF) {
    if (o + 4 < cap) {
      out[o++] = (char)(0xF0 | (cp >> 18)); out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
      out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F));
    }
  }
  return o;
}

static void k4_utf16_to_utf8(const uint8_t *p, uint32_t chars, char *out, size_t cap) {
  uint32_t i; size_t o = 0;
  if (!cap) return;
  for (i = 0; i < chars; i++) {
    unsigned cp = (unsigned)p[i * 2] | (unsigned)p[i * 2 + 1] << 8;
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < chars) {
      unsigned lo = (unsigned)p[(i + 1) * 2] | (unsigned)p[(i + 1) * 2 + 1] << 8;
      if (lo >= 0xDC00 && lo <= 0xDFFF) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i++; }
    }
    if (cp == 0) continue;
    o = k4_put_utf8(out, cap, o, cp);
  }
  out[o < cap ? o : cap - 1] = 0;
}

static int k4_str16(K4Cur *c, char *out, size_t cap) {
  uint32_t chars;
  if (!k4_u32(c, &chars) || chars > (c->n - c->at) / 2) return 0;
  k4_utf16_to_utf8(c->p + c->at, chars, out, cap);
  c->at += (size_t)chars * 2;
  return 1;
}

static int k4_ascii(K4Cur *c, char *out, size_t cap) {
  uint32_t len; size_t n;
  if (!k4_u32(c, &len) || len > c->n - c->at) return 0;
  n = len < cap - 1 ? len : cap - 1;
  if (n) memcpy(out, c->p + c->at, n);
  out[n] = 0; c->at += len;
  return 1;
}

static char *k4_dup_str(const char *s) {
  size_t n = strlen(s) + 1; char *p = malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

typedef struct { char **v; int n, cap; } K4Paths;

static void k4_paths_free(K4Paths *p) {
  int i;
  for (i = 0; i < p->n; i++) free(p->v[i]);
  free(p->v); memset(p, 0, sizeof *p);
}

static int k4_paths_add(K4Paths *p, const char *s) {
  if (!nki_grow((void **)&p->v, &p->cap, p->n + 1, sizeof *p->v)) return 0;
  p->v[p->n] = k4_dup_str(s);
  if (!p->v[p->n]) return 0;
  p->n++;
  return 1;
}

static void k4_add_s(KxBuf *b, const char *s) { kx_addn(b, s, strlen(s)); }

/* K4.2 FILENAME_LIST (0x3D): a special list, then the sample path list */
static int k4_read_path_list(K4Cur *c, K4Paths *out) {
  uint32_t cnt, i;
  if (!k4_u32(c, &cnt) || cnt > 65536) return 0;
  for (i = 0; i < cnt; i++) {
    uint32_t segs, s;
    KxBuf b;
    memset(&b, 0, sizeof b);
    if (!k4_u32(c, &segs) || segs > 4096) return 0;
    for (s = 0; s < segs; s++) {
      uint32_t typ; char tmp[1024];
      if (!k4_u8(c, &typ)) return 0;
      switch (typ) {
        case 0: {
          char d[2];
          if (!k4_take(c, 2)) return 0;
          d[0] = (char)c->p[c->at]; d[1] = (char)c->p[c->at + 1]; c->at += 2;
          if (!(d[0] > ' ' ? d[0] : 0) && !(d[1] > ' ' ? d[1] : 0)) kx_addc(&b, '/');
          else {
            if (d[0] > ' ' && d[0] < 127) kx_addc(&b, d[0]);
            if (d[1] > ' ' && d[1] < 127) kx_addc(&b, d[1]);
            k4_add_s(&b, ":/");
          }
          break;
        }
        case 1:
          if (!k4_str16(c, tmp, sizeof tmp)) return 0;
          if (!tmp[0]) kx_addc(&b, '/'); else { k4_add_s(&b, tmp); k4_add_s(&b, ":/"); }
          break;
        case 2:
          if (!k4_str16(c, tmp, sizeof tmp)) return 0;
          k4_add_s(&b, tmp); kx_addc(&b, '/');
          break;
        case 3: k4_add_s(&b, "../"); break;
        case 4:
          if (!k4_str16(c, tmp, sizeof tmp)) return 0;
          k4_add_s(&b, tmp);
          break;
        case 6: break;
        case 8: case 9:
          if (!k4_str16(c, tmp, sizeof tmp)) return 0;
          k4_add_s(&b, tmp);
          break;
        default: return 0;
      }
    }
    if (!k4_paths_add(out, b.s)) return 0;
  }
  return 1;
}

static int k4_parse_filelist(const uint8_t *d, size_t n, K4Paths *out, Nki *nk) {
  K4Cur c; K4Paths special;
  memset(&special, 0, sizeof special);
  c.p = d; c.n = n; c.at = 0;
  if (!k4_read_path_list(&c, &special)) return 0;
  k4_paths_free(&special);
  if (!k4_read_path_list(&c, out)) return 0;
  /* further path lists follow: list 4 is the IR sample list in compact files */
  {
    int li = 2;
    while (c.at < c.n) {
      K4Paths extra; int k;
      memset(&extra, 0, sizeof extra);
      if (!k4_read_path_list(&c, &extra)) { k4_paths_free(&extra); break; }
      if (li == 4)
        for (k = 0; k < extra.n; k++) if (!nki_add_ir_path(nk, extra.v[k])) { k4_paths_free(&extra); return 0; }
      k4_paths_free(&extra);
      li++;
    }
  }
  return 1;
}

/* compact monolith directory: tables of typed entries pointing at embedded WAVs and the compact NKI */
typedef struct { char *rel; const uint8_t *data; size_t size; } K4Emb;
typedef struct {
  K4Emb *v; int n, cap;
  const uint8_t *patch; size_t patchlen;
  uint32_t seen[256]; int nseen;
} K4Mono;

static void k4_mono_free(K4Mono *m) {
  int i;
  for (i = 0; i < m->n; i++) free(m->v[i].rel);
  free(m->v); memset(m, 0, sizeof *m);
}

static int k4_emb_add(K4Mono *m, const char *owner, const char *name, const uint8_t *data, size_t size) {
  KxBuf b; K4Emb *e;
  memset(&b, 0, sizeof b);
  if (owner && *owner) { k4_add_s(&b, owner); kx_addc(&b, '/'); }
  k4_add_s(&b, name);
  if (!nki_grow((void **)&m->v, &m->cap, m->n + 1, sizeof *m->v)) return 0;
  e = &m->v[m->n];
  memset(e, 0, sizeof *e);
  e->rel = k4_dup_str(b.s);
  if (!e->rel) return 0;
  e->data = data; e->size = size; m->n++;
  return 1;
}

static int k4_mono_table(const uint8_t *file, size_t flen, size_t off, const char *owner, K4Mono *m, int depth) {
  uint32_t tver, cnt, i; size_t cur; int k;
  if (depth > 12 || off > flen || flen - off < 0x16 || le32p(file + off) != 0x5e70ac54u) return 0;
  for (k = 0; k < m->nseen; k++) if (m->seen[k] == (uint32_t)off) return 1;
  if (m->nseen >= (int)(sizeof m->seen / sizeof m->seen[0])) return 0;
  m->seen[m->nseen++] = (uint32_t)off;
  tver = le16p(file + off + 4);
  if (tver >= 0x112) return 0;
  cnt = le32p(file + off + 0x0e);
  if (cnt > 65536) return 0;
  cur = off + 0x16;
  for (i = 0; i < cnt; i++) {
    char nm[512];
    uint32_t stored, typ, resolved;
    if (tver == 0x0100) {
      size_t j;
      if (cur > flen || flen - cur < 0x87) return 0;
      for (j = 0; j < 0x81 && file[cur + j]; j++) nm[j] = (char)file[cur + j];
      nm[j] = 0;
      stored = le32p(file + cur + 0x81); typ = le16p(file + cur + 0x85); cur += 0x87;
    } else {
      uint32_t esz, j, chars;
      if (cur > flen || flen - cur < 8) return 0;
      esz = le16p(file + cur);
      if (esz < 10 || (esz & 1) || esz > flen - cur) return 0;
      stored = le32p(file + cur + 2); typ = le16p(file + cur + 6);
      chars = (esz - 8) / 2;
      for (j = 0; j < chars && le16p(file + cur + 8 + j * 2); j++) {}
      k4_utf16_to_utf8(file + cur + 8, j, nm, sizeof nm);
      cur += esz;
    }
    resolved = typ == 2 ? stored ^ 0x1f4e0c8du : stored;
    if (typ == 1) {
      if (!k4_mono_table(file, flen, resolved, nm, m, depth + 1)) return 0;
    } else if (typ == 2) {
      uint64_t ssz; size_t hdr = 0x1f; uint32_t pver;
      if ((size_t)resolved > flen || flen - resolved < hdr || le32p(file + resolved) != 0x16ccf80au) return 0;
      pver = le16p(file + resolved + 4);
      ssz = pver >= 0x111 ? ((uint64_t)le32p(file + resolved + 0x13) | (uint64_t)le32p(file + resolved + 0x17) << 32)
                          : (uint64_t)le32p(file + resolved + 0x13);
      if (ssz > flen - resolved - hdr) return 0;
      if (!k4_emb_add(m, owner, nm, file + resolved + hdr, (size_t)ssz)) return 0;
    } else if (typ == 3) {
      uint64_t ssz; size_t hdr = 0x1b; uint32_t pver;
      if ((size_t)resolved > flen || flen - resolved < hdr || le32p(file + resolved) != 0x4916e63cu) return 0;
      pver = le16p(file + resolved + 4);
      ssz = pver >= 0x111 ? ((uint64_t)le32p(file + resolved + 0x13) | (uint64_t)le32p(file + resolved + 0x17) << 32)
                          : (uint64_t)le32p(file + resolved + 0x13);
      if (ssz > flen - resolved - hdr) return 0;
      if (!m->patch) { m->patch = file + resolved + hdr; m->patchlen = (size_t)ssz; }
    }
  }
  return 1;
}

static void k4_hash_path(const char *fu, size_t flen, unsigned __int64 *out) {
  unsigned __int64 h = nki_hash64(fu, strlen(fu)); int i;
  for (i = 0; i < 8; i++) { h ^= (flen >> (i * 8)) & 255; h *= 1099511628211ULL; }
  *out = h;
}

/* extract the embedded WAVs of a compact monolith once into cache_dir\ki_embedded\<hash>\NNNN.wav */
static int k4_extract_embs(const wchar_t *full, size_t flen, K4Mono *m, char **paths) {
  SmpSettings st; wchar_t *cw = NULL, dir[NKI_WP], fp[NKI_WP]; char *fu = NULL; unsigned __int64 h; int i;
  if (!m->n) return 1;
  smp_settings_get(&st);
  cw = nki_widen(st.cache_dir[0] ? st.cache_dir : ".");
  fu = nki_narrow(full);
  if (!cw || !fu) { free(cw); free(fu); return 0; }
  {
    size_t cl = wcslen(cw);
    if (cl && cw[cl - 1] != L'\\' && cw[cl - 1] != L'/') { cw[cl] = L'\\'; cw[cl + 1] = 0; }
  }
  k4_hash_path(fu, flen, &h);
  free(fu);
  if (swprintf(dir, NKI_WP, L"%lski_embedded\\%016I64x", cw, h) < 0) { free(cw); return 0; }
  free(cw);
  if (!nki_mkdirs(dir)) return 0;
  for (i = 0; i < m->n; i++) {
    if (!m->v[i].data || !m->v[i].size) continue;
    if (swprintf(fp, NKI_WP, L"%ls\\%04d.wav", dir, i) < 0) continue;
    if (nki_write_wav(fp, m->v[i].data, m->v[i].size)) paths[i] = nki_narrow(fp);
  }
  return 1;
}

static int k4_same_path(const char *a, const char *b) {
  for (;;) {
    unsigned char ca = (unsigned char)*a++, cb = (unsigned char)*b++;
    if (ca == '/') ca = '\\';
    if (cb == '/') cb = '\\';
    if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
    if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
    if (!ca || ca != cb) return ca == cb;
  }
}

static int k4_match_emb(const K4Mono *m, const char *rel) {
  const char *base = nki_base(rel); int i;
  for (i = 0; i < m->n; i++) if (k4_same_path(m->v[i].rel, rel)) return i;
  for (i = 0; i < m->n; i++) if (!_stricmp(nki_base(m->v[i].rel), base)) return i;
  return -1;
}

typedef struct {
  uint16_t ver;
  const uint8_t *priv, *pub, *child;
  size_t privlen, publen, childlen, total;
} K4Struct;

enum { NKIFX_INSERT = 0, NKIFX_SEND = 1, NKIFX_MAIN = 2, NKIFX_BUS = 3, NKIFX_GROUP = 4 };
static void nki_parse_parray(Nki *n, const uint8_t *p, size_t len, int rack, int bus, int group);
static void k5_group_effects(Nki *n, int group, const uint8_t *d, size_t len);
static void k5_parse_zone_slices(Nki *n, NkiZone *z, const uint8_t *b, size_t len, int zone_ver);
static void nki_parse_insert_bus_pub(Nki *n, int bus, const uint8_t *p, size_t len) {
  uint32_t nl, used; float level, pan; int32_t dest;
  if (!n || !p || len < 4) return;
  nl = le32p(p);
  if (nl > 512) return;
  used = 4 + nl * 2;
  if (used > len || len - used < 12) return;
  level = lef32p(p + used); pan = lef32p(p + used + 4); dest = (int32_t)le32p(p + used + 8);
  if (isfinite(level) && level != 1.0f) {
    double g = level <= 0 ? 0.0 : cbrt((double)level);
    nki_add_init_ep(n, KSP_EP_VOLUME, nki_clampd(g * 630000.0, 0.0, 1000000.0),
                    -1, -1, KSP_NI_BUS_OFFSET + bus);
  }
  if (isfinite(pan) && pan != 0.0f) {
    nki_add_init_ep(n, KSP_EP_PAN,
                    500000.0 + nki_clampd((double)pan, -1.0, 1.0) * 500000.0,
                    -1, -1, KSP_NI_BUS_OFFSET + bus);
  }
  if (dest >= -2 && dest <= 63 && dest != -1)
    nki_add_init_ep(n, KSP_EP_OUTPUT_CHANNEL, (double)dest, -1, -1, KSP_NI_BUS_OFFSET + bus);
}

static int k4_struct(const uint8_t *body, size_t blen, K4Struct *s) {
  size_t at = 0;
  memset(s, 0, sizeof *s);
  if (blen < 15 || body[0] != 1) return 0;
  s->ver = le16p(body + 1);
  s->privlen = le32p(body + 3); at = 7;
  if (s->privlen > blen - at) return 0;
  s->priv = body + at; at += s->privlen;
  if (blen - at < 4) return 0;
  s->publen = le32p(body + at); at += 4;
  if (s->publen > blen - at) return 0;
  s->pub = body + at; at += s->publen;
  if (blen - at < 4) return 0;
  s->childlen = le32p(body + at); at += 4;
  if (s->childlen > blen - at) return 0;
  s->child = body + at; at += s->childlen;
  s->total = at;
  return 1;
}

typedef struct {
  Nki *n;
  K4Paths files;
  int *file_sid;
  K4Mono embs;
  char **embpaths;
  int has_embs;
} K4Ctx;

static int k4_file_sid(K4Ctx *x, uint32_t fid, uint32_t frames) {
  const char *rel; int sid = -1;
  if (fid >= (uint32_t)x->files.n) return -1;
  if (x->file_sid[fid] != -2) return x->file_sid[fid];
  rel = x->files.v[fid];
  if (x->has_embs) {
    int ei = k4_match_emb(&x->embs, rel);
    if (ei >= 0 && x->embpaths[ei]) sid = nki_add_sample(x->n, x->embpaths[ei], nki_base(rel), rel, frames);
    else {
      char *res = nki_resolve(x->n, rel);
      sid = nki_add_sample(x->n, res, nki_base(rel), rel, frames);
      free(res);
    }
  } else {
    sid = nki_add_path(x->n, rel, frames);
  }
  x->file_sid[fid] = sid;
  return sid;
}

static void k4_parse_internal(Nki *n, NkiGroup *g, const uint8_t *d, size_t len) {
  size_t pos = 0, b1len, b2len;
  uint32_t mainv, ver;
  const uint8_t *b1, *b2;
  if (len < 16) return;
  mainv = d[pos++];
  if (mainv == 0) { if (pos >= len) return; mainv = d[pos++]; }
  if (mainv != 1 || pos + 6 > len) return;
  ver = le16p(d + pos); pos += 2;
  if (ver < 0x80 || ver > 0x81) return;
  b1len = le32p(d + pos); pos += 4;
  if (b1len > len - pos) return;
  b1 = d + pos; pos += b1len;
  if (pos + 4 > len || le32p(d + pos) != 0) return;
  pos += 4;
  if (pos + 4 > len) return;
  b2len = le32p(d + pos); pos += 4;
  if (b2len > len - pos) return;
  b2 = d + pos;
  nki_parse_internal_blocks(n, g, b1, b1len, b2, b2len);
}

static void k4_parse_external(Nki *n, NkiGroup *g, const uint8_t *d, size_t len) {
  size_t size;
  if (len < 11) return;
  size = le32p(d + 3);
  if (size < 4 || size > len - 7) return;
  nki_parse_external_block(n, g, d + 7, size);
}

static int k4_fixed_array(K4Ctx *x, NkiGroup *g, const uint8_t *d, size_t n, int defslots) {
  uint32_t ver, slots, s; size_t at = 3;
  if (n < 3 || d[0] != 0) return 0;
  ver = le16p(d + 1); slots = (uint32_t)defslots;
  if (ver >= 0x13) {
    if (n < 7) return 0;
    slots = le32p(d + 3); at = 7;
    if (slots > 1024) return 0;
  }
  for (s = 0; s < slots && at < n; s++) {
    uint32_t id, dl;
    if (d[at++] == 0) continue;
    if (n - at < 6) return 0;
    id = le16p(d + at); dl = le32p(d + at + 2); at += 6;
    if (dl > n - at) return 0;
    if (id == 0x0D) k4_parse_internal(x->n, g, d + at, dl);
    else if (id == 0x0C) k4_parse_external(x->n, g, d + at, dl);
    at += dl;
  }
  return 1;
}

static void k4_start_criteria(Nki *n, NkiGroup *g, const uint8_t *d, size_t len) {
  uint32_t cnt, i;
  if (len < 1) return;
  cnt = d[0];
  for (i = 0; i < cnt && 1 + (size_t)(i + 1) * 34 <= len; i++) {
    const uint8_t *e = d + 1 + (size_t)i * 34;
    uint32_t mode, kmin, kmax;
    if (le16p(e + 1) != 0x70) return;
    mode = le32p(e + 3);
    if (mode == 3 || mode == 4) {
      if (g->start_mode == 0) { g->start_mode = (int)mode; g->cycle_class = le16p(e + 21); }
    } else if (mode == 1) {
      kmin = le16p(e + 11); kmax = le16p(e + 13);
      if (g->key_switch < 0 && kmin <= 127) {
        g->start_mode = 1; g->key_switch = (int)kmin;
        g->sw_hi = (kmax >= kmin && kmax <= 127) ? (int)kmax : (int)kmin;
      }
    } else if (mode != 0) n->ig_other_start = 1;
  }
}

static int k4_parse_program_pub(Nki *n, const K4Struct *s) {
  K4Cur c; char nm[128], dummy[512]; float vol, pan, tune; uint32_t u, v;
  c.p = s->pub; c.n = s->publen; c.at = 0;
  if (!k4_str16(&c, nm, sizeof nm)) return 0;
  if (nm[0]) nki_copy(n->name, sizeof n->name, nm);
  if (!k4_skip(&c, 8)) return 0;                        /* size of all samples */
  if (!k4_u8(&c, &u)) return 0; n->transpose = (float)(signed char)u;
  if (!k4_f32(&c, &vol) || !k4_f32(&c, &pan) || !k4_f32(&c, &tune)) return 0;
  n->prog_volume = isfinite(vol) && vol >= 0 ? vol : 1;
  n->prog_pan = isfinite(pan) ? pan : 0;
  n->prog_tune = isfinite(tune) && tune > 0 ? tune : 1;
  n->is_additive = 0;
  if (!k4_u8(&c, &v)) return 0; n->clip_lov = (int)v;
  if (!k4_u8(&c, &v)) return 0; n->clip_hiv = (int)v;
  if (!k4_u8(&c, &v)) return 0; n->clip_lok = (int)v;
  if (!k4_u8(&c, &v)) return 0; n->clip_hik = (int)v;
  if (!k4_u16(&c, &v)) return 0;
  if (v <= 127) { n->sw_default = (int)v; n->has_sw_default = 1; }
  if (!k4_skip(&c, 16)) return 0;
  if (!k4_u8(&c, &v)) return 0; n->group_solo = v != 0;
  if (!k4_skip(&c, 4)) return 0;                        /* icon id */
  if (!k4_str16(&c, dummy, sizeof dummy)) return 0;     /* credits */
  if (!k4_str16(&c, dummy, sizeof dummy)) return 0;     /* author */
  if (!k4_str16(&c, dummy, sizeof dummy)) return 0;     /* URL */
  if (!k4_skip(&c, 6)) return 0;                        /* categories */
  return 1;
}

static int k4_parse_group(K4Ctx *x, const K4Struct *s) {
  K4Cur c; NkiGroup *g; uint32_t u, kt, rev, rel, relm, vg, muted, soloed; float vol, pan, tune; size_t p;
  c.p = s->pub; c.n = s->publen; c.at = 0;
  g = nki_add_group(x->n);
  if (!g) return 0;
  if (!k4_str16(&c, g->name, sizeof g->name)) return 0;
  if (!k4_f32(&c, &vol) || !k4_f32(&c, &pan) || !k4_f32(&c, &tune)) return 0;
  g->volume = isfinite(vol) ? vol : 1; g->pan = isfinite(pan) ? pan : 0;
  g->tune = isfinite(tune) && tune > 0 ? tune : 1;
  if (!k4_u8(&c, &kt) || !k4_u8(&c, &rev) || !k4_u8(&c, &rel) || !k4_u8(&c, &relm)) return 0;
  if (!k4_skip(&c, 4)) return 0;                        /* release trigger counter */
  if (!k4_skip(&c, 2)) return 0;                        /* MIDI channel */
  if (!k4_u32(&c, &vg)) return 0;
  if (!k4_skip(&c, 4)) return 0;                        /* amplitude split point */
  if (!k4_u8(&c, &muted) || !k4_u8(&c, &soloed)) return 0;
  if (!k4_skip(&c, 4)) return 0;                        /* interpolation quality */
  g->keytrack = kt != 0; g->reverse = rev != 0; g->release_trigger = rel != 0;
  g->voice_group = (int32_t)vg > 0 ? (int32_t)vg : 0;
  g->muted = muted != 0; g->soloed = soloed != 0;
  if (g->reverse) x->n->ig_reverse = 1;
  if (s->priv && s->privlen) k5_group_effects(x->n, (int)(g - x->n->g), s->priv, s->privlen);
  for (p = 0; p + 6 <= s->childlen;) {
    uint16_t cid = le16p(s->child + p);
    uint32_t clen = le32p(s->child + p + 2);
    const uint8_t *body = s->child + p + 6;
    if (clen > s->childlen - p - 6) return 0;
    if (cid == 0x38) k4_start_criteria(x->n, g, body, clen);
    else if (cid == 0x3B) { if (!k4_fixed_array(x, g, body, clen, 16)) return 0; }
    else if (cid == 0x3C) { if (!k4_fixed_array(x, g, body, clen, 32)) return 0; }
    p += 6 + clen;
  }
  (void)u;
  return 1;
}

static int k4_parse_zone(K4Ctx *x, const K4Struct *s, int groupref) {
  K4Cur c; NkiZone *z; uint32_t ss, se, modr, lows[9], fid, res, srate, ch, frames, rootnote, ssize, unk;
  float vol, pan, tune, notetune; size_t p; int i;
  if (groupref < 0 || groupref >= x->n->ng) return 0;
  c.p = s->pub; c.n = s->publen; c.at = 0;
  if (!k4_u32(&c, &ss) || !k4_u32(&c, &se) || !k4_u32(&c, &modr)) return 0;
  for (i = 0; i < 9; i++) if (!k4_u16(&c, &lows[i])) return 0;
  if (!k4_f32(&c, &vol) || !k4_f32(&c, &pan) || !k4_f32(&c, &tune)) return 0;
  if (s->ver >= 0x9A && !k4_skip(&c, 6)) return 0;
  if (!k4_u32(&c, &fid) || !k4_u32(&c, &res) || !k4_u32(&c, &srate) || !k4_u8(&c, &ch) ||
      !k4_u32(&c, &frames) || !k4_u32(&c, &unk)) return 0;
  if (s->ver <= 0x93 && !k4_u32(&c, &unk)) return 0;
  if (!k4_u32(&c, &rootnote) || !k4_f32(&c, &notetune) || !k4_u8(&c, &unk) || !k4_u32(&c, &ssize)) return 0;
  z = nki_add_zone(x->n);
  if (!z) return 0;
  z->group = groupref;
  z->start = ss > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)ss;
  z->mod_range = modr > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)modr;
  z->frames = frames;
  if (se == 0 || frames <= se) z->end = -1;
  else { long e = (long)frames - (long)se - 1; z->end = e > z->start ? (int)e : -1; }
  z->lovel = (int)lows[0]; z->hivel = (int)lows[1]; z->lokey = (int)lows[2]; z->hikey = (int)lows[3];
  z->fade_lov = (int)lows[4]; z->fade_hiv = (int)lows[5]; z->fade_lok = (int)lows[6]; z->fade_hik = (int)lows[7];
  z->root = (int)lows[8];
  z->volume = isfinite(vol) ? vol : 1; z->pan = isfinite(pan) ? pan : 0;
  z->tune = isfinite(tune) && tune > 0 ? tune : 1;
  z->sample = k4_file_sid(x, fid, frames);
  for (p = 0; p + 6 <= s->childlen;) {
    uint16_t cid = le16p(s->child + p);
    uint32_t clen = le32p(s->child + p + 2);
    const uint8_t *body = s->child + p + 6;
    if (clen > s->childlen - p - 6) return 0;
    if (cid == 0x39 && clen >= 2) {
      uint32_t en = le16p(body); size_t q = 2; int li, got = 0;
      NkiLoop tmp[8]; int any = 0;
      memset(tmp, 0, sizeof tmp);
      for (li = 0; li < 8; li++) {
        uint32_t mode, lstart, llen, lcount, lxf; int alt; float lt;
        if (!(en & (1u << li))) continue;
        if (q + 2 > clen || le16p(body + q) != 0x60) break;
        q += 2;
        if (clen - q < 25) break;
        mode = le32p(body + q); lstart = le32p(body + q + 4); llen = le32p(body + q + 8);
        lcount = le32p(body + q + 12); alt = body[q + 16] != 0; lt = lef32p(body + q + 17);
        lxf = le32p(body + q + 21);
        tmp[li].present = 1; tmp[li].mode = (int)mode; tmp[li].start = (int)lstart;
        tmp[li].length = (int)llen; tmp[li].count = (int)lcount; tmp[li].alt = alt;
        tmp[li].tuning = lt; tmp[li].xfade = (int)lxf;
        any = 1;
        q += 25;
        if (!got && mode >= 1 && mode <= 3) {
          got = 1; z->loop_mode = (int)mode; z->loop_start = (int)lstart;
          z->loop_end = llen > 0 ? (int)(lstart + llen - 1) : -1;
          z->loop_count = lcount > 0 ? (int)lcount : 0;
          z->alt_loop = alt;
        }
        if (alt) x->n->ig_altloop = 1;
        if (lxf > 0) x->n->ig_xfade = 1;
        if (q < clen) q++;                              /* padding between loops */
      }
      if (any && nki_grow((void **)&x->n->loops, &x->n->caploops, x->n->nloops + 8, sizeof *x->n->loops)) {
        z->loop_off = x->n->nloops;
        memset(&x->n->loops[x->n->nloops], 0, 8 * sizeof *x->n->loops);
        memcpy(&x->n->loops[x->n->nloops], tmp, sizeof tmp);
        x->n->nloops += 8;
      }
    } else if (cid == 0x35) {
      k5_parse_zone_slices(x->n, z, body, clen, s->ver);
    }
    p += 6 + clen;
  }
  (void)modr; (void)res; (void)srate; (void)ch; (void)rootnote; (void)notetune; (void)ssize;
  return 1;
}

static int k4_parse_groups(K4Ctx *x, const uint8_t *body, size_t blen) {
  uint32_t cnt, i; size_t at = 4;
  if (blen < 4) return 0;
  cnt = le32p(body);
  if (cnt > 16384) return 0;
  for (i = 0; i < cnt; i++) {
    K4Struct gs;
    if (at > blen || !k4_struct(body + at, blen - at, &gs)) return 0;
    if (!k4_parse_group(x, &gs)) return 0;
    at += gs.total;
  }
  return 1;
}

static int k4_parse_zones(K4Ctx *x, const uint8_t *body, size_t blen) {
  uint32_t cnt, i; size_t at = 4;
  if (blen < 4) return 0;
  cnt = le32p(body);
  if (cnt > 65536) return 0;
  for (i = 0; i < cnt; i++) {
    K4Struct zs; int ref;
    if (blen - at < 4) return 0;
    ref = (int32_t)le32p(body + at); at += 4;
    if (at > blen || !k4_struct(body + at, blen - at, &zs)) return 0;
    if (!k4_parse_zone(x, &zs, ref)) return 0;
    at += zs.total;
  }
  return 1;
}

/* Compact K4.2 stores up to five script slots inside the program private block, starting at offset 66:
   each slot is version 0x60, a signed source length (-1 empty), the source, 7 flag bytes, two
   length-prefixed strings, a count of saved persistent variable records, then a trailing flag byte. */
static int k4_parse_scripts(Nki *n, const K4Struct *ps) {
  const uint8_t *p; size_t at = 66, end; int slot;
  if (!ps || !ps->priv || ps->privlen < 66 + 26) return 1;
  p = ps->priv; end = ps->privlen;
  for (slot = 0; slot < 5 && at + 6 <= end; slot++) {
    int32_t slen, dl; size_t q; uint32_t nr, r;
    int have_script = 0, script_idx = -1;
    if (le16p(p + at) != 0x60) break;
    slen = (int32_t)le32p(p + at + 2); q = at + 6;
    if (slen < -1) break;
    if (slen >= 0) {
      if ((size_t)slen > end - q) break;
      if (slen > 0 && nki_script_text_ok((const char *)(p + q), (uint32_t)slen)) {
        if (nki_grow((void **)&n->scripts, &n->capscripts, n->nscripts + 1, sizeof *n->scripts)) {
          char *copy = malloc((size_t)slen + 1);
          if (copy) {
            memcpy(copy, p + q, (size_t)slen); copy[slen] = 0;
            n->scripts[n->nscripts++] = copy;
            have_script = 1; script_idx = n->nscripts - 1;
          }
        }
      }
      q += (size_t)slen;
    }
    if (q + 7 > end) break;
    q += 7;
    for (int k = 0; k < 2; k++) {
      if (q + 4 > end) goto slot_done;
      dl = (int32_t)le32p(p + q); q += 4;
      if (dl >= 0) { if ((size_t)dl > end - q) goto slot_done; q += (size_t)dl; }
      else if (dl != -1) goto slot_done;
    }
    if (q + 4 > end) goto slot_done;
    nr = le32p(p + q); q += 4;
    if (nr > 4096) goto slot_done;
    for (r = 0; r < nr; r++) {
      uint32_t rl, i; int ok = 1;
      if (q + 4 > end) goto slot_done;
      rl = le32p(p + q); q += 4;
      if (rl < 1 || (size_t)rl > end - q) goto slot_done;
      for (i = 0; i < rl; i++) {
        uint8_t c = p[q + i];
        if (c == 0 || c == 127 || (c < 32 && c != '\t' && c != '\r' && c != '\n')) { ok = 0; break; }
      }
      if (ok && have_script && script_idx >= 0) {
        uint8_t sig = p[q];
        if (sig == '$' || sig == '%' || sig == '~' || sig == '?' || sig == '!' || sig == '@')
          nki_add_script_rec(n, (const char *)(p + q), rl, script_idx);
      }
      q += rl;
    }
    if (q < end) q++;
    if (have_script && script_idx >= 0)
      k5_scan_controllers(n, (const uint8_t *)n->scripts[script_idx], (size_t)slen);
    at = q;
    continue;
slot_done:
    break;
  }
  return 1;
}

static void k4_parse_insert_bus(Nki *n, int bus, const uint8_t *body, size_t clen) {
  K4Struct bs; size_t p;
  if (!k4_struct(body, clen, &bs)) return;
  nki_parse_insert_bus_pub(n, bus, bs.pub, bs.publen);
  for (p = 0; p + 6 <= bs.childlen;) {
    uint16_t cid = le16p(bs.child + p);
    uint32_t sz = le32p(bs.child + p + 2);
    p += 6;
    if (sz > bs.childlen - p) break;
    if (cid == 0x3a && sz >= 1 && bs.child[p] == 0)
      nki_parse_parray(n, bs.child + p + 1, sz - 1, NKIFX_BUS, bus, -1);
    p += sz;
  }
}

static int k4_parse_program(K4Ctx *x, const K4Struct *ps) {
  const uint8_t *gl = NULL, *zl = NULL; size_t gll = 0, zll = 0, q;
  int fx_idx = 0, bus_idx = 0;
  if (!k4_parse_program_pub(x->n, ps)) return 0;
  if (!k4_parse_scripts(x->n, ps)) return 0;
  for (q = 0; q + 6 <= ps->childlen;) {
    uint16_t cid = le16p(ps->child + q);
    uint32_t clen = le32p(ps->child + q + 2);
    const uint8_t *body = ps->child + q + 6;
    if (clen > ps->childlen - q - 6) return 0;
    if (cid == 0x33 && !gl) { gl = body; gll = clen; }
    else if (cid == 0x34 && !zl) { zl = body; zll = clen; }
    else if (cid == 0x3a) {
      int rack = fx_idx == 0 ? NKIFX_INSERT : fx_idx == 1 ? NKIFX_SEND : fx_idx == 2 ? NKIFX_MAIN : -1;
      if (rack >= 0 && clen >= 1 && body[0] == 0)
        nki_parse_parray(x->n, body + 1, clen - 1, rack, 0, -1);
      fx_idx++;
    } else if (cid == 0x45 && bus_idx < 16) {
      k4_parse_insert_bus(x->n, bus_idx, body, clen);
      bus_idx++;
    }
    q += 6 + clen;
  }
  if (!gl || !zl) return 0;
  if (!k4_parse_groups(x, gl, gll)) return 0;
  if (!k4_parse_zones(x, zl, zll)) return 0;
  return 1;
}

static int k4_setup_files(K4Ctx *x, const uint8_t *fl_body, size_t fl_len) {
  size_t i;
  if (fl_body && !k4_parse_filelist(fl_body, fl_len, &x->files, x->n)) return 0;
  x->file_sid = malloc((size_t)(x->files.n ? x->files.n : 1) * sizeof *x->file_sid);
  if (!x->file_sid) return 0;
  for (i = 0; i < (size_t)x->files.n; i++) x->file_sid[i] = -2;
  return 1;
}

static int k4_add_multi_program(K4Ctx *parent, const uint8_t *fl_body, size_t fl_len, const K4Struct *ps) {
  K4Ctx subx; Nki *sub; Nki *na; int j;
  memset(&subx, 0, sizeof subx);
  sub = calloc(1, sizeof *sub);
  if (!sub) return 0;
  sub->clip_lok = sub->clip_hik = sub->clip_lov = sub->clip_hiv = -1;
  for (j = 0; j < 128; j++) sub->cc_init[j] = -1;
  sub->prog_volume = 1; sub->prog_tune = 1;
  sub->cancel = parent->n->cancel; sub->carg = parent->n->carg;
  wcsncpy(sub->dir, parent->n->dir, NKI_WP - 1); sub->dir[NKI_WP - 1] = 0;
  memcpy(sub->fallback_name, parent->n->fallback_name, sizeof sub->fallback_name);
  nki_copy(sub->name, sizeof sub->name, parent->n->name);
  subx.n = sub;
  subx.has_embs = parent->has_embs;
  subx.embs = parent->embs;
  subx.embpaths = parent->embpaths;
  if (!k4_setup_files(&subx, fl_body, fl_len)) goto bad;
  if (!k4_parse_program(&subx, ps) || sub->nz == 0) goto bad;
  na = realloc(parent->n->parts, (size_t)(parent->n->nparts + 1) * sizeof *na);
  if (!na) goto bad;
  parent->n->parts = na;
  parent->n->parts[parent->n->nparts] = *sub;
  parent->n->nparts++;
  free(sub);
  k4_paths_free(&subx.files);
  free(subx.file_sid);
  return 1;
bad:
  k4_paths_free(&subx.files);
  free(subx.file_sid);
  nki_free(sub);
  free(sub);
  return 0;
}

/* compact Kontakt 5 multi: BANK -> SLOT_LIST (8-byte slot bit mask + PROGRAM_CONTAINERs) -> PROGRAM_LIST */
static int k4_parse_multi(K4Ctx *x, const uint8_t *bank, size_t banklen, const uint8_t *fl_body, size_t fl_len) {
  K4Struct bs; const uint8_t *slots = NULL; size_t slotslen = 0, p; uint64_t mask; int slot;
  if (!k4_struct(bank, banklen, &bs)) return 0;
  for (p = 0; p + 6 <= bs.childlen;) {
    uint16_t cid = le16p(bs.child + p);
    uint32_t clen = le32p(bs.child + p + 2);
    const uint8_t *body = bs.child + p + 6;
    if (clen > bs.childlen - p - 6) return 0;
    if (cid == 0x37 && !slots) { slots = body; slotslen = clen; }
    p += 6 + clen;
  }
  if (!slots || slotslen < 8) return 0;
  mask = le64u(slots);
  p = 8;
  for (slot = 0; slot < 64; slot++) {
    uint16_t cid; uint32_t clen; const uint8_t *body;
    if (!(mask & (1ULL << slot))) continue;
    if (p + 6 > slotslen) return 0;
    cid = le16p(slots + p); clen = le32p(slots + p + 2);
    if (clen > slotslen - p - 6) return 0;
    body = slots + p + 6; p += 6 + clen;
    if (cid != 0x29) continue;
    {
      K4Struct cs; size_t q;
      if (!k4_struct(body, clen, &cs)) return 0;
      for (q = 0; q + 6 <= cs.childlen;) {
        uint16_t cid2 = le16p(cs.child + q);
        uint32_t clen2 = le32p(cs.child + q + 2);
        const uint8_t *pb = cs.child + q + 6;
        if (clen2 > cs.childlen - q - 6) return 0;
        if (cid2 == 0x36) {
          uint32_t cnt, k; size_t r;
          if (clen2 < 4) return 0;
          cnt = le32p(pb);
          if (cnt > 1024) return 0;
          r = 4;
          for (k = 0; k < cnt; k++) {
            K4Struct ps;
            if (r >= clen2 || !k4_struct(pb + r, clen2 - r, &ps)) return 0;
            if (!k4_add_multi_program(x, fl_body, fl_len, &ps)) return 0;
            r += ps.total;
          }
        }
        q += 6 + clen2;
      }
    }
  }
  return x->n->nparts > 0;
}

static int k4_parse_stream(K4Ctx *x, const uint8_t *heap, size_t hlen) {
  const uint8_t *prog_body = NULL, *bank_body = NULL, *fl_body = NULL;
  size_t prog_len = 0, bank_len = 0, fl_len = 0, p;
  for (p = 0; p + 6 <= hlen;) {
    uint16_t cid = le16p(heap + p);
    uint32_t clen = le32p(heap + p + 2);
    const uint8_t *body = heap + p + 6;
    if (clen > hlen - p - 6) return 0;
    if (cid == 0x28 && !prog_body) { prog_body = body; prog_len = clen; }
    else if (cid == 0x03 && !bank_body) { bank_body = body; bank_len = clen; }
    else if (cid == 0x3D && !fl_body) { fl_body = body; fl_len = clen; }
    p += 6 + clen;
  }
  if (bank_body) {
    if (!k4_parse_multi(x, bank_body, bank_len, fl_body, fl_len)) return 0;
    return x->n->nparts > 0;
  }
  if (!prog_body) return 0;
  if (!k4_setup_files(x, fl_body, fl_len)) return 0;
  {
    K4Struct ps;
    if (!k4_struct(prog_body, prog_len, &ps)) return 0;
    if (!k4_parse_program(x, &ps)) return 0;
  }
  return x->n->nz > 0;
}

static int k4_is_compact(const uint8_t *d, size_t n) {
  return n >= 0xDE && !memcmp(d, "\x12\x90\xa8\x7F", 4) && le16p(d + 8) == 0x110 &&
         le32p(d + 10) == 0xEA37631Au && !memcmp(d + 20, "4noK", 4);
}

static int parse_k4_compact(Nki *n, const uint8_t *data, size_t len, const wchar_t *full, char *why, int wcap) {
  K4Ctx x; const uint8_t *body = data; size_t bodylen = len, got = 0;
  uint32_t comp, declen; uint8_t *heap = NULL; int ok = 0, i;
  memset(&x, 0, sizeof x); x.n = n;
  if (!k4_is_compact(data, len)) { snprintf(why, (size_t)wcap, "it has no readable Kontakt data"); return 0; }
  if (le32p(data + 42) == 1) {
    if (!k4_mono_table(data, len, 0xDE, NULL, &x.embs, 0) || !x.embs.patch) {
      snprintf(why, (size_t)wcap, "its compact monolith table is damaged"); goto done;
    }
    body = x.embs.patch; bodylen = x.embs.patchlen; x.has_embs = 1;
    if (!k4_is_compact(body, bodylen)) {
      snprintf(why, (size_t)wcap, "its embedded instrument is damaged"); goto done;
    }
    x.embpaths = calloc((size_t)(x.embs.n ? x.embs.n : 1), sizeof *x.embpaths);
    if (!x.embpaths || !k4_extract_embs(full, len, &x.embs, x.embpaths)) {
      snprintf(why, (size_t)wcap, "its embedded samples can't be extracted"); goto done;
    }
  }
  comp = le32p(body + 4); declen = le32p(body + 0xBA);
  if (!declen || declen > NKI_MAX_XML || comp > bodylen - 0xDE) {
    snprintf(why, (size_t)wcap, "its compressed preset is damaged"); goto done;
  }
  heap = malloc(declen);
  if (!heap) { snprintf(why, (size_t)wcap, "out of memory"); goto done; }
  if (!flz_uncompress(body + 0xDE, comp, heap, declen, &got) || got != declen) {
    snprintf(why, (size_t)wcap, "its compressed preset is damaged"); goto done;
  }
  if (!k4_parse_stream(&x, heap, got)) {
    snprintf(why, (size_t)wcap, "its compact preset is damaged"); goto done;
  }
  ok = 1;
done:
  free(heap);
  for (i = 0; x.embpaths && i < x.embs.n; i++) free(x.embpaths[i]);
  free(x.embpaths);
  k4_paths_free(&x.files);
  free(x.file_sid);
  k4_mono_free(&x.embs);
  return ok;
}

typedef struct {
  int encrypted, bad, recording_sub, has_sub, has_preset;
  Bl sub, preset;
  uint8_t *heap; size_t heap_len;
  const wchar_t *dir;
} K5Ctx;

/* reads a chunk stack: each DSIN block contains its own header, the next chunk's block (unless it is the
   terminator 1), then its own data */
static int k5_dsin(Cur *c, K5Ctx *x, int depth);

static int k5_hsin_item(const uint8_t *p, size_t n, K5Ctx *x, int depth) {
  Cur c; uint32_t nchild, i; size_t pos;
  if (depth > 16 || n < 32) return 0;
  if (le32p(p) != 1 || memcmp(p + 4, "hsin", 4)) return 0;
  c.d = p; c.n = n; c.at = 32;
  if (!k5_dsin(&c, x, depth)) return 0;
  if (c.at + 8 > c.n) return 0;
  nchild = le32p(c.d + c.at + 4);
  pos = c.at + 8;
  for (i = 0; i < nchild && i < 4096; i++) {
    uint32_t type; Cur cc; Bl ci;
    if (pos + 12 > c.n) return 0;
    type = le32p(c.d + pos + 8);
    (void)type;
    cc.d = c.d; cc.n = c.n; cc.at = pos + 12;
    if (!blk64(&cc, &ci)) return 0;
    if (!k5_hsin_item(ci.p, ci.n, x, depth + 1)) return 0;
    pos = cc.at;
  }
  return 1;
}

static int k5_dsin(Cur *c, K5Ctx *x, int depth) {
  Bl b;
  uint32_t type;
  Cur in; Bl data;
  if (depth > 80 || !blk64(c, &b) || b.n < 12) return 0;
  type = le32p(b.p + 4);
  /* version is at b.p + 8 and is 1 in all files seen; other values are best skipped, not fatal */
  in.d = b.p + 12; in.n = b.n - 12; in.at = 0;
  if (type != 1 && !k5_dsin(&in, x, depth + 1)) return 0;
  data.p = in.d + in.at; data.n = in.n - in.at;
  if (type == 116) {
    /* ENCRYPTION_ITEM: version 1 then a flag byte: 0 clear, 1 encrypted */
    if (data.n >= 5 && data.p[4]) x->encrypted = 1;
  } else if (type == 115) {
    if (x->recording_sub && !x->has_sub) { x->sub = data; x->has_sub = 1; }
  } else if (type == 109) {
    /* PRESET_CHUNK_ITEM: version 1, dictionary type, 1 item, size, unknown, preset data, padding, magic */
    if (!x->has_preset && data.n >= 20 && le32p(data.p) == 1 && le32p(data.p + 8) == 1) {
      uint32_t sz = le32p(data.p + 12);
      if ((uint64_t)sz + 20 <= data.n) {
        x->preset.p = data.p + 20; x->preset.n = sz; x->has_preset = 1;
      }
    }
  }
  return 1;
}

static int k5_unpack_subtree(K5Ctx *x, char *why, int wcap) {
  Bl sub = x->sub;
  uint8_t *heap = NULL, *oldheap = x->heap; size_t heap_len = 0; int ok = 0;
  if (sub.n < 5 || le32p(sub.p) != 1) { snprintf(why, (size_t)wcap, "its preset subtree is damaged"); return 0; }
  if (sub.p[4]) {
    uint32_t us, cs; size_t got = 0;
    if (sub.n < 13) { snprintf(why, (size_t)wcap, "its preset subtree is damaged"); return 0; }
    us = le32p(sub.p + 5); cs = le32p(sub.p + 9);
    if (!us || us > NKI_MAX_XML || cs > sub.n - 13) { snprintf(why, (size_t)wcap, "its preset subtree is damaged"); return 0; }
    heap = malloc(us);
    if (!heap) { snprintf(why, (size_t)wcap, "out of memory"); return 0; }
    {
      const uint8_t *stream = sub.p + 13;
      uint8_t *tmp = NULL;
      int ok;
      if (x->encrypted) {
        char kerr[160];
        tmp = malloc(cs);
        if (!tmp) { snprintf(why, (size_t)wcap, "out of memory"); goto done; }
        memcpy(tmp, sub.p + 13, cs);
        if (!sf_ni_decrypt_subtree(x->dir, tmp, cs, kerr, sizeof kerr)) {
          snprintf(why, (size_t)wcap, "it's encrypted and its library key can't be read (%s)", kerr);
          free(tmp); goto done;
        }
        stream = tmp;
      }
      ok = flz_uncompress(stream, cs, heap, us, &got) && got == us;
      free(tmp);
      if (!ok) {
        snprintf(why, (size_t)wcap, x->encrypted ? "it's encrypted, which Samplosis can't read" :
                 "its compressed preset is damaged"); goto done;
      }
    }
    heap_len = got;
  } else {
    heap = malloc(sub.n - 5); if (!heap) { snprintf(why, (size_t)wcap, "out of memory"); return 0; }
    memcpy(heap, sub.p + 5, sub.n - 5); heap_len = sub.n - 5;
    if (x->encrypted) {
      char kerr[160];
      if (!sf_ni_decrypt_subtree(x->dir, heap, heap_len, kerr, sizeof kerr)) {
        snprintf(why, (size_t)wcap, "it's encrypted and its library key can't be read (%s)", kerr);
        goto done;
      }
    }
  }
  {
    Cur c; Bl item;
    c.d = heap; c.n = heap_len; c.at = 0;
    if (!blk64(&c, &item)) { snprintf(why, (size_t)wcap, "its preset subtree is damaged"); goto done; }
    x->recording_sub = 1; x->has_sub = 0; x->has_preset = 0;
    if (!k5_hsin_item(item.p, item.n, x, 0) || (!x->has_preset && !x->has_sub)) {
      snprintf(why, (size_t)wcap, "its preset data is damaged"); goto done;
    }
    x->heap = heap; x->heap_len = heap_len; heap = NULL;
    free(oldheap);
    ok = 1;
  }
done:
  free(heap);
  return ok;
}

/* preset chunks: id (16 bits), object size (32), then structure, array or fixed array data */
typedef struct KPChunk {
  uint16_t id; int version, has_version, slot;
  Bl pub, priv;
  const uint8_t *raw; size_t rawlen;
  struct KPChunk *ch; int nch, capch;
} KPChunk;

static void kp_free(KPChunk *c) {
  int i;
  if (!c) return;
  for (i = 0; i < c->nch; i++) kp_free(&c->ch[i]);
  free(c->ch);
}
static KPChunk *kp_add(KPChunk *c) {
  if (!nki_grow((void **)&c->ch, &c->capch, c->nch + 1, sizeof *c->ch)) return NULL;
  memset(&c->ch[c->nch], 0, sizeof c->ch[0]);
  return &c->ch[c->nch++];
}

static int kp_read_top_one(const uint8_t *b, size_t *pos, size_t end, KPChunk *c, int depth);

static int kp_struct(KPChunk *c, const uint8_t *b, size_t *pos, size_t end, int depth, long unstruct_hint) {
  uint8_t flag;
  size_t start = *pos;
  if (depth > 32 || *pos >= end) return 0;
  flag = b[(*pos)++];
  if (!flag) {
    size_t n = unstruct_hint >= 0 ? (size_t)unstruct_hint : end - *pos;
    if (n > end - *pos) n = end - *pos;
    c->pub.p = b + *pos; c->pub.n = n; *pos += n;
    c->raw = b + start; c->rawlen = *pos - start;
    return 1;
  }
  if (*pos + 2 > end) return 0;
  c->version = le16p(b + *pos); c->has_version = 1; *pos += 2;
  if (*pos + 4 > end) return 0;
  { uint32_t psz = le32p(b + *pos); *pos += 4; if (psz > end - *pos) return 0; c->priv.p = b + *pos; c->priv.n = psz; *pos += psz; }
  if (*pos + 4 > end) return 0;
  { uint32_t usz = le32p(b + *pos); *pos += 4; if (usz > end - *pos) return 0; c->pub.p = b + *pos; c->pub.n = usz; *pos += usz; }
  if (*pos + 4 > end) return 0;
  {
    uint32_t csz = le32p(b + *pos); size_t cend; *pos += 4;
    if (csz > end - *pos) return 0;
    cend = *pos + csz;
    while (*pos < cend) {
      KPChunk ch, *dst;
      memset(&ch, 0, sizeof ch);
      if (!kp_read_top_one(b, pos, cend, &ch, depth + 1)) { kp_free(&ch); return 0; }
      dst = kp_add(c);
      if (!dst) { kp_free(&ch); return 0; }
      *dst = ch;
    }
  }
  c->raw = b + start; c->rawlen = *pos - start;
  return 1;
}

static int kp_fixed(KPChunk *c, const uint8_t *b, size_t *pos, size_t end, int defslots) {
  int slots, i; uint32_t ver;
  if (*pos >= end) return 0;
  (*pos)++;                                           /* first byte is always 0 */
  if (*pos + 2 > end) return 0;
  ver = le16p(b + *pos); *pos += 2;
  slots = defslots;
  if (ver >= 0x13) {
    if (*pos + 4 > end) return 0;
    slots = (int)le32p(b + *pos); *pos += 4;
    if (slots < 0 || slots > 1024) return 0;
  }
  for (i = 0; i < slots && *pos < end; i++) {
    uint8_t present = b[(*pos)++];
    if (!present) continue;
    if (*pos + 6 > end) return 0;
    {
      uint16_t id = le16p(b + *pos); uint32_t sz = le32p(b + *pos + 2); KPChunk ch, *dst;
      *pos += 6;
      if (sz > end - *pos) return 0;
      memset(&ch, 0, sizeof ch);
      ch.id = id; ch.slot = i; ch.pub.p = b + *pos; ch.pub.n = sz; *pos += sz;
      dst = kp_add(c);
      if (!dst) return 0;
      *dst = ch;
    }
  }
  return 1;
}

static int kp_read_top_one(const uint8_t *b, size_t *pos, size_t end, KPChunk *c, int depth) {
  uint32_t size; size_t os, oe, p, start = *pos;
  if (depth > 32 || *pos + 6 > end) return 0;
  c->id = le16p(b + *pos); size = le32p(b + *pos + 2); *pos += 6;
  os = *pos; if (size > end - os) return 0; oe = os + size; *pos = oe;
  switch (c->id) {
    case 0x33: {                                     /* GROUP_LIST: array, no reference */
      uint32_t n, i; p = os;
      if (p + 4 > oe) return 0;
      n = le32p(b + p); p += 4;
      if (n > 16384) return 0;
      for (i = 0; i < n; i++) {
        KPChunk ch, *dst; memset(&ch, 0, sizeof ch);
        if (!kp_struct(&ch, b, &p, oe, depth + 1, -1)) { kp_free(&ch); return 0; }
        ch.id = 4; dst = kp_add(c); if (!dst) { kp_free(&ch); return 0; } *dst = ch;
      }
      break;
    }
    case 0x34: {                                     /* ZONE_LIST: array with a reference id before each */
      uint32_t n, i; p = os;
      if (p + 4 > oe) return 0;
      n = le32p(b + p); p += 4;
      if (n > NKI_MAX_ZONES) return 0;
      for (i = 0; i < n; i++) {
        KPChunk ch, *dst; uint32_t ref; memset(&ch, 0, sizeof ch);
        if (p + 4 > oe) return 0;
        ref = le32p(b + p); p += 4;
        if (!kp_struct(&ch, b, &p, oe, depth + 1, -1)) { kp_free(&ch); return 0; }
        ch.id = (uint16_t)ref; dst = kp_add(c); if (!dst) { kp_free(&ch); return 0; } *dst = ch;
      }
      break;
    }
    case 0x37: {                                     /* SLOT_LIST: 8-byte slot bit mask (or old count) + chunks */
      uint32_t n, k; int bad = 0; uint64_t mask; p = os;
      if (p + 8 > oe) { c->pub.p = b + os; c->pub.n = size; break; }
      mask = le64u(b + p);
      {
        size_t q = p + 8;
        for (k = 0; k < 64 && !bad; k++) {
          KPChunk ch, *dst;
          if (!(mask & (1ULL << k))) continue;
          if (q >= oe) { bad = 1; break; }
          memset(&ch, 0, sizeof ch);
          if (!kp_read_top_one(b, &q, oe, &ch, depth + 1)) { kp_free(&ch); bad = 1; break; }
          dst = kp_add(c);
          if (!dst) { kp_free(&ch); bad = 1; break; }
          *dst = ch;
        }
        if (!bad && q == oe) break;
        for (k = 0; k < (uint32_t)c->nch; k++) kp_free(&c->ch[k]);
        free(c->ch); c->ch = NULL; c->nch = c->capch = 0;
      }
      p = os;
      if (p + 8 > oe) { c->pub.p = b + os; c->pub.n = size; break; }
      n = le32p(b + p); p += 8;
      if (n == 0 || n > 64) { c->pub.p = b + os; c->pub.n = size; break; }
      for (k = 0; k < n && !bad; k++) {
        KPChunk ch, *dst; memset(&ch, 0, sizeof ch);
        if (!kp_read_top_one(b, &p, oe, &ch, depth + 1)) { kp_free(&ch); bad = 1; break; }
        dst = kp_add(c);
        if (!dst) { kp_free(&ch); bad = 1; break; }
        *dst = ch;
      }
      if (bad || p != oe) {
        for (k = 0; k < (uint32_t)c->nch; k++) kp_free(&c->ch[k]);
        free(c->ch); c->ch = NULL; c->nch = c->capch = 0;
        c->pub.p = b + os; c->pub.n = size;
      }
      break;
    }
    case 0x36: {                                     /* PROGRAM_LIST: count, then that many program structs */
      uint32_t n, k; int bad = 0; p = os;
      if (p + 4 > oe) { c->pub.p = b + os; c->pub.n = size; break; }
      n = le32p(b + p); p += 4;
      if (n == 0 || n > 1024) { c->pub.p = b + os; c->pub.n = size; break; }
      for (k = 0; k < n && !bad; k++) {
        KPChunk ch, *dst; memset(&ch, 0, sizeof ch);
        if (!kp_struct(&ch, b, &p, oe, depth + 1, -1)) { kp_free(&ch); bad = 1; break; }
        ch.id = 0x28;
        dst = kp_add(c);
        if (!dst) { kp_free(&ch); bad = 1; break; }
        *dst = ch;
      }
      if (bad || p != oe) {
        for (k = 0; k < (uint32_t)c->nch; k++) kp_free(&c->ch[k]);
        free(c->ch); c->ch = NULL; c->nch = c->capch = 0;
        c->pub.p = b + os; c->pub.n = size;
      }
      break;
    }
    case 0x03: case 0x29: case 0x28: case 0x06: case 0x17: case 0x32: case 0x3a: case 0x45: case 0x47: case 0x4e: {
      size_t q = os;
      if (!kp_struct(c, b, &q, oe, depth + 1, (long)size - 1)) return 0;
      break;
    }
    case 0x3b: p = os; if (!kp_fixed(c, b, &p, oe, 16)) return 0; break;
    case 0x3c: p = os; if (!kp_fixed(c, b, &p, oe, 32)) return 0; break;
    default:
      c->pub.p = b + os; c->pub.n = size;
      break;
  }
  c->raw = b + start; c->rawlen = *pos - start;
  return 1;
}

/* ==================== modern preset fields, groups and zones ==================== */

typedef struct { const uint8_t *p; size_t n, at; } Rd;
static int rd_need(Rd *r, size_t n) { return n <= r->n - r->at; }
static int rd_u8(Rd *r, uint32_t *v) { if (!rd_need(r, 1)) return 0; *v = r->p[r->at++]; return 1; }
static int rd_u16(Rd *r, uint32_t *v) { if (!rd_need(r, 2)) return 0; *v = le16p(r->p + r->at); r->at += 2; return 1; }
static int rd_u32(Rd *r, uint32_t *v) { if (!rd_need(r, 4)) return 0; *v = le32p(r->p + r->at); r->at += 4; return 1; }
static int rd_i32(Rd *r, int32_t *v) { uint32_t u; if (!rd_u32(r, &u)) return 0; *v = (int32_t)u; return 1; }
static int rd_f32(Rd *r, float *v) { if (!rd_need(r, 4)) return 0; *v = lef32p(r->p + r->at); r->at += 4; return 1; }
static int rd_f64(Rd *r, double *v) { if (!rd_need(r, 8)) return 0; *v = lef64p(r->p + r->at); r->at += 8; return 1; }
static int rd_skip(Rd *r, size_t n) { if (!rd_need(r, n)) return 0; r->at += n; return 1; }

static int rd_utf16(Rd *r, char *out, size_t cap) {
  uint32_t n; uint64_t bytes;
  if (!rd_u32(r, &n)) return 0;
  bytes = (uint64_t)n * 2;
  if (n > (1u << 20) || bytes > r->n - r->at) return 0;
  if (out && cap) {
    wchar_t *w = malloc(sizeof(wchar_t) * ((size_t)n + 1));
    if (w) {
      uint32_t i; int k;
      for (i = 0; i < n; i++) w[i] = (wchar_t)((uint32_t)r->p[r->at + i * 2] | (uint32_t)r->p[r->at + i * 2 + 1] << 8);
      w[n] = 0;
      k = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, out, (int)cap - 1, NULL, NULL);
      if (k < 0) k = 0;
      out[(size_t)k < cap ? (size_t)k : cap - 1] = 0;
      free(w);
    } else out[0] = 0;
  }
  r->at += (size_t)bytes;
  return 1;
}
static int rd_ascii(Rd *r, char *out, size_t cap) {
  uint32_t n;
  if (!rd_u32(r, &n) || n > r->n - r->at) return 0;
  if (out && cap) {
    size_t k = n < cap - 1 ? n : cap - 1;
    memcpy(out, r->p + r->at, k); out[k] = 0;
  }
  r->at += n;
  return 1;
}

/* FILENAME_LIST_EX (0x4b) and FILENAME_LIST (0x3d): sample paths, added to n's samples in order */
static void k5_append(char *out, size_t cap, size_t *o, const char *s) {
  size_t l = strlen(s);
  if (*o + l >= cap) l = cap - 1 - *o;
  memcpy(out + *o, s, l); *o += l; out[*o] = 0;
}
static int k5_read_file(Rd *r, char *out, size_t cap) {
  uint32_t segs, i; size_t o = 0;
  out[0] = 0;
  if (!rd_u32(r, &segs) || segs > 4096) return 0;
  for (i = 0; i < segs; i++) {
    uint32_t t, ch; char tmp[2048];
    if (!rd_u8(r, &t)) return 0;
    tmp[0] = 0;
    if (t == 0) {
      const uint8_t *q; char d[3];
      if (!rd_need(r, 2)) return 0;
      q = r->p + r->at; d[0] = (char)q[0]; d[1] = (char)q[1]; d[2] = 0; r->at += 2;
      if (!d[0] || !d[1] || d[0] == ' ' || d[1] == ' ') k5_append(out, cap, &o, "/");
      else { k5_append(out, cap, &o, d); k5_append(out, cap, &o, ":/"); }
    } else if (t == 1) {
      if (!rd_utf16(r, tmp, sizeof tmp)) return 0;
      if (!tmp[0]) k5_append(out, cap, &o, "/");
      else { k5_append(out, cap, &o, tmp); k5_append(out, cap, &o, ":/"); }
    } else if (t == 2) {
      if (!rd_utf16(r, tmp, sizeof tmp)) return 0;
      k5_append(out, cap, &o, tmp); k5_append(out, cap, &o, "/");
    } else if (t == 3) {
      k5_append(out, cap, &o, "../");
    } else if (t == 4 || t == 8 || t == 9) {
      if (!rd_utf16(r, tmp, sizeof tmp)) return 0;
      k5_append(out, cap, &o, tmp);
    } else if (t == 6) {
      /* nothing */
    } else return 0;
    (void)ch;
  }
  return 1;
}
static int k5_read_files(Rd *r, Nki *n, int add, uint32_t *count_out) {
  uint32_t cnt, i;
  if (count_out) *count_out = 0;
  if (r->at >= r->n) return 1;
  if (!rd_u32(r, &cnt)) return 0;
  if ((int32_t)cnt < 0 || cnt > NKI_MAX_PATHS) return 0;
  if (count_out) *count_out = cnt;
  for (i = 0; i < cnt; i++) {
    char path[4096];
    if (!k5_read_file(r, path, sizeof path)) return 0;
    if (add && path[0]) {
      size_t l;
      for (l = 0; path[l]; l++) if (path[l] == '/') path[l] = '\\';
      if (n->ns >= NKI_MAX_SAMPLES || nki_add_path(n, path, 0) < 0) return 0;
    }
  }
  return 1;
}
static int k5_add_ir_path(Nki *n, const char *path) {
  return nki_add_ir_path(n, path);
}
static int k5_read_ir_files(Rd *r, Nki *n) {
  uint32_t cnt, i;
  if (r->at >= r->n) return 1;
  if (!rd_u32(r, &cnt)) return 0;
  if ((int32_t)cnt < 0 || cnt > 4096) return 0;
  for (i = 0; i < cnt; i++) {
    char path[4096];
    if (!k5_read_file(r, path, sizeof path)) return 0;
    if (!k5_add_ir_path(n, path)) return 0;
  }
  return 1;
}
static int k5_filelist(Nki *n, const KPChunk *fl) {
  Rd r; r.p = fl->pub.p; r.n = fl->pub.n; r.at = 0;
  if (fl->id == 0x4b) {
    uint32_t ver;
    if (!rd_u16(&r, &ver) || ver < 2 || ver > 3) return 0;
    if (ver == 3) {
      uint32_t cnt, i; char path[4096];
      if (!rd_u32(&r, &cnt) || (int32_t)cnt < 0 || cnt > NKI_MAX_PATHS) return 0;
      if (!rd_skip(&r, 8)) return 0;
      for (i = 0; i + 1 < cnt; i++) {
        int is_ir;
        if (!k5_read_file(&r, path, sizeof path)) return 0;
        is_ir = nki_path_has_ci(path, "ir_samples");
        if (path[0]) {
          size_t l; for (l = 0; path[l]; l++) if (path[l] == '/') path[l] = '\\';
          if (n->ns >= NKI_MAX_SAMPLES || nki_add_path(n, path, 0) < 0) return 0;
        }
        if (!nki_add_ir_slot(n, path, is_ir)) return 0;
        if (r.at + 28 <= r.n) r.at += 28; else r.at = r.n;
      }
      if (r.at + 24 <= r.n) r.at += 24; else r.at = r.n;
      return 1;
    }
    {
      uint32_t nfiles = 0;
      if (!k5_read_files(&r, n, 0, NULL)) return 0;
      if (!k5_read_files(&r, n, 1, &nfiles)) return 0;
      if ((uint64_t)nfiles * 12 <= r.n - r.at) {
        r.at += (size_t)nfiles * 12;
        if (r.at + 4 <= r.n) k5_read_ir_files(&r, n);
      }
      return 1;
    }
  }
  if (!k5_read_files(&r, n, 0, NULL)) return 0;
  if (!k5_read_files(&r, n, 1, NULL)) return 0;
  return 1;
}

/* ---- modern group modulators ---- */

static void k5_internal_mod(Nki *n, NkiGroup *g, const KPChunk *c) {
  Rd r; uint32_t x, size1, size2; Bl blk1, blk2;
  r.p = c->pub.p; r.n = c->pub.n; r.at = 0;
  if (c->id == 0) { if (!rd_u32(&r, &x)) return; }
  if (!rd_u8(&r, &x)) return;
  if (x == 0) { if (!rd_u8(&r, &x)) return; }
  if (x != 1) return;
  if (!rd_u16(&r, &x) || x < 0x80 || x > 0x81) return;
  if (!rd_u32(&r, &size1) || size1 > r.n - r.at) return;
  blk1.p = r.p + r.at; blk1.n = size1; r.at += size1;
  if (!rd_u32(&r, &x) || x != 0) return;
  if (!rd_u32(&r, &size2) || size2 > r.n - r.at) return;
  blk2.p = r.p + r.at; blk2.n = size2;
  nki_parse_internal_blocks(n, g, blk1.p, blk1.n, blk2.p, blk2.n);
}

static void k5_external_mod(Nki *n, NkiGroup *g, const KPChunk *c) {
  const uint8_t *d = c->pub.p, *blk; size_t len = c->pub.n, bsz;
  if (len < 11) return;
  bsz = le32p(d + 3); if (bsz < 4 || bsz > len - 7) return;
  blk = d + 7;
  nki_parse_external_block(n, g, blk, bsz);
}

static void k5_start_criteria(Nki *n, NkiGroup *g, const Bl *b) {
  int count, i;
  if (b->n < 1) return;
  count = b->p[0];
  for (i = 0; i < count; i++) {
    size_t off = 1 + (size_t)i * 34;
    uint32_t mode; int kmin, kmax, cc;
    if (off + 34 > b->n || le16p(b->p + off + 1) != 0x70) return;
    mode = le32p(b->p + off + 3);
    kmin = le16p(b->p + off + 11); kmax = le16p(b->p + off + 13); cc = le16p(b->p + off + 21);
    if ((mode == 3 || mode == 4) && g->start_mode == 0) {
      g->start_mode = (int)mode; g->cycle_class = cc;
    } else if (mode == 1 && g->key_switch < 0) {
      if (kmin <= 127) { g->start_mode = 1; g->key_switch = kmin; g->sw_hi = kmax >= kmin && kmax <= 127 ? kmax : kmin; }
    } else if (mode != 0 && mode != 1 && mode != 3 && mode != 4) n->ig_other_start = 1;
  }
}

/* ---- modern saved engine FX state (BParameterArray / BParFX) ---- */

static double fx_unit(float v) {
  if (!(v == v)) return 0;
  return nki_clampd((double)v * 1000000.0, 0.0, 1000000.0);
}
static double fx_gain_param(float v) {
  if (!(v > 0) || !(v == v)) return 0;
  return nki_clampd(pow((double)v, 1.0 / 3.0) * 396851.0, 0.0, 1000000.0);
}
static int fx_fix_type(int fix) {
  static const int map[51] = { 0, 0, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 0, 0, 59, 60, 61, 62, 67, 70, 71,
                               13, 14, 17, 29, 5, 30, 32, 34, 35, 33, 18, 19, 20, 21, 25, 27, 28, 64,
                               63, 66, 36, 37, 39, 40, 42, 43, 22, 41, 0, 16 };
  static const struct { int fix, type; } extra[] = {
    { 49, 68 }, { 51, 65 }, { 52, 24 }, { 53, 26 }, { 54, 38 }, { 55, 15 }, { 56, 31 }, { 57, 69 },
    { 58, 23 }, { 59, 44 }, { 60, 45 }, { 61, 46 }, { 62, 47 }, { 63, 49 }, { 64, 48 }, { 65, 50 },
    { 66, 51 }, { 67, 52 }, { 68, 53 }, { 69, 54 }, { 70, 55 }, { 71, 56 }
  };
  int i;
  if (fix >= 0 && fix < 51 && ((0x5ffffffffcffdULL >> fix) & 1ULL)) return map[fix];
  for (i = 0; i < (int)(sizeof extra / sizeof extra[0]); i++) if (extra[i].fix == fix) return extra[i].type;
  return -1;
}
static int fx_map_type(int itype) {
  switch (itype) {
    case 2: return KSP_EFX_COMPRESSOR;
    case 3: return KSP_EFX_LIMITER;
    case 4: return KSP_EFX_INVERTER;
    case 5: return KSP_EFX_OTHER;
    case 7: return KSP_EFX_OTHER;
    case 8: return KSP_EFX_FILTER;
    case 9: return KSP_EFX_LOFI;
    case 10: return KSP_EFX_STEREO;
    case 11: case 26: return KSP_EFX_DISTORTION;
    case 12: return KSP_EFX_SEND_LEVELS;
    case 13: return KSP_EFX_SKREAMER;
    case 15: return KSP_EFX_CHORUS;
    case 17: case 18: case 19: case 20: case 21: case 22: case 25: case 28: case 29:
      return KSP_EFX_OTHER;
    case 27: return KSP_EFX_DSTORTION;
    case 30: return KSP_EFX_TAPE_SAT;
    case 32: return KSP_EFX_TRANS_MASTER;
    case 33: return KSP_EFX_COMPRESSOR;
    case 34: return KSP_EFX_SOLID_GEQ;
    case 35: return KSP_EFX_COMPRESSOR;
    case 36: return KSP_EFX_PHASER;
    case 37: return KSP_EFX_FLANGER;
    case 38: return KSP_EFX_OTHER;
    case 39: return KSP_EFX_CHORUS;
    case 42: return KSP_EFX_LIMITER_TC;
    case 43: return KSP_EFX_COMPRESSOR;
    case 44: case 45: return KSP_EFX_DISTORTION;
    case 46: return KSP_EFX_STEREO;
    case 59: return KSP_EFX_PHASER;
    case 60: return KSP_EFX_FLANGER;
    case 61: return KSP_EFX_CHORUS;
    case 62: return KSP_EFX_REVERB;
    case 63: return KSP_EFX_REVERB2;
    case 64: return KSP_EFX_PLATEREVERB;
    case 65: return KSP_EFX_RAUM;
    case 66: return KSP_EFX_REPLIKA;
    case 67: return KSP_EFX_DELAY;
    case 68: return KSP_EFX_REPLIKA;
    case 69: return KSP_EFX_DELAY;
    case 70: return KSP_EFX_IRC;
    case 71: return KSP_EFX_GAINER;
    default: return -1;
  }
}
static int fx_rd_f(Rd *r, float *v, int n) {
  int i;
  for (i = 0; i < n; i++) if (!rd_f32(r, &v[i])) return 0;
  return 1;
}
static int fx_filter_conv(int32_t s) {
  static const int legacy[23] = { 2, 3, 4, 0, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 0, 19, 0, 0, 95, 96, 97 };
  uint32_t v = (uint32_t)s;
  if (v >= 0x1e && v < 0x2a) return (int)(v - 8);
  if ((v & ~1u) == 0x32) return (int)(v - 8);
  if (v >= 0x34 && v < 0x37) return (int)(v - 6);
  if (v >= 0x37 && v < 0x3b) return (int)(v - 4);
  if (v >= 0x3b && v < 0x3f) return (int)(v - 2);
  if (v >= 0x3f && v < 0x42) return (int)v;
  if ((v & ~1u) == 0x5a) return (int)(v - 0x12);
  if ((v & ~1u) == 0x46) return (int)(v - 2);
  if (v >= 100 && v < 109) return (int)(v - 0x18);
  if (v == 0x78) return 0x58;
  if (v == 0x82) return 0x5b;
  if ((v & ~3u) == 0x8c) return (int)(v - 0x68);
  if (v >= 2 && v < 25) return legacy[v - 2];
  return 0;
}
static int fx_filter_subtype(int t) {
  switch (t) {
    case 2: return 10;                    /* LP1 */
    case 3: return 11;                    /* HP1 */
    case 4: case 46: return 18;           /* BP */
    case 6: case 42: return 12;           /* LP2 */
    case 7: case 43: return 13;           /* HP2 */
    case 8: case 51: return 14;           /* LP4 */
    case 9: return 15;                    /* HP4 */
    case 10: case 52: return 19;          /* BP4 */
    case 11: case 53: return 22;          /* BR4 */
    case 12: case 57: return 14;
    case 47: return 18;
    case 48: return 13;
    case 54: return 22;
    case 58: return 18;
    case 59: return 15;
    case 60: return 22;
    case 63: return 12;
    case 64: return 18;
    case 65: return 13;
    case 68: case 76: case 79: case 82: return 12;
    case 69: case 78: case 81: case 84: return 13;
    case 77: case 80: case 83: return 18;
    default: return 12;
  }
}
static void fx_parse_filter(Nki *n, const uint8_t *d, size_t len, uint32_t ver,
                            int group, int slot, int bus) {
  Rd r; int32_t st = 0; int t = 0; float cutoff = 1.0f, res = 0.0f; uint32_t u;
  r.p = d; r.n = len; r.at = 0;
  if (ver == 0x95) {
    if (!rd_i32(&r, &st)) return;
    if (st == 0x58 || (st >= 0x16 && st < 0x22)) { if (!rd_u8(&r, &u)) return; }
  }
  if (ver >= 0x94) {
    if (!rd_i32(&r, &st)) return;
    if (st >= 0x24 && st < 0x28) {
      if (!rd_skip(&r, 4)) return;
      { float tmp[5]; if (!fx_rd_f(&r, tmp, 5)) return; }
    }
  }
  if (ver >= 0x93) {
    if (!rd_i32(&r, &st)) return;
    if (st == 0x5b) { float tmp[5]; if (!fx_rd_f(&r, tmp, 5)) return; }
  }
  if (ver >= 0x92) {
    if (!rd_i32(&r, &st)) return;
    if (st >= 0x16 && st < 0x22) { if (!rd_u8(&r, &u)) return; }
  }
  if (!rd_i32(&r, &st)) return;
  t = fx_filter_conv(st);
  if ((st >= 0x16 && st < 0x22) || st == 0x44 || st == 0x45) { float tmp; if (!rd_f32(&r, &tmp)) return; }
  if (st == 0x48 || st == 0x49) { float tmp[3]; if (!fx_rd_f(&r, tmp, 3)) return; }
  if (st >= 0x3f && st < 0x42) { float tmp; if (!rd_f32(&r, &tmp)) return; }
  if (st == 0x58) { float tmp[2]; if (!fx_rd_f(&r, tmp, 2)) return; }
  if (st >= 2 && st <= 92 && st != 0x48 && st != 0x49 && st != 0x58 && st != 0x5b &&
      !(st >= 0x24 && st < 0x28)) {
    if (!rd_f32(&r, &cutoff) || !rd_f32(&r, &res)) return;
    if (st == 0x13) { float tmp[11]; if (!fx_rd_f(&r, tmp, 11)) return; }
  }
  if (st >= 0x5f && st < 0x62) {
    float tmp[9]; int k = 3;
    if (st == 0x60 || st == 0x61) k = 6;
    if (st == 0x61) k = 9;
    if (!fx_rd_f(&r, tmp, k)) return;
  }
  nki_add_init_ep(n, KSP_EP_EFFECT_SUBTYPE, (double)fx_filter_subtype(t), group, slot, bus);
  nki_add_init_ep(n, KSP_EP_CUTOFF, fx_unit(cutoff), group, slot, bus);
  nki_add_init_ep(n, KSP_EP_RESONANCE, fx_unit(res), group, slot, bus);
}

static void nki_parse_par_fx(Nki *n, const uint8_t *b, size_t len, int rack, int bus, int group, int slot) {
  Rd r; uint32_t u, csz, ctype, cver; int32_t fix; int itype, ktype, bypass = 0;
  float out_lvl = 1.0f, dry_lvl = 1.0f;
  const uint8_t *child = NULL; size_t clen = 0;
  int bus_arg, out_par;
  r.p = b; r.n = len; r.at = 0;
  if (!rd_u8(&r, &u) || u != 1) return;
  if (!rd_u16(&r, &u) || u != 0x50) return;
  if (!rd_skip(&r, 4)) return;                          /* phase marker 0 */
  if (!rd_i32(&r, &fix)) return;
  itype = fx_fix_type(fix);
  if (itype < 0) return;
  if (itype != 0) {
    if (!rd_u8(&r, &u)) return;                         /* routersOpen */
    if (!rd_skip(&r, 4)) return;
    if (!rd_u8(&r, &u)) return; bypass = u ? 1 : 0;
    if (!rd_f32(&r, &out_lvl)) return;
    if (!rd_f32(&r, &dry_lvl)) return;
    if (!rd_skip(&r, 4)) return;
  }
  if (!rd_skip(&r, 8)) return;                          /* phase markers 1 and 2 */
  if (itype != 0) {
    if (!rd_u16(&r, &ctype) || !rd_u32(&r, &csz)) return;
    if (csz > r.n - r.at) return;
    child = r.p + r.at; clen = csz; r.at += csz;
    if (clen < 3 || child[0] != 0) return;
    cver = le16p(child + 1);
    child += 3; clen -= 3;
    (void)ctype;
  } else cver = 0;
  ktype = fx_map_type(itype);
  if (ktype < 0) return;
  bus_arg = rack == NKIFX_INSERT ? KSP_NI_INSERT_BUS : rack == NKIFX_SEND ? KSP_NI_SEND_BUS :
            rack == NKIFX_MAIN ? KSP_NI_MAIN_BUS : rack == NKIFX_BUS ? KSP_NI_BUS_OFFSET + bus : -1;
  out_par = rack == NKIFX_SEND ? KSP_EP_SEND_OUTPUT_GAIN : KSP_EP_INSERT_OUTPUT_GAIN;
  nki_add_init_ep(n, KSP_EP_EFFECT_TYPE, (double)ktype, group, slot, bus_arg);
  nki_add_init_ep(n, KSP_EP_EFFECT_BYPASS, bypass ? 1.0 : 0.0, group, slot, bus_arg);
  nki_add_init_ep(n, out_par, fx_gain_param(out_lvl), group, slot, bus_arg);
  nki_add_init_ep(n, KSP_EP_SEND_DRY_LEVEL, fx_gain_param(dry_lvl), group, slot, bus_arg);

  if (itype == 12) {                                    /* Send Levels */
    Rd cr = { child, clen, 0 }; uint32_t cnt = 0; int i;
    if (rd_u32(&cr, &cnt)) {
      int lim = cnt < 8 ? (int)cnt : 8;
      for (i = 0; i < lim; i++) {
        float v;
        if (!rd_f32(&cr, &v)) break;
        nki_add_init_ep(n, KSP_EP_SENDLEVEL0 + i, nki_clampd((double)v * 1000000.0, 0.0, 1000000.0),
                        group, slot, bus_arg);
      }
    }
  } else if (itype == 2) {                              /* Compressor */
    Rd cr = { child, clen, 0 }; int32_t mode = 0; float f[4]; uint32_t link = 0;
    if (rd_i32(&cr, &mode) && fx_rd_f(&cr, f, 4) && rd_u8(&cr, &link)) {
      nki_add_init_ep(n, KSP_EP_COMP_THRESHOLD, fx_unit(f[0]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_RATIO, fx_unit(f[1]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_ATTACK, fx_unit(f[2]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_RELEASE, fx_unit(f[3]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_TYPE, (double)mode, group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_LINK, link ? 1.0 : 0.0, group, slot, bus_arg);
    }
  } else if (itype == 3) {                              /* Limiter */
    Rd cr = { child, clen, 0 }; float f[2];
    if (fx_rd_f(&cr, f, 2)) {
      nki_add_init_ep(n, KSP_EP_LIM_IN_GAIN, fx_unit(f[0]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_LIM_RELEASE, fx_unit(f[1]), group, slot, bus_arg);
    }
  } else if (itype == 4) {                              /* Inverter */
    Rd cr = { child, clen, 0 }; uint32_t a = 0, c = 0;
    if (rd_u8(&cr, &a) && rd_u8(&cr, &c)) {
      nki_add_init_ep(n, KSP_EP_PHASE_INVERT, a ? 1.0 : 0.0, group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_LR_SWAP, c ? 1.0 : 0.0, group, slot, bus_arg);
    }
  } else if (itype == 8) {                              /* Filter */
    fx_parse_filter(n, child, clen, cver, group, slot, bus_arg);
  } else if (itype == 9) {                              /* Lo-Fi */
    Rd cr = { child, clen, 0 }; float a, d, nl, nc; uint32_t hold = 0;
    if (rd_f32(&cr, &a) && rd_f32(&cr, &d) && rd_u8(&cr, &hold) &&
        rd_f32(&cr, &nl) && rd_f32(&cr, &nc)) {
      nki_add_init_ep(n, KSP_EP_LOFI_BITS, fx_unit(a), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_FREQUENCY, fx_unit(d), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_AMP_NOISE, fx_unit(nl), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_AMP_NOISECOLOR, fx_unit(nc), group, slot, bus_arg);
    }
  } else if (itype == 10) {                             /* Stereo Spread */
    Rd cr = { child, clen, 0 }; float f[2]; uint32_t pseudo = 0;
    if (fx_rd_f(&cr, f, 2) && rd_u8(&cr, &pseudo))
      nki_add_init_ep(n, KSP_EP_STEREO, nki_clampd(500000.0 + (double)f[0] * 500000.0, 0.0, 1000000.0),
                      group, slot, bus_arg);
  } else if (itype == 11) {                             /* Distortion */
    Rd cr = { child, clen, 0 }; int32_t model = 0; float drv, dmp;
    if (rd_i32(&cr, &model) && rd_f32(&cr, &drv) && rd_f32(&cr, &dmp)) {
      nki_add_init_ep(n, KSP_EP_DRIVE, fx_unit(drv), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SHAPE, fx_unit(dmp), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SHAPE_TYPE, (double)model, group, slot, bus_arg);
    }
  } else if (itype == 71) {                             /* Gainer */
    Rd cr = { child, clen, 0 }; float g = 0.5f;
    if (rd_f32(&cr, &g))
      nki_add_init_ep(n, KSP_EP_GN_GAIN, fx_unit(g), group, slot, bus_arg);
  } else if (itype == 30) {                             /* Tape saturation */
    Rd cr = { child, clen, 0 }; float f[3]; uint32_t q = 0;
    if (fx_rd_f(&cr, f, 3) && rd_u8(&cr, &q)) {
      nki_add_init_ep(n, KSP_EP_TP_GAIN, fx_unit(f[0]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_TP_WARMTH, fx_unit(f[1]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_TP_HF, fx_unit(f[2]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_TP_QUALITY, q ? 1000000.0 : 0.0, group, slot, bus_arg);
    }
  } else if (itype == 32) {                             /* Transient Master */
    Rd cr = { child, clen, 0 }; float f[3]; int32_t mode = 0;
    if (fx_rd_f(&cr, f, 3) && rd_i32(&cr, &mode)) {
      nki_add_init_ep(n, KSP_EP_TR_ATTACK, fx_unit(f[0]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_TR_SUSTAIN, fx_unit(f[1]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_TR_INPUT, fx_unit(f[2]), group, slot, bus_arg);
    }
  } else if (itype == 34) {                             /* Solid G-EQ */
    Rd cr = { child, clen, 0 }; float f[12] = { 0 }; uint32_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
    if (fx_rd_f(&cr, f, 2) && rd_u8(&cr, &b0) && fx_rd_f(&cr, f + 2, 8) && rd_u8(&cr, &b1)) {
      if (cver >= 0x11) {
        if (!fx_rd_f(&cr, f + 10, 2) || !rd_u8(&cr, &b2) || !rd_u8(&cr, &b3)) b2 = b3 = 0;
      }
      nki_add_init_ep(n, KSP_EP_SEQ_LF_GAIN, fx_unit(f[0]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_LF_FREQ, fx_unit(f[1]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_LF_BELL, b0 ? 1.0 : 0.0, group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_LMF_GAIN, fx_unit(f[2]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_LMF_FREQ, fx_unit(f[3]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_LMF_Q, fx_unit(f[4]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_HMF_GAIN, fx_unit(f[5]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_HMF_FREQ, fx_unit(f[6]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_HMF_Q, fx_unit(f[7]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_HF_GAIN, fx_unit(f[8]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_HF_FREQ, fx_unit(f[9]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_SEQ_HF_BELL, b1 ? 1.0 : 0.0, group, slot, bus_arg);
    }
  } else if (itype == 35) {                             /* Solid Bus Compressor */
    Rd cr = { child, clen, 0 }; float f[7] = { 0 }; uint32_t b0 = 0, b1 = 0;
    if (fx_rd_f(&cr, f, 6) && rd_u8(&cr, &b0)) {
      if (cver >= 0x11) rd_u8(&cr, &b1);
      nki_add_init_ep(n, KSP_EP_COMP_THRESHOLD, fx_unit(f[0]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_MAKEUP, fx_unit(f[1]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_ATTACK, fx_unit(f[2]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_RELEASE, fx_unit(f[3]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_RATIO, fx_unit(f[4]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_MIX, fx_unit(f[5]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_COMP_LINK, b0 ? 1.0 : 0.0, group, slot, bus_arg);
      if (cver >= 0x12) { float mix; if (rd_f32(&cr, &mix)) (void)mix; }
    }
  } else if (itype == 59 || itype == 60 || itype == 61 || itype == 67) {
    Rd cr = { child, clen, 0 }; float f[8] = { 0 }; uint32_t b = 0;
    int count = itype == 59 ? (cver == 0x50 ? 5 : 7) :
                itype == 60 ? (cver == 0x50 ? 6 : 8) :
                itype == 61 ? (cver == 0x50 ? 4 : 6) : (cver == 0x50 ? 5 : 7);
    if (fx_rd_f(&cr, f, count)) {
      if (cver == 0x51 && count < 8) rd_u8(&cr, &b);
      if (itype == 59) {
        nki_add_init_ep(n, KSP_EP_PH_DEPTH, fx_unit(f[0]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_PH_FEEDBACK, fx_unit(f[1]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_PH_SPEED, fx_unit(f[2]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_PH_PHASE, fx_unit(f[3]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_PH_SPEED_UNIT, 0.0, group, slot, bus_arg);
      } else if (itype == 60) {
        nki_add_init_ep(n, KSP_EP_FL_DEPTH, fx_unit(f[0]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_FL_FEEDBACK, fx_unit(f[1]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_FL_SPEED, fx_unit(f[2]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_FL_PHASE, fx_unit(f[3]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_FL_COLOR, fx_unit(f[4]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_FL_SPEED_UNIT, 0.0, group, slot, bus_arg);
      } else if (itype == 61) {
        nki_add_init_ep(n, KSP_EP_CH_DEPTH, fx_unit(f[0]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_CH_SPEED, fx_unit(f[1]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_CH_PHASE, fx_unit(f[2]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_CH_SPEED_UNIT, 0.0, group, slot, bus_arg);
      } else {
        nki_add_init_ep(n, KSP_EP_DL_TIME, nki_clampd((double)f[0] * 1000.0, 0.0, 1000000.0), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_DL_TIME_UNIT, 0.0, group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_DL_FEEDBACK, fx_unit(f[1]), group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_DL_DAMPING, fx_unit(f[3]), group, slot, bus_arg);
      }
    }
  } else if (itype == 62) {                             /* legacy reverb */
    Rd cr = { child, clen, 0 }; float f[5] = { 0 };
    if (fx_rd_f(&cr, f, 5)) {
      nki_add_init_ep(n, KSP_EP_RV2_PREDELAY, nki_clampd((double)f[0] / 1000.0 / 0.25, 0.0, 1.0) * 1000000.0,
                      group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RV2_SIZE, fx_unit(f[1]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RV2_TIME, fx_unit(f[1]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RV_STEREO, fx_unit(f[2]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RV_COLOUR, fx_unit(f[3]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RV2_DAMPING, fx_unit(f[4]), group, slot, bus_arg);
    }
  } else if (itype == 66) {                             /* Replika Delay */
    Rd cr = { child, clen, 0 }; int32_t style = 0; float f[10]; uint32_t flags[4] = { 0 };
    int i;
    if (rd_i32(&cr, &style) && fx_rd_f(&cr, f, 10)) {
      nki_add_init_ep(n, KSP_EP_RDL_TYPE, (double)nki_clampi(style, 0, 4), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_TIME, nki_clampd((double)f[0] * 1000.0, 0.0, 1000000.0), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_TIME_UNIT, 0.0, group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_FEEDBACK, fx_unit(f[1]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_LOWCUT, fx_unit(f[2]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_HIGHCUT, fx_unit(f[3]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_SATURATION, fx_unit(f[4]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_TAPEAGE, fx_unit(f[5]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_FLUTTER, fx_unit(f[6]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_QUALITY, fx_unit(f[7]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_DEPTH, fx_unit(f[8]), group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_RDL_RATE, fx_unit(f[9]), group, slot, bus_arg);
      for (i = 0; i < 4; i++) rd_u8(&cr, &flags[i]);
      if (flags[2]) nki_add_init_ep(n, KSP_EP_RDL_PINGPONG, 1.0, group, slot, bus_arg);
    }
  } else if (itype == 70) {                             /* IRC */
    Rd cr = { child, clen, 0 }; float dec, pred, f[7], tmp; uint32_t block, flags[5], cnt, i;
    if (rd_f32(&cr, &dec) && rd_u32(&cr, &block) && rd_f32(&cr, &pred) && fx_rd_f(&cr, f, 7)) {
      double hp_er = nki_clampd(((double)f[1] - 20.0) / 1980.0, 0.0, 1.0);
      double lp_er = f[2] > 0 ? nki_clampd(log((double)f[2] / 500.0) / log(40.0), 0.0, 1.0) : 0.0;
      double hp_lr = nki_clampd(((double)f[4] - 20.0) / 1980.0, 0.0, 1.0);
      double lp_lr = f[5] > 0 ? nki_clampd(log((double)f[5] / 200.0) / log(100.0), 0.0, 1.0) : 0.0;
      double boundary = f[6] < 0 ? 0.5 : nki_clampd((double)f[6], 0.0, 1.0);
      nki_add_init_ep(n, KSP_EP_IRC_PREDELAY,
                      nki_clampd((double)pred / 1000.0 / 0.25, 0.0, 1.0) * 1000000.0,
                      group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_IRC_LEN_ER, nki_clampd((double)f[0], 0.0, 1.0) * 1000000.0,
                      group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_IRC_LP_ER, lp_er * 1000000.0, group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_IRC_HP_ER, hp_er * 1000000.0, group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_IRC_LEN_LR, nki_clampd((double)f[3], 0.0, 1.0) * 1000000.0,
                      group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_IRC_LP_LR, lp_lr * 1000000.0, group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_IRC_HP_LR, hp_lr * 1000000.0, group, slot, bus_arg);
      nki_add_init_ep(n, KSP_EP_IRC_ER_LR_BOUNDARY, boundary * 1000000.0, group, slot, bus_arg);
      if (rd_u8(&cr, &flags[0]) && rd_u8(&cr, &flags[1]) &&
          rd_u8(&cr, &flags[2]) && rd_u8(&cr, &flags[3]) && rd_u8(&cr, &flags[4])) {
        nki_add_init_ep(n, KSP_EP_IRC_REVERSE, flags[0] ? 1.0 : 0.0, group, slot, bus_arg);
        nki_add_init_ep(n, KSP_EP_IRC_AUTO_GAIN, flags[1] ? 1000000.0 : 0.0, group, slot, bus_arg);
      }
      for (i = 0; i < 2; i++) {
        if (!rd_u32(&cr, &cnt)) break;
        if (cnt > 8) cnt = 8;
        { uint32_t j; for (j = 0; j < cnt; j++) if (!rd_f32(&cr, &tmp)) break; }
      }
      {
        int32_t fir = -1;
        if (rd_i32(&cr, &fir) && fir >= 0 && fir < n->nir_paths)
          nki_add_init_ir(n, n->ir_paths[fir], group, slot, bus_arg);
      }
      (void)dec; (void)block;
    }
  }
}

static void nki_parse_parray(Nki *n, const uint8_t *p, size_t len, int rack, int bus, int group) {
  uint32_t ver, count, id, sz, i; size_t at = 0;
  if (len < 2) return;
  ver = le16p(p); at = 2;
  if (ver < 0x13) count = 8;
  else {
    if (len < 6) return;
    count = le32p(p + 2); at = 6;
    if (count > 64) return;
  }
  for (i = 0; i < count; i++) {
    uint8_t present;
    if (at >= len) break;
    present = p[at++];
    if (!present) continue;
    if (at + 6 > len) break;
    id = le16p(p + at); sz = le32p(p + at + 2); at += 6;
    if (sz > len - at) break;
    if (id == 0x25) nki_parse_par_fx(n, p + at, sz, rack, bus, group, (int)i);
    at += sz;
  }
}

static void k5_group_effects(Nki *n, int group, const uint8_t *d, size_t len) {
  size_t p = 4; int i;
  if (!d || len < 4 + 136 * 4) return;
  for (i = 0; i < 136; i++) {
    uint32_t cnt;
    size_t stored;
    if (p + 4 > len) return;
    cnt = le32p(d + p); p += 4;
    stored = cnt < 8 ? (size_t)cnt : 8;
    if (stored > len - p) return;
    p += stored;
  }
  if (p + 24 > len) return;
  p += 24;
  if (p >= len || d[p] != 0) return;
  nki_parse_parray(n, d + p + 1, len - p - 1, NKIFX_GROUP, -1, group);
}

static void k5_group(Nki *n, const KPChunk *c, const NkiGroup *inherit) {
  NkiGroup *g; Rd r; char nm[256]; float vol = 1, pan = 0, tune = 1; uint32_t u, x; int keytr = 1, rev = 0, rel = 0, mon = 0, muted = 0, solo = 0;
  int32_t rls = 0, vgi = -1, fxi = 0, iq = 0, midi = 0; int i;
  (void)inherit;
  r.p = c->pub.p; r.n = c->pub.n; r.at = 0; nm[0] = 0;
  if (!rd_utf16(&r, nm, sizeof nm)) return;
  if (r.at + 4 + 4 + 4 + 4 + 4 + 2 + 4 + 4 + 1 + 1 + 4 > r.n) return;
  rd_f32(&r, &vol); rd_f32(&r, &pan); rd_f32(&r, &tune);
  rd_u8(&r, &u); keytr = u != 0; rd_u8(&r, &u); rev = u != 0; rd_u8(&r, &u); rel = u != 0; rd_u8(&r, &u); mon = u != 0;
  rd_i32(&r, &rls); rd_u16(&r, &x); midi = (int16_t)x; rd_i32(&r, &vgi); rd_i32(&r, &fxi);
  rd_u8(&r, &u); muted = u != 0; rd_u8(&r, &u); solo = u != 0; rd_i32(&r, &iq);
  (void)mon; (void)rls; (void)midi; (void)fxi; (void)iq;
  g = nki_add_group(n); if (!g) return;
  if (c->priv.p && c->priv.n) k5_group_effects(n, (int)(g - n->g), c->priv.p, c->priv.n);
  nki_copy(g->name, sizeof g->name, nm);
  g->volume = isfinite(vol) ? vol : 1; g->pan = isfinite(pan) ? pan : 0;
  g->tune = isfinite(tune) && tune > 0 ? tune : 1;
  g->keytrack = keytr; g->reverse = rev; g->release_trigger = rel; g->muted = muted; g->soloed = solo;
  g->voice_group = vgi > 0 ? (int)vgi : 0;
  if (rev) n->ig_reverse = 1;
  for (i = 0; i < c->nch; i++) {
    const KPChunk *ch = &c->ch[i];
    if (ch->id == 0x3b) {
      int k; for (k = 0; k < ch->nch; k++) if (ch->ch[k].id == 0x0c + 1 || ch->ch[k].id == 0x00) k5_internal_mod(n, g, &ch->ch[k]);
    } else if (ch->id == 0x3c) {
      int k; for (k = 0; k < ch->nch; k++) if (ch->ch[k].id == 0x0c) k5_external_mod(n, g, &ch->ch[k]);
    } else if (ch->id == 0x38) k5_start_criteria(n, g, &ch->pub);
  }
}

/* A modern zone's 0x35 sample chunk holds a serializable sample record followed by its slice table:
   count (includes the end boundary), header value, then count entries of i32 position + f32 position
   (zones newer than 0x93) + u32 value.  Slices are the count-1 intervals between positions. */
static void k5_parse_zone_slices(Nki *n, NkiZone *z, const uint8_t *b, size_t len, int zone_ver) {
  Rd r; uint32_t u, count, i; int32_t orig, prev = 0; uint32_t prev_flags = 0; int have = 0; size_t eb;
  r.p = b; r.n = len; r.at = 0;
  if (!rd_u8(&r, &u) || u != 0) return;
  if (!rd_u16(&r, &u) || u != 0x10) return;
  if (!rd_u8(&r, &u)) return;                       /* sample flag */
  if (!rd_i32(&r, &orig)) return;                   /* original file table index */
  if (!rd_u32(&r, &count) || count < 1 || count > 100000) return;
  if (!rd_u32(&r, &u)) return;                      /* header value (usually the end position) */
  eb = zone_ver > 0x93 ? 12 : 8;
  if (count > (r.n - r.at) / eb) return;
  if (count < 2) { z->slice_off = -1; z->nslices = 0; return; }
  if (!nki_grow((void **)&n->slices, &n->capslices, n->nslices + (int)count - 1, sizeof *n->slices)) return;
  z->slice_off = n->nslices;
  for (i = 0; i < count; i++) {
    int32_t pos; float pf; uint32_t val;
    if (!rd_i32(&r, &pos)) goto fail;
    if (zone_ver > 0x93) { if (!rd_f32(&r, &pf) || !rd_u32(&r, &val)) goto fail; }
    else { if (!rd_u32(&r, &val)) goto fail; }
    if (have) {
      n->slices[n->nslices].start = prev;
      n->slices[n->nslices].end = pos;
      n->slices[n->nslices].flags = prev_flags;
      n->nslices++;
    }
    prev = pos; prev_flags = val; have = 1;
  }
  z->nslices = (int)count - 1;
  return;
fail:
  n->nslices = z->slice_off;
  z->slice_off = -1; z->nslices = 0;
}

static void k5_zone(Nki *n, const KPChunk *c) {
  Rd r; uint32_t ux; uint32_t sampleStart, sampleEnd, modRange, x, lowVel, highVel, lowKey, highKey, flv, fhv, flk, fhk, rootKey, numFrames = 0, filenm = 0xFFFFFFFFu, sampleRate = 0, sampleRes = 0, numChannels = 0, rootNote = 0;
  float zoneVol = 1, zonePan = 0, zoneTune = 1, tuning = 1;
  NkiZone *z; int group_idx = c->id, ver = c->version, zone_id = -1;
  if (c->priv.n >= 4) {
    uint32_t pid = le32p(c->priv.p + c->priv.n - 4);
    if (pid <= 0xFFFFFu) zone_id = (int)pid;
  }
  if (group_idx < 0 || group_idx >= (int)n->ng) return;
  if (c->has_version && ver > 0x9C) { n->ig_other_zone = 1; return; }
  r.p = c->pub.p; r.n = c->pub.n; r.at = 0;
  if (!rd_u32(&r, &sampleStart) || !rd_u32(&r, &sampleEnd) || !rd_u32(&r, &modRange) || !rd_u16(&r, &lowVel) || !rd_u16(&r, &highVel) ||
      !rd_u16(&r, &lowKey) || !rd_u16(&r, &highKey) || !rd_u16(&r, &flv) || !rd_u16(&r, &fhv) || !rd_u16(&r, &flk) || !rd_u16(&r, &fhk) ||
      !rd_u16(&r, &rootKey) || !rd_f32(&r, &zoneVol) || !rd_f32(&r, &zonePan) || !rd_f32(&r, &zoneTune)) return;
  if (ver >= 0x9A) { if (!rd_skip(&r, 6)) { n->ig_other_zone = 1; return; } }
  if (!rd_u32(&r, &filenm) || !rd_u32(&r, &sampleRes) || !rd_u32(&r, &sampleRate) || !rd_u8(&r, &numChannels) || !rd_u32(&r, &numFrames)) return;
  if (!rd_u32(&r, &x)) return;
  if (ver <= 0x93) { if (!rd_u32(&r, &x)) return; }
  if (!rd_u32(&r, &rootNote) || !rd_f32(&r, &tuning) || !rd_u8(&r, &ux) || !rd_skip(&r, 4)) return;
  if (filenm == 0xFFFFFFFFu || filenm >= (uint32_t)n->ns) return;
  z = nki_add_zone(n); if (!z) return;
  if (zone_id >= 0) z->id = zone_id;
  z->group = group_idx; z->sample = (int)filenm;
  z->lokey = (int)(lowKey > 127 ? 127 : lowKey); z->hikey = (int)(highKey > 127 ? 127 : highKey);
  z->lovel = (int)(lowVel > 127 ? 127 : lowVel); z->hivel = (int)(highVel > 127 ? 127 : highVel);
  z->root = (int)(rootKey <= 127 ? rootKey : (rootNote <= 127 ? rootNote : 60));
  z->volume = isfinite(zoneVol) ? zoneVol : 1; z->pan = isfinite(zonePan) ? zonePan : 0;
  z->tune = isfinite(zoneTune) && zoneTune > 0 ? zoneTune : 1;
  z->start = sampleStart <= 0x7FFFFFFF ? (int)sampleStart : 0;
  z->mod_range = modRange <= 0x7FFFFFFF ? (int)modRange : 0x7FFFFFFF;
  z->frames = numFrames;
  if (sampleEnd > 0 && sampleEnd < numFrames && numFrames <= 0x7FFFFFFF) z->end = (int)numFrames - (int)sampleEnd - 1;
  else z->end = -1;
  z->fade_lok = (int)flk; z->fade_hik = (int)fhk; z->fade_lov = (int)flv; z->fade_hiv = (int)fhv;
  { int ck; for (ck = 0; ck < c->nch; ck++) {
      const KPChunk *ch = &c->ch[ck];
      if (ch->id == 0x39 && ch->pub.n >= 2) {
        const uint8_t *b = ch->pub.p; size_t bn = ch->pub.n; uint16_t en = le16p(b); size_t p = 2;
        NkiLoop tmp[8]; int any = 0;
        memset(tmp, 0, sizeof tmp);
        int q;
        for (q = 0; q < 8; q++) if (en & (1u << q)) {
          int mode, more = 0, q2; uint32_t ls, ll, lc, xf; uint8_t alt; float lt;
          if (p + 2 + 25 > bn || le16p(b + p) != 0x60) break;
          mode = lei32p(b + p + 2); ls = le32p(b + p + 6); ll = le32p(b + p + 10); lc = le32p(b + p + 14);
          alt = b[p + 18]; lt = lef32p(b + p + 19); xf = le32p(b + p + 23);
          tmp[q].present = 1; tmp[q].mode = mode; tmp[q].start = (int)ls; tmp[q].length = (int)ll;
          tmp[q].count = (int)lc; tmp[q].alt = alt; tmp[q].tuning = lt; tmp[q].xfade = (int)xf;
          any = 1;
          if (alt) n->ig_altloop = 1; if (xf) n->ig_xfade = 1;
          if (mode == 3) z->loop_mode = 3;
          else if ((mode == 1 || mode == 2) && z->loop_mode == 0) {
            z->loop_mode = mode == 2 ? 2 : 1;
            if (ll > 0) { z->loop_start = (int)ls; z->loop_end = (int)(ls + ll - 1); }
            else z->loop_start = 0, z->loop_end = -1;
            z->loop_count = lc > 0 ? (int)lc : 0;
            z->alt_loop = alt;
          }
          p += 2 + 25;
          for (q2 = q + 1; q2 < 8; q2++) if (en & (1u << q2)) { more = 1; break; }
          if (more) p += 1;
        }
        if (any && nki_grow((void **)&n->loops, &n->caploops, n->nloops + 8, sizeof *n->loops)) {
          z->loop_off = n->nloops;
          memset(&n->loops[n->nloops], 0, 8 * sizeof *n->loops);
          memcpy(&n->loops[n->nloops], tmp, sizeof tmp);
          n->nloops += 8;
        }
      } else if (ch->id == 0x35) {
        k5_parse_zone_slices(n, z, ch->pub.p, ch->pub.n, ver);
      }
    }
  }
  if (z->end >= 0 && z->end < z->start) z->end = z->start - 1;
}

/* the KSP source's controller plumbing: set_controller(dest, constant) starting values, and
   set_controller(dest, %CC[source]) routes (a moved CC sets another one too) */
static void k5_scan_controllers(Nki *n, const uint8_t *b, size_t len) {
  static const char pat[] = "set_controller(";
  size_t L = sizeof pat - 1, i;
  for (i = 0; i + L < len; i++) {
    size_t j; int dest = 0, src = 0, val = 0, any;
    if ((b[i] != 's' && b[i] != 'S') || _strnicmp((const char *)b + i, pat, L)) continue;
    j = i + L;
    while (j < len && (b[j] == ' ' || b[j] == '\t')) j++;
    any = 0; while (j < len && b[j] >= '0' && b[j] <= '9') { if (dest < 1000) dest = dest * 10 + (b[j] - '0'); j++; any = 1; }
    if (!any) continue;
    while (j < len && (b[j] == ' ' || b[j] == '\t')) j++;
    if (j >= len || b[j] != ',') continue;
    j++;
    while (j < len && (b[j] == ' ' || b[j] == '\t')) j++;
    if (j < len && b[j] == '%') {
      size_t k = j + 1;
      if (k + 3 >= len || (b[k] != 'C' && b[k] != 'c') || (b[k + 1] != 'C' && b[k + 1] != 'c') || b[k + 2] != '[') continue;
      k += 3; any = 0;
      while (k < len && b[k] >= '0' && b[k] <= '9') { if (src < 1000) src = src * 10 + (b[k] - '0'); k++; any = 1; }
      while (k < len && (b[k] == ' ' || b[k] == '\t')) k++;
      if (any && k < len && b[k] == ']' && dest >= 0 && dest < 128 && src >= 1 && src < 128)
        n->cc_route[src] = (uint8_t)(dest + 1);
    } else {
      any = 0; while (j < len && b[j] >= '0' && b[j] <= '9') { if (val < 1000000) val = val * 10 + (b[j] - '0'); j++; any = 1; }
      if (any && dest >= 0 && dest < 128 && val >= 0 && val <= 127) n->cc_init[dest] = (int16_t)val;
    }
  }
}

static int nki_script_rec_ok(const uint8_t *x, uint32_t L) {
  uint32_t i;
  if (L < 3) return 0;
  if (x[0] != '$' && x[0] != '%' && x[0] != '~' && x[0] != '?' && x[0] != '!' && x[0] != '@') return 0;
  if (!isalnum((unsigned char)x[1]) && x[1] != '_') return 0;
  for (i = 0; i < L; i++) {
    uint8_t ch = x[i];
    if (ch == 0 || ch == 127 || (ch < 32 && ch != '\t' && ch != '\r' && ch != '\n')) return 0;
  }
  return 1;
}

/* A compiled PAR_SCRIPT's saved variable block follows its source: seven flag bytes, two
   length-prefixed strings, a record count, then length-prefixed ASCII records. */
static void k5_scan_script_records(Nki *n, const uint8_t *b, size_t len, int slot) {
  size_t q = 0;
  uint32_t nr, r; int k;
  if (!n || !b || len < 7 + 8 || slot < 0) return;
  q += 7;
  for (k = 0; k < 2; k++) {
    uint32_t sl;
    if (q + 4 > len) return;
    sl = le32p(b + q); q += 4;
    if (sl == 0xFFFFFFFFu) continue;
    if ((size_t)sl > len - q) return;
    q += (size_t)sl;
  }
  if (q + 4 > len) return;
  nr = le32p(b + q); q += 4;
  if (nr > 100000u) return;
  for (r = 0; r < nr; r++) {
    uint32_t rl;
    if (q + 4 > len) return;
    rl = le32p(b + q); q += 4;
    if ((size_t)rl > len - q) return;
    if (nki_script_rec_ok(b + q, rl)) nki_add_script_rec(n, (const char *)(b + q), rl, slot);
    q += (size_t)rl;
  }
}

/* The compiled KSP source texts live in PAR_SCRIPT chunks. Each starts with a 7-byte marker and then its u32
   length, with the source text ("{ Compiled on ... }\n...") right after; scan for that text so a script's exact
   source is kept for the KSP runtime. */
static void k5_scan_scripts(Nki *n, const uint8_t *b, size_t len) {
  static const char mark[] = "{ Compiled on ";
  size_t L = sizeof mark - 1, i;
  for (i = 7 + 4; i + L <= len; i++) {
    uint32_t tl;
    if (b[i] != '{' || memcmp(b + i, mark, L)) continue;
    tl = le32p(b + i - 4);
    if (tl < 16 || (size_t)tl > 16u << 20 || i + tl > len) continue;
    if (nki_grow((void **)&n->scripts, &n->capscripts, n->nscripts + 1, sizeof *n->scripts)) {
      char *s = malloc((size_t)tl + 1);
      if (s) {
        memcpy(s, b + i, tl); s[tl] = 0;
        n->scripts[n->nscripts++] = s;
        k5_scan_script_records(n, b + i + tl, len - i - tl, n->nscripts - 1);
      }
    }
    n->has_compiled_scripts = n->nscripts > 0;
    i += tl - 1;
  }
}

/* PAR_SCRIPT chunk: 60 00, u32 source length, the KSP source, then optional saved persistent variable records */
static int nki_script_text_ok(const char *s, uint32_t n) {
  uint32_t i;
  int on = 0;
  for (i = 0; i < n && i < 64; i++) {
    if (s[i] == '\n' || s[i] == '\r' || s[i] == ' ' || s[i] == '\t') continue;
    if ((s[i] == 'o' || s[i] == 'O') && i + 2 < n && (s[i + 1] == 'n' || s[i + 1] == 'N')) on = 1;
    break;
  }
  if (!on) {
    /* compiled scripts start with "{ Compiled on ... }" */
    if (n < 16 || s[0] != '{') return 0;
  }
  for (i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == 0 || (c < 0x20 && c != '\n' && c != '\r' && c != '\t')) return 0;
  }
  return 1;
}
static void nki_add_script_rec(Nki *n, const char *s, uint32_t len, int script) {
  char *cp;
  if (n->nscript_recs >= n->capscript_recs) {
    int nc = n->capscript_recs ? n->capscript_recs * 2 : 16;
    NkiRec *na = realloc(n->script_recs, (size_t)nc * sizeof *na);
    if (!na) return;
    n->script_recs = na; n->capscript_recs = nc;
  }
  cp = malloc((size_t)len + 1);
  if (!cp) return;
  memcpy(cp, s, len); cp[len] = 0;
  n->script_recs[n->nscript_recs].text = cp;
  n->script_recs[n->nscript_recs].len = (int)len;
  n->script_recs[n->nscript_recs].script = script;
  n->nscript_recs++;
}
static void k5_script_pub(Nki *n, const KPChunk *c) {
  const uint8_t *p = c->pub.p; size_t len = c->pub.n, off;
  uint32_t tl; int slot;
  if (n->has_compiled_scripts || !p || len < 8) return;
  if (p[0] != 0x60 || p[1] != 0x00) return;
  tl = le32p(p + 2);
  if (tl < 16 || (size_t)tl > len - 6) return;
  {
    uint32_t slen = tl;
    while (slen > 0 && p[6 + slen - 1] == 0) slen--;
    if (!nki_script_text_ok((const char *)p + 6, slen)) return;
    if (nki_grow((void **)&n->scripts, &n->capscripts, n->nscripts + 1, sizeof *n->scripts)) {
      char *s = malloc((size_t)slen + 1);
      if (s) {
        memcpy(s, p + 6, slen); s[slen] = 0;
        n->scripts[n->nscripts++] = s;
      } else return;
    } else return;
  }
  slot = n->nscripts - 1;
  /* length-prefixed persistent variable records saved after the source (e.g. "$att 482164") */
  off = 6 + (size_t)tl;
  while (off + 4 <= len) {
    uint32_t L = le32p(p + off);
    if (L >= 3 && L <= (1u << 20) && (size_t)L <= len - off - 4) {
      const uint8_t *x = p + off + 4;
      if (nki_script_rec_ok(x, L)) {
        nki_add_script_rec(n, (const char *)x, L, slot);
        off += 4 + (size_t)L;
        continue;
      }
    }
    off++;
  }
}

/* find the first chunk with the given id in a parsed preset, descending through wrapper chunks such as
   BANK (0x03), SLOT_LIST (0x37), PROGRAM_CONTAINER (0x29) and PROGRAM_LIST (0x36), but not into a program's
   own groups and zones */
static const KPChunk *k5_find_chunk(const KPChunk *c, int id, int id2) {
  int i;
  if (c->id == id || (id2 >= 0 && c->id == id2)) return c;
  if (c->id == 0x28) return NULL;
  for (i = 0; i < c->nch; i++) {
    const KPChunk *r = k5_find_chunk(&c->ch[i], id, id2);
    if (r) return r;
  }
  return NULL;
}

/* Modern K5 program private block: after the fixed properties (offset 69) comes a count, a repeated count,
   a flag byte, and one 25-byte record plus a length-prefixed name per parameter mapping. Records with kind 1
   and a pts_script_<widget>_<slot>_<index> name map a MIDI-learned CC (record byte 7) to a script UI widget. */
static int nki_ui_kind_from_name(const char *s, size_t n) {
  if (n == 6 && !_strnicmp(s, "switch", 6)) return KSP_UI_SWITCH;
  if (n == 6 && !_strnicmp(s, "slider", 6)) return KSP_UI_SLIDER;
  if (n == 4 && !_strnicmp(s, "knob", 4)) return KSP_UI_KNOB;
  if (n == 4 && !_strnicmp(s, "menu", 4)) return KSP_UI_MENU;
  if (n == 5 && !_strnicmp(s, "table", 5)) return KSP_UI_TABLE;
  if (n == 2 && !_strnicmp(s, "xy", 2)) return KSP_UI_XY;
  if (n == 10 && !_strnicmp(s, "value_edit", 10)) return KSP_UI_SLIDER;
  return KSP_UI_NONE;
}
static void nki_parse_ui_cc(Nki *n, const uint8_t *p, size_t len) {
  uint32_t cnt, i;
  size_t off = 78;
  if (!n || !p || len < 78) return;
  cnt = le32p(p + 69);
  if (le32p(p + 73) != cnt || p[77] != 0 || cnt > 8192) return;
  for (i = 0; i < cnt; i++) {
    const uint8_t *rec;
    uint32_t nl;
    char name[96];
    if (off + 29 > len) break;
    rec = p + off;
    nl = le32p(p + off + 25);
    if (nl < 12 || nl >= sizeof name || off + 29 + nl >= len) break;
    memcpy(name, p + off + 29, nl); name[nl] = 0;
    if (rec[0] == 0x71 && rec[2] == 1 && rec[7] < 128 && !strncmp(name, "pts_script_", 11)) {
      char *kind_s = name + 11, *u2 = strrchr(kind_s, '_'), *u1 = NULL;
      if (u2 && u2 != kind_s) {
        char *q = u2;
        while (q > kind_s && q[-1] != '_') q--;
        if (q > kind_s + 1) u1 = q - 1;
        if (u1) {
          int kind = nki_ui_kind_from_name(kind_s, (size_t)(u1 - kind_s));
          const char *ps = u1 + 1, *pi = u2 + 1;
          char *ep1, *ep2;
          long slot = strtol(ps, &ep1, 10), index = strtol(pi, &ep2, 10);
          if (kind != KSP_UI_NONE && ep1 == u2 && ep2 && *ep2 == 0 &&
              slot >= 0 && slot < KSP_MAX_SCRIPT_SLOTS && index >= 0 && index < 4096 &&
              nki_grow((void **)&n->ui_cc, &n->capui_cc, n->nui_cc + 1, sizeof *n->ui_cc)) {
            KspUiCc *e = &n->ui_cc[n->nui_cc++];
            e->slot = (int)slot; e->kind = kind; e->index = (int)index; e->cc = (int)rec[7];
          }
        }
      }
    }
    off += 29 + nl + 1;
  }
}

static int k5_program_parse(Nki *n, const KPChunk *prog, char *why, int wcap) {
  int k, j;
  {
    Rd r; char nm[256]; double all; uint32_t x32, dks; int8_t trans; float iv, ip, it;
    r.p = prog->pub.p; r.n = prog->pub.n; r.at = 0; nm[0] = 0;
    if (!rd_utf16(&r, nm, sizeof nm) || !rd_f64(&r, &all) || !rd_u8(&r, &x32)) { snprintf(why, (size_t)wcap, "its program is damaged"); return 0; }
    trans = (int8_t)x32;
    if (!rd_f32(&r, &iv) || !rd_f32(&r, &ip) || !rd_f32(&r, &it)) { snprintf(why, (size_t)wcap, "its program is damaged"); return 0; }
    nki_copy(n->name, sizeof n->name, nm[0] ? nm : n->fallback_name);
    n->prog_volume = isfinite(iv) && iv > 0 ? iv : 1;
    n->prog_pan = isfinite(ip) ? ip : 0;
    n->prog_tune = isfinite(it) && it > 0 ? it : 1;
    n->transpose = (float)trans;
    /* clip low/high velocity, low/high key; default key-switch; five u32 values; group solo */
    {
      uint32_t solo = 0;
      if (rd_skip(&r, 4) && rd_u16(&r, &dks) && rd_skip(&r, 16) && rd_u8(&r, &solo)) {
        n->group_solo = solo != 0;
        if (dks <= 127) { n->sw_default = (int)dks; n->has_sw_default = 1; }
      }
    }
    (void)all;
  }
  nki_parse_ui_cc(n, prog->priv.p, prog->priv.n);
  {
    int fx_idx = 0, bus_idx = 0;
    for (k = 0; k < prog->nch; k++) {
      const KPChunk *ch = &prog->ch[k];
      if (ch->id == 0x33) {
        for (j = 0; j < ch->nch; j++) k5_group(n, &ch->ch[j], NULL);
      } else if (ch->id == 0x34) {
        for (j = 0; j < ch->nch; j++) k5_zone(n, &ch->ch[j]);
      } else if (ch->id == 0x06) {
        k5_script_pub(n, ch);
      } else if (ch->id == 0x3a && !ch->has_version) {
        int rack = fx_idx == 0 ? NKIFX_INSERT : fx_idx == 1 ? NKIFX_SEND : NKIFX_MAIN;
        if (fx_idx < 3) nki_parse_parray(n, ch->pub.p, ch->pub.n, rack, 0, -1);
        fx_idx++;
      } else if (ch->id == 0x45 && bus_idx < 16) {
        nki_parse_insert_bus_pub(n, bus_idx, ch->pub.p, ch->pub.n);
        for (j = 0; j < ch->nch; j++) {
          const KPChunk *bc = &ch->ch[j];
          if (bc->id == 0x3a && !bc->has_version)
            nki_parse_parray(n, bc->pub.p, bc->pub.n, NKIFX_BUS, bus_idx, -1);
        }
        bus_idx++;
      }
    }
  }
  return 1;
}

static int k5_collect_programs(const KPChunk *c, const KPChunk ***arr, int *n, int *cap) {
  int i;
  if (c->id == 0x28) {
    if (!nki_grow((void **)arr, cap, *n + 1, sizeof **arr)) return 0;
    (*arr)[(*n)++] = c;
    return 1;
  }
  if (c->id != 0x03 && c->id != 0x37 && c->id != 0x29 && c->id != 0x36) return 1;
  for (i = 0; i < c->nch; i++) if (!k5_collect_programs(&c->ch[i], arr, n, cap)) return 0;
  return 1;
}

static int k5_add_multi_part(Nki *parent, const KPChunk *fl, const KPChunk *prog, char *why, int wcap) {
  Nki *sub = calloc(1, sizeof *sub), *na; int j;
  if (!sub) { snprintf(why, (size_t)wcap, "out of memory"); return 0; }
  sub->clip_lok = sub->clip_hik = sub->clip_lov = sub->clip_hiv = -1;
  for (j = 0; j < 128; j++) sub->cc_init[j] = -1;
  sub->prog_volume = 1; sub->prog_tune = 1;
  sub->cancel = parent->cancel; sub->carg = parent->carg;
  wcsncpy(sub->dir, parent->dir, NKI_WP - 1); sub->dir[NKI_WP - 1] = 0;
  memcpy(sub->fallback_name, parent->fallback_name, sizeof sub->fallback_name);
  nki_copy(sub->name, sizeof sub->name, parent->name);
  if (fl && !k5_filelist(sub, fl)) { snprintf(why, (size_t)wcap, "its sample list is damaged"); nki_free(sub); free(sub); return 0; }
  if (prog->raw && prog->rawlen) {
    k5_scan_scripts(sub, prog->raw, prog->rawlen);
    k5_scan_controllers(sub, prog->raw, prog->rawlen);
  }
  if (!k5_program_parse(sub, prog, why, wcap)) { nki_free(sub); free(sub); return 0; }
  if (!sub->nz) { snprintf(why, (size_t)wcap, "it has no zones"); nki_free(sub); free(sub); return 0; }
  na = realloc(parent->parts, (size_t)(parent->nparts + 1) * sizeof *na);
  if (!na) { snprintf(why, (size_t)wcap, "out of memory"); nki_free(sub); free(sub); return 0; }
  parent->parts = na;
  parent->parts[parent->nparts++] = *sub;
  free(sub);
  return 1;
}

static int parse_k5(Nki *n, const uint8_t *file, size_t filelen, char *why, int wcap) {
  K5Ctx x; Cur fc; Bl top; KPChunk *topch = NULL; const KPChunk **progs = NULL, *fl = NULL;
  int ntop = 0, captop = 0, nprogs = 0, capprogs = 0, i, ok = 0, level;
  memset(&x, 0, sizeof x);
  x.dir = n->dir;
  fc.d = file; fc.n = filelen; fc.at = 0;
  if (!blk64(&fc, &top) || top.n < 32) { snprintf(why, (size_t)wcap, "its container is damaged"); return 0; }
  x.recording_sub = 1;
  if (!k5_hsin_item(top.p, top.n, &x, 0)) { snprintf(why, (size_t)wcap, "its container is damaged"); return 0; }
  if (!x.has_sub) { snprintf(why, (size_t)wcap, "it has no preset data"); return 0; }
  for (level = 0; level < 4; level++) {
    if (!k5_unpack_subtree(&x, why, wcap)) goto done;
    if (x.has_preset) break;
    if (!x.has_sub) { snprintf(why, (size_t)wcap, "it has no preset data"); goto done; }
  }
  if (!x.has_preset) { snprintf(why, (size_t)wcap, "it has no preset data"); goto done; }
  {
    const uint8_t *b = x.preset.p; size_t len = x.preset.n, pos = 0;
    while (pos < len) {
      KPChunk c;
      memset(&c, 0, sizeof c);
      if (!kp_read_top_one(b, &pos, len, &c, 0)) { kp_free(&c); snprintf(why, (size_t)wcap, "its preset data is damaged"); goto done; }
      if (!nki_grow((void **)&topch, &captop, ntop + 1, sizeof *topch)) { kp_free(&c); snprintf(why, (size_t)wcap, "out of memory"); goto done; }
      topch[ntop++] = c;
    }
  }
  for (i = 0; i < ntop && !fl; i++) fl = k5_find_chunk(&topch[i], 0x4b, 0x3d);
  for (i = 0; i < ntop; i++) if (!k5_collect_programs(&topch[i], &progs, &nprogs, &capprogs)) {
    snprintf(why, (size_t)wcap, "out of memory"); goto done;
  }
  if (nprogs > 1) {
    for (i = 0; i < nprogs; i++)
      if (!k5_add_multi_part(n, fl, progs[i], why, wcap)) goto done;
    ok = 1;
    goto done;
  }
  k5_scan_scripts(n, x.preset.p, x.preset.n);
  k5_scan_controllers(n, x.preset.p, x.preset.n);
  if (fl && !k5_filelist(n, fl)) { snprintf(why, (size_t)wcap, "its sample list is damaged"); goto done; }
  if (nprogs != 1) { snprintf(why, (size_t)wcap, "it has no program"); goto done; }
  if (!k5_program_parse(n, progs[0], why, wcap)) goto done;
  if (!n->nz) { snprintf(why, (size_t)wcap, "it has no zones"); goto done; }
  ok = 1;
done:
  free(progs);
  for (i = 0; i < ntop; i++) kp_free(&topch[i]);
  free(topch);
  free(x.heap);
  return ok;
}

/* ==================== NI FC MTD single-file containers ==================== */

typedef struct {
  char *name;
  uint32_t id, rev;
  size_t off, size;
} FcAsset;

typedef struct { FcAsset *v; int n, cap; } FcAssets;

static void fc_assets_free(FcAssets *a) {
  int i;
  for (i = 0; i < a->n; i++) free(a->v[i].name);
  free(a->v); memset(a, 0, sizeof *a);
}

static int fc_is_mtd(const uint8_t *d, size_t n) {
  return n >= 16 && !memcmp(d, "/\\ NI FC MTD  /\\", 16);
}

static int fc_add_asset(FcAssets *a, const char *name, uint32_t id, uint32_t rev, size_t off, size_t size) {
  FcAsset *e;
  if (!nki_grow((void **)&a->v, &a->cap, a->n + 1, sizeof *a->v)) return 0;
  e = &a->v[a->n];
  memset(e, 0, sizeof *e);
  e->name = nki_dup(name);
  if (!e->name) return 0;
  e->id = id; e->rev = rev; e->off = off; e->size = size;
  a->n++;
  return 1;
}

/* FC MTD header blocks, then one or more FC TOC tables; every TOC holds a content region of named entries */
static int fc_parse_assets(const uint8_t *d, size_t len, FcAssets *out) {
  static const char mtd_magic[] = "/\\ NI FC MTD  /\\";
  static const char toc_magic[] = "/\\ NI FC TOC  /\\";
  size_t off = 0;
  if (!fc_is_mtd(d, len) || len < 0x100) return 0;
  while (off <= len && len - off >= 0x100 && !memcmp(d + off, mtd_magic, 16)) {
    uint32_t skip = le32p(d + off + 0x94);
    if (skip > len - off - 0x100) return 0;
    off += 0x100 + (size_t)skip;
  }
  if (off == 0) return 0;
  while (off < len) {
    uint32_t ver, ec, flags;
    uint64_t total;
    size_t rs, index_size, records, content, nextoff;
    uint32_t i;
    if (len - off < 0x28 || memcmp(d + off + 0x20, toc_magic, 16)) goto bad;
    if (le32p(d + off + 4) != 0 || le64u(d + off + 8) != 0xf0f0f0f0f0f0f0f0ULL) goto bad;
    ver = le32p(d + off); rs = ver == 1 ? 0x280 : 0xa0;
    ec = le32p(d + off + 0x10); flags = le32p(d + off + 0x14); total = le64u(d + off + 0x18);
    if (ec > 100000) goto bad;
    index_size = (flags & 1) ? (size_t)ec * 8 : 0;
    if ((uint64_t)(ec + 2) * rs > len - off) goto bad;
    if (index_size > len - off - (size_t)((uint64_t)(ec + 2) * rs)) goto bad;
    records = off + rs + index_size;
    content = off + index_size + (size_t)((uint64_t)(ec + 2) * rs);
    if (total > len - content) goto bad;
    if (content + (size_t)total < content) goto bad;
    for (i = 0; i < ec; i++) {
      size_t rec = records + (size_t)i * rs;
      uint64_t rel, nxt;
      char name[1024];
      uint32_t chars = 0, nm;
      if (rec + rs > len) goto bad;
      rel = le64u(d + rec);
      nxt = le64u(d + rec + rs);
      if (nxt < rel || nxt > total) goto bad;
      while (chars < (rs - 0x20) / 2 && le16p(d + rec + 0x20 + chars * 2)) chars++;
      k4_utf16_to_utf8(d + rec + 0x20, chars, name, sizeof name);
      nm = le32p(d + rec + 8);
      if (!fc_add_asset(out, name, nm, le32p(d + rec + 0x0c), content + (size_t)rel, (size_t)(nxt - rel))) goto bad;
    }
    nextoff = content + (size_t)total;
    if (nextoff <= off) goto bad;
    off = nextoff;
  }
  return out->n > 0;
bad:
  fc_assets_free(out);
  return 0;
}

static int fc_match_entry(const FcAssets *a, const char *rel) {
  const char *base = nki_base(rel); int i;
  for (i = 0; i < a->n; i++) if (k4_same_path(a->v[i].name, rel)) return i;
  for (i = 0; i < a->n; i++) if (!_stricmp(nki_base(a->v[i].name), base)) return i;
  return -1;
}

static int fc_write_asset(const wchar_t *full, size_t flen, const FcAssets *a, int idx, const uint8_t *d,
                          char **out) {
  SmpSettings st; wchar_t *cw = NULL, dir[NKI_WP], fp[NKI_WP], *wext = NULL; char *fu = NULL;
  unsigned __int64 h; const FcAsset *e = &a->v[idx]; char ext[16] = ".wav";
  const char *base = nki_base(e->name), *dot = strrchr(base, '.');
  if (dot && dot[1] && strlen(dot) <= 12) {
    size_t k, ok = 1;
    for (k = 1; dot[k]; k++) if (!isalnum((unsigned char)dot[k])) ok = 0;
    if (ok) { strncpy(ext, dot, sizeof ext - 1); ext[sizeof ext - 1] = 0; }
  }
  smp_settings_get(&st);
  cw = nki_widen(st.cache_dir[0] ? st.cache_dir : ".");
  fu = nki_narrow(full);
  wext = nki_widen(ext);
  if (!cw || !fu || !wext) { free(cw); free(fu); free(wext); return 0; }
  {
    size_t cl = wcslen(cw);
    if (cl && cw[cl - 1] != L'\\' && cw[cl - 1] != L'/') { cw[cl] = L'\\'; cw[cl + 1] = 0; }
  }
  k4_hash_path(fu, flen, &h);
  free(fu);
  if (swprintf(dir, NKI_WP, L"%lski_embedded\\%016I64x", cw, h) < 0) { free(cw); free(wext); return 0; }
  free(cw);
  if (!nki_mkdirs(dir)) { free(wext); return 0; }
  if (swprintf(fp, NKI_WP, L"%ls\\fc_%04d%ls", dir, idx, wext) < 0) { free(wext); return 0; }
  free(wext);
  if (!nki_write_wav(fp, d + e->off, e->size)) return 0;
  *out = nki_narrow(fp);
  return *out != NULL;
}

static int fc_resolve_samples(Nki *n, const uint8_t *d, size_t len, const wchar_t *full, const FcAssets *a,
                              char *why, int wcap) {
  char **paths; int i, j, missing = 0;
  for (i = 0; i < n->ns; i++) if (!n->s[i].path && n->s[i].rel) missing++;
  if (!missing || !a->n) return 1;
  paths = calloc((size_t)a->n, sizeof *paths);
  if (!paths) { snprintf(why, (size_t)wcap, "out of memory"); return 0; }
  for (i = 0; i < n->ns; i++) {
    NkiSample *s = &n->s[i];
    int ei;
    if (s->path || !s->rel) continue;
    for (j = 0; j < i; j++) {
      if (n->s[j].rel && n->s[j].path && !strcmp(n->s[j].rel, s->rel)) {
        s->path = nki_dup(n->s[j].path);
        break;
      }
    }
    if (j < i) {
      if (!s->path) {
        for (j = 0; j < a->n; j++) free(paths[j]);
        free(paths);
        snprintf(why, (size_t)wcap, "out of memory");
        return 0;
      }
      continue;
    }
    ei = fc_match_entry(a, s->rel);
    if (ei < 0) continue;
    if (!paths[ei]) {
      if (!fc_write_asset(full, len, a, ei, d, &paths[ei])) {
        for (j = 0; j < a->n; j++) free(paths[j]);
        free(paths);
        snprintf(why, (size_t)wcap, "its embedded samples can't be extracted");
        return 0;
      }
    }
    s->path = nki_dup(paths[ei]);
    if (!s->path) {
      for (j = 0; j < a->n; j++) free(paths[j]);
      free(paths);
      snprintf(why, (size_t)wcap, "out of memory");
      return 0;
    }
  }
  for (j = 0; j < a->n; j++) free(paths[j]);
  free(paths);
  return 1;
}

static int fc_parse_inner(Nki *n, const uint8_t *p, size_t plen, const wchar_t *full, char *why, int wcap) {
  char *xml; size_t xml_len = 0;
  if (plen >= 16 && !memcmp(p + 12, "hsin", 4)) return parse_k5(n, p, plen, why, wcap);
  if (k4_is_compact(p, plen)) return parse_k4_compact(n, p, plen, full, why, wcap);
  xml = k2_inflate(p, plen, &xml_len);
  if (xml) {
    int ok;
    if (!parse_k2(n, xml, xml_len, why, wcap)) { free(xml); return 0; }
    ok = k2_embedded_samples(n, p, plen, full, why, wcap);
    free(xml);
    return ok;
  }
  {
    size_t scan = plen < 4096 ? plen : 4096, i; int xmlhead = 0;
    for (i = 0; i + 4 <= scan; i++) if (!memcmp(p + i, "<K2_", 4)) { xmlhead = 1; break; }
    if (xmlhead && parse_k2(n, (const char *)p, plen, why, wcap)) return 1;
  }
  snprintf(why, (size_t)wcap, "its embedded instrument has no readable Kontakt data");
  return 0;
}

static int parse_fc_mtd(Nki *n, const uint8_t *d, size_t len, const wchar_t *full, char *why, int wcap) {
  FcAssets a; int i, best = -1, ok = 0;
  memset(&a, 0, sizeof a);
  if (!fc_is_mtd(d, len) || len < 0x100) {
    snprintf(why, (size_t)wcap, "its container is damaged");
    return 0;
  }
  if (!fc_parse_assets(d, len, &a)) {
    snprintf(why, (size_t)wcap, "its FC TOC is damaged");
    goto done;
  }
  for (i = 0; i < a.n; i++) {
    const char *base = nki_base(a.v[i].name);
    size_t bl = strlen(base);
    if (bl < 4 || _stricmp(base + bl - 4, ".nki")) continue;
    if (best < 0 || a.v[i].rev > a.v[best].rev ||
        (a.v[i].rev == a.v[best].rev && !_stricmp(base, "patch.nki"))) best = i;
  }
  if (best < 0) {
    snprintf(why, (size_t)wcap, "its container has no instrument");
    goto done;
  }
  if (!fc_parse_inner(n, d + a.v[best].off, a.v[best].size, full, why, wcap)) goto done;
  if (!fc_resolve_samples(n, d, len, full, &a, why, wcap)) goto done;
  ok = 1;
done:
  fc_assets_free(&a);
  return ok;
}

/* ==================== snapshots (.nksn): reading and playing them ==================== */

/* A region of a snapshot preset: the base zone's ranges and settings, narrowed by its slot's key range, velocity
   range (through the snapshot's velocity map) and round robin, plus the slot's keyswitch, volume, pan and tuning. */
static int snap_emit_region(SfzBuild *b, Nki *n, const NkiSnap *s, int gi, const NkiZone *z,
                            const NkiSnapSlot *sl, const int *vmap, int trig, int seq_len, int seq_pos,
                            int seq_random, int sw_lo, int sw_hi, int sw_ks, int sw_def, double lorand,
                            double hirand) {
  const NkiGroup *g; const NkiSample *smp;
  double ratio, semis, voldb, pan, gvol, gpan;
  int lok, hik, lov, hiv, root, total_cents, semi, cents, mode;
  if (gi < 0 || gi >= n->ng || z->sample < 0 || z->sample >= n->ns) return 0;
  g = &n->g[gi]; smp = &n->s[z->sample];
  lok = nki_clampi(z->lokey, 0, 127); hik = nki_clampi(z->hikey, 0, 127);
  lov = nki_clampi(z->lovel, 0, 127); hiv = nki_clampi(z->hivel, 0, 127);
  if (n->clip_lok >= 0 && n->clip_lok > lok) lok = n->clip_lok;
  if (n->clip_hik >= 0 && n->clip_hik < hik) hik = n->clip_hik;
  if (n->clip_lov >= 0 && n->clip_lov > lov) lov = n->clip_lov;
  if (n->clip_hiv >= 0 && n->clip_hiv < hiv) hiv = n->clip_hiv;
  if (lok > hik) hik = lok;
  if (lov > hiv) hiv = lov;
  if (sl) {
    int klo = nki_clampi(sl->min_kr, 0, 127), khi = nki_clampi(sl->max_kr, 0, 127);
    int vlo = nki_clampi(sl->vmin, 1, 127), vhi = nki_clampi(sl->vmax, 1, 127);
    if (klo > lok) lok = klo;
    if (khi < hik) hik = khi;
    if (vlo > lov) lov = vlo;
    if (vhi < hiv) hiv = vhi;
    if (lok > hik || lov > hiv) return 0;
    if (vmap) {
      int v, ilo = -1, ihi = -1;
      for (v = 1; v <= 127; v++) if (vmap[v] >= lov && vmap[v] <= hiv) { if (ilo < 0) ilo = v; ihi = v; }
      if (ilo < 0) return 0;
      lov = ilo; hiv = ihi;
    }
  }
  gvol = g->volume; gpan = g->pan;
  if (s && gi < s->ngcfg) {
    if (isfinite(s->gvol[gi]) && s->gvol[gi] >= 0) gvol = s->gvol[gi];
    if (isfinite(s->gpan[gi])) gpan = s->gpan[gi];
  }
  root = nki_clampi(z->root, 0, 127);
  sfz_header(b, "region");
  if (g->reverse) sfz_opcode(b, "direction", "reverse");
  sfz_opcode(b, "sample", smp->path ? smp->path : smp->name);
  nki_opi(b, "pitch_keycenter", root);
  nki_opi(b, "lokey", lok); nki_opi(b, "hikey", hik);
  nki_opi(b, "lovel", lov); nki_opi(b, "hivel", hiv);
  nki_emit_zone_fades(b, z, lok, hik, lov, hiv);
  if (!g->keytrack) nki_opi(b, "pitch_keytrack", 0);
  ratio = (z->tune > 0 ? z->tune : 1) * (g->tune > 0 ? g->tune : 1) * (n->prog_tune > 0 ? n->prog_tune : 1);
  semis = nki_tune_semis(ratio) + n->transpose;
  total_cents = (int)floor(semis * 100.0 + (semis >= 0 ? 0.5 : -0.5));
  if (sl && sl->pitch) total_cents += (int)floor((double)sl->pitch / 1000.0 + (sl->pitch >= 0 ? 0.5 : -0.5));
  semi = total_cents / 100; cents = total_cents % 100;
  if (semi) nki_opi(b, "transpose", nki_clampi(semi, -127, 127));
  if (cents) nki_opi(b, "tune", cents);
  voldb = nki_vol_db((z->volume > 0 ? z->volume : 0) * (gvol > 0 ? gvol : 0) * (n->prog_volume > 0 ? n->prog_volume : 0));
  if (sl) voldb += (double)sl->vol / 1000.0;
  if (voldb != 0) nki_opd(b, "volume", voldb);
  pan = nki_clampd(n->prog_pan + gpan + z->pan + (sl ? (double)sl->pan / 1000.0 : 0.0), -1, 1) * 100.0;
  if (pan != 0) nki_opf(b, "pan", pan);
  if (z->start > 0) nki_opi(b, "offset", z->start);
  if (z->end >= 0 && z->end >= z->start) nki_opi(b, "end", z->end);
  mode = g->one_shot ? 3 : z->loop_mode;
  if (mode == 1 || mode == 2) {
    sfz_opcode(b, "loop_mode", mode == 2 ? "loop_sustain" : "loop_continuous");
    if (z->loop_end > z->loop_start) { nki_opi(b, "loop_start", z->loop_start); nki_opi(b, "loop_end", z->loop_end); }
    else sfz_loop_whole(b);
    nki_emit_loop_extra(b, n, z);
  } else if (mode == 3) sfz_opcode(b, "loop_mode", "one_shot");
  else sfz_opcode(b, "loop_mode", "no_loop");
  if (trig == 1) sfz_opcode(b, "trigger", "release");
  else if (trig == 2) sfz_opcode(b, "trigger", "ambient");
  if (g->voice_group > 0) { nki_opi(b, "group", g->voice_group); nki_opi(b, "off_by", g->voice_group); }
  if (lorand >= 0 && hirand >= 0) { nki_opd(b, "lorand", lorand); nki_opd(b, "hirand", hirand); }
  if (sw_ks >= 0 && sw_ks <= 127 && sw_lo >= 0 && sw_lo <= 127 && sw_hi >= sw_lo && sw_hi <= 127) {
    nki_opi(b, "sw_lokey", sw_lo); nki_opi(b, "sw_hikey", sw_hi); nki_opi(b, "sw_last", sw_ks);
    if (sw_def >= 0 && sw_def <= 127) nki_opi(b, "sw_default", sw_def);
  }
  if (seq_len > 1 && seq_pos > 0) {
    nki_opi(b, "seq_length", seq_len); nki_opi(b, "seq_position", seq_pos);
    if (seq_random) sfz_opcode(b, "seq_mode", "random");
    if (sl && sl->rr > 0) {
      /* an always-true CC range of its own, so the region's round-robin set is this slot's alone */
      char nm[24];
      snprintf(nm, sizeof nm, "locc%d", 102 + (sl->id & 15)); nki_opi(b, nm, 0);
      snprintf(nm, sizeof nm, "hicc%d", 102 + (sl->id & 15)); nki_opi(b, nm, 127);
    }
  }
  return 1;
}

/* a group header for a snapshot preset: envelopes, velocity-to-volume and pitch bend, with the snapshot's
   dynamics depth and velocity map when it has them */
static void snap_group_header(SfzBuild *b, Nki *n, const NkiSnap *s, int gi, double fade) {
  const NkiGroup *g = &n->g[gi];
  sfz_header(b, "group");
  if (g->env_valid) {
    nki_opd(b, "ampeg_delay", 0);
    nki_opd(b, "ampeg_attack", g->env_attack + fade);
    nki_opd(b, "ampeg_hold", g->env_hold);
    nki_opd(b, "ampeg_decay", g->env_decay);
    nki_opf(b, "ampeg_sustain", nki_clampd(g->env_sustain, 0, 1) * 100.0);
    nki_opd(b, "ampeg_release", g->env_release);
  } else if (fade > 0) nki_opd(b, "ampeg_attack", fade);
  if (g->has_velvol) {
    double depth = (s && s->has_state && s->has_dyn) ? s->dynamics : g->velvol;
    int k;
    nki_opi(b, "amp_veltrack", 100);
    for (k = 1; k < 128; k++) {
      char nm[32];
      int v = (s && s->has_state && s->has_velmap) ? nki_clampi(s->vmap[k], 1, 127) : k;
      snprintf(nm, sizeof nm, "amp_velcurve_%d", k);
      nki_opd(b, nm, pow((double)v / 127.0, 3.0 * nki_clampd(depth, 0, 1)));
    }
  } else nki_opi(b, "amp_veltrack", 0);
  if (g->bend_cents) {
    int cents = nki_clampi(g->bend_cents, -4800, 4800);
    nki_opi(b, "bend_up", cents); nki_opi(b, "bend_down", -cents);
  }
  nki_ccvol_opcode(b, g);
  nki_emit_mods(b, g, 0);
}

/* a snapshot whose instrument has no script state: its groups with the snapshot's mutes, volumes and pans */
static int snap_feed_plain(SfzBuild *b, Nki *n, const NkiSnap *s) {
  int gi, zi, emitted = 0, sw_lo = 128, sw_hi = -1, any_solo = 0;
  for (gi = 0; gi < n->ng; gi++) {
    const NkiGroup *g = &n->g[gi];
    if (g->start_mode == 1 && g->key_switch >= 0 && g->key_switch <= 127) {
      int hi = g->sw_hi >= g->key_switch && g->sw_hi <= 127 ? g->sw_hi : g->key_switch;
      if (g->key_switch < sw_lo) sw_lo = g->key_switch;
      if (hi > sw_hi) sw_hi = hi;
    }
    if (n->group_solo && g->soloed) any_solo = 1;
  }
  for (gi = 0; gi < n->ng; gi++) {
    const NkiGroup *g = &n->g[gi];
    if (g->sequencer_only) continue;
    if (n->group_solo && any_solo ? !g->soloed : g->muted) continue;
    if (gi < s->ngcfg && s->gmute && s->gmute[gi]) continue;
    snap_group_header(b, n, s, gi, 0.0);
    for (zi = 0; zi < n->nz; zi++) {
      const NkiZone *z = &n->z[zi];
      int seq_len = 0, seq_pos = 0, sw_ks = -1, lo = -1, hi = -1, def = -1;
      double rlo = -1, rhi = -1;
      if (z->group != gi) continue;
      if (g->start_mode == 1 && g->key_switch >= 0 && sw_hi >= sw_lo) {
        sw_ks = g->key_switch; lo = sw_lo; hi = sw_hi;
        def = n->has_sw_default ? n->sw_default : -1;
      } else if (g->start_mode == 3 || g->start_mode == 4) {
        int len = nki_seq_len(n, zi, g->start_mode);
        int pos = (g->cycle_class >= 0 ? g->cycle_class : 0) + 1;
        if (pos > len) pos = len;
        if (g->start_mode == 3) { seq_len = len; seq_pos = pos; }
        else { rlo = (double)(pos - 1) / len; rhi = (double)pos / len; }
      }
      if (snap_emit_region(b, n, s, gi, z, NULL, NULL, g->release_trigger ? 1 : 0, seq_len, seq_pos, 0,
                           lo, hi, sw_ks, def, rlo, rhi)) emitted++;
    }
  }
  return emitted;
}

static void nki_feed_snapshot(SfzBuild *b, Nki *n, const NkiSnap *s) {
  int si, part;
  if (!s->has_state) {
    (void)snap_feed_plain(b, n, s);
  } else {
    int vmap[128]; const int *vm = NULL;
    if (s->has_velmap) {
      int v;
      for (v = 0; v < 128; v++) vmap[v] = nki_clampi(s->vmap[v], 1, 127);
      vm = vmap;
    }
    for (si = 0; si < s->nslots; si++) {
      const NkiSnapSlot *sl = &s->slots[si];
      if (sl->art == 1000000 || sl->art < 0) continue;
      if (sl->instrument < 0 || sl->instrument > 1 || !s->inst_states[sl->instrument]) continue;
      if (sl->ks < 0 || sl->ks > 127) continue;
      if (sl->vol <= 0) continue;
      if (sl->min_kr > sl->max_kr || sl->min_kr > 127 || sl->max_kr < 0) continue;
      if (sl->vmin > sl->vmax || sl->vmin > 127 || sl->vmax < 1) continue;
      for (part = 0; part < 2; part++) {
        int a = part ? sl->rel_start : sl->start;
        int e = part ? sl->rel_end : sl->end;
        int rr = sl->rr > 0 ? sl->rr : 0, gi;
        if (a < 0 || e < a || a >= n->ng || e < 0) continue;
        if (e >= n->ng) e = n->ng - 1;
        for (gi = a; gi <= e; gi++) {
          const NkiGroup *g = &n->g[gi];
          int seq_len = 0, seq_pos = 0, zi;
          if (gi < s->ngcfg && s->gmute && s->gmute[gi]) continue;
          if (g->muted) continue;
          if (rr > 0) {
            int m = (gi - a) % (rr + 1);
            if (m < 0) m += rr + 1;
            seq_len = rr + 1; seq_pos = m + 1;
          }
          snap_group_header(b, n, s, gi, part ? 0.004 : 0.0);
          for (zi = 0; zi < n->nz; zi++) {
            const NkiZone *z = &n->z[zi];
            if (z->group != gi) continue;
            snap_emit_region(b, n, s, gi, z, sl, vm, part, seq_len, seq_pos, rr > 0,
                             sl->ks, sl->ks, sl->ks, s->ks_number, -1, -1);
          }
        }
      }
    }
    if (s->home_noise > 0) {
      int gi;
      for (gi = 0; gi < n->ng; gi++) {
        const NkiGroup *g = &n->g[gi]; int zi;
        if (_strnicmp(g->name, "RM_", 3)) continue;
        if (g->muted) continue;
        if (gi < s->ngcfg && s->gmute && s->gmute[gi]) continue;
        snap_group_header(b, n, s, gi, 0.5);
        for (zi = 0; zi < n->nz; zi++) {
          const NkiZone *z = &n->z[zi];
          if (z->group != gi) continue;
          snap_emit_region(b, n, s, gi, z, NULL, NULL, 2, 0, 0, 0, -1, -1, -1, -1, -1, -1);
        }
      }
    }
  }
}

/* ---- reading a .nksn file ---- */

#define SNAP_MAX_FILE (32u << 20)
#define SNAP_MAX_RECORDS 4096

typedef struct { const char *s; int len; } SnapRec;

static const SnapRec *snap_rec_find(const SnapRec *r, int nr, const char *name) {
  size_t nl = strlen(name); int i;
  for (i = 0; i < nr; i++) {
    if ((size_t)r[i].len >= nl && !strncmp(r[i].s, name, nl) &&
        ((size_t)r[i].len == nl || r[i].s[nl] == ' ')) return &r[i];
  }
  return NULL;
}

static int snap_rec_ints(const SnapRec *r, int nr, const char *name, int *out, int cap) {
  const SnapRec *q = snap_rec_find(r, nr, name);
  const char *p, *e; int c = 0;
  if (!q) return 0;
  p = q->s + strlen(name); e = q->s + q->len;
  while (p < e) {
    int sign = 1, val = 0, any = 0;
    while (p < e && *p == ' ') p++;
    if (p < e && *p == '-') { sign = -1; p++; }
    while (p < e && *p >= '0' && *p <= '9') {
      any = 1; if (val < 100000000) val = val * 10 + (*p - '0'); p++;
    }
    if (!any) break;
    if (c < cap) out[c] = sign * val;
    c++;
    if (p < e && *p != ' ') break;
  }
  return c > cap ? cap : c;
}

/* the array from a record, its trailing repeats shortened by Kontakt's serializer filled back out */
static int snap_rec_array(const SnapRec *r, int nr, const char *name, int *out, int cap, int def) {
  int v[128], c, i;
  if (cap > 128) cap = 128;
  c = snap_rec_ints(r, nr, name, v, cap);
  if (c <= 0) { for (i = 0; i < cap; i++) out[i] = def; return 0; }
  for (i = 0; i < cap; i++) out[i] = i < c ? v[i] : v[c - 1];
  return 1;
}

static void snap_parse_state(NkiSnap *s, const uint8_t *d, size_t n) {
  static const uint8_t gm[14] = { 0x01, 0x25, 0x00, 0x30, 0x00, 0x00, 0x00, 0x01, 0x50, 0x00, 0x16, 0x00, 0x00, 0x00 };
  SnapRec recs[SNAP_MAX_RECORDS]; int nrec = 0, i, pre;
  size_t p; int ng = 0, k;
  s->inst_states[0] = s->inst_states[1] = 1;
  s->ks_number = -1; s->has_dyn = 0; s->dynamics = 0.4625; s->has_velmap = 0; s->has_state = 0;
  s->home_reverb = 0; s->home_noise = 0;
  s->recs = NULL; s->nrecs = 0; s->reccap = 0;
  for (i = 0; i < 12; i++) {
    NkiSnapSlot *sl = &s->slots[i];
    memset(sl, 0, sizeof *sl);
    sl->id = i; sl->instrument = i / 6; sl->art = 1000000;
    sl->start = sl->end = sl->rel_start = sl->rel_end = -1;
    sl->min_kr = 0; sl->max_kr = 127; sl->vmin = 1; sl->vmax = 127; sl->ks = 24;
    sl->vol = 15000;
  }
  s->nslots = 12;
  /* the group state blocks: each has a group config with the volume/pan and a mute flag for the group before it */
  for (p = 0; p + 14 <= n && ng <= NKI_MAX_GROUPS; p++) {
    if (!memcmp(d + p, gm, 14) && p >= 0x24 && p - 0x24 + 102 <= n) ng++;
  }
  if (ng > 0 && ng <= NKI_MAX_GROUPS) {
    unsigned char *raw;
    s->gvol = malloc((size_t)ng * sizeof *s->gvol);
    s->gpan = malloc((size_t)ng * sizeof *s->gpan);
    s->gmute = malloc((size_t)ng);
    raw = malloc((size_t)ng);
    if (s->gvol && s->gpan && s->gmute && raw) {
      k = 0;
      for (p = 0; p + 14 <= n && k < ng; p++) {
        if (memcmp(d + p, gm, 14) || p < 0x24 || p - 0x24 + 102 > n) continue;
        s->gvol[k] = lef32p(d + p - 0x24 + 4);
        s->gpan[k] = lef32p(d + p - 0x24 + 8);
        raw[k] = d[p - 0x24] != 0;
        k++;
      }
      s->ngcfg = ng;
      for (k = 0; k < ng; k++) s->gmute[k] = (k + 1 < ng) ? raw[k + 1] : 0;
    } else { free(s->gvol); free(s->gpan); free(s->gmute); s->gvol = NULL; s->gpan = NULL; s->gmute = NULL; ng = 0; s->ngcfg = 0; }
    free(raw);
  }
  /* the KSP persistent variables, each record length-prefixed ASCII */
  for (p = 0; p + 4 <= n && nrec < SNAP_MAX_RECORDS; ) {
    uint32_t L;
    if (p + 7 > n || !(d[p + 4] == '$' || d[p + 4] == '%' || d[p + 4] == '~' || d[p + 4] == '?' ||
                       d[p + 4] == '!' || d[p + 4] == '@')) { p++; continue; }
    L = le32p(d + p);
    if (L >= 3 && L <= n - p - 4) {
      const uint8_t *b = d + p + 4; int j, ok = 0, numeric = 0;
      {
        numeric = b[0] == '$' || b[0] == '%' || b[0] == '~' || b[0] == '?';
        j = 1;
        while (j < (int)L && (isalnum((unsigned char)b[j]) || b[j] == '_')) j++;
        if (j > 1 && (j == (int)L || b[j] == ' ' || (!numeric && b[j] == '\n'))) {
          int v = j + 1;
          ok = 1;
          if (numeric) {
            while (v < (int)L) {
              uint8_t c = b[v++];
              if (c != ' ' && c != '-' && c != '+' && c != '.' && c != 'e' && c != 'E' && (c < '0' || c > '9')) { ok = 0; break; }
            }
          } else {
            while (v < (int)L) {
              uint8_t c = b[v++];
              if (c == 0 || c == 127 || (c < 32 && c != '\t' && c != '\r' && c != '\n')) { ok = 0; break; }
            }
          }
        }
        if (ok) {
          int room = 1;
          if (s->nrecs >= s->reccap) {
            int nc = s->reccap ? s->reccap * 2 : 64;
            NkiRec *na = realloc(s->recs, (size_t)nc * sizeof *s->recs);
            if (na) { s->recs = na; s->reccap = nc; } else room = 0;
          }
          if (room) {
            char *cp = malloc((size_t)L + 1);
            if (cp) {
              memcpy(cp, b, L); cp[L] = 0;
              s->recs[s->nrecs].text = cp; s->recs[s->nrecs].len = (int)L;
              recs[nrec].s = cp; recs[nrec].len = (int)L;
              s->nrecs++; nrec++;
              p += 4 + L; continue;
            }
          }
        }
      }
    }
    p++;
  }
  {
    int arr[6], ks, mn, mx, vols[6], pans[6], pits[6], vv[128];
    char nm[64];
    if (snap_rec_find(recs, nrec, "%hf_active_arts") || snap_rec_find(recs, nrec, "%vc_active_arts")) s->has_state = 1;
    if (s->has_state) {
      snap_rec_array(recs, nrec, "%inst_states", s->inst_states, 2, 1);
      if (snap_rec_ints(recs, nrec, "$ks_number", arr, 1) > 0) s->ks_number = arr[0];
      if (snap_rec_ints(recs, nrec, "$home_dynamics", arr, 1) > 0) {
        s->has_dyn = 1; s->dynamics = nki_clampd((double)arr[0] / 1e6, 0, 1);
      } else if (snap_rec_ints(recs, nrec, "$advanced_dynamic_range", arr, 1) > 0) {
        s->has_dyn = 1; s->dynamics = nki_clampd((double)arr[0] / 1e6, 0, 1);
      }
      if (snap_rec_ints(recs, nrec, "%table", vv, 128) > 0) {
        int c = snap_rec_ints(recs, nrec, "%table", vv, 128), x;
        s->has_velmap = 1;
        for (x = 0; x < 128; x++) s->vmap[x] = nki_clampi(x < c ? vv[x] : vv[c - 1], 1, 127);
      }
      if (snap_rec_ints(recs, nrec, "$home_reverb", arr, 1) > 0) s->home_reverb = arr[0];
      if (snap_rec_ints(recs, nrec, "$home_noise", arr, 1) > 0) s->home_noise = arr[0];
    }
    for (pre = 0; pre < 2; pre++) {
      const char *pf = pre ? "vc" : "hf";
      NkiSnapSlot *base = &s->slots[pre * 6];
      snprintf(nm, sizeof nm, "%%%s_active_arts", pf); snap_rec_array(recs, nrec, nm, arr, 6, 1000000);
      for (i = 0; i < 6; i++) base[i].art = arr[i];
      snprintf(nm, sizeof nm, "%%%s_active_start_groups", pf); snap_rec_array(recs, nrec, nm, arr, 6, -1);
      for (i = 0; i < 6; i++) base[i].start = arr[i];
      snprintf(nm, sizeof nm, "%%%s_active_end_groups", pf); snap_rec_array(recs, nrec, nm, arr, 6, -1);
      for (i = 0; i < 6; i++) base[i].end = arr[i];
      snprintf(nm, sizeof nm, "%%%s_active_rel_start_groups", pf); snap_rec_array(recs, nrec, nm, arr, 6, -1);
      for (i = 0; i < 6; i++) base[i].rel_start = arr[i];
      snprintf(nm, sizeof nm, "%%%s_active_rel_end_groups", pf); snap_rec_array(recs, nrec, nm, arr, 6, -1);
      for (i = 0; i < 6; i++) base[i].rel_end = arr[i];
      snprintf(nm, sizeof nm, "%%%s_active_rr_count", pf); snap_rec_array(recs, nrec, nm, arr, 6, 0);
      for (i = 0; i < 6; i++) base[i].rr = arr[i];
      snprintf(nm, sizeof nm, "%%%s_active_min_kr", pf); snap_rec_array(recs, nrec, nm, arr, 6, 0);
      for (i = 0; i < 6; i++) base[i].min_kr = arr[i];
      snprintf(nm, sizeof nm, "%%%s_active_max_kr", pf); snap_rec_array(recs, nrec, nm, arr, 6, 127);
      for (i = 0; i < 6; i++) base[i].max_kr = arr[i];
      snprintf(nm, sizeof nm, "%%%s_art_vols", pf); snap_rec_array(recs, nrec, nm, vols, 6, 15000);
      snprintf(nm, sizeof nm, "%%%s_art_pan", pf); snap_rec_array(recs, nrec, nm, pans, 6, 0);
      snprintf(nm, sizeof nm, "%%%s_art_pitch", pf); snap_rec_array(recs, nrec, nm, pits, 6, 0);
      for (i = 0; i < 6; i++) {
        base[i].vol = vols[i]; base[i].pan = pans[i]; base[i].pitch = pits[i];
        snprintf(nm, sizeof nm, "$builder_%s_ks_ks_%d", pf, i + 1);
        if (snap_rec_ints(recs, nrec, nm, &ks, 1) <= 0) ks = 24; base[i].ks = ks;
        snprintf(nm, sizeof nm, "$builder_%s_ks_min_%d", pf, i + 1);
        if (snap_rec_ints(recs, nrec, nm, &mn, 1) <= 0) mn = 1; base[i].vmin = mn;
        snprintf(nm, sizeof nm, "$builder_%s_ks_max_%d", pf, i + 1);
        if (snap_rec_ints(recs, nrec, nm, &mx, 1) <= 0) mx = 127; base[i].vmax = mx;
      }
    }
  }
}

static int nki_parse_snapshot(const wchar_t *full, NkiSnap *s, char *why, int wcap) {
  char *data = NULL; size_t len = 0; K5Ctx x; Cur fc; Bl top; int ok = 0, i, ntop = 0, captop = 0;
  KPChunk *topch = NULL; wchar_t dir[NKI_WP], *sl;
  memset(s, 0, sizeof *s);
  memset(&x, 0, sizeof x);
  wcsncpy(dir, full, NKI_WP - 1); dir[NKI_WP - 1] = 0;
  sl = wcsrchr(dir, L'\\'); if (sl) sl[1] = 0; else dir[0] = 0;
  x.dir = dir; x.recording_sub = 1;
  data = nki_read_file(full, SNAP_MAX_FILE, &len, why, wcap);
  if (!data) return 0;
  fc.d = (const uint8_t *)data; fc.n = len; fc.at = 0;
  if (!blk64(&fc, &top) || !k5_hsin_item(top.p, top.n, &x, 0) || !x.has_sub) {
    snprintf(why, (size_t)wcap, "its snapshot data is damaged"); goto done;
  }
  if (!k5_unpack_subtree(&x, why, wcap)) goto done;
  {
    size_t pos = 0;
    while (pos < x.preset.n) {
      KPChunk c;
      memset(&c, 0, sizeof c);
      if (!kp_read_top_one(x.preset.p, &pos, x.preset.n, &c, 0)) { kp_free(&c); snprintf(why, (size_t)wcap, "its snapshot data is damaged"); goto done; }
      if (!nki_grow((void **)&topch, &captop, ntop + 1, sizeof *topch)) { kp_free(&c); snprintf(why, (size_t)wcap, "out of memory"); goto done; }
      topch[ntop++] = c;
    }
    for (i = 0; i < ntop; i++) if (topch[i].id == 0x4f) {
      snap_parse_state(s, topch[i].pub.p, topch[i].pub.n);
      ok = 1; break;
    }
    if (!ok) snprintf(why, (size_t)wcap, "its snapshot state is missing");
  }
done:
  for (i = 0; i < ntop; i++) kp_free(&topch[i]);
  free(topch); free(x.heap); free(data);
  if (!ok) {
    int r;
    free(s->gvol); free(s->gpan); free(s->gmute);
    for (r = 0; r < s->nrecs; r++) free(s->recs[r].text);
    free(s->recs);
    memset(s, 0, sizeof *s);
  }
  return ok;
}

static void snap_display_name(const wchar_t *full, char *out, size_t cap) {
  const wchar_t *b = wcsrchr(full, L'\\'); const wchar_t *dot; wchar_t w[128]; int n, i;
  size_t len;
  b = b ? b + 1 : full; dot = wcsrchr(b, L'.');
  len = dot ? (size_t)(dot - b) : wcslen(b);
  if (len > 100) len = 100;
  for (i = 0; i < (int)len; i++) w[i] = b[i];
  w[len] = 0;
  if (!cap) return;
  n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
  if (n <= 0) out[0] = 0;
  out[cap - 1] = 0;
}

static int nki_add_snapshot_file(Nki *n, const wchar_t *full, const char *name, char *why, int wcap) {
  NkiSnap s;
  if (!nki_parse_snapshot(full, &s, why, wcap)) return 0;
  nki_copy(s.name, sizeof s.name, name);
  if (!nki_grow((void **)&n->snaps, &n->capsnaps, n->nsnaps + 1, sizeof *n->snaps)) {
    int r;
    free(s.gvol); free(s.gpan); free(s.gmute);
    for (r = 0; r < s.nrecs; r++) free(s.recs[r].text);
    free(s.recs);
    snprintf(why, (size_t)wcap, "out of memory"); return 0;
  }
  n->snaps[n->nsnaps++] = s;
  return 1;
}

typedef struct { wchar_t *full, *rel; } SnapFound;

static int snap_found_cmp(const void *a, const void *b) {
  return _wcsicmp(((const SnapFound *)a)->rel, ((const SnapFound *)b)->rel);
}

static void snap_walk(const wchar_t *dir, const wchar_t *root, int depth, SnapFound **arr, int *n, int *cap) {
  wchar_t pat[NKI_WP]; WIN32_FIND_DATAW fd; HANDLE h;
  if (depth > 6 || *n >= NKI_MAX_SNAPS) return;
  if (swprintf(pat, NKI_WP, L"%ls\\*", dir) < 0) return;
  h = FindFirstFileW(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    wchar_t sub[NKI_WP]; size_t rl;
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    if (swprintf(sub, NKI_WP, L"%ls\\%ls", dir, fd.cFileName) < 0) continue;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      snap_walk(sub, root, depth + 1, arr, n, cap);
    } else {
      const wchar_t *dot = wcsrchr(fd.cFileName, L'.');
      if (!dot || _wcsicmp(dot, L".nksn") || *n >= NKI_MAX_SNAPS) continue;
      if (*n == *cap) {
        SnapFound *na = realloc(*arr, sizeof **arr * (size_t)(*cap = *cap ? *cap * 2 : 16));
        if (!na) continue;
        *arr = na;
      }
      (*arr)[*n].full = _wcsdup(sub);
      rl = wcslen(root);
      (*arr)[*n].rel = _wcsdup(sub + rl + 1);
      if ((*arr)[*n].full && (*arr)[*n].rel) (*n)++;
      else { free((*arr)[*n].full); free((*arr)[*n].rel); }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

static void nki_discover_snapshots(Nki *n) {
  wchar_t cand[NKI_WP], stem[NKI_WP]; SnapFound *found = NULL; int nf = 0, cf = 0, i, tried;
  if (!n->fallback_name[0]) return;
  if (MultiByteToWideChar(CP_UTF8, 0, n->fallback_name, -1, stem, NKI_WP) <= 0) return;
  for (tried = 0; tried < 7 && nf == 0; tried++) {
    DWORD a;
    wchar_t up[16] = L"";
    int k;
    /* the NKI can sit deep in Instruments\<category>\..., so look for Snapshots\ beside each parent folder */
    for (k = 0; k < tried; k++) wcscat(up, L"..\\");
    if (swprintf(cand, NKI_WP, L"%ls%lsSnapshots\\%ls", n->dir, up, stem) < 0) continue;
    a = GetFileAttributesW(cand);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) continue;
    snap_walk(cand, cand, 0, &found, &nf, &cf);
  }
  if (nf > 1) qsort(found, (size_t)nf, sizeof *found, snap_found_cmp);
  /* Default first, as it is the instrument's usual starting snapshot */
  for (i = 1; i < nf; i++) {
    wchar_t name[128]; const wchar_t *b = wcsrchr(found[i].rel, L'\\'); size_t L; const wchar_t *dot;
    b = b ? b + 1 : found[i].rel; dot = wcsrchr(b, L'.'); L = dot ? (size_t)(dot - b) : wcslen(b);
    if (L > 100) L = 100; wcsncpy(name, b, L); name[L] = 0;
    if (!_wcsicmp(name, L"Default")) {
      SnapFound t = found[i];
      memmove(&found[1], &found[0], (size_t)i * sizeof *found);
      found[0] = t;
      break;
    }
  }
  for (i = 0; i < nf; i++) {
    char nm[64], why[200]; snap_display_name(found[i].full, nm, sizeof nm);
    if (!nki_add_snapshot_file(n, found[i].full, nm, why, sizeof why)) { /* a damaged snapshot is skipped */ }
    free(found[i].full); free(found[i].rel);
  }
  free(found);
  (void)i;
}

static const wchar_t *snap_wcsistr(const wchar_t *hay, const wchar_t *needle) {
  size_t nl = wcslen(needle); const wchar_t *p;
  for (p = hay; *p; p++) if (!_wcsnicmp(p, needle, nl)) return p;
  return NULL;
}

/* an instrument named name.nki somewhere under dir (Instruments is usually split into category folders) */
static int snap_find_nki_w(const wchar_t *dir, const wchar_t *name, wchar_t *out, int depth) {
  wchar_t pat[NKI_WP]; WIN32_FIND_DATAW fd; HANDLE h;
  if (depth > 4) return 0;
  if (swprintf(pat, NKI_WP, L"%ls\\*", dir) < 0) return 0;
  h = FindFirstFileW(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      wchar_t sub[NKI_WP];
      if (swprintf(sub, NKI_WP, L"%ls\\%ls", dir, fd.cFileName) > 0 && snap_find_nki_w(sub, name, out, depth + 1)) {
        FindClose(h); return 1;
      }
    } else {
      wchar_t base[NKI_WP]; const wchar_t *dot; size_t L;
      wcscpy(base, fd.cFileName);
      dot = wcsrchr(base, L'.');
      if (!dot || _wcsicmp(dot, L".nki")) continue;
      L = (size_t)(dot - base);
      if (L == wcslen(name) && !_wcsnicmp(base, name, L)) {
        if (swprintf(out, NKI_WP, L"%ls\\%ls", dir, fd.cFileName) > 0) { FindClose(h); return 1; }
      }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return 0;
}

/* the instrument (.nki) a snapshot belongs to: the library's Instruments\<name>.nki, from Snapshots\<name>\... */
static int snap_find_base(const char *snap_utf8, char *out, size_t cap, char *why, int wcap) {
  wchar_t *full = sf_full_path(snap_utf8), cand[NKI_WP], inst[256], tryp[NKI_WP], try2[NKI_WP];
  wchar_t *m, *slash; const wchar_t *name; size_t rootlen, ilen; int i;
  if (!full) { snprintf(why, (size_t)wcap, "it can't be read"); return 0; }
  m = (wchar_t *)snap_wcsistr(full, L"\\snapshots\\");
  if (m) {
    rootlen = (size_t)(m - full);
    if (rootlen >= NKI_WP) rootlen = NKI_WP - 1;
    for (i = 0; i < (int)rootlen; i++) cand[i] = full[i]; cand[rootlen] = 0;
    m += 11;
    slash = wcschr(m, L'\\');
    ilen = slash ? (size_t)(slash - m) : wcslen(m);
    name = m;
    if (!slash) { /* Snapshots\<file>.nksn: use its own stem as the instrument name */
      wchar_t *dot = wcsrchr(m, L'.'); ilen = dot ? (size_t)(dot - m) : wcslen(m);
    }
  } else {
    const wchar_t *b = wcsrchr(full, L'\\'); const wchar_t *dot;
    if (!b) { free(full); snprintf(why, (size_t)wcap, "its instrument (.nki) wasn't found"); return 0; }
    name = b + 1;
    dot = wcsrchr(name, L'.'); ilen = dot ? (size_t)(dot - name) : wcslen(name);
    rootlen = (size_t)(name - full);
    if (rootlen > 0 && full[rootlen - 1] == L'\\') rootlen--;
    for (i = 0; i < (int)rootlen; i++) cand[i] = full[i]; cand[rootlen] = 0;
  }
  if (ilen > 200) ilen = 200;
  for (i = 0; i < (int)ilen; i++) inst[i] = name[i];
  inst[ilen] = 0;
  if (swprintf(tryp, NKI_WP, L"%ls\\Instruments\\%ls.nki", cand, inst) > 0 && nki_exists_w(tryp)) goto found;
  if (swprintf(tryp, NKI_WP, L"%ls\\%ls.nki", cand, inst) > 0 && nki_exists_w(tryp)) goto found;
  if (swprintf(tryp, NKI_WP, L"%ls\\..\\Instruments\\%ls.nki", cand, inst) > 0 && nki_exists_w(tryp)) goto found;
  if (swprintf(tryp, NKI_WP, L"%ls\\Instruments", cand) > 0 && snap_find_nki_w(tryp, inst, try2, 0)) {
    wcscpy(tryp, try2); goto found;
  }
  free(full);
  snprintf(why, (size_t)wcap, "its instrument (.nki) wasn't found");
  return 0;
found:
  free(full);
  {
    char *u = nki_narrow(tryp);
    if (u && strlen(u) < cap) { strcpy(out, u); free(u); return 1; }
    free(u);
  }
  snprintf(why, (size_t)wcap, "its instrument (.nki) wasn't found");
  return 0;
}

/* ==================== detection and entry points ==================== */

int sf_is_nki(const char *path, const uint8_t *head, size_t n) {
  static const uint8_t magic[][4] = {
    {0x7F, 0xA8, 0x90, 0x12}, {0x12, 0x90, 0xA8, 0x7F},       /* Kontakt 2 instrument */
    {0x5E, 0xE5, 0x6E, 0xB3}, {0xB3, 0x6E, 0xE5, 0x5E},       /* Kontakt 1 instrument */
    {0x5A, 0xE5, 0xD6, 0xA4}, {0xA4, 0xD6, 0xE5, 0x5A},       /* Kontakt 1 multi */
    {0xAB, 0x85, 0xEF, 0x01}, {0x01, 0xEF, 0x85, 0xAB}        /* Kontakt 2 multi */
  };
  const char *dot = path ? strrchr(path, '.') : NULL;
  size_t i;
  if (dot && !_stricmp(dot, ".nkm")) return k4_is_compact(head, n) || (n >= 16 && !memcmp(head + 12, "hsin", 4));
  if (dot && (!_stricmp(dot, ".nki") || !_stricmp(dot, ".nksn"))) return 1;
  if (n >= 16 && !memcmp(head, "/\\ NI FC MTD  /\\", 16)) return 1;
  if (n >= 16 && !memcmp(head + 12, "hsin", 4)) return 1;
  if (n >= 4) for (i = 0; i < sizeof magic / sizeof magic[0]; i++) if (!memcmp(head, magic[i], 4)) return 1;
  return 0;
}

static void nki_free(Nki *x) {
  int i;
  if (x->parts) {
    for (i = 0; i < x->nparts; i++) nki_free(&x->parts[i]);
    free(x->parts);
    x->parts = NULL; x->nparts = 0;
  }
  for (i = 0; i < x->ns; i++) { free(x->s[i].path); free(x->s[i].name); free(x->s[i].rel); }
  for (i = 0; i < x->ng; i++) { free(x->g[i].mods); free(x->g[i].names); }
  for (i = 0; i < x->nidx; i++) { free(x->idx[i].base); free(x->idx[i].path); }
  free(x->idx);
  free(x->s); free(x->g); free(x->z);
  for (i = 0; i < x->nsnaps; i++) {
    int r;
    free(x->snaps[i].gvol); free(x->snaps[i].gpan); free(x->snaps[i].gmute);
    for (r = 0; r < x->snaps[i].nrecs; r++) free(x->snaps[i].recs[r].text);
    free(x->snaps[i].recs);
  }
  free(x->snaps);
  for (i = 0; i < x->nscripts; i++) free(x->scripts[i]);
  free(x->scripts);
  for (i = 0; i < x->nscript_recs; i++) free(x->script_recs[i].text);
  free(x->script_recs);
  free(x->curves);
  free(x->ui_cc);
  free(x->emap);
  for (i = 0; i < x->ninit_eps; i++) free(x->init_eps[i].ir);
  free(x->init_eps);
  for (i = 0; i < x->nir_paths; i++) free(x->ir_paths[i]);
  free(x->ir_paths);
  free(x->slices);
  free(x->loops);
  if (x->progs) {
    for (i = 0; i < x->nprogs; i++) ksp_prog_free(x->progs[i]);
    free(x->progs);
  }
}

/* UTF-8 path with forward slashes and a trailing slash */
static char *nki_slash_dir_w(const wchar_t *w) {
  char *s = nki_narrow(w), *p;
  if (!s) return NULL;
  for (p = s; *p; p++) if (*p == '\\') *p = '/';
  {
    size_t n = strlen(s);
    if (n && s[n - 1] != '/') {
      char *t = realloc(s, n + 2);
      if (!t) { free(s); return NULL; }
      s = t; s[n] = '/'; s[n + 1] = 0;
    }
  }
  return s;
}
/* library root: the folder above an "Instruments" component of the NKI's path, else the NKI's folder */
static void nki_library_root_w(const wchar_t *dir, wchar_t *out, int cap) {
  wchar_t d[NKI_WP], *p;
  size_t n;
  wcsncpy(d, dir, NKI_WP - 1); d[NKI_WP - 1] = 0;
  n = wcslen(d); while (n > 1 && (d[n - 1] == L'\\' || d[n - 1] == L'/')) d[--n] = 0;
  wcsncpy(out, d, (size_t)cap - 1); out[cap - 1] = 0;
  p = d;
  while (*p) {
    wchar_t *st = p;
    while (*p && *p != L'\\' && *p != L'/') p++;
    if ((p - st) == 11 && !_wcsnicmp(st, L"Instruments", 11)) {
      if (st == d) { wcsncpy(out, d, (size_t)cap - 1); out[cap - 1] = 0; }
      else {
        size_t rn = (size_t)(st - d);
        if (rn >= (size_t)cap) rn = (size_t)cap - 1;
        wcsncpy(out, d, rn); out[rn] = 0;
      }
      return;
    }
    if (*p) p++;
  }
}
static int nki_find_nkr_in(const wchar_t *dir, wchar_t *out, int cap) {
  wchar_t pat[NKI_WP], d[NKI_WP]; WIN32_FIND_DATAW fd; HANDLE h; int ok = 0;
  size_t n;
  if (!dir || !dir[0]) return 0;
  wcsncpy(d, dir, NKI_WP - 1); d[NKI_WP - 1] = 0;
  n = wcslen(d); while (n > 1 && (d[n - 1] == L'\\' || d[n - 1] == L'/')) d[--n] = 0;
  if (swprintf(pat, NKI_WP, L"%ls\\*.nkr", d) < 0) return 0;
  h = FindFirstFileW(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    if (swprintf(out, (size_t)cap, L"%ls\\%ls", dir, fd.cFileName) > 0) { ok = 1; break; }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return ok;
}
static int nki_find_nkr(const wchar_t *dir, const wchar_t *root, wchar_t *out, int cap) {
  wchar_t d[NKI_WP], p[NKI_WP], cand[NKI_WP], rt[NKI_WP];
  size_t n;
  if (nki_find_nkr_in(dir, out, cap)) return 1;
  wcsncpy(rt, root ? root : L"", NKI_WP - 1); rt[NKI_WP - 1] = 0;
  n = wcslen(rt); while (n > 1 && (rt[n - 1] == L'\\' || rt[n - 1] == L'/')) rt[--n] = 0;
  if (rt[0] && nki_find_nkr_in(rt, out, cap)) return 1;
  if (rt[0]) {
    if (swprintf(cand, NKI_WP, L"%ls\\Samples", rt) > 0 && nki_find_nkr_in(cand, out, cap)) return 1;
    if (swprintf(cand, NKI_WP, L"%ls\\Resources", rt) > 0 && nki_find_nkr_in(cand, out, cap)) return 1;
  }
  wcsncpy(p, dir, NKI_WP - 1); p[NKI_WP - 1] = 0;
  n = wcslen(p); while (n > 1 && (p[n - 1] == L'\\' || p[n - 1] == L'/')) p[--n] = 0;
  {
    wchar_t *sl = wcsrchr(p, L'\\');
    if (!sl) sl = wcsrchr(p, L'/');
    if (sl && sl != p) {
      *sl = 0;
      if (nki_find_nkr_in(p, out, cap)) return 1;
      if (swprintf(cand, NKI_WP, L"%ls\\Samples", p) > 0 && nki_find_nkr_in(cand, out, cap)) return 1;
    }
  }
  (void)d;
  return 0;
}

/* make the KspFont metadata for script-driven NKI(s) once the SFZ builder has made the font: each scripted
   part (a single NKI or one program of a multi) owns its compiled slots, group/zone metadata and template
   regions, which live in the first preset that part emits; snapshot or saved-record state is per preset. */
static int nki_make_ksp_font(SmpFont *f, Nki *x) {
  KspFont *kf;
  Nki *roots = x->nparts > 0 ? x->parts : x;
  int nroots = x->nparts > 0 ? x->nparts : 1;
  int ri, i, j, pi = 0;
  if (!f || !roots || nroots <= 0) return 0;
  kf = calloc(1, sizeof *kf);
  if (!kf) return 0;
  kf->npresets = f->nphdr;
  kf->presets = calloc((size_t)kf->npresets, sizeof *kf->presets);
  if (!kf->presets) { ksp_font_free(kf); return 0; }
  for (i = 0; i < kf->npresets; i++) kf->presets[i].part = -1;
  for (ri = 0; ri < nroots; ri++) {
    Nki *n = &roots[ri];
    int cnt = n->nsnaps ? n->nsnaps : 1;
    if (pi + cnt > kf->npresets) { ksp_font_free(kf); return 0; }
    if (n->scripted || n->ninit_eps > 0) {
      KspPart *p, *np;
      int pidx = kf->nparts, nr = 0, r0 = 0, zc = 0;
      np = realloc(kf->parts, (size_t)(kf->nparts + 1) * sizeof *np);
      if (!np) { ksp_font_free(kf); return 0; }
      kf->parts = np;
      p = &kf->parts[kf->nparts++];
      memset(p, 0, sizeof *p);
      p->progs = n->progs; p->nprogs = n->nprogs;
      n->progs = NULL; n->nprogs = 0;
      p->ui_cc = n->ui_cc; p->nui_cc = n->nui_cc;
      n->ui_cc = NULL; n->nui_cc = n->capui_cc = 0;
      p->init_eps = n->init_eps; p->ninit_eps = n->ninit_eps;
      n->init_eps = NULL; n->ninit_eps = n->capinit_eps = 0;
      if (n->scripted && (!p->progs || p->nprogs <= 0)) { ksp_font_free(kf); return 0; }
      p->ngroups = n->ng; p->nzones = n->nz;
      if (p->ngroups > 0) {
        p->group_names = calloc((size_t)p->ngroups, sizeof *p->group_names);
        p->group_ccvol = calloc((size_t)p->ngroups * KSP_MAX_GROUP_CCVOL, sizeof *p->group_ccvol);
        p->group_nccvol = calloc((size_t)p->ngroups, sizeof *p->group_nccvol);
        if (!p->group_names || !p->group_ccvol || !p->group_nccvol) { ksp_font_free(kf); return 0; }
        for (i = 0; i < p->ngroups; i++) {
          int k, ncv = n->g[i].nccvol;
          p->group_names[i] = _strdup(n->g[i].name);
          if (!p->group_names[i]) { ksp_font_free(kf); return 0; }
          if (ncv > KSP_MAX_GROUP_CCVOL) ncv = KSP_MAX_GROUP_CCVOL;
          p->group_nccvol[i] = (uint8_t)ncv;
          for (k = 0; k < ncv; k++) {
            p->group_ccvol[i * KSP_MAX_GROUP_CCVOL + k].cc = (uint8_t)n->g[i].ccvol[k].cc;
            p->group_ccvol[i * KSP_MAX_GROUP_CCVOL + k].depth = (float)n->g[i].ccvol[k].depth;
            p->group_ccvol[i * KSP_MAX_GROUP_CCVOL + k].curve = n->g[i].ccvol[k].curve;
          }
        }
      }
      {
        int total = 0, gi, ni, k = 0;
        for (gi = 0; gi < n->ng; gi++) total += n->g[gi].nnames;
        if (total > 0) {
          p->mod_names = calloc((size_t)total, sizeof *p->mod_names);
          if (!p->mod_names) { ksp_font_free(kf); return 0; }
          for (gi = 0; gi < n->ng; gi++) for (ni = 0; ni < n->g[gi].nnames; ni++) {
            const struct NkiModName *nm = &n->g[gi].names[ni];
            KspModName *km = &p->mod_names[k++];
            snprintf(km->name, sizeof km->name, "%s", nm->name);
            km->group = gi; km->target = nm->target; km->is_lfo = nm->is_lfo;
            km->intensity = (float)nki_clampd(fabs(nm->intensity), 0.0, 1.0);
          }
          p->nmod_names = k;
        }
      }
      if (f->rstart) { r0 = f->rstart[pi]; nr = f->rstart[pi + 1] - r0; }
      p->nregions = nr;
      if (nr > 0) {
        p->regions = malloc((size_t)nr * sizeof *p->regions);
        p->region_group = malloc((size_t)nr * sizeof *p->region_group);
        p->region_zone = malloc((size_t)nr * sizeof *p->region_zone);
        if (!p->regions || !p->region_group || !p->region_zone) { ksp_font_free(kf); return 0; }
        for (i = 0; i < nr; i++) {
          const SmpSfRegion *r = &f->regions[r0 + i];
          int zi;
          p->regions[i] = *r;
          if (i == 0 || !r->cond.pair) zi = zc++;
          else zi = zc - 1;
          p->region_zone[i] = zi;
          p->region_group[i] = (zi >= 0 && zi < n->nemap) ? n->emap[zi] : 0;
        }
      }
      if (p->nzones > 0) {
        int max_id = -1;
        p->zone_frames = calloc((size_t)p->nzones, sizeof *p->zone_frames);
        p->zone_ids = malloc((size_t)p->nzones * sizeof *p->zone_ids);
        p->zone_names = calloc((size_t)p->nzones, sizeof *p->zone_names);
        if (!p->zone_frames || !p->zone_ids || !p->zone_names) { ksp_font_free(kf); return 0; }
        for (i = 0; i < p->nzones; i++) {
          p->zone_frames[i] = n->z[i].frames;
          p->zone_ids[i] = n->z[i].id;
          if (n->z[i].name[0]) {
            p->zone_names[i] = _strdup(n->z[i].name);
            if (!p->zone_names[i]) { ksp_font_free(kf); return 0; }
          }
          if (n->z[i].id > max_id) max_id = n->z[i].id;
        }
        if (max_id >= 0) {
          p->zone_map_n = max_id + 1;
          p->zone_map = malloc((size_t)p->zone_map_n * sizeof *p->zone_map);
          if (!p->zone_map) { ksp_font_free(kf); return 0; }
          for (i = 0; i < p->zone_map_n; i++) p->zone_map[i] = -1;
          for (i = 0; i < p->nzones; i++) if (p->zone_ids[i] >= 0 && p->zone_ids[i] < p->zone_map_n)
            p->zone_map[p->zone_ids[i]] = i;
        }
        if (nr > 0 && f->shdr) {
          p->zone_rate = calloc((size_t)p->nzones, sizeof *p->zone_rate);
          if (!p->zone_rate) { ksp_font_free(kf); return 0; }
          for (i = 0; i < nr; i++) {
            int zi = p->region_zone[i], si = p->regions[i].sample;
            if (zi >= 0 && zi < p->nzones && !p->zone_rate[zi] && si >= 0 && si < f->nshdr)
              p->zone_rate[zi] = (int)f->shdr[si].rate;
          }
        }
        p->zone_meta = calloc((size_t)p->nzones, sizeof *p->zone_meta);
        if (!p->zone_meta) { ksp_font_free(kf); return 0; }
        for (i = 0; i < p->nzones; i++) {
          KspZoneMeta *m = &p->zone_meta[i];
          const NkiZone *z = &n->z[i];
          int q;
          m->group = z->group; m->low_key = z->lokey; m->high_key = z->hikey;
          m->low_velo = z->lovel; m->high_velo = z->hivel; m->root_key = z->root;
          m->fade_low_key = z->fade_lok; m->fade_high_key = z->fade_hik;
          m->fade_low_velo = z->fade_lov; m->fade_high_velo = z->fade_hiv;
          m->volume = z->volume > 0 ? (int)floor(2000.0 * log10((double)z->volume) + (z->volume >= 1 ? 0.5 : -0.5)) : -3600;
          if (m->volume < -3600) m->volume = -3600; else if (m->volume > 3600) m->volume = 3600;
          m->pan = z->pan >= 0 ? (int)floor((double)z->pan * 1000.0 + 0.5)
                               : (int)ceil((double)z->pan * 1000.0 - 0.5);
          if (m->pan < -1000) m->pan = -1000; else if (m->pan > 1000) m->pan = 1000;
          m->tune = z->tune > 0 ? (int)floor(1200.0 * log((double)z->tune) / log(2.0) + (z->tune >= 1 ? 0.5 : -0.5)) : 0;
          if (m->tune < -3600) m->tune = -3600; else if (m->tune > 3600) m->tune = 3600;
          m->bpm = 120000;
          m->sample_start = z->start;
          m->sample_end = z->end >= 0 ? z->end + 1 : (int)z->frames;
          m->sample_mod_range = z->mod_range;
          m->slice_off = z->slice_off; m->nslices = z->nslices;
          if (z->loop_off >= 0 && z->loop_off + 8 <= n->nloops) {
            for (q = 0; q < 8; q++) {
              const NkiLoop *l = &n->loops[z->loop_off + q];
              m->loops[q].present = l->present; m->loops[q].mode = l->mode;
              m->loops[q].start = l->start; m->loops[q].length = l->length;
              m->loops[q].count = l->count; m->loops[q].xfade = l->xfade;
              m->loops[q].alt = l->alt; m->loops[q].tuning = l->tuning;
            }
          } else if (z->loop_mode > 0) {
            m->loops[0].present = 1; m->loops[0].mode = z->loop_mode;
            m->loops[0].start = z->loop_start;
            m->loops[0].length = z->loop_end >= z->loop_start ? z->loop_end - z->loop_start + 1 : 0;
            m->loops[0].count = z->loop_count;
            m->loops[0].alt = z->alt_loop;
            m->loops[0].tuning = 1.0f;
          }
        }
        if (n->slices) {
          p->slices = n->slices; p->nslices = n->nslices;
          n->slices = NULL; n->nslices = n->capslices = 0;
        }
      }
      p->cc_curves = n->curves; p->ncc_curves = n->ncurves;
      n->curves = NULL; n->ncurves = n->capcurves = 0;
      for (j = 0; j < cnt; j++) {
        KspPresetData *pd = &kf->presets[pi + j];
        pd->scripted = n->scripted ? 1 : 0; pd->part = pidx;
        if (n->nsnaps) {
          NkiSnap *s = &n->snaps[j];
          pd->nrec = s->nrecs;
          if (s->nrecs) {
            pd->recs = malloc((size_t)s->nrecs * sizeof *pd->recs);
            pd->rec_slot = malloc((size_t)s->nrecs * sizeof *pd->rec_slot);
            if (!pd->recs || !pd->rec_slot) { ksp_font_free(kf); return 0; }
            for (i = 0; i < s->nrecs; i++) {
              pd->recs[i] = s->recs[i].text;
              pd->rec_slot[i] = -1;
            }
            { NkiRec *old = s->recs; s->nrecs = 0; s->recs = NULL; s->reccap = 0; free(old); }
          }
        } else if (j == 0 && n->nscript_recs > 0) {
          pd->nrec = n->nscript_recs;
          pd->recs = malloc((size_t)n->nscript_recs * sizeof *pd->recs);
          pd->rec_slot = malloc((size_t)n->nscript_recs * sizeof *pd->rec_slot);
          if (!pd->recs || !pd->rec_slot) { ksp_font_free(kf); return 0; }
          for (i = 0; i < n->nscript_recs; i++) {
            pd->recs[i] = n->script_recs[i].text;
            pd->rec_slot[i] = n->script_recs[i].script;
          }
          { NkiRec *old = n->script_recs; n->nscript_recs = n->capscript_recs = 0; n->script_recs = NULL; free(old); }
        }
      }
    }
    pi += cnt;
  }
  if (kf->nparts == 0) { ksp_font_free(kf); return 0; }
  {
    wchar_t root[NKI_WP], nkr[NKI_WP];
    nki_library_root_w(x->dir, root, NKI_WP);
    kf->patch_dir = nki_slash_dir_w(x->dir);
    kf->library_dir = nki_slash_dir_w(root);
    if (nki_find_nkr(x->dir, root, nkr, NKI_WP)) {
      wchar_t nd[NKI_WP]; wchar_t *sl;
      kf->rc_file = nki_slash_dir_w(nkr);
      if (kf->rc_file) {
        char *s = kf->rc_file; size_t ln = strlen(s);
        if (ln && s[ln - 1] == '/') s[--ln] = 0;
        sl = wcsrchr(nkr, L'\\'); if (!sl) sl = wcsrchr(nkr, L'/');
        if (sl) { wcsncpy(nd, nkr, (size_t)(sl - nkr)); nd[sl - nkr] = 0; }
        else nd[0] = 0;
        kf->rc_dir = nki_slash_dir_w(nd);
      }
    }
    if (!kf->patch_dir || !kf->library_dir) { ksp_font_free(kf); return 0; }
  }
  f->ksp = kf;
  return 1;
}

/* ---- performance views (.nckp): load_performance_view() declares controls in the resource container ---- */

typedef struct { char *d; size_t n, cap; } PvStr;
static void pv_str_add(PvStr *b, const char *s) {
  size_t n = strlen(s);
  if (b->n + n + 1 > b->cap) {
    size_t c = b->cap ? b->cap : 4096;
    while (c < b->n + n + 1) c *= 2;
    char *q = realloc(b->d, c);
    if (!q) return;
    b->d = q; b->cap = c;
  }
  memcpy(b->d + b->n, s, n); b->n += n; b->d[b->n] = 0;
}
static void pv_str_addf(PvStr *b, const char *fmt, ...) {
  char tmp[1024]; va_list ap;
  va_start(ap, fmt); vsnprintf(tmp, sizeof tmp, fmt, ap); va_end(ap);
  pv_str_add(b, tmp);
}

typedef struct PvJVal PvJVal;
typedef struct { char *key; PvJVal *val; } PvJMember;
struct PvJVal {
  int type;                          /* 1 object, 2 array, 3 string, 4 number, 5 bool, 6 null */
  double num; char *str;
  PvJVal **items; PvJMember *mem;
  int n, cap;
};
static void pv_jfree(PvJVal *v) {
  int i;
  if (!v) return;
  if (v->type == 3) free(v->str);
  if (v->type == 1) for (i = 0; i < v->n; i++) { free(v->mem[i].key); pv_jfree(v->mem[i].val); }
  if (v->type == 2) for (i = 0; i < v->n; i++) pv_jfree(v->items[i]);
  free(v->mem); free(v->items); free(v);
}
static PvJVal *pv_jnew(int type) {
  PvJVal *v = calloc(1, sizeof *v);
  if (v) v->type = type;
  return v;
}
static const char *pv_ws(const char *p, const char *end) {
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
  return p;
}
static char *pv_jstr(const char **pp, const char *end) {
  const char *p = *pp; PvStr b = {0};
  if (p >= end || *p != '"') return NULL;
  p++;
  while (p < end && *p != '"') {
    char ch = *p++;
    if (ch == '\\') {
      char e;
      if (p >= end) break;
      e = *p++;
      switch (e) {
        case 'b': ch = '\b'; break; case 'f': ch = '\f'; break; case 'n': ch = '\n'; break;
        case 'r': ch = '\r'; break; case 't': ch = '\t'; break;
        case 'u': {
          unsigned cp = 0; int k;
          for (k = 0; k < 4 && p < end; k++) {
            char h = *p++; cp <<= 4;
            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
          }
          if (cp < 0x80) { char t[2] = {(char)cp, 0}; pv_str_add(&b, t); }
          else { char t[4]; int n = 0; if (cp < 0x800) { t[n++] = (char)(0xc0 | (cp >> 6)); t[n++] = (char)(0x80 | (cp & 63)); }
            else { t[n++] = (char)(0xe0 | (cp >> 12)); t[n++] = (char)(0x80 | ((cp >> 6) & 63)); t[n++] = (char)(0x80 | (cp & 63)); }
            t[n] = 0; pv_str_add(&b, t); }
          continue;
        }
        default: ch = e; break;
      }
    }
    { char t[2] = {ch, 0}; pv_str_add(&b, t); }
  }
  if (p >= end) { free(b.d); return NULL; }
  *pp = p + 1;
  return b.d ? b.d : _strdup("");
}
static PvJVal *pv_jval(const char **pp, const char *end);
static PvJVal *pv_jval(const char **pp, const char *end) {
  const char *p = pv_ws(*pp, end);
  PvJVal *v; int c, i;
  if (p >= end) { *pp = p; return NULL; }
  c = (unsigned char)*p;
  if (c == '{' || c == '[') {
    int obj = c == '{';
    v = pv_jnew(obj ? 1 : 2); if (!v) { *pp = p; return NULL; }
    p++;
    for (;;) {
      p = pv_ws(p, end);
      if (p >= end) { pv_jfree(v); *pp = p; return NULL; }
      if (*p == (obj ? '}' : ']')) { p++; break; }
      if (obj) {
        char *k; PvJVal *x;
        p = pv_ws(p, end); k = pv_jstr(&p, end); if (!k) { pv_jfree(v); *pp = p; return NULL; }
        p = pv_ws(p, end); if (p >= end || *p != ':') { free(k); pv_jfree(v); *pp = p; return NULL; }
        p++; x = pv_jval(&p, end); if (!x) { free(k); pv_jfree(v); *pp = p; return NULL; }
        if (v->n == v->cap) { int nc = v->cap ? v->cap * 2 : 8; PvJMember *nm = realloc(v->mem, (size_t)nc * sizeof *nm);
          if (!nm) { free(k); pv_jfree(x); pv_jfree(v); *pp = p; return NULL; } v->mem = nm; v->cap = nc; }
        v->mem[v->n].key = k; v->mem[v->n].val = x; v->n++;
      } else {
        PvJVal *x = pv_jval(&p, end); if (!x) { pv_jfree(v); *pp = p; return NULL; }
        if (v->n == v->cap) { int nc = v->cap ? v->cap * 2 : 8; PvJVal **ni = realloc(v->items, (size_t)nc * sizeof *ni);
          if (!ni) { pv_jfree(x); pv_jfree(v); *pp = p; return NULL; } v->items = ni; v->cap = nc; }
        v->items[v->n++] = x;
      }
      p = pv_ws(p, end);
      if (p < end && *p == ',') { p++; continue; }
      if (p < end && *p == (obj ? '}' : ']')) { p++; break; }
      pv_jfree(v); *pp = p; return NULL;
    }
    *pp = p; return v;
  }
  if (c == '"') {
    char *s = pv_jstr(&p, end); if (!s) { *pp = p; return NULL; }
    v = pv_jnew(3); if (!v) { free(s); *pp = p; return NULL; }
    v->str = s; *pp = p; return v;
  }
  if (c == 't' && end - p >= 4 && !memcmp(p, "true", 4)) { v = pv_jnew(5); if (v) v->num = 1; *pp = p + 4; return v; }
  if (c == 'f' && end - p >= 5 && !memcmp(p, "false", 5)) { v = pv_jnew(5); if (v) v->num = 0; *pp = p + 5; return v; }
  if (c == 'n' && end - p >= 4 && !memcmp(p, "null", 4)) { *pp = p + 4; return pv_jnew(6); }
  {
    char *ep; double d = strtod(p, &ep);
    if (ep == p || ep > end) { *pp = p; return NULL; }
    v = pv_jnew(4); if (v) v->num = d; *pp = ep; return v;
  }
  (void)i;
}
static const PvJVal *pv_get(const PvJVal *v, const char *key) {
  int i;
  if (!v || v->type != 1 || !key) return NULL;
  for (i = 0; i < v->n; i++) if (!_stricmp(v->mem[i].key, key)) return v->mem[i].val;
  return NULL;
}
static const char *pv_s(const PvJVal *v) { return v && v->type == 3 && v->str ? v->str : ""; }
static double pv_n(const PvJVal *v, double def) { return v && v->type == 4 ? v->num : def; }

static void pv_emit_decls(const PvJVal *ctrl, const char *parent, PvStr *out) {
  const PvJVal *v = pv_get(ctrl, "value"), *kids;
  const char *id = pv_s(pv_get(v, "common") ? pv_get(pv_get(v, "common"), "id") : NULL);
  char path[512];
  int idx = (int)pv_n(pv_get(ctrl, "index"), -1), i, valid = 1;
  if (!v || v->type != 1 || !id[0]) return;
  if (parent && parent[0]) snprintf(path, sizeof path, "%s_%s", parent, id);
  else snprintf(path, sizeof path, "%s", id);
  for (i = 0; path[i]; i++) {
    unsigned char c = (unsigned char)path[i];
    if (!(isalnum(c) || c == '_')) { valid = 0; break; }
  }
  if (valid && path[0] && strlen(path) < 200) {
    if (idx == 0) pv_str_addf(out, "declare ui_panel $%s\n", path);
    else if (idx == 1) pv_str_addf(out, "declare ui_button $%s\n", path);
    else if (idx == 4) pv_str_addf(out, "declare ui_label $%s(1,1)\n", path);
    else if (idx == 5) pv_str_addf(out, "declare ui_level_meter $%s\n", path);
    else if (idx == 6) pv_str_addf(out, "declare ui_menu $%s\n", path);
    else if (idx == 7) {
      const PvJVal *rv = pv_get(v, "value"), *a;
      long long lo = 0, hi = 1000000, def = 0; int hasdef = 0;
      if (rv && rv->type == 1) {
        if ((a = pv_get(rv, "min")) != NULL) lo = (long long)llround(pv_n(a, 0));
        if ((a = pv_get(rv, "max")) != NULL) hi = (long long)llround(pv_n(a, 1000000));
        if ((a = pv_get(rv, "default")) != NULL) { def = (long long)llround(pv_n(a, 0)); hasdef = 1; }
      }
      if (hi < lo) { long long t = lo; lo = hi; hi = t; }
      if (hasdef) pv_str_addf(out, "declare ui_slider $%s(%lld,%lld) := %lld\n", path, lo, hi, def);
      else pv_str_addf(out, "declare ui_slider $%s(%lld,%lld)\n", path, lo, hi);
    } else if (idx == 8) pv_str_addf(out, "declare ui_switch $%s\n", path);
    else if (idx == 9) {
      const PvJVal *steps = pv_get(v, "steps");
      long long total = (long long)llround(pv_n(pv_get(steps, "total"), 0));
      if (total < 1) total = 1;
      pv_str_addf(out, "declare ui_table %%%s[%lld]\n", path, total);
    } else if (idx == 11) {
      const PvJVal *rv = pv_get(v, "value"), *a;
      long long lo = 0, hi = 127, step = 1;
      if (rv && rv->type == 1) {
        if ((a = pv_get(rv, "min")) != NULL) lo = (long long)llround(pv_n(a, 0));
        if ((a = pv_get(rv, "max")) != NULL) hi = (long long)llround(pv_n(a, 127));
      }
      pv_str_addf(out, "declare ui_value_edit $%s(%lld,%lld,%lld)\n", path, lo, hi, step);
    } else if (idx == 14) {
      const PvJVal *cur = pv_get(v, "cursors");
      int nc = cur && cur->type == 2 && cur->n > 0 ? cur->n : 1;
      pv_str_addf(out, "declare ui_xy ?%s[%d]\n", path, nc * 2);
    }
  }
  kids = pv_get(v, "controls");
  if (kids && kids->type == 2)
    for (i = 0; i < kids->n; i++) pv_emit_decls(kids->items[i], path, out);
}

static char *nki_perf_view_json(Nki *n, const char *fname, size_t *outlen) {
  wchar_t root[NKI_WP], nkrw[NKI_WP], cand[NKI_WP];
  char *nkr; int len = 0; char err[160]; unsigned char *data = NULL;
  const char *nm = fname; char leaf[256];
  if (!n || !fname || !fname[0]) return NULL;
  { const char *s = fname, *b = fname; for (; *s; s++) if (*s == '/' || *s == '\\') b = s + 1; nm = b; }
  nki_library_root_w(n->dir, root, NKI_WP);
  if (nki_find_nkr(n->dir, root, nkrw, NKI_WP)) {
    nkr = nki_narrow(nkrw);
    if (nkr) {
      data = sf_nkr_read_file(nkr, "Resources/performance_view", fname, &len, err, sizeof err);
      free(nkr);
      if (data && len > 0) { *outlen = (size_t)len; return (char *)data; }
      free(data);
    }
  }
  /* loose fallbacks: beside the NKI, or under the library's Resources/performance_view */
  snprintf(leaf, sizeof leaf, "%s", nm);
  if (!strstr(leaf, ".")) { size_t l = strlen(leaf); snprintf(leaf + l, sizeof leaf - l, ".nckp"); }
  {
    wchar_t lib[NKI_WP]; char *out = NULL;
    nki_library_root_w(n->dir, lib, NKI_WP);
    if (swprintf(cand, NKI_WP, L"%ls%hs", n->dir, leaf) > 0) out = nki_read_file(cand, NKI_MAX_FILE, outlen, err, sizeof err);
    if (!out && swprintf(cand, NKI_WP, L"%lsResources\\performance_view\\%hs", n->dir, leaf) > 0)
      out = nki_read_file(cand, NKI_MAX_FILE, outlen, err, sizeof err);
    if (!out && swprintf(cand, NKI_WP, L"%ls\\Resources\\performance_view\\%hs", lib, leaf) > 0)
      out = nki_read_file(cand, NKI_MAX_FILE, outlen, err, sizeof err);
    return out;
  }
  (void)fname;
}

static void nki_apply_perf_views(Nki *n) {
  int si, i;
  if (!n) return;
  if (n->nparts > 0) { for (i = 0; i < n->nparts; i++) nki_apply_perf_views(&n->parts[i]); return; }
  for (si = 0; si < n->nscripts; si++) {
    char *src = n->scripts[si], *hit, *q, *fname = NULL;
    size_t cut, flen;
    char filebuf[256];
    if (!src) continue;
    hit = NULL;
    for (q = src; *q; q++) if (!_strnicmp(q, "load_performance_view", 21)) { hit = q; break; }
    if (!hit) continue;
    q = hit + 21;
    while (*q == ' ' || *q == '\t') q++;
    if (*q != '(') continue;
    q++;
    while (*q && *q != '"') q++;
    if (*q != '"') continue;
    q++;
    { size_t k = 0; while (*q && *q != '"' && k + 1 < sizeof filebuf) filebuf[k++] = *q++; filebuf[k] = 0; }
    if (!filebuf[0]) continue;
    fname = filebuf;
    {
      size_t jlen = 0; char *json = nki_perf_view_json(n, fname, &jlen), *z;
      PvStr out = {0}; const PvJVal *root, *pv, *controls;
      const char *p, *end;
      if (!json || jlen == 0) { free(json); continue; }
      for (p = json; p < json + jlen && (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t' || (unsigned char)*p == 0xef ||
           (unsigned char)*p == 0xbb || (unsigned char)*p == 0xbf); p++);
      z = malloc(jlen + 1); if (!z) { free(json); continue; }
      memcpy(z, json, jlen); z[jlen] = 0; free(json);
      end = z + jlen;
      p = z;
      root = pv_jval(&p, end);
      if (root && root->type == 1) {
        pv = pv_get(root, "value"); if (pv) pv = pv_get(pv, "performanceView");
        controls = pv ? pv_get(pv, "controls") : NULL;
        if (controls && controls->type == 2)
          for (i = 0; i < controls->n; i++) pv_emit_decls(controls->items[i], "", &out);
      }
      pv_jfree(root); free(z);
      if (!out.d || !out.d[0]) { free(out.d); continue; }
      /* insert the generated declarations right after the load_performance_view line */
      q = hit; while (*q && *q != '\n') q++; cut = (size_t)(q - src) + (*q == '\n' ? 1 : 0);
      {
        size_t slen = strlen(src), dn = strlen(out.d);
        char *ns = malloc(slen + dn + 2);
        if (!ns) { free(out.d); continue; }
        memcpy(ns, src, cut);
        memcpy(ns + cut, out.d, dn);
        memcpy(ns + cut + dn, src + cut, slen - cut + 1);
        free(src); n->scripts[si] = ns;
      }
      free(out.d); flen = 0; (void)flen;
    }
  }
}

/* Compile the KSP sources read into one NKI program (a single instrument or one multi part). Snapshots that
   carry static articulation-slot state keep using the older slot importer instead. */
static void nki_compile_scripts(Nki *n, int legacy) {
  char kerr[200];
  int si, okall = 1, ncomp;
  if (!n || n->nscripts <= 0 || n->nprogs > 0) return;
  ncomp = n->nscripts < KSP_MAX_SCRIPT_SLOTS ? n->nscripts : KSP_MAX_SCRIPT_SLOTS;
  if (legacy) return;
  n->progs = calloc((size_t)ncomp, sizeof *n->progs);
  if (n->progs) {
    for (si = 0; si < ncomp; si++) {
      KspProg *pr = ksp_compile(n->scripts[si], kerr, sizeof kerr);
      if (!pr) { okall = 0; break; }
      n->progs[n->nprogs++] = pr;
    }
  } else okall = 0;
  if (okall && n->nprogs > 0) n->scripted = 1;
  else {
    for (si = 0; si < n->nprogs; si++) ksp_prog_free(n->progs[si]);
    free(n->progs); n->progs = NULL; n->nprogs = 0;
    n->ksp_failed = 1;
  }
}

int sf_parse_nki(SmpFont *f, const char *path, int (*cancel)(void *), void *carg, char *why, int wcap) {
  Nki x; wchar_t *full = NULL, *slash; char *data = NULL, *xml = NULL; size_t len = 0, xml_len = 0; int ok = 0;
  int is_snap = 0; char basebuf[1024]; const char *load_path = path;
  memset(&x, 0, sizeof x);
  x.clip_lok = x.clip_hik = x.clip_lov = x.clip_hiv = -1;
  { int j; for (j = 0; j < 128; j++) x.cc_init[j] = -1; }
  x.cancel = cancel; x.carg = carg;
  why[0] = 0;
  {
    const char *dot = path ? strrchr(nki_base(path), '.') : NULL;
    if (dot && !_stricmp(dot, ".nksn")) {
      is_snap = 1;
      if (!snap_find_base(path, basebuf, sizeof basebuf, why, wcap)) goto done;
      load_path = basebuf;
    }
  }
  {
    const char *b = nki_base(load_path), *dot = strrchr(b, '.');
    size_t n = dot ? (size_t)(dot - b) : strlen(b);
    if (n >= sizeof x.fallback_name) n = sizeof x.fallback_name - 1;
    memcpy(x.fallback_name, b, n); x.fallback_name[n] = 0;
    nki_copy(x.name, sizeof x.name, x.fallback_name);
  }
  full = sf_full_path(load_path);
  if (!full) { snprintf(why, (size_t)wcap, "it can't be read"); goto done; }
  wcsncpy(x.dir, full, NKI_WP - 1); x.dir[NKI_WP - 1] = 0;
  slash = wcsrchr(x.dir, L'\\');
  if (slash) slash[1] = 0; else x.dir[0] = 0;
  data = nki_read_file(full, NKI_MAX_FILE, &len, why, wcap);
  if (!data) goto done;
  if (len >= 16 && !memcmp(data + 12, "hsin", 4)) {
    if (!parse_k5(&x, (const uint8_t *)data, len, why, wcap)) {
      if (strstr(why, "encrypted")) {
        snprintf(why, (size_t)wcap, "%s is encrypted; Samplosis can't read protected Kontakt libraries", nki_base(load_path));
        ok = -1;
      }
      goto done;
    }
  } else if (k4_is_compact((const uint8_t *)data, len)) {
    if (!parse_k4_compact(&x, (const uint8_t *)data, len, full, why, wcap)) goto done;
  } else if (fc_is_mtd((const uint8_t *)data, len)) {
    if (!parse_fc_mtd(&x, (const uint8_t *)data, len, full, why, wcap)) goto done;
  } else {
    xml = k2_inflate((const uint8_t *)data, len, &xml_len);
    if (xml) {
      if (xml_has_niss(xml, xml_len)) {
        if (!parse_k1(&x, xml, xml_len, why, wcap)) goto done;
      } else {
        if (!parse_k2(&x, xml, xml_len, why, wcap)) goto done;
        if (!k2_embedded_samples(&x, (const uint8_t *)data, len, full, why, wcap)) goto done;
      }
    } else {
      /* some very old files are plain XML */
      size_t scan = len < 4096 ? len : 4096, i; int xmlhead = 0;
      for (i = 0; i + 4 <= scan; i++) if (!memcmp(data + i, "<K2_", 4)) { xmlhead = 1; break; }
      if (!xmlhead) { snprintf(why, (size_t)wcap, "it has no readable Kontakt data"); goto done; }
      if (!parse_k2(&x, data, len, why, wcap)) goto done;
    }
  }
  if (is_snap) {
    wchar_t *sfull = sf_full_path(path); char nm[64]; int added = 0;
    if (sfull) {
      snap_display_name(sfull, nm, sizeof nm);
      added = nki_add_snapshot_file(&x, sfull, nm, why, wcap);
      free(sfull);
    } else snprintf(why, (size_t)wcap, "its snapshot can't be read");
    if (!added) goto done;
  } else if (x.nparts == 0) {
    nki_discover_snapshots(&x);
  }
  if (cancel && cancel(carg)) { snprintf(why, (size_t)wcap, "cancelled"); goto done; }
  nki_apply_perf_views(&x);
  {
    int legacy = 0, any_scripted = 0, any_ksp = 0, pi;
    for (int si = 0; si < x.nsnaps; si++) if (x.snaps[si].has_state) legacy = 1;
    if (x.nparts > 0) {
      for (pi = 0; pi < x.nparts; pi++) nki_compile_scripts(&x.parts[pi], 0);
    } else {
      nki_compile_scripts(&x, legacy);
    }
    any_ksp = x.scripted || x.ninit_eps > 0;
    any_scripted = x.scripted;
    for (pi = 0; pi < x.nparts; pi++) {
      if (x.parts[pi].scripted) any_scripted = 1;
      if (x.parts[pi].scripted || x.parts[pi].ninit_eps > 0) any_ksp = 1;
    }
    x.scripted = any_scripted;
    ok = sfz_build(f, path, feed_nki, &x, cancel, carg, why, wcap);
    if (ok > 0 && any_ksp) { if (!nki_make_ksp_font(f, &x)) { ok = 0; snprintf(why, (size_t)wcap, "out of memory"); } }
  }
  if (ok == 0 && !strcmp(why, "it has no regions with samples")) snprintf(why, (size_t)wcap, "it has no samples to play");
done:
  free(data); free(xml); free(full);
  nki_free(&x);
  return ok;
}
