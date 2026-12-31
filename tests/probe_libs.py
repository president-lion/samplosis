#!/usr/bin/env python3
"""Lightweight probes over a small, curated set of real Kontakt libraries.

Run from the repository root:  python tests/probe_libs.py
List the cases:                  python tests/probe_libs.py --list
Run selected cases:              python tests/probe_libs.py --only harmonica --only hegalong
Use --strict to fail when a configured library is missing.

Each case opens one library/preset, renders a held note followed by note-off, and checks for
open/apply/render errors, silence, note-off-only sound, late onset, non-finite samples and
clipping. Missing libraries are skipped unless --strict is given.
"""
from __future__ import annotations

import argparse
import ctypes
import glob
import os
import shutil
import sys
import tempfile
import time
from dataclasses import dataclass, field

import numpy as np
import soundfile as sf

RATE = 48000.0
BLOCK = 256
SILENCE_FLOOR = 1e-5


@dataclass(frozen=True)
class Target:
    name: str
    pattern: str
    preset: int = 0
    note: int = 60
    hold_ms: int = 800
    tail_ms: int = 400
    max_onset_ms: float = 400.0
    max_peak: float = 1.0
    description: str = ""


@dataclass
class Analysis:
    failures: list[str] = field(default_factory=list)
    peak: float = 0.0
    rms: float = 0.0
    hold_peak: float = 0.0
    tail_peak: float = 0.0
    onset_ms: float | None = None
    clipped_samples: int = 0
    nonfinite_samples: int = 0


@dataclass
class ProbeResult:
    target: Target
    path: str
    failures: list[str] = field(default_factory=list)
    seconds: float = 0.0
    presets: int = -1
    ignored_count: int = 0
    ignored: str = ""
    problem: str = ""
    ui: int = -1
    voices: int = -1
    peak: float = 0.0
    rms: float = 0.0
    hold_peak: float = 0.0
    tail_peak: float = 0.0
    onset_ms: float | None = None
    clipped_samples: int = 0
    nonfinite_samples: int = 0
    error: str = ""


# Curated coverage of format and runtime corners: K5/K8 scripts, NCKP/UI-CC, NCW/NKX,
# old XML and XML monoliths, compact K4.2, FC MTD, embedded/protected resources, sends and IRs.
DEFAULT_TARGETS = [
    Target("harmonica", r"D:\musiclibs\Chris Hein Harmonica 1.0\Instruments\CH-Harmonica Full.nki",
           description="K5 scripted NCW, IR sends, external shaper curves"),
    Target("hegalong", r"D:\musiclibs\*\Instruments\Hegalong.nki",
           description="NCKP performance view and MIDI-learned UI CCs"),
    Target("cloud_guitar", r"D:\musiclibs\*\Cloud Guitar.nki",
           description="scripted sends, effects and controls"),
    Target("friedlander", r"D:\musiclibs\Friedlander Violin\Instruments\Signor Paganini Solo Violin\Signor Paganini Solo Violin.nki",
           description="scripted envelopes, groups and EQ"),
    Target("siel_backwards", r"D:\musiclibs\Synth Magic SIEL PX\Instrument\Presets\Backwards.nki",
           description="K5 scripted saved sends and insert FX"),
    Target("oblique", r"D:\musiclibs\Synth Magic 8 Oblique S\Synth Magic 8 OBLIQUE S.nki",
           description="scripted filter controls"),
    Target("piano_uno", r"D:\kontakt8\Kontakt 8\Content\Presets\Piano Uno\Instruments\Piano Uno.nki",
           description="K8 script, EQ and effects"),
    Target("modality", r"E:\samplepacks\sfz\hq-extra\SampleScienceVortexSoundWavesv2Free\SampleScienceVortexSoundWavesv2Free\Kontakt 5\1980 Modality.nki",
           description="K5 compact script, case-insensitive variables"),
    Target("organic_hits", r"E:\samplepacks\Devastator Breakout Pro\Instruments\01. HITS\01. Organic Hits.nki",
           description="large legacy KSP script"),
    Target("leviathan_bass", r"E:\samplepacks\Black Octopus - Leviathan*\Tonal - Multisampled bass\+Lev_Bass_21st_Century_Bite.nki",
           description="compact K4.2 with external samples"),
    Target("hideaway_k3", r"D:\musiclibs\Hideaway Studio Freebies\DIY Tube Harpsichord\DIY Tube Harpsichord.nki",
           description="Kontakt 3 monolith with embedded WAVs"),
    Target("hideaway_k4", r"D:\musiclibs\Hideaway Studio Freebies\Fairlight Series II Choral 5\Fairlight Series II Choral 5.nki",
           description="compact K4.2 monolith"),
    Target("hideaway_nkm", r"D:\musiclibs\Hideaway Studio Freebies\Cinema Strings\Hideaway Studio - Cinema Strings.nkm",
           description="compact K4.2 multi"),
    Target("warm_pentode", r"D:\musiclibs\Hideaway Studio Freebies\Warm Pentode Brass\HIDEAWAY STUDIO Warm Pentode Brass.nki",
           description="compact K4.2 monolith with saved FX"),
    Target("kalimba", r"D:\musiclibs\Bigcat Kalimba\Kalimba.nki",
           description="FC MTD single-file container"),
    Target("anasynth", r"D:\musiclibs\Humanworkshop HWS Kontakt Instruments Pack 01\AnaSynth\anasynth.nki",
           description="old XML scripted instrument"),
    Target("arabflutist", r"D:\musiclibs\Humanworkshop HWS Kontakt Instruments Pack 01\ArabFlutist\arabflutist.nki",
           description="old XML scripted instrument"),
    Target("jazz_funk", r"D:\musiclibs\Orange Tree Samples Jazz Funk Kit\Jazz Funk Kit.nki",
           description="old XML monolith kit"),
    Target("for_effect", r"E:\samplepacks\sfz\publicsamples-synths\publicsamples__Akai-AX80\Kontakt\ForEffect.nki",
           description="saved insert delay with wet-only zero output gain"),
    Target("em25_frontend", r"E:\samplepacks\sfz\publicsamples-synths\publicsamples__Elektronika-EM-25-K6\EM25 FrontEnd XL.nki",
           description="saved wet/dry insert effects"),
    Target("alarms_tenet", r"E:\samplepacks\Devastator Breakout Pro\Instruments\07. ALARMS\04. Alarms - Full Spectrum (Tenet Pulse Mode).nki",
           note=36, description="scripted group filter cutoff table and rhythm sequencer"),
    Target("squares_juno", r"E:\samplepacks\sfz\publicsamples-synths\publicsamples__Roland-Alpha-Juno\Kontakt\Square\Squares.nki",
           note=24, description="low-keyed samples with a shifted playable range"),
    Target("casio_modular", r"E:\samplepacks\sfz\publicsamples-synths\publicsamples__Casio-HT700-Waveform-Library\Modular Filter\ht700-00 Disting Resonator.nki",
           description="samples in a similarly named sibling category folder"),
    Target("drones_preserves", r"E:\samplepacks\sfz\publicsamples-synths\publicsamples__Drones\Kontakt\Computers Preserves.nki",
           description="sample name with characters Windows filenames cannot hold"),
]


def resolve_pattern(pattern: str) -> str | None:
    """First existing file matching a glob pattern, sorted, or None."""
    matches = sorted(p for p in glob.glob(os.path.expandvars(os.path.expanduser(pattern))) if os.path.isfile(p))
    return os.path.normpath(matches[0]) if matches else None


def analyze_render(samples, rate: float, hold_ms: float, max_onset_ms: float = 400.0,
                   max_peak: float = 1.0) -> Analysis:
    """Check a note-on/note-off render for common playback failures."""
    x = np.asarray(samples)
    if x.ndim == 1:
        x = x[:, None]
    a = Analysis()
    if x.size == 0:
        a.failures.append("SILENT")
        return a
    a.nonfinite_samples = int((~np.isfinite(x)).sum())
    clean = np.nan_to_num(x, copy=True, nan=0.0, posinf=0.0, neginf=0.0).astype(np.float64)
    mag = np.abs(clean).max(axis=1)
    a.peak = float(mag.max())
    a.rms = float(np.sqrt(np.mean(clean * clean)))
    hold_frames = min(len(mag), max(0, int(round(hold_ms * rate / 1000.0))))
    a.hold_peak = float(mag[:hold_frames].max()) if hold_frames else 0.0
    a.tail_peak = float(mag[hold_frames:].max()) if hold_frames < len(mag) else 0.0
    a.clipped_samples = int((np.abs(clean) > max_peak).sum())
    threshold = max(SILENCE_FLOOR, a.peak * 0.01)
    if a.peak > SILENCE_FLOOR:
        idx = np.flatnonzero(mag > threshold)
        if len(idx):
            a.onset_ms = float(idx[0] * 1000.0 / rate)

    if a.nonfinite_samples:
        a.failures.append("NAN")
    if a.peak <= SILENCE_FLOOR:
        a.failures.append("SILENT")
    else:
        if a.hold_peak <= SILENCE_FLOOR and a.tail_peak > SILENCE_FLOOR:
            a.failures.append("NOTE-OFF-ONLY")
        elif a.onset_ms is not None and a.onset_ms > max_onset_ms:
            a.failures.append("LATE")
        if a.peak > max_peak:
            a.failures.append("CLIP")
    return a


def bind_library(path: str):
    """Load the plugin and declare the small C API used here."""
    dll = ctypes.CDLL(path)
    vp, cp, ci, cl, cd = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_long, ctypes.c_double
    sigs = (
        ("smp_sf_open", vp, [cp, cp, ci]), ("smp_sf_close", None, [vp]),
        ("smp_sf_preset_count", ci, [vp]), ("smp_sf_ignored", ci, [vp, cp, ci]),
        ("smp_sf_problem", cp, [vp]),
        ("smp_sf_preset_info", ci, [vp, ci, ctypes.POINTER(ci), ctypes.POINTER(ci), cp, ci]),
        ("smp_synth_new", vp, [cd, ci]), ("smp_synth_free", None, [vp]),
        ("smp_synth_script_apply", ci, [vp, cp, cp, ci]),
        ("smp_synth_render_test", ci, [vp, cp, cl, ci, cp, ci]),
        ("smp_synth_voices", ci, [vp, ctypes.POINTER(ci)]),
        ("smp_synth_ksp_ui_count", ci, [vp]),
    )
    for name, restype, argtypes in sigs:
        fn = getattr(dll, name)
        fn.restype = restype
        fn.argtypes = argtypes
    return dll


def probe_target(dll, target: Target, path: str, workdir: str) -> ProbeResult:
    t0 = time.perf_counter()
    r = ProbeResult(target=target, path=path)
    err = ctypes.create_string_buffer(2048)
    f = dll.smp_sf_open(path.encode("utf-8"), err, 2048)
    if not f:
        r.error = err.value.decode("utf-8", "replace")
        r.failures.append("OPEN")
        r.seconds = time.perf_counter() - t0
        return r
    bank = program = 0
    try:
        r.presets = int(dll.smp_sf_preset_count(f))
        ib = ctypes.create_string_buffer(2048)
        r.ignored_count = int(dll.smp_sf_ignored(f, ib, 2048))
        r.ignored = ib.value.decode("utf-8", "replace")
        prob = dll.smp_sf_problem(f)
        r.problem = prob.decode("utf-8", "replace") if prob else ""
        if 0 <= target.preset < r.presets:
            cb = ctypes.c_int(); cp = ctypes.c_int(); nm = ctypes.create_string_buffer(256)
            dll.smp_sf_preset_info(f, target.preset, ctypes.byref(cb), ctypes.byref(cp), nm, 256)
            bank, program = cb.value, cp.value
    finally:
        dll.smp_sf_close(f)
    if r.problem:
        r.failures.append("PROBLEM")
    if r.presets <= 0 or target.preset >= r.presets:
        r.failures.append("PRESET")
        r.error = "preset %d unavailable (library has %d)" % (target.preset, r.presets)
        r.seconds = time.perf_counter() - t0
        return r

    s = dll.smp_synth_new(RATE, BLOCK)
    if not s:
        r.failures.append("SYNTH")
        r.error = "smp_synth_new failed"
        r.seconds = time.perf_counter() - t0
        return r
    try:
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset %d %d\nsf_used %d:%d\n'
                 % (path, bank, program, bank, program)).encode("utf-8")
        rc = dll.smp_synth_script_apply(s, state, err, 2048)
        if rc != 0:
            r.failures.append("APPLY")
            r.error = err.value.decode("utf-8", "replace")
            return r
        frames = int(round((target.hold_ms + target.tail_ms) * RATE / 1000.0))
        hold_frames = int(round(target.hold_ms * RATE / 1000.0))
        events = "midi 144 %d 100 0\nmidi 128 %d 0 %d\n" % (target.note, target.note, hold_frames)
        out = os.path.join(workdir, "probe_%s.wav" % target.name)
        rc = dll.smp_synth_render_test(s, events.encode("utf-8"), frames, BLOCK, out.encode("utf-8"), 0)
        if rc != 0:
            r.failures.append("RENDER")
            r.error = "render rc=%d" % rc
            return r
        r.ui = int(dll.smp_synth_ksp_ui_count(s))
        v = ctypes.c_int()
        r.voices = int(dll.smp_synth_voices(s, ctypes.byref(v)))
        x, rate = sf.read(out, dtype="float32", always_2d=True)
        a = analyze_render(x, float(rate), target.hold_ms, target.max_onset_ms, target.max_peak)
        r.failures.extend(a.failures)
        r.peak, r.rms = a.peak, a.rms
        r.hold_peak, r.tail_peak = a.hold_peak, a.tail_peak
        r.onset_ms = a.onset_ms
        r.clipped_samples, r.nonfinite_samples = a.clipped_samples, a.nonfinite_samples
    finally:
        dll.smp_synth_free(s)
        r.seconds = time.perf_counter() - t0
    return r


def _work_parent() -> str | None:
    if os.environ.get("SAMPLOSIS_PROBE_WORKDIR"):
        p = os.environ["SAMPLOSIS_PROBE_WORKDIR"]
        os.makedirs(p, exist_ok=True)
        return p
    for p in (r"E:\pypy\build", r"E:\scratch"):
        if os.path.isdir(p):
            return p
    return None


def _format_result(r: ProbeResult) -> str:
    if r.failures:
        status = "FAIL"
        fail = " [" + ",".join(r.failures) + "]"
    else:
        status = "OK  "
        fail = ""
    onset = "-" if r.onset_ms is None else "%.1fms" % r.onset_ms
    ign = ("%d:%s" % (r.ignored_count, r.ignored)) if r.ignored_count else "0"
    line = ("%-4s %-15s %5.1fs pk=%.4f rms=%.4f hold=%.4f tail=%.4f onset=%-7s ui=%d voices=%d ign=%s%s"
            % (status, r.target.name, r.seconds, r.peak, r.rms, r.hold_peak, r.tail_peak,
               onset, r.ui, r.voices, ign, fail))
    if r.error:
        line += " err=" + r.error.replace("\n", " ")[:160]
    return line


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--only", action="append", default=[], metavar="NAME",
                    help="probe only targets whose name contains NAME (repeatable)")
    ap.add_argument("--list", action="store_true", help="list targets and exit")
    ap.add_argument("--strict", action="store_true", help="treat missing library files as failures")
    ap.add_argument("--dll", default=os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                                                  "samplosis.clap"))
    args = ap.parse_args(argv)
    targets = [t for t in DEFAULT_TARGETS
               if not args.only or any(tok.lower() in t.name.lower() for tok in args.only)]
    if args.list:
        for t in targets:
            p = resolve_pattern(t.pattern)
            print("%-15s %-8s %s%s" % (t.name, "found" if p else "missing", t.description,
                                       ("\n  " + p) if p else ""))
        return 0
    if not targets:
        print("no probe targets matched", file=sys.stderr)
        return 2
    parent = _work_parent()
    workdir = tempfile.mkdtemp(prefix="samplosis_probe_", dir=parent)
    os.environ["SAMPLOSIS_SETTINGS"] = os.path.join(workdir, "settings.ini")
    t0 = time.perf_counter()
    failures = missing = probed = 0
    try:
        dll = bind_library(args.dll)
        for t in targets:
            path = resolve_pattern(t.pattern)
            if not path:
                print("SKIP %-15s missing: %s" % (t.name, t.pattern))
                missing += 1
                continue
            r = probe_target(dll, t, path, workdir)
            print(_format_result(r), flush=True)
            probed += 1
            if r.failures:
                failures += 1
    finally:
        shutil.rmtree(workdir, ignore_errors=True)
    print("summary: %d probed, %d ok, %d failed, %d skipped, %.1fs"
          % (probed, probed - failures, failures, missing, time.perf_counter() - t0))
    return 1 if failures or (args.strict and missing) else 0


if __name__ == "__main__":
    raise SystemExit(main())
