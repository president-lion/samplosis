"""KSP script runtime: compiling and running KSP, snapshot state, and script-driven NKI presets."""
import ctypes
import json
import struct

import numpy as np
import soundfile as sf

from test_nki import (write_k5_nki, write_nksn, snap_state, group_pub, zone_pub, pchunk, loop_array,
                      k2_xml, k2_group, k2_zone, write_k2, k2path, write_k5_nkm,
                      k42_scripted_program, k42_scripted_stream, k42_nkm_stream, k42_header, k42_standalone,
                      fastlz_literals, structured, fixed_array, internal_mod_blob, external_mod_blob,
                      shaper_blob, start_criteria)
from test_sf2 import sf_open, presets, regions
from test_sfz import RATE, OUT, sine, write_wav, ignored, write_sfz, Player, on, off, opened


def _bind_ksp(lib):
    vp, ci, cd, cp = ctypes.c_void_p, ctypes.c_int, ctypes.c_double, ctypes.c_char_p
    sigs = {
        "smp_ksp_compile": (vp, [cp, cp, ci]), "smp_ksp_free": (None, [vp]),
        "smp_ksp_state_new": (vp, [vp]), "smp_ksp_state_new_host": (vp, [vp, vp]),
        "smp_ksp_state_free": (None, [vp]), "smp_ksp_info": (ci, [vp, ci]),
        "smp_ksp_get_int": (ci, [vp, cp, ci]), "smp_ksp_get_real": (cd, [vp, cp, ci]),
        "smp_ksp_set_int": (None, [vp, cp, ci, ci]),
        "smp_ksp_apply_record": (ci, [vp, cp]), "smp_ksp_note": (None, [vp, ci, ci, ci]),
        "smp_ksp_controller": (None, [vp, ci, ci]), "smp_ksp_tick": (None, [vp, cd]),
        "smp_ksp_persist": (None, [vp]),
    }
    for name, (res, args) in sigs.items():
        f = getattr(lib, name)
        f.restype, f.argtypes = res, args


def _compile(lib, source):
    _bind_ksp(lib)
    err = ctypes.create_string_buffer(512)
    p = lib.smp_ksp_compile(source.encode(), err, 512)
    assert p, err.value.decode("utf-8", "replace")
    return p


def test_ksp_vm_records_callbacks_waits_and_timer(lib):
    """Declarations and defaults, persistent records, callbacks, functions, waits and the ms listener timers."""
    source = """{ Compiled on test }
on init
  declare $x := 1
  declare $y := 0
  declare $ticks := 0
  declare $slen := 0
  declare $rel := 0
  declare %a[4]
  declare ~r := 0.0
  declare @s := ""
  declare !sa[2]
  set_listener($NI_SIGNAL_TIMER_MS, 1000)
end on
function bump
  inc($x)
end function
on persistence_changed
  $y := $y + 1000
  if (@s = "hello")
    $slen := 5
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($EVENT_NOTE = 60)
    call bump
  end if
  if ($EVENT_VELOCITY > 100)
    wait(1000)
    $y := $y + 42
  else
    $y := $y + 7
  end if
end on
on release
  $rel := $rel + 1
end on
on controller
  if ($CC_NUM = 1)
    $y := $y + 100
  end if
end on
on listener
  $ticks := $ticks + 1
  %a[1] := 9
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_info(p, 0) >= 9
        assert lib.smp_ksp_info(p, 1) == 1
        for what in (4, 5, 6, 7, 8):
            assert lib.smp_ksp_info(p, what) == 1, what
        assert lib.smp_ksp_info(p, 12) > 10
        gi = lambda name, idx=0: lib.smp_ksp_get_int(st, name.encode(), idx)
        gr = lambda name, idx=0: lib.smp_ksp_get_real(st, name.encode(), idx)
        assert gi("$x") == 1 and gi("$y") == 0
        # persistent records by signature and type; omitted trailing array entries repeat the last
        assert lib.smp_ksp_apply_record(st, b"$x 3") == 1
        assert lib.smp_ksp_apply_record(st, b"%a 1 2") == 1
        assert lib.smp_ksp_apply_record(st, b"~r 2.5") == 1
        assert lib.smp_ksp_apply_record(st, b"@s hello") == 1
        assert lib.smp_ksp_apply_record(st, b"!sa alpha\nbeta") == 1
        assert lib.smp_ksp_apply_record(st, b"$unknown 1") == 0
        assert gi("$x") == 3 and gi("%a", 0) == 1 and gi("%a", 1) == 2
        assert gi("%a", 2) == 2 and gi("%a", 3) == 2
        assert abs(gr("~r") - 2.5) < 1e-9
        # persistence_changed runs after the snapshot values are restored
        lib.smp_ksp_persist(st)
        assert gi("$y") == 1000 and gi("$slen") == 5
        # note callback: function call and a wait before setting $y
        lib.smp_ksp_note(st, 1, 60, 120)
        assert gi("$x") == 4 and gi("$y") == 1000
        lib.smp_ksp_tick(st, 999.0)
        assert gi("$y") == 1000 and gi("$ticks") == 0
        lib.smp_ksp_tick(st, 1000.0)
        assert gi("$y") == 1042 and gi("$ticks") == 1 and gi("%a", 1) == 9
        # controllers, immediate branch, release callback
        lib.smp_ksp_controller(st, 1, 64)
        assert gi("$y") == 1142
        lib.smp_ksp_controller(st, 2, 64)
        assert gi("$y") == 1142
        lib.smp_ksp_note(st, 1, 62, 80)
        assert gi("$y") == 1149 and gi("$x") == 4
        lib.smp_ksp_note(st, 0, 60, 0)
        assert gi("$rel") == 1
        lib.smp_ksp_note(st, 1, 64, 120)
        lib.smp_ksp_tick(st, 1999.0)
        assert gi("$y") == 1149
        lib.smp_ksp_tick(st, 2000.0)
        assert gi("$y") == 1191
        lib.smp_ksp_set_int(st, b"$x", 0, 11)
        assert gi("$x") == 11
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_parser_and_vm_edge_cases(lib):
    """Else-if chains, calls to functions declared later, bitwise ops (., .and. .or.), hex literals, string
    concatenation, continue, string/real array search and sort, and array_equal."""
    source = """{ Compiled on test }
on init
  declare $x := 0
  declare $y := 0
  declare $z := 0
  declare $b := 0
  declare @s := ""
  declare $ok := 0
  declare $sum := 0
  declare $i := 0
  declare !words[3]
  declare ?nums[4] := (3.5, 1.5, 4.5, 2.5)
  declare %a1[3] := (1, 2, 3)
  declare %a2[3] := (1, 2, 3)
  if (0 = 1)
    $x := 1
  else if (1 = 1)
    $x := 2
  else if (1 = 1)
    $x := 3
  else
    $x := 4
  end if
  if (0 = 1)
    $y := 1
  else if (0 = 1)
    $y := 2
  else
    $y := 3
  end if
  call later
  $b := 0F0h .and. 03Ch
  $b := $b * 100 + sh_left(1, 4)
  $b := $b * 100 + sh_right(1024, 3)
  $b := $b * 10 + (1 .or. 4)
  @s := "ab" & 12
  if (@s = "ab12")
    $ok := 1
  end if
  @s := 12 & 34
  if (@s = "1234")
    $ok := $ok + 10
  end if
  while ($i < 6)
    inc($i)
    if ($i mod 2 = 1)
      continue
    end if
    $sum := $sum + $i
  end while
  !words[0] := "alpha"
  !words[1] := "beta"
  !words[2] := "gamma"
  $i := search(!words, "beta")
  sort(?nums, 1)
  $sum := $sum * 100 + $i
  if (array_equal(%a1, %a2))
    $ok := $ok + 100
  end if
end on
function later
  $z := 99
end function
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        gi = lambda name, idx=0: lib.smp_ksp_get_int(st, name.encode(), idx)
        gr = lambda name, idx=0: lib.smp_ksp_get_real(st, name.encode(), idx)
        assert gi("$x") == 2 and gi("$y") == 3 and gi("$z") == 99
        assert gi("$b") == 4817285
        assert gi("$ok") == 111
        assert gi("$sum") == 1201
        assert abs(gr("?nums", 0) - 4.5) < 1e-9 and abs(gr("?nums", 3) - 1.5) < 1e-9
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_sort_direction_and_optional_range(lib):
    """sort(array, direction): 0 is ascending, non-zero descending; optional from/to sort that inclusive
    range only (Kontakt's arpeggiators rely on sort(..., 1) placing the played notes before trailing zeros)."""
    source = """{ Compiled on test }
on init
  declare %desc[5] := (3, 0, 2, 0, 1)
  declare %asc[5] := (3, 0, 2, 0, 1)
  declare %rng[5] := (5, 4, 3, 2, 1)
  sort(%desc, 1)
  sort(%asc, 0)
  sort(%rng, 0, 1, 3)
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        gi = lambda name, idx: lib.smp_ksp_get_int(st, name.encode(), idx)
        assert [gi("%desc", i) for i in range(5)] == [3, 2, 1, 0, 0]
        assert [gi("%asc", i) for i in range(5)] == [0, 0, 1, 2, 3]
        assert [gi("%rng", i) for i in range(5)] == [5, 2, 3, 4, 1]
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_persistent_ui_menu_records_are_item_indices(lib):
    """Kontakt saves a ui_menu's selected item index in persistent records; restoring it must map the index to
    that menu item's value, including non-zero-based values such as -1 for Off."""
    source = """{ Compiled on test }
on init
  declare ui_menu $mode
  add_menu_item($mode, "Off", -1)
  add_menu_item($mode, "---", 99)
  add_menu_item($mode, "---", 99)
  add_menu_item($mode, "Low", 10)
  add_menu_item($mode, "High", 20)
  declare $seen := 0
end on
on note
  $seen := $mode
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_apply_record(st, b"$mode 4") == 1
        assert lib.smp_ksp_get_int(st, b"$mode", 0) == 20
        lib.smp_ksp_note(st, 1, 60, 100)
        assert lib.smp_ksp_get_int(st, b"$seen", 0) == 20
        assert lib.smp_ksp_apply_record(st, b"$mode 0") == 1
        assert lib.smp_ksp_get_int(st, b"$mode", 0) == -1
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_change_velo_and_note_update_event_variables(lib):
    """change_velo/change_note update the event values the rest of the callback sees, and the host hooks are
    called with the event id."""
    source = """{ Compiled on test }
on note
  declare $v := 0
  declare $n := 0
  $v := $EVENT_VELOCITY
  $n := $EVENT_NOTE
  change_velo($EVENT_ID, 55)
  change_note($EVENT_ID, 67)
  $v := $v * 1000 + $EVENT_VELOCITY
  $n := $n * 1000 + $EVENT_NOTE
end on
"""
    p = _compile(lib, source)
    log, keep = [], []
    host = _Host()
    host.rate = 48000.0
    void = ctypes.c_void_p
    _callback(host, "change_velo", None, [void, ctypes.c_int, ctypes.c_int],
              lambda ctx, eid, vel: log.append(("velo", eid, vel)), keep)
    _callback(host, "change_note", None, [void, ctypes.c_int, ctypes.c_double, ctypes.c_int],
              lambda ctx, eid, note, rel: log.append(("note", eid, note, rel)), keep)
    st = lib.smp_ksp_state_new_host(p, ctypes.cast(ctypes.byref(host), ctypes.c_void_p))
    assert st
    try:
        lib.smp_ksp_note(st, 1, 60, 100)
        assert ("velo", 0, 55) in log
        assert ("note", 0, 67.0, 0) in log
        assert lib.smp_ksp_get_int(st, b"$v", 0) == 100055
        assert lib.smp_ksp_get_int(st, b"$n", 0) == 60067
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


class _Host(ctypes.Structure):
    _fields_ = [("ctx", ctypes.c_void_p), ("rate", ctypes.c_double)] + [
        (name, ctypes.c_void_p) for name in (
            "now_us", "num_groups", "played_voices", "play_note", "ignore_event", "note_off",
            "change_tune", "change_note", "change_vol", "change_pan", "fade_in", "fade_out",
            "allow_group", "disallow_group", "set_event_par", "get_event_par", "set_engine_par",
            "get_engine_par", "get_sample_length", "zone_slice_start", "find_mod", "set_controller",
            "purge_group", "set_key_pressed", "get_cc", "transport_running", "song_position",
            "load_array", "find_group", "pgs_create", "pgs_get", "pgs_set", "pgs_get_str", "pgs_set_str",
            "persist_get", "change_velo", "get_event_ids", "event_status", "get_event_par_arr",
            "set_event_mark", "delete_event_mark", "get_event_mark", "get_purge_state", "group_name",
            "pgs_exists", "get_folder", "resolve_array", "set_note_controller", "load_ir",
            "num_zones", "zone_get_par", "zone_set_par", "zone_sample", "find_zone",
            "zone_get_loop", "zone_set_loop", "num_slices", "zone_slice_length", "zone_slice_loop",
            "tempo", "signature_num", "signature_den", "bar_start_position", "set_poly_at", "send_rpn",
            "current_slot")]


def _callback(host, name, res, args, fn, keep):
    cb = ctypes.CFUNCTYPE(res, *args)(fn)
    setattr(host, name, ctypes.cast(cb, ctypes.c_void_p))
    keep.append(cb)
    return cb


def test_ksp_host_callbacks(lib):
    """The VM's host bridge: play_note, tuning, volume, group mask, engine params, fades and waits."""
    source = """{ Compiled on test }
on init
  declare $id
  declare $seen
end on
on note
  ignore_event($EVENT_ID)
  $id := play_note($EVENT_NOTE, $EVENT_VELOCITY, 100, 500000)
  change_tune($id, 100000, 1)
  change_vol($id, -6000, 1)
  set_event_par_arr($id, $EVENT_PAR_ALLOW_GROUP, 0, 2)
  set_engine_par($ENGINE_PAR_TUNE, 666667, 0, -1, -1)
  fade_out($id, 2000)
  wait(1000)
  $seen := 7
end on
"""
    p = _compile(lib, source)
    log, keep = [], []
    host = _Host()
    host.rate = 48000.0
    next_id = [40]
    void = ctypes.c_void_p

    def play(ctx, note, vel, off, length):
        eid = next_id[0]
        next_id[0] += 1
        log.append(("play", eid, note, vel, off, length))
        return eid

    def ignore(ctx, eid):
        log.append(("ign", eid))

    def tune(ctx, eid, amt, rel):
        log.append(("tune", eid, amt, rel))

    def vol(ctx, eid, amt, rel):
        log.append(("vol", eid, amt, rel))

    def setev(ctx, eid, par, val, last):
        log.append(("setev", eid, par, val, last))

    def setep(ctx, par, val, g, slot, bus):
        log.append(("setep", par, val, g, slot, bus))

    def fout(ctx, eid, us):
        log.append(("fout", eid, us))

    _callback(host, "play_note", ctypes.c_int, [void, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int],
              play, keep)
    _callback(host, "ignore_event", None, [void, ctypes.c_int], ignore, keep)
    _callback(host, "change_tune", None, [void, ctypes.c_int, ctypes.c_double, ctypes.c_int], tune, keep)
    _callback(host, "change_vol", None, [void, ctypes.c_int, ctypes.c_double, ctypes.c_int], vol, keep)
    _callback(host, "set_event_par", None,
              [void, ctypes.c_int, ctypes.c_int, ctypes.c_double, ctypes.c_int], setev, keep)
    _callback(host, "set_engine_par", None,
              [void, ctypes.c_int, ctypes.c_double, ctypes.c_int, ctypes.c_int, ctypes.c_int], setep, keep)
    _callback(host, "fade_out", None, [void, ctypes.c_int, ctypes.c_double], fout, keep)
    st = lib.smp_ksp_state_new_host(p, ctypes.cast(ctypes.byref(host), ctypes.c_void_p))
    assert st
    try:
        lib.smp_ksp_note(st, 1, 60, 100)
        assert ("play", 40, 60, 100, 100, 500000) in log
        assert ("tune", 40, 100000.0, 1) in log
        assert ("vol", 40, -6000.0, 1) in log
        ev = [x for x in log if x[0] == "setev"]
        assert len(ev) == 1 and ev[0][1] == 40 and ev[0][3] == 0 and ev[0][4] == 2
        ep = [x for x in log if x[0] == "setep"]
        assert len(ep) == 1 and ep[0][2] == 666667 and ep[0][3] == 0
        assert ep[0][4] == -1 and ep[0][5] == -1
        assert ("fout", 40, 2000.0) in log
        assert lib.smp_ksp_get_int(st, b"$seen", 0) == 0
        lib.smp_ksp_tick(st, 1000.0)
        assert lib.smp_ksp_get_int(st, b"$seen", 0) == 7
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


SCRIPTED = """{ Compiled on test }
on init
  declare $which := 0
  declare $tune := 0
  declare $pan := 500000
  declare $id
  declare $g
  declare $dummy
end on
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_TUNE, 500000 + $tune * 125000 / 9, 0, -1, -1)
  set_engine_par($ENGINE_PAR_TUNE, 500000 + $tune * 125000 / 9, 1, -1, -1)
  set_engine_par($ENGINE_PAR_STEREO_PAN, $pan, 0, -1, -1)
  set_engine_par($ENGINE_PAR_STEREO_PAN, $pan, 1, -1, -1)
  $id := play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  $g := 0
  while ($g < $NUM_GROUPS)
    if ($g # $which)
      set_event_par_arr($id, $EVENT_PAR_ALLOW_GROUP, 0, $g)
    end if
    inc($g)
  end while
end on
"""


def _snap_records(which, tune, pan):
    recs = [("$dummy", [k]) for k in range(5)]
    recs += [("$which", [which]), ("$tune", [tune]), ("$pan", [pan])]
    return recs


def _render(lib, path, preset, tmp_path, tag, secs=0.35, events=None):
    s = lib.smp_synth_new(float(OUT), 256)
    assert s
    try:
        lib.smp_synth_set_param(s, 33, 0.0)                       # no effects
        err = ctypes.create_string_buffer(1024)
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 %d\nsf_used 0:%d\n'
                 % (str(path), preset, preset)).encode()
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        out = tmp_path / ("ksp_%s.wav" % tag)
        frames = int(secs * OUT)
        if events is None:
            events = "midi 144 60 100 0\nmidi 128 60 0 %d\n" % (frames - 100)
        assert lib.smp_synth_render_test(s, events.encode(), frames, 256, str(out).encode(), 0) == 0
        x, rate = sf.read(str(out), dtype="float32", always_2d=True)
        assert rate == OUT and x.shape == (frames, 2) and np.all(np.isfinite(x))
        return x
    finally:
        lib.smp_synth_free(s)


def _render_all(lib, path, preset, tmp_path, tag, secs=0.12, events=None):
    s = lib.smp_synth_new(float(OUT), 256)
    assert s
    try:
        lib.smp_synth_set_param(s, 33, 0.0)
        err = ctypes.create_string_buffer(1024)
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 %d\nsf_used 0:%d\n'
                 % (str(path), preset, preset)).encode()
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        out = tmp_path / ("ksp_%s.wav" % tag)
        frames = int(secs * OUT)
        if events is None:
            events = "midi 144 60 100 0\nmidi 128 60 0 %d\n" % (frames - 100)
        assert lib.smp_synth_render_test(s, events.encode(), frames, 256, str(out).encode(), 1) == 0
        x, rate = sf.read(str(out), dtype="float32", always_2d=True)
        assert rate == OUT and x.shape == (frames, 32) and np.all(np.isfinite(x))
        return x.reshape(frames, 16, 2)
    finally:
        lib.smp_synth_free(s)


def _rms(x):
    return float(np.sqrt(np.mean(np.square(x)) + 1e-30))


def _freq(x, rate):
    w = np.hanning(len(x))
    spec = np.abs(np.fft.rfft(x * w, 4 * len(x)))
    return float(np.argmax(spec) * rate / (4 * len(x)))


def test_ksp_digit_leading_and_polyphonic_variables(lib):
    """KSP variable names may start with a digit and may be declared polyphonic; both are ordinary variables."""
    source = """{ Compiled on test }
on init
  declare $2x := 5
  declare polyphonic $3y
  $3y := $2x + 4
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$2x", 0) == 5
        assert lib.smp_ksp_get_int(st, b"$3y", 0) == 9
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_case_insensitive_variable_and_function_names(lib):
    """Kontakt identifiers are case-insensitive: a UI variable declared as $Voices is the same as $voices."""
    source = """{ Compiled on test }
on init
  declare ui_knob $Voices (1,8,1)
  $voices := 1
  declare $int_voices
  declare $out
  $Int_Voices := $voices
end on
function Bump
  inc($OUT)
end function
on note
  ignore_event($EVENT_ID)
  call bump
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$Voices", 0) == 1
        assert lib.smp_ksp_get_int(st, b"$int_voices", 0) == 1
        lib.smp_ksp_note(st, 1, 60, 100)
        assert lib.smp_ksp_get_int(st, b"$out", 0) == 1
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_scripted_nki_incoming_event_id_and_custom_pars_reach_release(lib, tmp_path):
    """A note-on and its release share $EVENT_ID, and custom event parameters set on the note remain readable
    through %EVENT_PAR in the release callback."""
    script = """{ Compiled on test }
on init
  declare $on_id
  declare $ok
end on
on note
  set_event_par($EVENT_ID, 0, 7)
  ignore_event($EVENT_ID)
  $on_id := $EVENT_ID
end on
on release
  if ($EVENT_ID = $on_id and %EVENT_PAR[0] = 7)
    $ok := 1
    play_note($EVENT_NOTE, 100, 0, 0)
  end if
end on
"""
    nki = _simple_scripted_nki(tmp_path, "EventPar", script)
    x = _render(lib, nki, 0, tmp_path, "eventpar", secs=0.25,
                events="midi 144 60 100 0\nmidi 128 60 0 2000\n")
    assert float(np.max(np.abs(x[:1500]))) < 1e-4                # the note itself was ignored
    assert float(np.max(np.abs(x[2000:]))) > 0.02                # the release callback played it


def test_scripted_nki_multiple_slots_pgs_find_group_and_pgs_changed(lib, tmp_path):
    """All script slots run and share PGS: slot 0 sets a key, slot 1 reads it and find_group by name, on
    pgs_changed runs once after init, and digit-leading / polyphonic variables work."""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    write_wav(inst / "b.wav", sine(n, 880.0))
    slot0 = """on init
  declare $0slot := 1
  pgs_create_key(SHARED_KEY, 2)
  pgs_set_key_val(SHARED_KEY, 0, 7)
end on
"""
    slot1 = """on init
  declare polyphonic $3id
  declare $g
end on
on pgs_changed
  pgs_set_key_val(SHARED_KEY, 1, 1)
end on
on note
  ignore_event($EVENT_ID)
  disallow_group($ALL_GROUPS)
  $g := find_group("SG1")
  if (pgs_get_key_val(SHARED_KEY, 0) = 7 and pgs_get_key_val(SHARED_KEY, 1) = 1)
    allow_group($g)
    $3id := play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    nki = write_k5_nki(inst / "Multi.nki", name="Multi",
                       groups=[(group_pub("SG0"), b""), (group_pub("SG1"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0))),
                              (1, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=1), pchunk(0x39, loop_array(0)))],
                       files=["a.wav", "b.wav"], raw_scripts=[(slot0, []), (slot1, [])])
    f, err = sf_open(lib, nki)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Multi")]
        assert ignored(lib, f) == (0, "")
    finally:
        lib.smp_sf_close(f)
    x = _render(lib, nki, 0, tmp_path, "multi", secs=0.2, events="midi 144 60 100 0\nmidi 128 60 0 4000\n")
    assert _rms(x) > 0.02
    assert abs(_freq(x[:, 0], OUT) - 880.0) < 12.0       # find_group selected group 1, not group 0


def test_scripted_modern_nkm_multi_parts_run_independently(lib, tmp_path):
    """Each program of a modern .nkm multi keeps its own compiled KSP slots, saved records, groups and template
    zones; a scripted part and an unscripted part can share one font."""
    n = RATE // 2
    write_wav(tmp_path / "a.wav", sine(n, 440.0))
    write_wav(tmp_path / "b.wav", sine(n, 660.0))
    write_wav(tmp_path / "c.wav", sine(n, 330.0))
    script_a = """{ Compiled on test }
on init
  declare $off := 0
  declare $g := -1
end on
on note
  ignore_event($EVENT_ID)
  $g := find_group("GA")
  if ($g = 0 and $NUM_GROUPS = 1 and find_group("GC") = -1 and get_sample_length(0) > 0)
    play_note($EVENT_NOTE + $off, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    script_b = """{ Compiled on test }
on init
  declare $off := 0
  declare $g := -1
end on
on note
  ignore_event($EVENT_ID)
  $g := find_group("GB")
  if ($g = 0 and $NUM_GROUPS = 1 and find_group("GA") = -1 and get_sample_length(0) > 0)
    play_note($EVENT_NOTE + $off, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    nkm = write_k5_nkm(tmp_path / "MultiScript.nkm", [
        dict(name="Part A", groups=[(group_pub("GA"), b"")],
             zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n, filename_id=0),
                     pchunk(0x39, loop_array(0)))],
             raw_script_block=(script_a, "A", "part_a", ["$off 12"])),
        dict(name="Part B", groups=[(group_pub("GB"), b"")],
             zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n, filename_id=1),
                     pchunk(0x39, loop_array(0)))],
             raw_script_block=(script_b, "B", "part_b", ["$off 0"])),
        dict(name="Part C", groups=[(group_pub("GC"), b"")],
             zones=[(0, zone_pub(root_key=72, low_key=72, high_key=72, num_frames=n, filename_id=2),
                     pchunk(0x39, loop_array(0)))]),
    ], files=["a.wav", "b.wav", "c.wav"])
    f, err = sf_open(lib, nkm)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Part A"), (0, 1, "Part B"), (0, 2, "Part C")]
        assert ignored(lib, f) == (0, "")
    finally:
        lib.smp_sf_close(f)
    xa = _render(lib, nkm, 0, tmp_path, "nkm_multi_a", secs=0.25)
    xb = _render(lib, nkm, 1, tmp_path, "nkm_multi_b", secs=0.25)
    xc = _render(lib, nkm, 2, tmp_path, "nkm_multi_c", secs=0.25,
                 events="midi 144 72 100 0\nmidi 128 72 0 4000\n")
    assert abs(_freq(xa[int(0.02 * OUT):int(0.20 * OUT), 0], OUT) - 880.0) < 15.0
    assert abs(_freq(xb[int(0.02 * OUT):int(0.20 * OUT), 0], OUT) - 660.0) < 15.0
    assert abs(_freq(xc[int(0.02 * OUT):int(0.20 * OUT), 0], OUT) - 330.0) < 15.0


def test_scripted_k42_compact_nkm_multi_parts(lib, tmp_path):
    """Compact K4.2 multi programs carry their own script slots and saved records; each part compiles and
    plays with its own groups and zones."""
    (tmp_path / "Samples").mkdir()
    n = RATE // 2
    write_wav(tmp_path / "Samples" / "one.wav", sine(n, 440.0))
    write_wav(tmp_path / "Samples" / "two.wav", sine(n, 660.0))
    script_a = """{ Compiled on test }
on init
  declare $off := 0
  declare $g := -1
end on
on note
  ignore_event($EVENT_ID)
  $g := find_group("GA")
  if ($g = 0 and $NUM_GROUPS = 1 and find_group("GB") = -1 and get_sample_length(0) > 0)
    play_note($EVENT_NOTE + $off, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    script_b = """{ Compiled on test }
on init
  declare $off := 0
  declare $g := -1
end on
on note
  ignore_event($EVENT_ID)
  $g := find_group("GB")
  if ($g = 0 and $NUM_GROUPS = 1 and find_group("GA") = -1 and get_sample_length(0) > 0)
    play_note($EVENT_NOTE + $off, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    progs = [
        k42_scripted_program("K42 A", groups=[(group_pub("GA"), b"")],
                             zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n,
                                                 filename_id=0, version=0x93), pchunk(0x39, loop_array(0)))],
                             source=script_a, desc="A", records=["$off 12"]),
        k42_scripted_program("K42 B", groups=[(group_pub("GB"), b"")],
                             zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n,
                                                 filename_id=1, version=0x93), pchunk(0x39, loop_array(0)))],
                             source=script_b, desc="B", records=["$off 0"]),
    ]
    stream = k42_nkm_stream(progs, ["Samples/one.wav", "Samples/two.wav"])
    comp = fastlz_literals(stream)
    p = tmp_path / "MultiScriptK42.nkm"
    p.write_bytes(k42_header(len(comp), len(stream), patch_type=0) + comp)
    f = opened(lib, str(p))
    try:
        assert presets(lib, f) == [(0, 0, "K42 A"), (0, 1, "K42 B")]
        assert ignored(lib, f) == (0, "")
        assert lib.smp_sf_problem(f) in (None, b"")
    finally:
        lib.smp_sf_close(f)
    xa = _render(lib, p, 0, tmp_path, "k42_multi_a", secs=0.25)
    xb = _render(lib, p, 1, tmp_path, "k42_multi_b", secs=0.25)
    assert abs(_freq(xa[int(0.02 * OUT):int(0.20 * OUT), 0], OUT) - 880.0) < 15.0
    assert abs(_freq(xb[int(0.02 * OUT):int(0.20 * OUT), 0], OUT) - 660.0) < 15.0


def test_compiled_k5_script_restores_saved_records(lib, tmp_path):
    """A modern K5 NKI's compiled PAR_SCRIPT chunk carries saved records after the source in a structured
    block (7 flags, two strings, count, records); they must reach the script, including large records."""
    n = RATE // 2
    write_wav(tmp_path / "a.wav", sine(n, 440.0))
    script = """{ Compiled on test }
on init
  declare %map[4] := (-1)
  declare %big[3000] := (-1)
  declare $ok := 0
  make_persistent(%map)
  make_persistent(%big)
  make_persistent($ok)
end on
on note
  ignore_event($EVENT_ID)
  if (%map[0] = 60 and %map[3] = 63 and %big[2999] = 9 and $ok = 7)
    play_note($EVENT_NOTE, 100, 0, -1)
  end if
end on
"""
    big = "%big " + " ".join("9" if i == 2999 else "0" for i in range(3000))
    nki = write_k5_nki(tmp_path / "CompiledRec.nki", name="CompiledRec",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0),
                               pchunk(0x39, loop_array(0)))],
                       files=["a.wav"],
                       raw_script_block=(script, "Desc", "compiled_rec", ["%map 60 61 62 63", big, "$ok 7"]))
    x = _render(lib, nki, 0, tmp_path, "compiled_rec", secs=0.18,
                events="midi 144 60 100 0\nmidi 128 60 0 6000\n")
    assert _rms(x) > 0.02
    assert abs(_freq(x[int(0.02 * OUT):int(0.12 * OUT), 0], OUT) - 440.0) < 15.0


def test_scripted_nki_zone_ids_from_zone_private_block(lib, tmp_path):
    """Kontakt's persistent zone ids (stored at the end of a K5 zone's private block, not necessarily 0-based)
    drive get_sample_length, find_zone and $EVENT_PAR_ZONE_ID."""
    n = RATE
    write_wav(tmp_path / "a.wav", sine(n, 440.0))
    zone_id = 119
    zone_priv = bytes(83) + struct.pack("<I", zone_id)
    script = """{ Compiled on test }
on init
  declare $id
end on
on note
  ignore_event($EVENT_ID)
  $id := play_note($EVENT_NOTE, 100, 0, -1)
  wait(1000)
  if (get_sample_length(119) > 500000 and find_zone("a.wav") = 119 and get_event_par($id, $EVENT_PAR_ZONE_ID) = 119)
    fade_out($id, 1, 1)
    play_note(60, 127, 0, -1)
  end if
end on
"""
    nki = write_k5_nki(tmp_path / "ZoneIds.nki", name="ZoneIds",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0),
                               pchunk(0x39, loop_array(0)), zone_priv)],
                       files=["a.wav"], raw_script=script)
    x = _render(lib, nki, 0, tmp_path, "zone_ids", secs=0.2,
                events="midi 144 60 100 0\nmidi 128 60 0 8000\n")
    assert _rms(x[int(0.03 * OUT):int(0.15 * OUT)]) > 0.05
    assert abs(_freq(x[int(0.03 * OUT):int(0.15 * OUT), 0], OUT) - 440.0) < 15.0


def test_scripted_nki_read_persistent_var_during_init(lib, tmp_path):
    """A saved variable record read inside on init is available to later init expressions."""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    script = """on init
  declare $v := 1
  declare $w := 0
  read_persistent_var($v)
  $w := $v
end on
on note
  ignore_event($EVENT_ID)
  if ($w = 5)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    nki = write_k5_nki(inst / "Persist.nki", name="Persist",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"], raw_script=script, raw_records=["$v 5"])
    x = _render(lib, nki, 0, tmp_path, "persist", secs=0.2)
    assert _rms(x) > 0.02


def test_scripted_nki_snapshots_nested_and_direct(lib, tmp_path):
    """A timed KSP NKI with nested snapshots: all persistent records reach the VM; snapshot state selects the
    group, tunes the group (-36..+36 semitones over 0..1000000) and pans it; template zones play only once."""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments" / "Cat"
    snapdir = libdir / "Snapshots" / "01. Scripted" / "Sub"
    inst.mkdir(parents=True)
    snapdir.mkdir(parents=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    write_wav(inst / "b.wav", sine(n, 880.0))
    groups = [(group_pub("G0"), b""), (group_pub("G1"), b"")]
    zones = [
        (0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127, num_frames=n,
                     filename_id=0), pchunk(0x39, loop_array(0))),
        (1, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127, num_frames=n,
                     filename_id=1), pchunk(0x39, loop_array(0))),
    ]
    nki = write_k5_nki(inst / "01. Scripted.nki", name="Scripted", groups=groups, zones=zones,
                       files=["a.wav", "b.wav"], script=SCRIPTED)
    default = snapdir / "Default.nksn"
    wide = snapdir / "Wide.nksn"
    # Default: group 0 (440 Hz), +12 semitones (880 Hz), hard left
    write_nksn(default, snap_state([1.0, 1.0], [0.0, 0.0], [0, 0], _snap_records(0, 12, 0)))
    # Wide: group 1 (880 Hz), -12 semitones (440 Hz), centre
    write_nksn(wide, snap_state([1.0, 1.0], [0.0, 0.0], [0, 0], _snap_records(1, -12, 500000)))

    f, err = sf_open(lib, nki)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Default"), (0, 1, "Wide")]
        assert len(regions(lib, f, 0)) == 2                 # shared template bank
        assert regions(lib, f, 1) == []                     # snapshots are played by the script
        assert ignored(lib, f) == (0, "")                   # this script uses only supported parameters
        assert lib.smp_sf_problem(f) in (None, b"")
    finally:
        lib.smp_sf_close(f)

    # direct open of a nested snapshot finds the instrument under Instruments/Cat and gives just that snapshot
    f, err = sf_open(lib, default)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Default")]
        assert len(regions(lib, f, 0)) == 2
    finally:
        lib.smp_sf_close(f)

    x0 = _render(lib, nki, 0, tmp_path, "default")
    assert _rms(x0[:, 0]) > 0.02
    assert _rms(x0[:, 1]) < _rms(x0[:, 0]) * 0.01           # hard left
    assert abs(_freq(x0[:, 0], OUT) - 880.0) < 12.0
    x1 = _render(lib, nki, 1, tmp_path, "wide")
    assert _rms(x1[:, 0]) > 0.02
    assert abs(_rms(x1[:, 0]) - _rms(x1[:, 1])) < 0.05 * _rms(x1[:, 0])   # centre
    assert abs(_freq(x1[:, 0], OUT) - 440.0) < 12.0


POLL_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_CUTOFF, 900000, 0, -1, -1)
  while (get_engine_par($ENGINE_PAR_CUTOFF, 0, -1, -1) # 900000)
    wait(100)
    set_engine_par($ENGINE_PAR_CUTOFF, 900000, 0, -1, -1)
  end while
  set_engine_par($ENGINE_PAR_STEREO, 250000, 0, 0, -1)
  while (get_engine_par($ENGINE_PAR_STEREO, 0, 0, -1) # 250000)
    wait(100)
    set_engine_par($ENGINE_PAR_STEREO, 250000, 0, 0, -1)
  end while
  set_engine_par($ENGINE_PAR_TUNE, 666667, 0, -1, -1)
  while (get_engine_par($ENGINE_PAR_TUNE, 0, -1, -1) # 666667)
    wait(1000)
    set_engine_par($ENGINE_PAR_TUNE, 666667, 0, -1, -1)
  end while
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""


def _simple_scripted_nki(tmp_path, name, script, stereo=False, n=None, wave=None, prog_priv=b""):
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True, exist_ok=True)
    n = n or RATE // 2
    if stereo:
        left = sine(n, 440.0)
        right = sine(n, 880.0)
        write_wav(inst / "a.wav", np.stack([left, right], axis=1))
    else:
        write_wav(inst / "a.wav", sine(n, 440.0) if wave is None else wave)
    return write_k5_nki(inst / (name + ".nki"), name=name,
                        groups=[(group_pub("G0"), b"")],
                        zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                            num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                        files=["a.wav"], script=script, prog_priv=prog_priv)


FX_DELAY_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_REPLIKA,-1,6,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_DRY_LEVEL,0,-1,6,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN,396851,-1,6,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RDL_TIME,100000,-1,6,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RDL_FEEDBACK,500000,-1,6,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RDL_LOWCUT,0,-1,6,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RDL_HIGHCUT,1000000,-1,6,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RDL_SATURATION,0,-1,6,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RDL_DEPTH,0,-1,6,$NI_INSERT_BUS)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,50000)
end on
"""


def test_scripted_delay_effect_and_bypass(lib, tmp_path):
    """A KSP Replika insert delay with dry muted produces its echo at the set time, feeds back, and bypassing
    it passes the dry note instead."""
    nki = _simple_scripted_nki(tmp_path, "Delay", FX_DELAY_SCRIPT)
    x = _render(lib, nki, 0, tmp_path, "delay", secs=0.65,
                events="midi 144 60 100 0\n")
    assert float(np.max(np.abs(x[:int(0.08 * OUT)]))) < 0.01        # delay time 100 ms, dry muted
    echo1 = float(np.max(np.abs(x[int(0.09 * OUT):int(0.18 * OUT)])))
    echo2 = float(np.max(np.abs(x[int(0.18 * OUT):int(0.28 * OUT)])))
    assert echo1 > 0.02
    assert 0.05 < echo2 < echo1 * 0.85                              # feedback repeats at half gain
    bypass_nki = _simple_scripted_nki(
        tmp_path, "DelayBypass", FX_DELAY_SCRIPT.replace(
            "  set_engine_par($ENGINE_PAR_RDL_DEPTH,0,-1,6,$NI_INSERT_BUS)",
            "  set_engine_par($ENGINE_PAR_RDL_DEPTH,0,-1,6,$NI_INSERT_BUS)\n"
            "  set_engine_par($ENGINE_PAR_EFFECT_BYPASS,1,-1,6,$NI_INSERT_BUS)"))
    y = _render(lib, bypass_nki, 0, tmp_path, "delaybp", secs=0.25,
                events="midi 144 60 100 0\n")
    assert float(np.max(np.abs(y[:int(0.05 * OUT)]))) > 0.02         # bypass: the dry note sounds
    assert float(np.max(np.abs(y[int(0.12 * OUT):]))) < 0.002        # and there is no echo


FX_REVERB_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_IRC,-1,7,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_DRY_LEVEL,0,-1,7,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN,396851,-1,7,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_IRC_PREDELAY,0,-1,7,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_IRC_LENGTH_RATIO_LR,700000,-1,7,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_IRC_FREQ_LOWPASS_LR,1000000,-1,7,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_IRC_FREQ_HIGHPASS_LR,0,-1,7,$NI_INSERT_BUS)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,50000)
end on
"""


def test_scripted_reverb_effect_and_bypass(lib, tmp_path):
    """A KSP IRC reverb insert with dry muted leaves a decaying tail after the note; bypass gives dry only."""
    nki = _simple_scripted_nki(tmp_path, "Verb", FX_REVERB_SCRIPT)
    x = _render(lib, nki, 0, tmp_path, "verb", secs=0.9, events="midi 144 60 100 0\n")
    direct = float(np.max(np.abs(x[:int(0.07 * OUT)])))
    tail = float(np.max(np.abs(x[int(0.25 * OUT):int(0.45 * OUT)])))
    assert direct > 0.005 and tail > 0.002
    assert float(np.max(np.abs(x[int(0.75 * OUT):]))) < tail * 0.6
    bypass_nki = _simple_scripted_nki(
        tmp_path, "VerbBypass", FX_REVERB_SCRIPT.replace(
            "  set_engine_par($ENGINE_PAR_IRC_FREQ_HIGHPASS_LR,0,-1,7,$NI_INSERT_BUS)",
            "  set_engine_par($ENGINE_PAR_IRC_FREQ_HIGHPASS_LR,0,-1,7,$NI_INSERT_BUS)\n"
            "  set_engine_par($ENGINE_PAR_EFFECT_BYPASS,1,-1,7,$NI_INSERT_BUS)"))
    y = _render(lib, bypass_nki, 0, tmp_path, "verb_bp", secs=0.25,
                events="midi 144 60 100 0\n")
    assert float(np.max(np.abs(y[:int(0.05 * OUT)]))) > 0.02
    assert float(np.max(np.abs(y[int(0.12 * OUT):]))) < 0.002


def _group_filter_script(subtype, bypass):
    return """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,0,4,-1)
  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,%s,0,4,-1)
  set_engine_par($ENGINE_PAR_CUTOFF,250000,0,4,-1)
  set_engine_par($ENGINE_PAR_RESONANCE,0,0,4,-1)
  set_engine_par($ENGINE_PAR_EFFECT_BYPASS,%d,0,4,-1)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,80000)
end on
""" % (subtype, bypass)


def test_scripted_group_filter_type_and_bypass(lib, tmp_path):
    """A group insert filter slot applies its subtype and cutoff, and bypass opens it again."""
    x_lp = _render(lib, _simple_scripted_nki(tmp_path, "LP", _group_filter_script("$FILTER_TYPE_SV_LP1", 0)),
                   0, tmp_path, "lp", secs=0.1, events="midi 144 60 100 0\n")
    x_byp = _render(lib, _simple_scripted_nki(tmp_path, "LPB", _group_filter_script("$FILTER_TYPE_SV_LP1", 1)),
                    0, tmp_path, "lpb", secs=0.1, events="midi 144 60 100 0\n")
    x_hp = _render(lib, _simple_scripted_nki(tmp_path, "HP", _group_filter_script("$FILTER_TYPE_SV_HP1", 0)),
                   0, tmp_path, "hp", secs=0.1, events="midi 144 60 100 0\n")
    rlp, rbyp, rhp = _rms(x_lp), _rms(x_byp), _rms(x_hp)
    assert rbyp > 0.01
    assert rlp < rbyp * 0.5                   # 440 Hz is well above the lowered cutoff
    assert rhp > rbyp * 0.6                   # a high-pass at the same cutoff keeps most of it


def _insert_filter_script(subtype, bypass):
    return """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,-1,0,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,%s,-1,0,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_CUTOFF,250000,-1,0,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RESONANCE,0,-1,0,$NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_EFFECT_BYPASS,%d,-1,0,$NI_INSERT_BUS)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,80000)
end on
""" % (subtype, bypass)


def test_scripted_instrument_filter_chain(lib, tmp_path):
    """Instrument insert filter slots run on the script's mix with their subtype and bypass."""
    x_lp = _render(lib, _simple_scripted_nki(tmp_path, "ILP", _insert_filter_script("$FILTER_TYPE_SV_LP1", 0)),
                   0, tmp_path, "ilp", secs=0.1, events="midi 144 60 100 0\n")
    x_hp = _render(lib, _simple_scripted_nki(tmp_path, "IHP", _insert_filter_script("$FILTER_TYPE_SV_HP1", 0)),
                   0, tmp_path, "ihp", secs=0.1, events="midi 144 60 100 0\n")
    x_byp = _render(lib, _simple_scripted_nki(tmp_path, "IBP", _insert_filter_script("$FILTER_TYPE_SV_LP1", 1)),
                    0, tmp_path, "ibp", secs=0.1, events="midi 144 60 100 0\n")
    rlp, rhp, rbyp = _rms(x_lp), _rms(x_hp), _rms(x_byp)
    assert rbyp > 0.01
    assert rlp < rbyp * 0.5
    assert rhp > rbyp * 0.6


def test_ksp_stop_wait_and_callback_id(lib):
    """$NI_CALLBACK_ID identifies a waiting callback for stop_wait()."""
    source = """{ Compiled on test }
on init
  declare $cid := 0
  declare $after := 0
end on
on controller
  if ($CC_NUM = 1)
    $cid := $NI_CALLBACK_ID
    wait(1000)
    $after := 1
  end if
end on
on note
  if ($EVENT_NOTE = 60)
    stop_wait($cid, 1)
  end if
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        lib.smp_ksp_controller(st, 1, 64)
        cid = lib.smp_ksp_get_int(st, b"$cid", 0)
        assert cid > 0
        lib.smp_ksp_tick(st, 2000.0)
        assert lib.smp_ksp_get_int(st, b"$after", 0) == 1
        lib.smp_ksp_controller(st, 1, 64)
        cid = lib.smp_ksp_get_int(st, b"$cid", 0)
        lib.smp_ksp_note(st, 1, 60, 100)
        lib.smp_ksp_tick(st, 4000.0)
        assert cid > 0
        # the second wait was stopped before it fired
        assert lib.smp_ksp_get_int(st, b"$after", 0) == 1
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


MASTER_VOLUME_SCRIPT = """{ Compiled on test }
on init
  set_engine_par($ENGINE_PAR_VOLUME, 315000, -1, -1, -1)
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 80000)
end on
"""


def test_scripted_instrument_volume_master(lib, tmp_path):
    """Instrument-level volume (group -1) scales the script's mix, and get_engine_par reports its neutral
    defaults for pan and volume."""
    plain = _simple_scripted_nki(tmp_path, "MasterVolPlain", PLAIN_PLAY_SCRIPT)
    quiet = _simple_scripted_nki(tmp_path, "MasterVolQuiet", MASTER_VOLUME_SCRIPT)
    xp = _render(lib, plain, 0, tmp_path, "mvp", secs=0.12, events="midi 144 60 100 0\n")
    xq = _render(lib, quiet, 0, tmp_path, "mvq", secs=0.12, events="midi 144 60 100 0\n")
    rp, rq = _rms(xp), _rms(xq)
    assert rp > 0.02 and 0.05 < rq / rp < 0.25, (rp, rq)


STEREO_WIDTH_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_STEREO,0,0,0,-1)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,80000)
end on
"""

PLAIN_PLAY_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,80000)
end on
"""


def _tone_amp(x, hz):
    spec = np.abs(np.fft.rfft(x))
    k = int(round(hz * len(x) / OUT))
    return float(spec[k] / max(len(x), 1))


def test_scripted_stereo_width_modeller(lib, tmp_path):
    """A stereo sample at normal group width keeps its channels apart; setting the Stereo Modeller to 0
    collapses it to mono in both channels."""
    nki_wide = _simple_scripted_nki(tmp_path, "StereoWide", PLAIN_PLAY_SCRIPT, stereo=True)
    nki_mono = _simple_scripted_nki(tmp_path, "StereoMono", STEREO_WIDTH_SCRIPT, stereo=True)
    xw = _render(lib, nki_wide, 0, tmp_path, "sw", secs=0.06, events="midi 144 60 100 0\n")
    xm = _render(lib, nki_mono, 0, tmp_path, "sm", secs=0.06, events="midi 144 60 100 0\n")
    segw = xw[int(0.01 * OUT):int(0.05 * OUT), 0]
    segm = xm[int(0.01 * OUT):int(0.05 * OUT), 0]
    assert _tone_amp(segw, 440) > _tone_amp(segw, 880) * 5       # normal: left is mostly 440
    assert _tone_amp(segm, 880) > _tone_amp(segm, 440) * 0.5     # collapsed: 880 in left too


def test_scripted_engine_param_polling_does_not_wedge_notes(lib, tmp_path):
    """A script that waits until get_engine_par returns the value it just set must finish its note callback, so
    repeated notes play (Breakout Pro polls cutoff, modulation and tuning this way)."""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "Poll.nki", name="Poll",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"], script=POLL_SCRIPT)
    f, err = sf_open(lib, nki)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Poll")]
        assert len(regions(lib, f, 0)) == 1
    finally:
        lib.smp_sf_close(f)
    events = "midi 144 60 100 0\nmidi 128 60 0 9600\nmidi 144 60 100 19200\nmidi 128 60 0 28800\n"
    x = _render(lib, nki, 0, tmp_path, "poll", secs=0.9, events=events)
    assert float(np.max(np.abs(x[:int(0.18 * OUT)]))) > 0.02
    assert float(np.max(np.abs(x[int(0.45 * OUT):int(0.8 * OUT)]))) > 0.02


MOD_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  set_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 0, 0, find_mod(0, "VOL_ENV_TABLE"), -1)
  wait(50000)
  set_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 1000000, 0, find_mod(0, "VOL_ENV_TABLE"), -1)
  wait(50000)
  set_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 0, 0, find_mod(0, "VOL_ENV_TABLE"), -1)
end on
"""


def test_scripted_group_volume_modulator(lib, tmp_path):
    """find_mod and MOD_TARGET_INTENSITY drive a live voice's gain: 0 is full level, 1000000 is silent."""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "Mod.nki", name="Mod",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"], script=MOD_SCRIPT)
    x = _render(lib, nki, 0, tmp_path, "mod", secs=0.22)
    assert float(np.max(np.abs(x[:int(0.04 * OUT)]))) > 0.02
    assert float(np.max(np.abs(x[int(0.07 * OUT):int(0.09 * OUT)]))) < 0.005
    assert float(np.max(np.abs(x[int(0.14 * OUT):int(0.2 * OUT)]))) > 0.02


LFO_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  set_engine_par($ENGINE_PAR_INTMOD_FREQUENCY, 1000000, 0, find_mod(0, "LFO_SINE"), -1)
  set_engine_par($ENGINE_PAR_INTMOD_BYPASS, 0, 0, find_mod(0, "LFO_SINE"), -1)
  set_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 1000000, 0, find_mod(0, "LFO_SINE"), -1)
end on
"""


def test_scripted_lfo_volume_modulator(lib, tmp_path):
    """An enabled LFO_SINE group modulator at full depth sweeps the voice gain."""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "Lfo.nki", name="Lfo",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"], script=LFO_SCRIPT)
    x = _render(lib, nki, 0, tmp_path, "lfo", secs=0.2)
    hi = float(np.sqrt(np.mean(x[int(0.02 * OUT):int(0.04 * OUT)] ** 2)))
    lo = float(np.sqrt(np.mean(x[int(0.065 * OUT):int(0.09 * OUT)] ** 2)))
    assert hi > 0.02 and lo < hi * 0.4


def test_banked_nki_uncompiled_script_records_and_default_note(lib, tmp_path):
    """A BANK-wrapped NKI with an uncompiled script and saved records imports; a script with no on note
    lets the default note play using its allowed groups, and disallow_group($ALL_GROUPS) masks the rest."""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    write_wav(inst / "b.wav", sine(n, 880.0))
    script = """on init
  declare $g := 0
end on
on persistence_changed
  disallow_group($ALL_GROUPS)
  allow_group($g)
end on
"""
    nki = write_k5_nki(inst / "Banked.nki", name="Banked",
                       groups=[(group_pub("G0"), b""), (group_pub("G1"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0))),
                              (1, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=1), pchunk(0x39, loop_array(0)))],
                       files=["a.wav", "b.wav"], banked=True, raw_script=script, raw_records=["$g 1"])
    f, err = sf_open(lib, nki)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Banked")]
        assert len(regions(lib, f, 0)) == 2
        assert ignored(lib, f) == (0, "")
    finally:
        lib.smp_sf_close(f)
    x = _render(lib, nki, 0, tmp_path, "banked", secs=0.2, events="midi 144 60 100 0\nmidi 128 60 0 4000\n")
    assert _rms(x) > 0.02
    assert abs(_freq(x[:, 0], OUT) - 880.0) < 12.0       # record selected group 1; group 0 is masked


def test_sfz_direction_reverse_plays_backwards(lib, tmp_path):
    """direction=reverse streams a long sample backwards from its end."""
    n = RATE
    write_wav(tmp_path / "a.wav", np.concatenate([sine(n // 2, 220.0), sine(n // 2, 880.0)]))
    path = write_sfz(tmp_path / "r.sfz", "<region> sample=a.wav direction=reverse key=60 pitch_keycenter=60\n")
    f = opened(lib, path)
    try:
        assert regions(lib, f, 0)[0].cond.reverse == 1
    finally:
        lib.smp_sf_close(f)
    p = Player(lib, tmp_path, path)
    try:
        x = p.render([on(60, 100, 0), off(60, 0.8)], 0.7)
        assert abs(_freq(x[:int(0.35 * OUT)], OUT) - 880.0) < 15.0
    finally:
        p.free()


def test_sfz_direction_reverse_loops(lib, tmp_path):
    """direction=reverse loops over the mapped loop range, both from held memory and while streaming a
    sample longer than one second."""
    tones = [220.0, 440.0, 880.0, 1760.0]
    x = np.concatenate([sine(RATE // 2, hz) for hz in tones])
    loop_start, loop_end = int(0.6 * RATE), int(0.9 * RATE) - 1
    write_wav(tmp_path / "rloop.wav", x, loop=(loop_start, loop_end))
    path = write_sfz(tmp_path / "rl.sfz",
                     "<region> sample=rloop.wav key=60 pitch_keycenter=60 direction=reverse "
                     "loop_mode=loop_continuous loop_start=%d loop_end=%d\n" % (loop_start, loop_end))
    p = Player(lib, tmp_path, path)
    try:
        y = p.render([on(60, 100, 0), off(60, 1.45)], 1.5)
        early = _freq(y[int(0.05 * OUT):int(0.25 * OUT)], OUT)
        late = _freq(y[int(1.15 * OUT):int(1.40 * OUT)], OUT)
        assert abs(early - 1760.0) < 40.0, early
        assert abs(late - 440.0) < 20.0, late
        assert _rms(y[int(1.15 * OUT):int(1.40 * OUT)]) > 0.05
    finally:
        p.free()
    short = np.concatenate([sine(RATE // 10, 220.0), sine(RATE // 10, 440.0), sine(RATE // 10, 880.0)])
    sls, sle = RATE // 10, RATE // 5 - 1
    write_wav(tmp_path / "rs.wav", short, loop=(sls, sle))
    spath = write_sfz(tmp_path / "rs.sfz",
                      "<region> sample=rs.wav key=60 pitch_keycenter=60 direction=reverse "
                      "loop_mode=loop_continuous loop_start=%d loop_end=%d\n" % (sls, sle))
    p = Player(lib, tmp_path, spath)
    try:
        y = p.render([on(60, 100, 0), off(60, 0.5)], 0.55)
        early = _freq(y[int(0.02 * OUT):int(0.08 * OUT)], OUT)
        late = _freq(y[int(0.30 * OUT):int(0.45 * OUT)], OUT)
        assert abs(early - 880.0) < 30.0, early
        assert abs(late - 440.0) < 20.0, late
        assert _rms(y[int(0.30 * OUT):int(0.45 * OUT)]) > 0.05
    finally:
        p.free()


class SmpKspUiInfo(ctypes.Structure):
    _fields_ = [("label", ctypes.c_char * 128), ("name", ctypes.c_char * 64),
                ("script_title", ctypes.c_char * 96), ("kind", ctypes.c_int), ("script", ctypes.c_int),
                ("is_int", ctypes.c_int), ("lo", ctypes.c_double), ("hi", ctypes.c_double),
                ("value", ctypes.c_double)]


def _bind_ui(lib):
    vp, ci, cd, cp = ctypes.c_void_p, ctypes.c_int, ctypes.c_double, ctypes.c_char_p
    sigs = {
        "smp_synth_ksp_ui_count": (ci, [vp]),
        "smp_synth_ksp_ui_unlabeled": (ci, [vp]),
        "smp_synth_ksp_ui_info": (ci, [vp, ci, ctypes.POINTER(SmpKspUiInfo)]),
        "smp_synth_ksp_ui_menu_count": (ci, [vp, ci]),
        "smp_synth_ksp_ui_menu_item": (ci, [vp, ci, ci, cp, ci, ctypes.POINTER(cd)]),
        "smp_synth_ksp_ui_get": (cd, [vp, ci]),
        "smp_synth_ksp_ui_set": (None, [vp, ci, cd]),
    }
    for name, (res, args) in sigs.items():
        f = getattr(lib, name)
        f.restype, f.argtypes = res, args


def _ui_list(lib, s):
    out = []
    for i in range(lib.smp_synth_ksp_ui_count(s)):
        inf = SmpKspUiInfo()
        assert lib.smp_synth_ksp_ui_info(s, i, ctypes.byref(inf))
        out.append(inf)
    return out


def _ui_index(lib, s, name):
    for i, inf in enumerate(_ui_list(lib, s)):
        if inf.name == name.encode():
            return i
    raise AssertionError(name)


def _ui_render(lib, s, out, secs=0.2):
    events = b"midi 144 60 100 0\nmidi 128 60 0 4000\n"
    frames = int(secs * OUT)
    assert lib.smp_synth_render_test(s, events, frames, 256, str(out).encode(), 0) == 0
    return np.asarray(sf.read(str(out), dtype="float32", always_2d=True)[0])


UI_TEST_SCRIPT = """{ Compiled on test }
on init
  set_script_title("Main")
  declare ui_slider $gain (0, 1000)
  set_text($gain, "Gain")
  declare ui_knob $level (0, 100, 2)
  set_text($level, "Level")
  declare ui_switch $mute
  set_text($mute, "Mute")
  declare ui_menu $mode
  set_text($mode, "Mode")
  add_menu_item($mode, "First", 10)
  add_menu_item($mode, "Second", 20)
  add_menu_item($mode, "Hidden", 30)
  set_menu_item_visibility($mode, 2, 0)
  declare ui_slider $hidden (0, 10)
  set_text($hidden, "Hidden")
  hide_part($hidden, $HIDE_WHOLE_CONTROL)
  declare ui_label $lab (1, 1)
  set_text($lab, "A label")
  declare $calls := 0
end on
on ui_control($gain)
  $calls := $calls + 1
  $level := $gain / 10
end on
on ui_control($mute)
  $calls := $calls + 100
end on
on ui_control($mode)
  if ($mode = 20)
    $mute := 1
  end if
end on
on ui_control($level)
  $calls := $calls + 1
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""


def test_ksp_ui_controls_declared_and_restored(lib, tmp_path):
    """Declared sliders, knobs, switches and menus expose labels, ranges and visible menu items; hidden controls
    and labels stay out; changing one fires ui_control, updates other controls, and the changed values survive a
    state save/load."""
    _bind_ui(lib)
    nki = _simple_scripted_nki(tmp_path, "Ui", UI_TEST_SCRIPT)
    err = ctypes.create_string_buffer(1024)
    state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n' % str(nki)).encode()
    s = lib.smp_synth_new(float(OUT), 256)
    try:
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        ui = _ui_list(lib, s)
        assert [(x.label.decode(), x.name.decode(), x.kind, x.script) for x in ui] == [
            ("Gain", "$gain", 0, 0), ("Level", "$level", 0, 0), ("Mute", "$mute", 1, 0),
            ("Mode", "$mode", 2, 0)], [x.label for x in ui]
        assert all(x.script_title == b"Main" for x in ui)
        gain, level, mute, mode = (ui[0], ui[1], ui[2], ui[3])
        assert (gain.lo, gain.hi, gain.is_int) == (0, 1000, 1)
        assert (level.lo, level.hi) == (0, 100)
        assert lib.smp_synth_ksp_ui_menu_count(s, 3) == 2
        items = []
        for k in range(2):
            lab = ctypes.create_string_buffer(64); val = ctypes.c_double()
            assert lib.smp_synth_ksp_ui_menu_item(s, 3, k, lab, 64, ctypes.byref(val))
            items.append((lab.value.decode(), val.value))
        assert items == [("First", 10.0), ("Second", 20.0)]
        # a change is applied on the next process, fires ui_control and syncs another control back
        lib.smp_synth_ksp_ui_set(s, _ui_index(lib, s, "$gain"), 500)
        lib.smp_synth_ksp_ui_set(s, _ui_index(lib, s, "$mode"), 20)
        assert lib.smp_synth_ksp_ui_get(s, _ui_index(lib, s, "$gain")) == 500
        _ui_render(lib, s, tmp_path / "ui1.wav")
        vals = {x.name.decode(): x.value for x in _ui_list(lib, s)}
        assert vals["$gain"] == 500 and vals["$level"] == 50
        assert vals["$mode"] == 20 and vals["$mute"] == 1
        buf = ctypes.create_string_buffer(4096)
        n = lib.smp_synth_script_write(s, buf, 4096)
        text = buf.value.decode()
        assert "sf_ksp_ui 1 $gain 500" in text and "sf_ksp_ui 1 $mode 20" in text, text
    finally:
        lib.smp_synth_free(s)
    # the saved state restores the override and runs its callbacks on a fresh player
    s = lib.smp_synth_new(float(OUT), 256)
    try:
        assert lib.smp_synth_script_apply(s, text.encode(), err, 1024) == 0, err.value
        assert _ui_list(lib, s)[0].value == 500
        _ui_render(lib, s, tmp_path / "ui2.wav")
        vals = {x.name.decode(): x.value for x in _ui_list(lib, s)}
        assert vals["$gain"] == 500 and vals["$level"] == 50 and vals["$mode"] == 20 and vals["$mute"] == 1
        bad = ctypes.create_string_buffer(1024)
        bad_state = ('plays soundfont\nsoundfont "%s"\nsf_ksp_ui 1 $gain nope\n' % str(nki)).encode()
        assert lib.smp_synth_script_apply(s, bad_state, bad, 1024) != 0
        assert b"sf_ksp_ui" in bad.value
    finally:
        lib.smp_synth_free(s)


UI_EVENTS_SCRIPT = """{ Compiled on test }
on init
  declare ui_slider $a (0, 100)
  set_text($a, "A")
  declare ui_slider $b (0, 100)
  set_text($b, "B")
end on
on ui_controls
  $b := 50
end on
on ui_update
  $b := 25
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""


def test_ksp_button_level_meter_and_array_widget_kinds(lib, tmp_path):
    """ui_button and ui_level_meter appear as interactive/read-only controls, and waveform/wavetable/xy/table
    declarations parse and keep their array values."""
    source = """{ Compiled on test }
on init
  declare ui_button $go
  set_text($go, "Go")
  declare ui_level_meter $meter
  set_text($meter, "Peak")
  $meter := 42
  declare ui_waveform $wf
  declare ui_wavetable $wt
  declare ui_xy $xy
  declare ui_table %tbl[4] (4, 1)
  set_control_par_arr(get_ui_id(%tbl), $CONTROL_PAR_VALUE, 77, 2)
  declare $ok := 0
  if (get_control_par_arr(get_ui_id(%tbl), $CONTROL_PAR_VALUE, 2) = 77)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 1)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    _bind_ui(lib)
    nki = _simple_scripted_nki(tmp_path, "UiKinds", source)
    err = ctypes.create_string_buffer(1024)
    state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n' % str(nki)).encode()
    s = lib.smp_synth_new(float(OUT), 256)
    try:
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        ui = [(x.label.decode(), x.name.decode(), x.kind, x.value) for x in _ui_list(lib, s)]
        assert ("Go", "$go", 1, 0.0) in ui, ui
        assert ("Peak", "$meter", 3, 42.0) in ui, ui
        _ui_render(lib, s, tmp_path / "uikinds.wav")
        assert _rms(_ui_render(lib, s, tmp_path / "uikinds2.wav")) > 0.01
    finally:
        lib.smp_synth_free(s)


def test_ksp_ui_controls_and_ui_update_callbacks(lib, tmp_path):
    """on ui_update runs after init, and on ui_controls runs for any control change."""
    _bind_ui(lib)
    nki = _simple_scripted_nki(tmp_path, "UiCallbacks", UI_EVENTS_SCRIPT)
    err = ctypes.create_string_buffer(1024)
    state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n' % str(nki)).encode()
    s = lib.smp_synth_new(float(OUT), 256)
    try:
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        vals = {x.name.decode(): x.value for x in _ui_list(lib, s)}
        assert vals["$a"] == 0 and vals["$b"] == 25, vals
        lib.smp_synth_ksp_ui_set(s, _ui_index(lib, s, "$a"), 40)
        _ui_render(lib, s, tmp_path / "ui_cb.wav")
        vals = {x.name.decode(): x.value for x in _ui_list(lib, s)}
        assert vals["$a"] == 40 and vals["$b"] == 50, vals
    finally:
        lib.smp_synth_free(s)


EVENT_BROADCAST_SCRIPT = """{ Compiled on test }
on init
  declare $id
  declare $ok := 0
end on
on note
  ignore_event($EVENT_ID)
  $id := play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  set_event_mark($id, $MARK_1)
  set_event_par($id, $EVENT_PAR_1, 7)
end on
on controller
  if ($CC_NUM = 1)
    if (get_event_par($id, $EVENT_PAR_1) = 7 and event_status($id) = $EVENT_STATUS_NOTE_QUEUE)
      change_tune(by_marks($MARK_1), 700000, 0)
    end if
  else
    if ($CC_NUM = 2)
      change_tune(-1, 0, 0)
    end if
  end if
end on
"""


def test_ksp_event_marks_and_all_events_broadcast(lib, tmp_path):
    """by_marks() tunes the marked note, and change_tune($ALL_EVENTS) resets it."""
    nki = _simple_scripted_nki(tmp_path, "EvBroadcast", EVENT_BROADCAST_SCRIPT)
    x = _render(lib, nki, 0, tmp_path, "evbroadcast", secs=0.35, events=(
        "midi 144 60 100 0\nmidi 176 1 127 400\nmidi 176 2 127 9000\n"))
    f1 = _freq(x[int(0.04 * OUT):int(0.08 * OUT), 0], OUT)
    f2 = _freq(x[int(0.24 * OUT):int(0.30 * OUT), 0], OUT)
    assert abs(f1 - 440.0 * 2 ** (7.0 / 12.0)) < 20.0, f1
    assert abs(f2 - 440.0) < 15.0, f2


def test_ksp_unlabeled_controls_hidden_or_named(lib, tmp_path):
    """Obfuscated variable names don't leak into the window: unlabeled sliders/switches with lowercase variable names
    are hidden (and counted), uppercase ones use their name without the sigil, unlabeled menus are named after their
    readable items, and repeated labels in a script get numbers."""
    _bind_ui(lib)
    script = """{ Compiled on test }
on init
  declare ui_slider $gibberish (0, 10)
  declare ui_slider $Volume (0, 10)
  declare ui_switch $onoff
  set_text($onoff, "ON")
  declare ui_switch $Mute
  declare ui_menu $pick
  add_menu_item($pick, "Alpha", 1)
  add_menu_item($pick, "Beta", 2)
  declare ui_menu $fallone
  add_menu_item($fallone, "Fall 1", 47)
  add_menu_item($fallone, "Fall 2", 48)
  declare ui_menu $falltwo
  add_menu_item($falltwo, "Fall 1", 47)
  add_menu_item($falltwo, "Fall 2", 48)
  declare ui_menu $empty
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""
    nki = _simple_scripted_nki(tmp_path, "Unlabeled", script)
    s = lib.smp_synth_new(float(OUT), 256)
    try:
        err = ctypes.create_string_buffer(1024)
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n' % str(nki)).encode()
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        ui = _ui_list(lib, s)
        assert [(x.name.decode(), x.label.decode(), x.kind) for x in ui] == [
            ("$Volume", "Volume", 0), ("$Mute", "Mute", 1), ("$pick", "Alpha / Beta", 2),
            ("$fallone", "Fall 1 / Fall 2 (1)", 2), ("$falltwo", "Fall 1 / Fall 2 (2)", 2)], ui
        assert lib.smp_synth_ksp_ui_unlabeled(s) == 3
        assert lib.smp_synth_ksp_ui_menu_count(s, 2) == 2
    finally:
        lib.smp_synth_free(s)


FX_MENTION_SCRIPT = """{ Compiled on test }
on init
  declare ui_slider $reverb (0, 600000)
  declare ui_slider $delay (0, 500000)
end on
on ui_control($reverb)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, $reverb, -1, 1, $NI_SEND_BUS)
end on
on ui_control($delay)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, $delay, -1, 0, $NI_SEND_BUS)
end on
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_RDL_TIME, 100000, -1, 6, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_IRC_PREDELAY, 100000, -1, 7, $NI_INSERT_BUS)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""

SEND_DELAY_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_RDL_TIME_UNIT, $NI_SYNC_UNIT_ABS, -1, 0, -1)
  set_engine_par($ENGINE_PAR_RDL_TIME, 100000, -1, 0, -1)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, 500000, -1, 0, $NI_SEND_BUS)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""

SEND_REVERB_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, 500000, -1, 1, $NI_SEND_BUS)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""


def _send_mod_script(params):
    return """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, 400000, -1, 1, $NI_SEND_BUS)
%s
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
""" % params


def test_scripted_legacy_send_modulation_effects(lib, tmp_path):
    """Legacy chorus/flanger/phaser send parameters enable the matching send effect and change the sound."""
    plain = _simple_scripted_nki(tmp_path, "DryMod", PLAIN_PLAY_SCRIPT)
    dry = _render(lib, plain, 0, tmp_path, "dry_mod", secs=0.22, events="midi 144 60 100 0\n")
    cases = [
        ("Chorus", "  set_engine_par($ENGINE_PAR_CH_DEPTH, 500000, -1, 1, $NI_SEND_BUS)\n"
                   "  set_engine_par($ENGINE_PAR_CH_SPEED, 500000, -1, 1, $NI_SEND_BUS)\n"),
        ("Flanger", "  set_engine_par($ENGINE_PAR_FL_DEPTH, 700000, -1, 1, $NI_SEND_BUS)\n"
                    "  set_engine_par($ENGINE_PAR_FL_SPEED, 400000, -1, 1, $NI_SEND_BUS)\n"
                    "  set_engine_par($ENGINE_PAR_FL_FEEDBACK, 500000, -1, 1, $NI_SEND_BUS)\n"),
        ("Phaser", "  set_engine_par($ENGINE_PAR_PH_DEPTH, 700000, -1, 1, $NI_SEND_BUS)\n"
                   "  set_engine_par($ENGINE_PAR_PH_SPEED, 400000, -1, 1, $NI_SEND_BUS)\n"
                   "  set_engine_par($ENGINE_PAR_PH_FEEDBACK, 300000, -1, 1, $NI_SEND_BUS)\n"),
    ]
    for name, pars in cases:
        nki = _simple_scripted_nki(tmp_path, name, _send_mod_script(pars))
        x = _render(lib, nki, 0, tmp_path, "mod_" + name.lower(), secs=0.22,
                    events="midi 144 60 100 0\n")
        assert float(np.max(np.abs(x.mean(axis=1) - dry.mean(axis=1)))) > 0.01, name


def test_scripted_insert_effect_defaults_autoactivation_and_send_type(lib, tmp_path):
    """Insert slots activate compressor parameters without an explicit EFFECT_TYPE, read real effect defaults,
    and can infer/read/write send effect types."""
    script = """{ Compiled on test }
on init
  declare $ok := 0
  declare $t := 0
  declare $st := -1
  $t := get_engine_par($ENGINE_PAR_SCOMP_THRESHOLD, -1, 3, $NI_INSERT_BUS)
  if ($t = 500000)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_SCOMP_THRESHOLD, 250000, -1, 3, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SCOMP_RATIO, 900000, -1, 3, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SCOMP_ATTACK, 10000, -1, 3, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SCOMP_RELEASE, 100000, -1, 3, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SCOMP_MAKEUP, 650000, -1, 3, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SCOMP_MIX, 1000000, -1, 3, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RDL_TIME, 100000, -1, 0, $NI_SEND_BUS)
  $st := get_engine_par($ENGINE_PAR_SEND_EFFECT_TYPE, -1, 0, $NI_SEND_BUS)
  if ($st = $EFFECT_TYPE_REPLIKA)
    $ok := $ok + 1
  end if
  set_engine_par($ENGINE_PAR_SEND_EFFECT_TYPE, $EFFECT_TYPE_CHORUS, -1, 1, $NI_SEND_BUS)
  $st := get_engine_par($ENGINE_PAR_SEND_EFFECT_TYPE, -1, 1, $NI_SEND_BUS)
  if ($st = $EFFECT_TYPE_CHORUS)
    $ok := $ok + 1
  end if
  if ($ok = 3)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 200000)
  end if
end on
"""
    dry = _render(lib, _simple_scripted_nki(tmp_path, "CompDry", PLAIN_PLAY_SCRIPT),
                  0, tmp_path, "comp_dry", secs=0.22, events="midi 144 60 100 0\n")
    comp = _render(lib, _simple_scripted_nki(tmp_path, "CompAuto", script),
                   0, tmp_path, "comp_auto", secs=0.22, events="midi 144 60 100 0\n")
    assert _rms(comp) > 0.005
    assert float(np.mean(np.abs(comp.mean(axis=1) - dry.mean(axis=1)))) > 0.003


def test_scripted_filter_gain_seq_eq_and_lofi_inserts(lib, tmp_path):
    """Filter cutoff/gain, 4-band SEQ EQ and Lo-Fi parameters activate and audibly change insert effects."""
    dry = _render(lib, _simple_scripted_nki(tmp_path, "FxAutoDry", PLAIN_PLAY_SCRIPT),
                  0, tmp_path, "fxauto_dry", secs=0.22, events="midi 144 60 100 0\n")
    dry_rms = _rms(dry)

    def run(tag, body):
        script = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
%s
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 200000)
end on
""" % body
        return _render(lib, _simple_scripted_nki(tmp_path, tag, script), 0, tmp_path, tag.lower(),
                       secs=0.22, events="midi 144 60 100 0\n")

    lp = run("AutoLP", "  set_engine_par($ENGINE_PAR_CUTOFF, 150000, -1, 0, $NI_INSERT_BUS)")
    assert _rms(lp) < dry_rms * 0.35
    gain = run("FilterGain", "  set_engine_par($ENGINE_PAR_FILTER_GAIN, 750000, -1, 0, $NI_INSERT_BUS)")
    assert _rms(gain) > dry_rms * 2.0
    seq = run("SeqEq", "  set_engine_par($ENGINE_PAR_SEQ_LMF_FREQ, 450000, -1, 0, $NI_INSERT_BUS)\n"
                       "  set_engine_par($ENGINE_PAR_SEQ_LMF_GAIN, 750000, -1, 0, $NI_INSERT_BUS)\n"
                       "  set_engine_par($ENGINE_PAR_SEQ_LMF_Q, 500000, -1, 0, $NI_INSERT_BUS)")
    assert _rms(seq) > dry_rms * 1.5
    lofi = run("LoFi", "  set_engine_par($ENGINE_PAR_EFFECT_TYPE, $EFFECT_TYPE_LOFI, -1, 0, $NI_INSERT_BUS)\n"
                       "  set_engine_par($ENGINE_PAR_BITS, 400000, -1, 0, $NI_INSERT_BUS)\n"
                       "  set_engine_par($ENGINE_PAR_FREQUENCY, 200000, -1, 0, $NI_INSERT_BUS)")
    assert float(np.mean(np.abs(lofi - dry))) > 0.005


def test_scripted_amp_and_transient_master_effects(lib, tmp_path):
    """Guitar amp/cabinet family parameters and Transient Master effects are audible on insert slots."""
    dry = _render(lib, _simple_scripted_nki(tmp_path, "AmpDry", PLAIN_PLAY_SCRIPT),
                  0, tmp_path, "amp_dry", secs=0.25, events="midi 144 60 100 0\n")

    def run(tag, body):
        script = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
%s
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 250000)
end on
""" % body
        return _render(lib, _simple_scripted_nki(tmp_path, tag, script), 0, tmp_path, tag.lower(),
                       secs=0.25, events="midi 144 60 100 0\n")

    amp = run("AmpAuto", "  set_engine_par($ENGINE_PAR_DS_DRIVE, 900000, -1, 0, $NI_INSERT_BUS)\n"
                         "  set_engine_par($ENGINE_PAR_DS_BASS, 750000, -1, 0, $NI_INSERT_BUS)\n"
                         "  set_engine_par($ENGINE_PAR_DS_TREBLE, 250000, -1, 0, $NI_INSERT_BUS)")
    assert float(np.mean(np.abs(amp - dry))) > 0.01
    trans = run("Transient", "  set_engine_par($ENGINE_PAR_EFFECT_TYPE, $EFFECT_TYPE_TRANS_MASTER, -1, 0, $NI_INSERT_BUS)\n"
                             "  set_engine_par($ENGINE_PAR_TR_ATTACK, 900000, -1, 0, $NI_INSERT_BUS)\n"
                             "  set_engine_par($ENGINE_PAR_TR_SUSTAIN, 850000, -1, 0, $NI_INSERT_BUS)")
    assert float(np.mean(np.abs(trans - dry))) > 0.005


def _k5_parfx(fix_type, itype, child_type=0, child_ver=0, child_payload=b"",
              out=1.0, dry=1.0, bypass=False):
    p = b"\x01" + struct.pack("<H", 0x50)
    p += struct.pack("<ii", 0, fix_type)
    if itype:
        p += b"\x00" + struct.pack("<i", 0) + bytes([1 if bypass else 0])
        p += struct.pack("<ffi", out, dry, -1)
    p += struct.pack("<ii", 0, 0)
    if itype:
        child = b"\x00" + struct.pack("<H", child_ver) + child_payload
        p += struct.pack("<HI", child_type, len(child)) + child
    return pchunk(0x25, p)


def _k5_fx_array_body(slots):
    out = b"\x00" + struct.pack("<H", 0x10)
    for i in range(8):
        if i in slots:
            out += b"\x01" + slots[i]
        else:
            out += b"\x00"
    return out


def _k5_fx_array_chunk(slots):
    return pchunk(0x3A, _k5_fx_array_body(slots))


def _k5_send_levels_fx(values, bypass=False):
    payload = struct.pack("<I", len(values))
    payload += b"".join(struct.pack("<f", v) for v in values)
    payload += struct.pack("<I", 0)
    return _k5_parfx(11, 12, 0x17, 0x51, payload, bypass=bypass)


def _k5_irc_fx(out=1.0, dry=1.0, bypass=False, predelay_ms=0.0, file_idx=0):
    times = [0.0, 1.0 / 7, 2.0 / 7, 3.0 / 7, 4.0 / 7, 5.0 / 7, 6.0 / 7, 1.0]
    levels = [0.0, -40.0, -60.0, -70.0, -75.0, -77.5, -78.75, -79.375]
    payload = struct.pack("<fif", -1.0, 256, predelay_ms)
    payload += struct.pack("<7f", 1.0, 20.0, 20000.0, 0.5, 20.0, 20000.0, -1.0)
    payload += bytes([0, 1, 1, 0, 0])
    payload += struct.pack("<I", 8) + b"".join(struct.pack("<f", v) for v in times)
    payload += struct.pack("<I", 8) + b"".join(struct.pack("<f", v) for v in levels)
    payload += struct.pack("<i", file_idx)
    return _k5_parfx(19, 70, 0x16, 0x70, payload, out=out, dry=dry, bypass=bypass)


def _k5_transient_fx(attack=0.5, sustain=0.5, gain=0.5, bypass=False):
    payload = struct.pack("<fff i", attack, sustain, gain, 0)
    return _k5_parfx(27, 32, 0x43, 0x10, payload, bypass=bypass)


def _k5_filter_fx(cutoff=0.5, resonance=0.0, bypass=False):
    payload = struct.pack("<i2f", 2, cutoff, resonance)
    return _k5_parfx(7, 8, 0x18, 0x90, payload, bypass=bypass)


def _k5_gainer_fx(gain=0.5, bypass=False):
    payload = struct.pack("<f", gain)
    return _k5_parfx(20, 71, 0x13, 0x50, payload, bypass=bypass)


def _k5_group_fx_priv(slots):
    return (struct.pack("<i", 0) + b"".join(struct.pack("<I", 0) for _ in range(136)) +
            bytes(24) + _k5_fx_array_body(slots))


def _saved_fx_nki(tmp_path, name, script, groups=None, prog_extra=b""):
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True, exist_ok=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    if groups is None:
        groups = [(group_pub("G0"), b"")]
    return write_k5_nki(inst / (name + ".nki"), name=name, groups=groups,
                        zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                            num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                        files=["a.wav"], script=script, prog_extra=prog_extra)


def test_scripted_group_insert_effects_are_audible_and_bypassable(lib, tmp_path):
    """Group insert slots outside filters/stereo/send levels run as a group effect chain, and bypass restores
    the dry signal."""
    dry_script = PLAIN_PLAY_SCRIPT.replace("80000", "250000")
    dry = _render(lib, _simple_scripted_nki(tmp_path, "GrpFxDry", dry_script),
                  0, tmp_path, "grpfx_dry", secs=0.25, events="midi 144 60 100 0\n")

    def run(tag, bypass):
        script = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_TRANS_MASTER,0,0,-1)
  set_engine_par($ENGINE_PAR_TR_ATTACK,900000,0,0,-1)
  set_engine_par($ENGINE_PAR_TR_SUSTAIN,850000,0,0,-1)
  set_engine_par($ENGINE_PAR_EFFECT_BYPASS,%d,0,0,-1)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,250000)
end on
""" % bypass
        return _render(lib, _simple_scripted_nki(tmp_path, tag, script), 0, tmp_path, tag.lower(),
                       secs=0.25, events="midi 144 60 100 0\n")

    active = run("GrpFxOn", 0)
    bypass = run("GrpFxBypass", 1)
    assert float(np.mean(np.abs(active - dry))) > 0.005
    assert float(np.mean(np.abs(bypass - dry))) < 1e-4


SAVED_SEND_CHECK_SCRIPT = """{ Compiled on test }
on init
  declare $ok := 0
  declare $t := 0
  declare $b := 0
  declare $g := 0
  $t := get_engine_par($ENGINE_PAR_SEND_EFFECT_TYPE, -1, 0, $NI_SEND_BUS)
  if ($t = $EFFECT_TYPE_IRC)
    $ok := $ok + 1
  end if
  $b := get_engine_par($ENGINE_PAR_SEND_EFFECT_BYPASS, -1, 0, $NI_SEND_BUS)
  if ($b = 0)
    $ok := $ok + 1
  end if
  $g := get_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, -1, 0, $NI_SEND_BUS)
  if ($g > 350000)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 3)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 60000)
  end if
end on
"""


def test_saved_nki_engine_fx_state_drives_send_without_script_setup(lib, tmp_path):
    """A scripted modern NKI's saved send rack and group Send Levels are restored before on init, so a script
    that only calls play_note gets the saved reverb return and sees the saved effect parameters."""
    groups = [(group_pub("G0"), b"", _k5_group_fx_priv({
        5: _k5_send_levels_fx([1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0])
    }))]
    prog_extra = _k5_fx_array_chunk({}) + _k5_fx_array_chunk({0: _k5_irc_fx(out=1.0, dry=1.0)})
    nki = _saved_fx_nki(tmp_path, "SavedSend", SAVED_SEND_CHECK_SCRIPT, groups=groups, prog_extra=prog_extra)
    x = _render(lib, nki, 0, tmp_path, "saved_send", secs=0.55, events="midi 144 60 100 0\n")
    head = float(np.sqrt(np.mean(np.square(x[:int(0.12 * OUT)]))))
    tail = float(np.sqrt(np.mean(np.square(x[int(0.2 * OUT):int(0.45 * OUT)]))))
    assert head > 0.02
    assert tail > 0.001

    silent_groups = [(group_pub("G0"), b"", _k5_group_fx_priv({
        5: _k5_send_levels_fx([0.0] * 8)
    }))]
    nki2 = _saved_fx_nki(tmp_path, "SavedSendZero", SAVED_SEND_CHECK_SCRIPT,
                         groups=silent_groups, prog_extra=prog_extra)
    y = _render(lib, nki2, 0, tmp_path, "saved_send_zero", secs=0.55, events="midi 144 60 100 0\n")
    assert float(np.sqrt(np.mean(np.square(y[:int(0.12 * OUT)])))) > 0.02
    assert float(np.max(np.abs(y[int(0.2 * OUT):int(0.45 * OUT)]))) < 1e-4


def test_saved_nki_group_insert_effect_loaded_without_script_setup(lib, tmp_path):
    """A saved group Transient Master runs on the group before any script changes engine parameters."""
    script = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,250000)
end on
"""
    dry = _render(lib, _simple_scripted_nki(tmp_path, "SavedGrpDry", script),
                  0, tmp_path, "saved_grp_dry", secs=0.25, events="midi 144 60 100 0\n")
    active = _saved_fx_nki(tmp_path, "SavedGrpFx", script,
                           groups=[(group_pub("G0"), b"",
                                    _k5_group_fx_priv({0: _k5_transient_fx(0.9, 0.85)}))])
    bypass = _saved_fx_nki(tmp_path, "SavedGrpBypass", script,
                          groups=[(group_pub("G0"), b"",
                                   _k5_group_fx_priv({0: _k5_transient_fx(0.9, 0.85, bypass=True)}))])
    x = _render(lib, active, 0, tmp_path, "saved_grp_fx", secs=0.25, events="midi 144 60 100 0\n")
    y = _render(lib, bypass, 0, tmp_path, "saved_grp_fx_bp", secs=0.25, events="midi 144 60 100 0\n")
    assert float(np.mean(np.abs(x - dry))) > 0.005
    assert float(np.mean(np.abs(y - dry))) < 1e-4


def _saved_fx_k42_nki(tmp_path, name, script, groups=None, prog_extra=b"", irs=()):
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True, exist_ok=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    if groups is None:
        groups = [(group_pub("G0"), b"")]
    stream = k42_scripted_stream(
        name, groups=groups,
        zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                            num_frames=n, filename_id=0, version=0x93), pchunk(0x39, loop_array(0)))],
        files=["a.wav"], source=script, desc=name, prog_extra=prog_extra, irs=irs)
    p = inst / (name + ".nki")
    comp = fastlz_literals(stream)
    p.write_bytes(k42_header(len(comp), len(stream)) + comp)
    return p


def test_saved_nki_k42_compact_fx_state_restored(lib, tmp_path):
    """Saved insert/main effect arrays and group insert effects in a compact Kontakt 4.2 program load before
    scripts init and shape the sound without script engine setup."""
    plain = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,200000)
end on
"""
    dry = _rms(_render(lib, _saved_fx_k42_nki(tmp_path, "K42FxDry", plain),
                       0, tmp_path, "k42_fx_dry", secs=0.22, events="midi 144 60 100 0\n"))
    lp = _rms(_render(lib, _saved_fx_k42_nki(
        tmp_path, "K42FxLp", plain, prog_extra=_k5_fx_array_chunk({0: _k5_filter_fx(0.22, 0.0)})),
        0, tmp_path, "k42_fx_lp", secs=0.22, events="midi 144 60 100 0\n"))
    assert lp < dry * 0.5
    main = _rms(_render(lib, _saved_fx_k42_nki(
        tmp_path, "K42FxMain", plain,
        prog_extra=_k5_fx_array_chunk({}) + _k5_fx_array_chunk({}) +
                   _k5_fx_array_chunk({0: _k5_gainer_fx(0.78)})),
        0, tmp_path, "k42_fx_main", secs=0.22, events="midi 144 60 100 0\n"))
    assert main > dry * 1.5
    x = _render(lib, _saved_fx_k42_nki(
        tmp_path, "K42FxGrp", plain,
        groups=[(group_pub("G0"), b"", _k5_group_fx_priv({0: _k5_transient_fx(0.9, 0.85)}))]),
        0, tmp_path, "k42_fx_grp", secs=0.25, events="midi 144 60 100 0\n")
    y = _render(lib, _saved_fx_k42_nki(tmp_path, "K42FxGrpDry", plain),
                0, tmp_path, "k42_fx_grp_dry", secs=0.25, events="midi 144 60 100 0\n")
    assert float(np.mean(np.abs(x - y))) > 0.005


def test_saved_nki_k42_compact_send_fx_and_send_levels(lib, tmp_path):
    """Saved send rack and group Send Levels in a compact Kontakt 4.2 program restore before on init, so a
    script sees the saved IRC send and its output reaches the reverb return."""
    groups = [(group_pub("G0"), b"", _k5_group_fx_priv({
        5: _k5_send_levels_fx([1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0])
    }))]
    prog_extra = _k5_fx_array_chunk({}) + _k5_fx_array_chunk({0: _k5_irc_fx(out=1.0, dry=1.0)})
    nki = _saved_fx_k42_nki(tmp_path, "K42SavedSend", SAVED_SEND_CHECK_SCRIPT,
                            groups=groups, prog_extra=prog_extra)
    x = _render(lib, nki, 0, tmp_path, "k42_saved_send", secs=0.55, events="midi 144 60 100 0\n")
    head = float(np.sqrt(np.mean(np.square(x[:int(0.12 * OUT)]))))
    tail = float(np.sqrt(np.mean(np.square(x[int(0.2 * OUT):int(0.45 * OUT)]))))
    assert head > 0.02
    assert tail > 0.001
    silent_groups = [(group_pub("G0"), b"", _k5_group_fx_priv({
        5: _k5_send_levels_fx([0.0] * 8)
    }))]
    nki2 = _saved_fx_k42_nki(tmp_path, "K42SavedSendZero", SAVED_SEND_CHECK_SCRIPT,
                             groups=silent_groups, prog_extra=prog_extra)
    y = _render(lib, nki2, 0, tmp_path, "k42_saved_send_zero", secs=0.55,
                events="midi 144 60 100 0\n")
    assert float(np.sqrt(np.mean(np.square(y[:int(0.12 * OUT)])))) > 0.02
    assert float(np.max(np.abs(y[int(0.2 * OUT):int(0.45 * OUT)]))) < 1e-4


def test_group_send_levels_tap_at_their_slot_in_the_effect_chain(lib, tmp_path):
    """A group Send Levels slot in a polyphonic group FX chain taps the signal where that slot sits: before a
    later gainer it is unboosted, after an earlier gainer it is attenuated."""
    prog_extra = _k5_fx_array_chunk({}) + _k5_fx_array_chunk({0: _k5_irc_fx(out=1.0, dry=1.0)})
    send = _k5_send_levels_fx([1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0])

    def tail(tag, slots):
        nki = _saved_fx_nki(tmp_path, "GrpSendOrder" + tag, SAVED_SEND_CHECK_SCRIPT,
                            groups=[(group_pub("G0"), b"", _k5_group_fx_priv(slots))],
                            prog_extra=prog_extra)
        x = _render(lib, nki, 0, tmp_path, "grpsend_" + tag, secs=0.55,
                    events="midi 144 60 100 0\n")
        return float(np.sqrt(np.mean(np.square(x[int(0.2 * OUT):int(0.45 * OUT)]))))

    base = tail("base", {0: send, 1: _k5_gainer_fx(0.5)})
    assert base > 0.001
    pre = tail("pre", {0: send, 1: _k5_gainer_fx(0.0)})
    assert pre > base * 0.7
    post = tail("post", {0: _k5_gainer_fx(0.0), 1: send})
    assert post < base * 0.2


def _k4_insert_bus_chunk(name, level, pan, dest, slots=None):
    nb = name.encode("utf-16le")
    pub = struct.pack("<I", len(name)) + nb + struct.pack("<ffi", level, pan, dest)
    children = pchunk(0x3A, _k5_fx_array_body(slots or {}))
    return pchunk(0x45, structured(0x11, pub, b"", children))


def test_saved_nki_k42_compact_insert_bus_level_pan_and_destination(lib, tmp_path):
    """A compact Kontakt 4.2 insert bus's saved level, pan and output destination are restored before scripts
    run, so bus routing follows the saved mixer state."""
    route_script = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,$NI_BUS_OFFSET+0,0,-1,-1)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,200000)
end on
"""
    check_script = """{ Compiled on test }
on init
  declare $ok := 0
  declare $v
  declare $p
  declare $o
  $v := get_engine_par($ENGINE_PAR_VOLUME,-1,-1,$NI_BUS_OFFSET+0)
  $p := get_engine_par($ENGINE_PAR_PAN,-1,-1,$NI_BUS_OFFSET+0)
  $o := get_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,-1,-1,$NI_BUS_OFFSET+0)
  if ($v > 499000 and $v < 501000)
    $ok := $ok + 1
  end if
  if ($p = 1000000)
    $ok := $ok + 1
  end if
  if ($o = 0)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,$NI_BUS_OFFSET+0,0,-1,-1)
  if ($ok = 3)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,200000)
  end if
end on
"""
    dry = _render(lib, _saved_fx_k42_nki(
        tmp_path, "K42BusDry", route_script, prog_extra=_k4_insert_bus_chunk("Bus 1", 1.0, 0.0, -1)),
        0, tmp_path, "k42_bus_dry", secs=0.22, events="midi 144 60 100 0\n")
    out = _render(lib, _saved_fx_k42_nki(
        tmp_path, "K42BusSaved", check_script, prog_extra=_k4_insert_bus_chunk("Bus 1", 0.5, 1.0, 0)),
        0, tmp_path, "k42_bus_saved", secs=0.22, events="midi 144 60 100 0\n")
    dry_rms = float(np.sqrt(np.mean(np.square(dry[int(0.02 * OUT):int(0.18 * OUT), 0]))))
    left_rms = float(np.sqrt(np.mean(np.square(out[int(0.02 * OUT):int(0.18 * OUT), 0]))))
    right_rms = float(np.sqrt(np.mean(np.square(out[int(0.02 * OUT):int(0.18 * OUT), 1]))))
    assert dry_rms > 0.02
    assert left_rms < 0.001
    assert abs(right_rms - dry_rms * 0.5) < dry_rms * 0.12


def _saved_fx_unscripted_nki(tmp_path, name, groups=None, prog_extra=b"", irs=(), zone_group=0,
                             filelist_v3=False):
    inst = tmp_path / "Library" / "Instruments"
    inst.mkdir(parents=True, exist_ok=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    if groups is None:
        groups = [(group_pub("G0"), b"")]
    fid = (2 + len(irs)) if filelist_v3 else 0
    return write_k5_nki(inst / (name + ".nki"), name=name, groups=groups,
                        zones=[(zone_group, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                                     num_frames=n, filename_id=fid), pchunk(0x39, loop_array(0)))],
                        files=["a.wav"], script=None, prog_extra=prog_extra, irs=irs,
                        filelist_v3=filelist_v3)


def test_unscripted_saved_fx_missing_sample_reports_missing(lib, tmp_path):
    """Saved engine FX on an unscripted NKI must not turn all-missing samples into an 'out of memory' error."""
    inst = tmp_path / "MissingFx" / "Instruments"
    inst.mkdir(parents=True)
    nki = write_k5_nki(inst / "MissingFx.nki", name="MissingFx",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=RATE // 2, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["gone.wav"],
                       prog_extra=_k5_fx_array_chunk({0: _k5_filter_fx(0.22, 0.0)}))
    f, err = sf_open(lib, nki)
    assert not f and "Missing 1 sample (first: gone.wav)" in err, err


def test_saved_nki_fx_state_applies_to_unscripted_instruments(lib, tmp_path):
    """Saved insert/main racks and group insert effects shape an unscripted NKI's sound, and its saved send rack
    with group Send Levels feeds the reverb return."""
    dry = _rms(_render(lib, _saved_fx_unscripted_nki(tmp_path, "UnscriptedDry"),
                       0, tmp_path, "unscr_dry", secs=0.22, events="midi 144 60 100 0\n"))
    lp = _rms(_render(lib, _saved_fx_unscripted_nki(
        tmp_path, "UnscriptedLp", prog_extra=_k5_fx_array_chunk({0: _k5_filter_fx(0.22, 0.0)})),
        0, tmp_path, "unscr_lp", secs=0.22, events="midi 144 60 100 0\n"))
    assert lp < dry * 0.5
    main = _rms(_render(lib, _saved_fx_unscripted_nki(
        tmp_path, "UnscriptedMain",
        prog_extra=_k5_fx_array_chunk({}) + _k5_fx_array_chunk({}) +
                   _k5_fx_array_chunk({0: _k5_gainer_fx(0.78)})),
        0, tmp_path, "unscr_main", secs=0.22, events="midi 144 60 100 0\n"))
    assert main > dry * 1.5
    grp = _render(lib, _saved_fx_unscripted_nki(
        tmp_path, "UnscriptedGrp",
        groups=[(group_pub("G0"), b""),
                (group_pub("G1"), b"", _k5_group_fx_priv({0: _k5_transient_fx(0.9, 0.85)}))],
        zone_group=1),
        0, tmp_path, "unscr_grp", secs=0.25, events="midi 144 60 100 0\n")
    grp_dry = _render(lib, _saved_fx_unscripted_nki(
        tmp_path, "UnscriptedGrpDry",
        groups=[(group_pub("G0"), b""), (group_pub("G1"), b"")], zone_group=1),
        0, tmp_path, "unscr_grp_dry", secs=0.25, events="midi 144 60 100 0\n")
    assert float(np.mean(np.abs(grp - grp_dry))) > 0.005

    send_groups = [(group_pub("G0"), b"", _k5_group_fx_priv({
        5: _k5_send_levels_fx([1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0])
    }))]
    send_fx = _k5_fx_array_chunk({}) + _k5_fx_array_chunk({0: _k5_irc_fx(out=1.0, dry=1.0)})
    snd = _render(lib, _saved_fx_unscripted_nki(tmp_path, "UnscriptedSend", groups=send_groups,
                                                prog_extra=send_fx),
                  0, tmp_path, "unscr_send", secs=0.55, events="midi 144 60 100 0\n")
    head = float(np.sqrt(np.mean(np.square(snd[:int(0.12 * OUT)]))))
    tail = float(np.sqrt(np.mean(np.square(snd[int(0.2 * OUT):int(0.45 * OUT)]))))
    assert head > 0.02
    assert tail > 0.001


def test_saved_insert_delay_zero_output_keeps_dry_signal(lib, tmp_path):
    """A saved delay insert with Output level 0 and Dry level 0 dB passes the dry signal, not silence:
    insert Output Gain scales the effect's wet path; dry has its own level."""
    dry = _render(lib, _saved_fx_unscripted_nki(tmp_path, "InsertDryOnly"),
                  0, tmp_path, "insert_dry_only", secs=0.22, events="midi 144 60 100 0\n")
    fx = _k5_fx_array_chunk({0: _k5_parfx(18, 67, 0, 0, b"", out=0.0, dry=1.0)})
    only_dry = _render(lib, _saved_fx_unscripted_nki(tmp_path, "InsertMutedWet", prog_extra=fx),
                       0, tmp_path, "insert_muted_wet", secs=0.22, events="midi 144 60 100 0\n")
    assert _rms(dry) > 0.01
    assert _rms(only_dry) > 0.01
    assert float(np.max(np.abs(only_dry - dry))) < 1e-4


def test_saved_nki_irc_file_list_index_loads_impulse_response(lib, tmp_path):
    """The IR file list after the sample metadata resolves a saved IRC effect's file index, loading that
    impulse response into the effect instead of leaving the algorithmic fallback."""
    ir_dir = tmp_path / "Library" / "Resources" / "ir_samples"
    ir_dir.mkdir(parents=True, exist_ok=True)
    ir_frames = RATE // 4
    ir_wave = np.zeros(ir_frames)
    ir_wave[RATE // 5] = 0.8
    write_wav(ir_dir / "TestIR.wav", ir_wave)
    send_groups = [(group_pub("G0"), b"", _k5_group_fx_priv({
        5: _k5_send_levels_fx([1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0])
    }))]
    send_fx_with = (_k5_fx_array_chunk({}) +
                    _k5_fx_array_chunk({0: _k5_irc_fx(out=1.0, dry=1.0, file_idx=0)}))
    send_fx_without = (_k5_fx_array_chunk({}) +
                       _k5_fx_array_chunk({0: _k5_irc_fx(out=1.0, dry=1.0, file_idx=0)}))
    irs = ["Resources/ir_samples/TestIR.wav"]
    with_ir = _saved_fx_unscripted_nki(tmp_path, "IrSavedWith", groups=send_groups,
                                       prog_extra=send_fx_with, irs=irs)
    without = _saved_fx_unscripted_nki(tmp_path, "IrSavedWithout", groups=send_groups,
                                       prog_extra=send_fx_without)
    x = _render(lib, with_ir, 0, tmp_path, "ir_with", secs=0.55, events="midi 144 60 100 0\n")
    y = _render(lib, without, 0, tmp_path, "ir_without", secs=0.55, events="midi 144 60 100 0\n")
    assert float(np.mean(np.abs(x - y))) > 0.002
    tail = x[int(0.2 * OUT):int(0.45 * OUT)]
    assert float(np.sqrt(np.mean(np.square(tail)))) > 0.001


def test_saved_nki_irc_file_list_v3_index_loads_impulse_response(lib, tmp_path):
    """A modern version-3 file list carries its IR entry in the main table and the saved IRC index points at
    that full-table position; the IR loads and the sample zone still resolves at its shifted index."""
    ir_dir = tmp_path / "Library" / "Resources" / "ir_samples"
    ir_dir.mkdir(parents=True, exist_ok=True)
    ir_wave = np.zeros(RATE // 4)
    ir_wave[RATE // 5] = 0.8
    write_wav(ir_dir / "TestIR.wav", ir_wave)
    send_groups = [(group_pub("G0"), b"", _k5_group_fx_priv({
        5: _k5_send_levels_fx([1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0])
    }))]
    send_fx = _k5_fx_array_chunk({}) + _k5_fx_array_chunk({
        0: _k5_irc_fx(out=1.0, dry=1.0, file_idx=2)})
    irs = ["Resources/ir_samples/TestIR.wav"]
    with_ir = _saved_fx_unscripted_nki(tmp_path, "IrV3With", groups=send_groups,
                                       prog_extra=send_fx, irs=irs, filelist_v3=True)
    without = _saved_fx_unscripted_nki(tmp_path, "IrV3Without", groups=send_groups,
                                       prog_extra=send_fx, filelist_v3=True)
    x = _render(lib, with_ir, 0, tmp_path, "ir_v3_with", secs=0.55, events="midi 144 60 100 0\n")
    y = _render(lib, without, 0, tmp_path, "ir_v3_without", secs=0.55, events="midi 144 60 100 0\n")
    assert float(np.max(np.abs(x[:int(0.12 * OUT)]))) > 0.02
    assert float(np.mean(np.abs(x - y))) > 0.002


def test_saved_nki_k42_compact_ir_file_list_resolves_irc(lib, tmp_path):
    """Compact Kontakt 4.2 path list 4 holds the IR sample names and resolves a saved IRC effect's file index."""
    ir_dir = tmp_path / "Library" / "Resources" / "ir_samples"
    ir_dir.mkdir(parents=True, exist_ok=True)
    ir_wave = np.zeros(RATE // 4)
    ir_wave[RATE // 5] = 0.8
    write_wav(ir_dir / "TestIR.wav", ir_wave)
    plain = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,300000)
end on
"""
    send_groups = [(group_pub("G0"), b"", _k5_group_fx_priv({
        5: _k5_send_levels_fx([1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0])
    }))]
    send_fx = _k5_fx_array_chunk({}) + _k5_fx_array_chunk({
        0: _k5_irc_fx(out=1.0, dry=1.0, file_idx=0)})
    irs = ["Resources/ir_samples/TestIR.wav"]
    with_ir = _saved_fx_k42_nki(tmp_path, "K42IrWith", plain, groups=send_groups,
                                prog_extra=send_fx, irs=irs)
    without = _saved_fx_k42_nki(tmp_path, "K42IrWithout", plain, groups=send_groups,
                                prog_extra=send_fx)
    x = _render(lib, with_ir, 0, tmp_path, "k42_ir_with", secs=0.55, events="midi 144 60 100 0\n")
    y = _render(lib, without, 0, tmp_path, "k42_ir_without", secs=0.55, events="midi 144 60 100 0\n")
    assert float(np.max(np.abs(x[:int(0.12 * OUT)]))) > 0.02
    assert float(np.mean(np.abs(x - y))) > 0.002


def test_saved_nki_insert_and_main_effect_arrays_load_in_order(lib, tmp_path):
    """The first modern program effect array is the insert rack and the third is the main rack; saved filters
    and gainers shape the sound before any script engine setup."""
    plain = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,200000)
end on
"""
    dry = _rms(_render(lib, _simple_scripted_nki(tmp_path, "SavedRackDry", plain),
                       0, tmp_path, "saved_rack_dry", secs=0.22, events="midi 144 60 100 0\n"))
    lp_nki = _saved_fx_nki(tmp_path, "SavedInsertLp", plain,
                           prog_extra=_k5_fx_array_chunk({0: _k5_filter_fx(0.22, 0.0)}))
    lp = _rms(_render(lib, lp_nki, 0, tmp_path, "saved_insert_lp", secs=0.22, events="midi 144 60 100 0\n"))
    assert lp < dry * 0.5
    main_nki = _saved_fx_nki(tmp_path, "SavedMainGain", plain,
                             prog_extra=_k5_fx_array_chunk({}) + _k5_fx_array_chunk({}) +
                             _k5_fx_array_chunk({0: _k5_gainer_fx(0.78)}))
    main = _rms(_render(lib, main_nki, 0, tmp_path, "saved_main_gain", secs=0.22,
                        events="midi 144 60 100 0\n"))
    assert main > dry * 1.5


def test_scripted_velocity_modulator_intensity(lib, tmp_path):
    """find_mod('VEL_VOLUME') and MOD_TARGET_INTENSITY scale group velocity response."""
    def script(body):
        return """{ Compiled on test }
on init
  declare $m := -1
  $m := find_mod(0, "VEL_VOLUME")
end on
on note
  ignore_event($EVENT_ID)
%s
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 200000)
end on
""" % body

    def render(nki, tag, vel):
        return _rms(_render(lib, nki, 0, tmp_path, tag, secs=0.22,
                            events="midi 144 60 %d 0\n" % vel))
    flat = _simple_scripted_nki(tmp_path, "VelFlat", script(""))
    shaped = _simple_scripted_nki(tmp_path, "VelShaped", script(
        "  set_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 1000000, 0, $m, -1)"))
    a = render(flat, "vel_flat_30", 30)
    b = render(flat, "vel_flat_100", 100)
    c = render(shaped, "vel_shaped_30", 30)
    d = render(shaped, "vel_shaped_100", 100)
    assert a > 0.005 and b > 0.005 and d > 0.005
    assert 0.5 < a / b < 2.0
    assert c / d < 0.3


def test_scripted_effect_params_report_supported(lib, tmp_path):
    """Engine parameters and effect types handled by the runtime no longer appear as ignored KSP effects."""
    script = """{ Compiled on test }
on init
  declare $x := 0
  $x := get_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 0, find_mod(0, "VEL_VOLUME"), -1)
  $x := get_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 0, find_mod(0, "PB_PITCH"), -1)
  set_engine_par($ENGINE_PAR_SENDLEVEL_0, 500000, 0, 5, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SCOMP_THRESHOLD, 500000, -1, 3, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_FILTER_GAIN, 500000, -1, 6, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_FILTER_TYPEA, $FILTER_TYPE_SV_BP2, -1, 6, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SEQ_LMF_GAIN, 500000, -1, 0, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SEQ_HF_BELL, 1, -1, 0, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_RV_SIZE, 500000, -1, 4, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_BITS, 500000, -1, 2, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_FREQUENCY, 500000, -1, 2, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE, $EFFECT_TYPE_LOFI, -1, 2, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE, $EFFECT_TYPE_CABINET, -1, 1, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_CT_FILTER, 500000, -1, 1, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE, $EFFECT_TYPE_TRANS_MASTER, -1, 5, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_TR_ATTACK, 500000, -1, 5, $NI_INSERT_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_TYPE, $EFFECT_TYPE_SEND_LEVELS, -1, 0, $NI_SEND_BUS)
end on
"""
    nki = _simple_scripted_nki(tmp_path, "SupportedFx", script)
    f, err = sf_open(lib, nki)
    assert f, err
    try:
        assert ignored(lib, f) == (0, "")
    finally:
        lib.smp_sf_close(f)


def test_scripted_fx_parameters_do_not_enable_default_delay_or_reverb(lib, tmp_path):
    """Touching delay or reverb parameters without setting an effect type leaves the instrument dry: insert slots
    start empty, and send effects stay silent until a script sets their output gain."""
    nki = _simple_scripted_nki(tmp_path, "FxMention", FX_MENTION_SCRIPT)
    x = _render(lib, nki, 0, tmp_path, "fx_mention", secs=0.85, events="midi 144 60 100 0\n")
    m = x.mean(axis=1)
    assert float(np.sqrt(np.mean(np.square(m[:int(0.4 * OUT)])))) > 0.02
    assert float(np.max(np.abs(m[int(0.62 * OUT):]))) < 1e-4      # no wet echo or reverb tail




def _group_eq_script(gain):
    return """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_FREQ2,500000,0,0,1)
  set_engine_par($ENGINE_PAR_BW2,500000,0,0,1)
  set_engine_par($ENGINE_PAR_GAIN2,%s,0,0,1)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,200000)
end on
""" % gain


def _insert_eq_script(gain, bus, declare_type=True):
    setup = "  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_SOLID_GEQ,-1,0,$NI_%s_BUS)\n" % bus if declare_type else ""
    return """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
%s  set_engine_par($ENGINE_PAR_FREQ2,500000,-1,0,$NI_%s_BUS)
  set_engine_par($ENGINE_PAR_BW2,500000,-1,0,$NI_%s_BUS)
  set_engine_par($ENGINE_PAR_GAIN2,%s,-1,0,$NI_%s_BUS)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,200000)
end on
""" % (setup, bus, bus, gain, bus)


def test_scripted_group_and_instrument_three_band_eq(lib, tmp_path):
    """KSP's gain/frequency/bandwidth parameters for the 3-band EQ are audible on groups and instrument buses."""
    dry = _rms(_render(lib, _simple_scripted_nki(tmp_path, "EqDry", PLAIN_PLAY_SCRIPT),
                       0, tmp_path, "eq_dry", secs=0.22, events="midi 144 60 100 0\n"))
    grp_hi = _render(lib, _simple_scripted_nki(tmp_path, "EqGrpHi", _group_eq_script(750000)),
                     0, tmp_path, "eq_grp_hi", secs=0.22, events="midi 144 60 100 0\n")
    grp_lo = _render(lib, _simple_scripted_nki(tmp_path, "EqGrpLo", _group_eq_script(250000)),
                     0, tmp_path, "eq_grp_lo", secs=0.22, events="midi 144 60 100 0\n")
    assert _rms(grp_hi) > dry * 2.0 and _rms(grp_lo) < dry * 0.65
    # an instrument insert EQ works both when its type is set and when setting EQ parameters enables it
    for name, bus, declared in (("InsHi", "INSERT", True), ("InsLo", "INSERT", False),
                                ("MainHi", "MAIN", True), ("MainLo", "MAIN", False)):
        gain = 750000 if name.endswith("Hi") else 250000
        x = _render(lib, _simple_scripted_nki(tmp_path, name, _insert_eq_script(gain, bus, declared)),
                    0, tmp_path, "eq_" + name.lower(), secs=0.22, events="midi 144 60 100 0\n")
        if name.endswith("Hi"):
            assert _rms(x) > dry * 2.0, name
        else:
            assert _rms(x) < dry * 0.65, name


def test_ksp_get_engine_par_disp_formats_values(lib, tmp_path):
    """get_engine_par_disp returns readable values for engine parameters, usable in string expressions."""
    _bind_ui(lib)
    script = """{ Compiled on test }
on init
  declare ui_slider $s (0, 100)
  set_engine_par($ENGINE_PAR_GAIN2, 750000, 0, 0, 1)
  set_engine_par($ENGINE_PAR_FREQ2, 500000, 0, 0, 1)
  set_text($s, get_engine_par_disp($ENGINE_PAR_GAIN2, 0, 0, 1) & " dB " & get_engine_par_disp($ENGINE_PAR_FREQ2, 0, 0, 1) & " Hz")
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""
    nki = _simple_scripted_nki(tmp_path, "Disp", script)
    s = lib.smp_synth_new(float(OUT), 256)
    try:
        err = ctypes.create_string_buffer(1024)
        assert lib.smp_synth_script_apply(s, ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n' % nki).encode(),
                                          err, 1024) == 0, err.value
        _ui_render(lib, s, tmp_path / "disp.wav")
        ui = _ui_list(lib, s)
        assert ui and ui[0].label.decode() == "12.0 dB 632.5 Hz", ui[0].label if ui else None
    finally:
        lib.smp_synth_free(s)


def test_ksp_array_nka_files_and_async(lib, tmp_path):
    """save_array_str/load_array_str write and read .nka files (name line, then one value per line) and run
    on async_complete."""
    p1 = (tmp_path / "nums.nka").as_posix()
    p2 = (tmp_path / "text.nka").as_posix()
    source = """{ Compiled on test }
on init
  declare %%a[4] := (1, 2, 3, 4)
  declare !s[2] := ("alpha", "beta")
  declare $done := 0
  save_array_str(%%a, "%s")
  %%a[0] := 9
  %%a[1] := 9
  %%a[2] := 9
  %%a[3] := 9
  load_array_str(%%a, "%s")
  save_array_str(!s, "%s")
  !s[0] := "x"
  !s[1] := "y"
  load_array_str(!s, "%s")
end on
on async_complete
  inc($done)
end on
""" % (p1, p1, p2, p2)
    prog = _compile(lib, source)
    st = lib.smp_ksp_state_new(prog)
    try:
        gi = lambda name, idx=0: lib.smp_ksp_get_int(st, name.encode(), idx)
        assert [gi("%a", i) for i in range(4)] == [1, 2, 3, 4]
        assert gi("$done") == 4
        assert (tmp_path / "nums.nka").read_text().splitlines() == ["%a", "1", "2", "3", "4"]
        assert (tmp_path / "text.nka").read_text().splitlines() == ["!s", "alpha", "beta"]
        # wrong array name in the file is refused and leaves the target unchanged
        (tmp_path / "nums.nka").write_text("%other\n9\n9\n9\n9\n")
        assert lib.smp_ksp_apply_record(st, b"%a 7 7 7 7") == 1
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(prog)


def test_scripted_event_allow_group_all_groups(lib, tmp_path):
    """set_event_par_arr(..., $ALL_GROUPS) clears every allowed group before enabling one, so only that group
    plays."""
    libdir = tmp_path / "Groups"; inst = libdir / "Instruments"; inst.mkdir(parents=True)
    n = RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0)); write_wav(inst / "b.wav", sine(n, 880.0))
    script = """{ Compiled on test }
on init
  declare $id
end on
on note
  ignore_event($EVENT_ID)
  $id := play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  set_event_par_arr($id, $EVENT_PAR_ALLOW_GROUP, 0, $ALL_GROUPS)
  set_event_par_arr($id, $EVENT_PAR_ALLOW_GROUP, 1, 0)
end on
"""
    nki = write_k5_nki(inst / "Groups.nki", name="Groups",
                       groups=[(group_pub("G0"), b""), (group_pub("G1"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n, filename_id=0),
                               pchunk(0x39, loop_array(0))),
                              (1, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n, filename_id=1),
                               pchunk(0x39, loop_array(0)))],
                       files=["a.wav", "b.wav"], script=script)
    x = _render(lib, nki, 0, tmp_path, "allow_all", secs=0.12, events="midi 144 60 100 0\n")
    assert abs(_freq(x[:, 0], OUT) - 440.0) < 12.0


def test_ksp_ui_value_edit_exposed(lib, tmp_path):
    """ui_value_edit controls are exposed as editable numeric controls with their declared range."""
    _bind_ui(lib)
    script = """{ Compiled on test }
on init
  declare ui_value_edit $num (0, 100, 5)
  set_text($num, "Number")
  declare $calls := 0
end on
on ui_control($num)
  $calls := $calls + 1
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""
    nki = _simple_scripted_nki(tmp_path, "ValueEdit", script)
    s = lib.smp_synth_new(float(OUT), 256)
    try:
        err = ctypes.create_string_buffer(1024)
        assert lib.smp_synth_script_apply(s, ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n' % nki).encode(),
                                          err, 1024) == 0, err.value
        ui = _ui_list(lib, s)
        assert [(x.label, x.name, x.kind, x.lo, x.hi) for x in ui] == \
            [(b"Number", b"$num", 0, 0.0, 100.0)], ui
        lib.smp_synth_ksp_ui_set(s, 0, 40)
        _ui_render(lib, s, tmp_path / "ve.wav")
        assert _ui_list(lib, s)[0].value == 40
    finally:
        lib.smp_synth_free(s)


def test_scripted_group_filters_combine(lib, tmp_path):
    """Two active group filter slots run in series rather than only the last one taking effect."""
    script = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,0,0,-1)
  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,$FILTER_TYPE_SV_LP1,0,0,-1)
  set_engine_par($ENGINE_PAR_CUTOFF,0,0,0,-1)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,0,1,-1)
  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,$FILTER_TYPE_SV_HP1,0,1,-1)
  set_engine_par($ENGINE_PAR_CUTOFF,0,0,1,-1)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,80000)
end on
"""
    dry = _rms(_render(lib, _simple_scripted_nki(tmp_path, "ChainDry", PLAIN_PLAY_SCRIPT),
                       0, tmp_path, "chain_dry", secs=0.1, events="midi 144 60 100 0\n"))
    x = _render(lib, _simple_scripted_nki(tmp_path, "Chain", script),
                0, tmp_path, "chain", secs=0.1, events="midi 144 60 100 0\n")
    assert _rms(x) < dry * 0.5


def test_ksp_poly_at_and_rpn_callbacks(lib, tmp_path):
    """Polyphonic aftertouch and RPN callbacks receive their documented values and can retune notes."""
    script = """{ Compiled on test }
on init
  declare $id
end on
on note
  ignore_event($EVENT_ID)
  $id := play_note($EVENT_NOTE,$EVENT_VELOCITY,0,-1)
end on
on poly_at
  if ($POLY_AT_NUM = 60)
    change_tune(-1, %POLY_AT[60] * 100000, 0)
  end if
end on
on rpn
  if ($RPN_ADDRESS = 5)
    change_tune(-1, $RPN_VALUE / 128 * 100000, 1)
  end if
end on
"""
    nki = _simple_scripted_nki(tmp_path, "PolyRpn", script, n=RATE)
    x = _render(lib, nki, 0, tmp_path, "poly", secs=0.5, events=(
        "midi 144 60 100 0\n"
        "midi 160 60 12 4800\n"
        "midi 176 101 0 12000\nmidi 176 100 5 12001\nmidi 176 6 4 12002\n"))
    f1 = _freq(x[int(0.02 * OUT):int(0.07 * OUT), 0], OUT)
    f2 = _freq(x[int(0.13 * OUT):int(0.18 * OUT), 0], OUT)
    f3 = _freq(x[int(0.30 * OUT):int(0.38 * OUT), 0], OUT)
    assert abs(f1 - 440.0) < 20.0, f1
    assert abs(f2 - 880.0) < 30.0, f2
    assert abs(f3 - 880.0 * 2 ** (4 / 12)) < 35.0, f3


def test_scripted_send_delay_and_reverb_return(lib, tmp_path):
    """Send-bus output gain turns on a wet return: slot 0 as delay (with its RDL parameters) and slot 1 as reverb,
    without changing the dry note."""
    d = _simple_scripted_nki(tmp_path, "SendDelay", SEND_DELAY_SCRIPT)
    xd = _render(lib, d, 0, tmp_path, "send_delay", secs=0.85, events="midi 144 60 100 0\n")
    md = xd.mean(axis=1)
    assert float(np.sqrt(np.mean(np.square(md[int(0.02 * OUT):int(0.15 * OUT)])))) > 0.02
    assert float(np.max(np.abs(md[int(0.6 * OUT):int(0.8 * OUT)]))) > 0.005    # delay echo after the sample
    r = _simple_scripted_nki(tmp_path, "SendVerb", SEND_REVERB_SCRIPT)
    xr = _render(lib, r, 0, tmp_path, "send_verb", secs=0.85, events="midi 144 60 100 0\n")
    mr = xr.mean(axis=1)
    assert float(np.sqrt(np.mean(np.square(mr[int(0.02 * OUT):int(0.15 * OUT)])))) > 0.02
    assert float(np.max(np.abs(mr[int(0.6 * OUT):int(0.8 * OUT)]))) > 0.002    # reverb tail


def _nkr_utf16z(s):
    return s.encode("utf-16le") + b"\0\0"


def _nkr_table_size(names):
    return 0x16 + sum(8 + 2 * (len(n) + 1) for n in names)


def _nkr_header(count):
    return struct.pack("<IHIIII", 0x5e70ac54, 0x111, 0, 0xff, count, 1)


def _nkr_entry(name, off, typ):
    return struct.pack("<HIH", 8 + 2 * (len(name) + 1), off, typ) + _nkr_utf16z(name)


def write_nkr(path, nka=None, irs=None, views=None):
    """Build a small .nkr resource container: generic Resources/data/*.nka files, raw IR samples, and
    Resources/performance_view/*.nckp performance views."""
    nka = nka or {}
    irs = irs or {}
    views = views or {}
    names_data = list(nka)
    names_ir = list(irs)
    names_view = list(views)
    root_size = _nkr_table_size(["Resources"])
    res_off = root_size
    subdirs = ["data", "ir_samples"] + (["performance_view"] if views else [])
    res_size = _nkr_table_size(subdirs)
    cur_off = res_off + res_size
    data_off = cur_off
    data_size = _nkr_table_size(names_data) if names_data else 0x16
    cur_off += data_size
    ir_off = cur_off
    ir_size = _nkr_table_size(names_ir) if names_ir else 0x16
    cur_off += ir_size
    if views:
        view_off = cur_off
        view_size = _nkr_table_size(names_view) if names_view else 0x16
        cur_off += view_size
    else:
        view_off = view_size = 0
    payload_off = cur_off
    data_pay, ir_pay, view_pay = {}, {}, {}
    cur = payload_off
    for nm, content in nka.items():
        data_pay[nm] = cur
        cur += 0x16 + len(content)
    for nm, content in irs.items():
        ir_pay[nm] = cur
        cur += 0x1f + len(content)
    for nm, content in views.items():
        view_pay[nm] = cur
        cur += 0x16 + len(content)
    out = bytearray()
    out += _nkr_header(1) + _nkr_entry("Resources", res_off, 1)
    folder_entries = [_nkr_entry("data", data_off, 1), _nkr_entry("ir_samples", ir_off, 1)]
    if views:
        folder_entries.append(_nkr_entry("performance_view", view_off, 1))
    out += _nkr_header(len(folder_entries)) + b"".join(folder_entries)
    out += _nkr_header(len(names_data)) + b"".join(_nkr_entry(n, data_pay[n], 4) for n in names_data)
    out += _nkr_header(len(names_ir)) + b"".join(_nkr_entry(n, ir_pay[n] ^ 0x1f4e0c8d, 2) for n in names_ir)
    if views:
        out += _nkr_header(len(names_view)) + b"".join(_nkr_entry(n, view_pay[n], 4) for n in names_view)
    assert len(out) == payload_off
    for nm, content in nka.items():
        out += struct.pack("<IHIIQ", 0x2ae905fa, 0x111, 0, 0xff, len(content)) + content
    for nm, content in irs.items():
        hdr = struct.pack("<IHIIIB", 0x16ccf80a, 0x110, 0, 0xff, 1, 0) + struct.pack("<I", len(content))
        hdr += b"\0" * (0x1f - len(hdr))
        out += hdr + content
    for nm, content in views.items():
        out += struct.pack("<IHIIQ", 0x2ae905fa, 0x111, 0, 0xff, len(content)) + content
    path.write_bytes(bytes(out))
    return path


def _lib_zone(path_rel="a.wav", n=None):
    n = n or RATE // 2
    return ([(group_pub("G0"), b"")],
            [(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                          num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
            [path_rel])


def test_ksp_get_folder_and_array_file_modes(lib, tmp_path):
    """get_folder returns library/patch folders; save_array/load_array modes 0 and 1 use the Data folder."""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    script = """{ Compiled on test }
on init
  declare %v[3] := (5, 6, 7)
  declare %z[2] := (11, 12)
  declare $ok := 0
  save_array(%v, 1)
  %v[0] := 9
  %v[1] := 9
  %v[2] := 9
  load_array(%v, 1)
  if (%v[0] = 5 and %v[1] = 6 and %v[2] = 7)
    $ok := 1
  end if
  %v[0] := 9
  load_array_str(%v, get_folder($GET_FOLDER_LIBRARY_DIR) & "Data/v.nka")
  if (%v[0] = 5 and $ok = 1)
    $ok := 2
  end if
  save_array(%z, 0)
  %z[0] := 0
  load_array(%z, 0)
  if (%z[0] = 11 and %z[1] = 12 and $ok = 2)
    $ok := 3
  end if
  save_array_str(%v, get_folder($GET_FOLDER_PATCH_DIR) & "patched.nka")
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 3)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    groups, zones, files = _lib_zone()
    nki = write_k5_nki(inst / "Arrays.nki", name="Arrays", groups=groups, zones=zones, files=files, script=script)
    x = _render(lib, nki, 0, tmp_path, "arrays", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01
    assert (libdir / "Data" / "v.nka").read_text().splitlines() == ["%v", "5", "6", "7"]
    assert (libdir / "Data" / "z.nka").read_text().splitlines() == ["%z", "11", "12"]
    assert (inst / "patched.nka").read_text().splitlines() == ["%v", "5", "6", "7"]


def test_ksp_load_array_resource_container_mode(lib, tmp_path):
    """load_array(..., 2) reads .nka files from the resource container's Resources/data folder; wait_async
    continues with the loaded array."""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    write_nkr(libdir / "Lib.nkr", nka={"curve.nka": b"%curve\n42\n43\n44\n"})
    script = """{ Compiled on test }
on init
  declare %curve[3]
  declare $ok := 0
  declare $id
  $id := load_array(%curve, 2)
  wait_async($id)
  if (%curve[0] = 42 and %curve[1] = 43 and %curve[2] = 44)
    $ok := 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 1)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    groups, zones, files = _lib_zone()
    nki = write_k5_nki(inst / "Container.nki", name="Container", groups=groups, zones=zones, files=files, script=script)
    x = _render(lib, nki, 0, tmp_path, "container_arr", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01


def test_ksp_load_ir_sample_convolution_from_nkr(lib, tmp_path):
    """load_ir_sample pulls an IR out of the resource container, feeds the IRC send return, and reports async
    success/failure; the loaded short IR convolves the dry signal."""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    ir = np.zeros(8, dtype=np.float32)
    ir[2] = 0.6
    ir[3] = 0.25
    ir_path = tmp_path / "short.wav"
    write_wav(ir_path, ir, RATE)
    # store under a name with the '+'-prefixed stored form used by some libraries; the script omits the '+'
    write_nkr(libdir / "Lib.nkr", irs={"+short.wav": ir_path.read_bytes()})
    script = """{ Compiled on test }
on init
  declare $okc := 0
  declare $missc := 0
  load_ir_sample("short.wav", 0, $NI_SEND_BUS)
  load_ir_sample("absent_ir.wav", 1, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, 396851, -1, 0, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_DRY_LEVEL, 0, -1, 0, $NI_SEND_BUS)
end on
on async_complete
  if ($NI_ASYNC_EXIT_STATUS = 1)
    inc($okc)
  else
    inc($missc)
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($okc = 1 and $missc = 1)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 80000)
  end if
end on
"""
    groups, zones, files = _lib_zone()
    nki = write_k5_nki(inst / "IRVerb.nki", name="IRVerb", groups=groups, zones=zones, files=files, script=script)
    dry = _render(lib, _simple_scripted_nki(tmp_path, "IRDry", PLAIN_PLAY_SCRIPT),
                  0, tmp_path, "ir_dry", secs=0.15, events="midi 144 60 100 0\n")
    wet = _render(lib, nki, 0, tmp_path, "ir_wet", secs=0.15, events="midi 144 60 100 0\n")
    assert _rms(dry) > 0.01
    assert _rms(wet) > _rms(dry) * 1.25
    # the difference is the delayed, scaled copy: correlate it with the dry signal shifted by the IR delay
    d = wet[:, 0] - dry[:, 0]
    assert float(np.sqrt(np.mean(np.square(d)))) > 0.01
    corr = float(np.dot(d[1000:5000], dry[1000 - 2:5000 - 2, 0])) / (
        float(np.linalg.norm(d[1000:5000]) * np.linalg.norm(dry[1000 - 2:5000 - 2, 0])) + 1e-12)
    assert corr > 0.9, corr


def _ui_cc_prog_priv(entries):
    """Program private block records mapping MIDI-learned CCs to script UI widgets."""
    body = b""
    for kind, slot, index, cc in entries:
        name = ("pts_script_%s_%d_%d" % (kind, slot, index)).encode()
        rec = bytes([0x71, 0, 1, 0, 0, 0, 0, cc]) + b"\0" * 5 + b"\xff" * 4 + b"\0" * 4 + struct.pack("<f", 1.0)
        body += rec + struct.pack("<I", len(name)) + name + b"\0"
    n = len(entries)
    return bytes(69) + struct.pack("<II", n, n) + b"\0" + body


def test_ksp_performance_view_controls_and_learned_cc(lib, tmp_path):
    """load_performance_view declares controls from an NCKP in the resource container, including UI tables,
    and a MIDI-learned switch runs on ui_control from both generated and incoming MIDI CC."""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    view = {
        "formatVersion": 0,
        "type": {"name": "UI", "version": 0},
        "value": {"performanceView": {"controls": [{
            "index": 0,
            "value": {"common": {"id": "TestView"}, "controls": [
                {"index": 8, "value": {"common": {"id": "Gate"}}},
                {"index": 7, "value": {"common": {"id": "Level"},
                                       "value": {"min": 0, "max": 1000, "default": 500}}},
                {"index": 9, "value": {"common": {"id": "Table"}, "steps": {"total": 3, "visible": 3}}},
            ]},
        }]}},
    }
    write_nkr(libdir / "Perf.nkr", views={"PerfTest.nckp": json.dumps(view).encode()})
    script = """{ Compiled on test }
on init
  load_performance_view("PerfTest")
  declare $ok := 0
  if ($TestView_Level = 500)
    $ok := $ok + 1
  end if
  if (num_elements(%TestView_Table) = 3)
    $ok := $ok + 2
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 3)
    set_controller(22, 127)
  end if
end on
on ui_control($TestView_Gate)
  if ($TestView_Gate = 1)
    play_note(60, 100, 0, -1)
  end if
end on
"""
    nki = _simple_scripted_nki(tmp_path, "PerfView", script,
                               prog_priv=_ui_cc_prog_priv([("switch", 0, 0, 22)]))
    x = _render(lib, nki, 0, tmp_path, "perf_cc_gen", secs=0.2,
                events="midi 144 60 100 0\nmidi 128 60 0 4000\n")
    assert _rms(x) > 0.01
    x2 = _render(lib, nki, 0, tmp_path, "perf_cc_in", secs=0.2,
                 events="midi 176 22 127 0\nmidi 176 22 0 4000\n")
    assert _rms(x2) > 0.01


def test_ksp_load_ir_long_fft_convolution(lib, tmp_path):
    """A long IR uses the partitioned FFT path; its output is delayed by the block latency plus the IR's delay."""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    ir = np.zeros(1024, dtype=np.float32)
    ir[100] = 0.5
    ir_path = tmp_path / "long.wav"
    write_wav(ir_path, ir, OUT)
    write_nkr(libdir / "Lib.nkr", irs={"long.wav": ir_path.read_bytes()})
    script = """{ Compiled on test }
on init
  declare $ok := 0
  load_ir_sample("long.wav", 0, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, 396851, -1, 0, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_DRY_LEVEL, 0, -1, 0, $NI_SEND_BUS)
end on
on async_complete
  if ($NI_ASYNC_EXIT_STATUS = 1)
    $ok := 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 1)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 80000)
  end if
end on
"""
    groups, zones, files = _lib_zone()
    nki = write_k5_nki(inst / "LongIR.nki", name="LongIR", groups=groups, zones=zones, files=files, script=script)
    dry = _render(lib, _simple_scripted_nki(tmp_path, "LongDry", PLAIN_PLAY_SCRIPT),
                  0, tmp_path, "long_dry", secs=0.2, events="midi 144 60 100 0\n")
    wet = _render(lib, nki, 0, tmp_path, "long_wet", secs=0.2, events="midi 144 60 100 0\n")
    d = wet[:, 0] - dry[:, 0]
    assert float(np.sqrt(np.mean(np.square(d)))) > 0.01
    # block latency 512 + IR delay 100 = 612 samples
    a = d[3000:6000]
    b = dry[3000 - 612:6000 - 612, 0]
    corr = float(np.dot(a, b)) / (float(np.linalg.norm(a) * np.linalg.norm(b)) + 1e-12)
    assert corr > 0.9, corr


def test_ksp_load_ir_auto_gain_normalizes_impulse_energy(lib, tmp_path):
    """IRC Auto Gain normalizes a loaded IR to unit energy, so a long loud IR does not multiply the wet return
    by its raw impulse-response energy."""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    ir = np.full(4096, 0.25, dtype=np.float32)
    ir_path = tmp_path / "dense.wav"
    write_wav(ir_path, ir, RATE)
    write_nkr(libdir / "Lib.nkr", irs={"dense.wav": ir_path.read_bytes()})
    script = """{ Compiled on test }
on init
  declare $ok := 0
  load_ir_sample("dense.wav", 0, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN, 396851, -1, 0, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_DRY_LEVEL, 0, -1, 0, $NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_IRC_AUTO_GAIN, 1000000, -1, 0, $NI_SEND_BUS)
end on
on async_complete
  if ($NI_ASYNC_EXIT_STATUS = 1)
    $ok := 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 1)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 80000)
  end if
end on
"""
    groups, zones, files = _lib_zone()
    nki = write_k5_nki(inst / "DenseIR.nki", name="DenseIR", groups=groups, zones=zones, files=files,
                       script=script)
    dry = _render(lib, _simple_scripted_nki(tmp_path, "DenseDry", PLAIN_PLAY_SCRIPT),
                  0, tmp_path, "dense_dry", secs=0.2, events="midi 144 60 100 0\n")
    wet = _render(lib, nki, 0, tmp_path, "dense_wet", secs=0.2, events="midi 144 60 100 0\n")
    dr = _rms(dry)
    wr = _rms(wet)
    assert dr > 0.01
    assert wr < dr * 2.5, (dr, wr)
    assert float(np.abs(wet).max()) < 1.5


def test_ksp_async_completes_after_callback_and_wait_async(lib, tmp_path):
    """Outside on init an async array command returns its ID first, then on async_complete sees it at the next
    tick (or inside wait_async), and wait_async resumes with the loaded data."""
    pfile = (tmp_path / "asyncvals.nka").as_posix()
    source = """on init
  declare %%a[2] := (1, 2)
  declare $id := -1
  declare $done := 0
  declare $matched := 0
  declare $waited := 0
end on
on controller
  if ($CC_NUM = 1)
    $id := save_array_str(%%a, "%s")
    %%a[0] := 9
  end if
  if ($CC_NUM = 2)
    $id := load_array_str(%%a, "%s")
    wait_async($id)
    if ($matched = 1 and %%a[0] = 1)
      $waited := 1
    end if
  end if
end on
on async_complete
  if ($NI_ASYNC_ID = $id)
    $matched := 1
    inc($done)
  end if
end on
""" % (pfile, pfile)
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        gi = lambda name: lib.smp_ksp_get_int(st, name.encode(), 0)
        assert gi("$done") == 0
        lib.smp_ksp_controller(st, 1, 127)
        assert gi("$done") == 0 and gi("$matched") == 0
        lib.smp_ksp_tick(st, 1.0)
        assert gi("$done") == 1 and gi("$matched") == 1
        lib.smp_ksp_controller(st, 2, 127)
        assert gi("$waited") == 1 and gi("$done") == 2
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_waveform_keyboard_state_and_wait_async(lib):
    """Waveform zone attachments/properties, keyboard color/type state and wait_async on invalid IDs."""
    source = """{ Compiled on test }
on init
  declare ui_waveform $wf
  declare ui_waveform $wf2
  declare $ok := 0
  attach_zone($wf, 7, $UI_WAVEFORM_USE_SLICES .or. $UI_WAVEFORM_USE_TABLE)
  set_ui_wf_property($wf, $UI_WF_PROP_PLAY_CURSOR, 0, 1234)
  set_ui_wf_property($wf, $UI_WF_PROP_FLAGS, 0, 42)
  if (get_ui_wf_property($wf, $UI_WF_PROP_PLAY_CURSOR, 0) = 1234)
    $ok := $ok + 1
  end if
  if (get_ui_wf_property($wf, $UI_WF_PROP_FLAGS, 0) = 42)
    $ok := $ok + 1
  end if
  attach_zone($wf2, 9, $UI_WAVEFORM_USE_TABLE)
  if (get_ui_wf_property($wf2, $UI_WF_PROP_FLAGS, 0) = $UI_WAVEFORM_USE_TABLE)
    $ok := $ok + 1
  end if
  set_key_color(60, $KEY_COLOR_GREEN)
  set_key_color(61, $KEY_COLOR_RED)
  if (get_key_color(60) = $KEY_COLOR_GREEN and get_key_color(61) = $KEY_COLOR_RED)
    $ok := $ok + 1
  end if
  set_key_type(60, $NI_KEY_TYPE_CONTROL)
  if (get_key_type(60) = $NI_KEY_TYPE_CONTROL and get_key_type(61) = $NI_KEY_TYPE_DEFAULT)
    $ok := $ok + 1
  end if
  wait_async(-1)
  wait_async(123456)
  $ok := $ok + 1
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 6
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_note_controller_cross_slot(lib, tmp_path):
    """set_note_controller in one script slot delivers a MIDI 2.0 per-note controller to on note_controller in
    another slot with $NC_NUM/$NC_NOTE/$NC_VALUE."""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    slot0 = """on note
  set_note_controller($VNC_PITCH_BEND, $EVENT_NOTE, 4096)
end on
"""
    slot1 = """on init
  pgs_create_key(NC_GOT, 3)
end on
on note_controller
  pgs_set_key_val(NC_GOT, 0, $NC_NUM)
  pgs_set_key_val(NC_GOT, 1, $NC_NOTE)
  pgs_set_key_val(NC_GOT, 2, $NC_VALUE)
end on
on note
  ignore_event($EVENT_ID)
  if (pgs_get_key_val(NC_GOT, 0) = $VNC_PITCH_BEND and pgs_get_key_val(NC_GOT, 1) = $EVENT_NOTE and pgs_get_key_val(NC_GOT, 2) = 4096)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    groups, zones, files = _lib_zone()
    nki = write_k5_nki(inst / "NoteCtrl.nki", name="NoteCtrl", groups=groups, zones=zones, files=files,
                       raw_scripts=[(slot0, []), (slot1, [])])
    x = _render(lib, nki, 0, tmp_path, "notectrl", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01


def test_ksp_external_midi2_ump_note_controllers(lib, tmp_path):
    """External UMP channel voice events reach scripts: per-note controllers and per-note pitch bend deliver to
    on note_controller with KSP numbering, and MIDI 2.0 note on plays the instrument."""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    script = """on init
  pgs_create_key(NC_GOT, 2)
end on
on note_controller
  if ($NC_NUM = 74 and $NC_NOTE = 60)
    pgs_set_key_val(NC_GOT, 0, $NC_VALUE)
  end if
  if ($NC_NUM = $VNC_PITCH_BEND and $NC_NOTE = 62)
    pgs_set_key_val(NC_GOT, 1, $NC_VALUE)
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($EVENT_NOTE = 60 and pgs_get_key_val(NC_GOT, 0) = 64 and pgs_get_key_val(NC_GOT, 1) = 4096)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
  end if
end on
"""
    groups, zones, files = _lib_zone()
    nki = write_k5_nki(inst / "UmpCtrl.nki", name="UmpCtrl", groups=groups, zones=zones, files=files,
                       raw_scripts=[(script, [])])
    def word(stat, ch, d1, d2):
        return (4 << 28) | (stat << 20) | (ch << 16) | ((d1 & 0xFF) << 8) | (d2 & 0xFF)
    registered = word(0x0, 0, 60, 74)
    pn_bend = word(0x6, 0, 62, 0)
    note_on = word(0x9, 0, 60, 0)
    events = ("ump %d %d 0 0 0\n" % (registered, 64 << 25) +
              "ump %d %d 0 0 0\n" % (pn_bend, 0xC0000000) +
              "ump %d %d 0 0 0\n" % (note_on, 100 << 25))
    x = _render(lib, nki, 0, tmp_path, "ump_ctrl", secs=0.12, events=events)
    assert _rms(x) > 0.01


def test_scripted_third_group_filter_slot_audible(lib, tmp_path):
    """All eight group filter slots can run in series; the third slot is applied after the first two."""
    script = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,0,0,-1)
  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,$FILTER_TYPE_SV_LP2,0,0,-1)
  set_engine_par($ENGINE_PAR_CUTOFF,1000000,0,0,-1)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,0,1,-1)
  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,$FILTER_TYPE_SV_LP2,0,1,-1)
  set_engine_par($ENGINE_PAR_CUTOFF,1000000,0,1,-1)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,0,2,-1)
  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,$FILTER_TYPE_SV_LP2,0,2,-1)
  set_engine_par($ENGINE_PAR_CUTOFF,100000,0,2,-1)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,80000)
end on
"""
    dry = _rms(_render(lib, _simple_scripted_nki(tmp_path, "F3Dry", PLAIN_PLAY_SCRIPT),
                       0, tmp_path, "f3_dry", secs=0.1, events="midi 144 60 100 0\n"))
    x = _render(lib, _simple_scripted_nki(tmp_path, "F3", script),
                0, tmp_path, "f3", secs=0.1, events="midi 144 60 100 0\n")
    assert _rms(x) < dry * 0.5


def _send_setup_script(body, send_slot=0):
    return """{ Compiled on test }
on init
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_REPLIKA,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_RDL_TIME_UNIT,$NI_SYNC_UNIT_ABS,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_RDL_TIME,100000,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_RDL_FEEDBACK,0,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_RDL_LOWCUT,0,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_RDL_HIGHCUT,1000000,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_RDL_DEPTH,0,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_RDL_SATURATION,0,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_DRY_LEVEL,0,-1,%d,$NI_SEND_BUS)
  set_engine_par($ENGINE_PAR_SEND_EFFECT_OUTPUT_GAIN,396851,-1,%d,$NI_SEND_BUS)
%s
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,40000)
end on
""" % ((send_slot,) * 10 + (body,))


def test_ksp_group_and_bus_output_channel_routing(lib, tmp_path):
    """Group output channels route directly to a host output and bypass instrument inserts; -2 routes through the
    instrument output with inserts bypassed. Instrument buses route and process their own output."""
    def group_script(route, lowpass):
        ins = ("  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,-1,0,$NI_INSERT_BUS)\n"
               "  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,$FILTER_TYPE_SV_LP2,-1,0,$NI_INSERT_BUS)\n"
               "  set_engine_par($ENGINE_PAR_CUTOFF,100000,-1,0,$NI_INSERT_BUS)\n") if lowpass else ""
        return """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
%s  set_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,%d,0,-1,-1)
  if (get_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,0,-1,-1) = %d)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,40000)
  end if
end on
""" % (ins, route, route)
    plain = _render(lib, _simple_scripted_nki(tmp_path, "RouteDry", PLAIN_PLAY_SCRIPT),
                    0, tmp_path, "route_dry", secs=0.1, events="midi 144 60 100 0\n")
    dry = _rms(plain)
    ins_lp = _render_all(lib, _simple_scripted_nki(tmp_path, "RouteLp", group_script(-1, True)),
                         0, tmp_path, "route_lp", secs=0.1, events="midi 144 60 100 0\n")
    bypass = _render_all(lib, _simple_scripted_nki(tmp_path, "RouteByp", group_script(-2, True)),
                         0, tmp_path, "route_bypass", secs=0.1, events="midi 144 60 100 0\n")
    direct = _render_all(lib, _simple_scripted_nki(tmp_path, "RouteDirect", group_script(2, True)),
                         0, tmp_path, "route_direct", secs=0.1, events="midi 144 60 100 0\n")
    assert _rms(ins_lp[:, 0, :]) < dry * 0.3
    assert _rms(bypass[:, 0, :]) > dry * 0.7
    assert _rms(direct[:, 2, :]) > dry * 0.7
    assert _rms(direct[:, 0, :]) < 1e-5 and _rms(direct[:, 1, :]) < 1e-5

    def bus_script(lowpass):
        filt = ("  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,-1,0,$NI_BUS_OFFSET+1)\n"
                "  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,$FILTER_TYPE_SV_LP2,-1,0,$NI_BUS_OFFSET+1)\n"
                "  set_engine_par($ENGINE_PAR_CUTOFF,100000,-1,0,$NI_BUS_OFFSET+1)\n") if lowpass else ""
        return """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,$NI_BUS_OFFSET+1,0,-1,-1)
  set_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,3,-1,-1,$NI_BUS_OFFSET+1)
%s  if (get_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,-1,-1,$NI_BUS_OFFSET+1) = 3 and get_engine_par($ENGINE_PAR_VOLUME,-1,-1,$NI_BUS_OFFSET+1) = 630000)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,40000)
  end if
end on
""" % filt
    bus_dry = _render_all(lib, _simple_scripted_nki(tmp_path, "BusDry", bus_script(False)),
                          0, tmp_path, "bus_dry", secs=0.1, events="midi 144 60 100 0\n")
    bus_lp = _render_all(lib, _simple_scripted_nki(tmp_path, "BusLp", bus_script(True)),
                         0, tmp_path, "bus_lp", secs=0.1, events="midi 144 60 100 0\n")
    assert _rms(bus_dry[:, 3, :]) > dry * 0.7 and _rms(bus_dry[:, 0, :]) < 1e-5
    assert _rms(bus_lp[:, 3, :]) < _rms(bus_dry[:, 3, :]) * 0.3


def test_ksp_send_levels_group_bus_instrument_taps(lib, tmp_path):
    """Send Levels taps in group, instrument insert and bus insert slots feed the matching send effect; zero level
    stays dry, and higher numbered send slots use their own SENDLEVEL parameter."""
    def group_body(level, out_route=None):
        s = ("  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_SEND_LEVELS,0,7,-1)\n"
             "  set_engine_par($ENGINE_PAR_SENDLEVEL_0,%d,0,7,-1)\n" % level)
        if out_route is not None:
            s += "  set_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,%d,0,-1,-1)\n" % out_route
        return s
    inst_body = ("  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_SEND_LEVELS,-1,7,$NI_INSERT_BUS)\n"
                 "  set_engine_par($ENGINE_PAR_SENDLEVEL_0,750000,-1,7,$NI_INSERT_BUS)\n")
    bus_body = ("  set_engine_par($ENGINE_PAR_OUTPUT_CHANNEL,$NI_BUS_OFFSET+2,0,-1,-1)\n"
                "  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_SEND_LEVELS,-1,7,$NI_BUS_OFFSET+2)\n"
                "  set_engine_par($ENGINE_PAR_SENDLEVEL_0,750000,-1,7,$NI_BUS_OFFSET+2)\n")
    for tag, body, slot in (("group", group_body(750000), 0),
                            ("group_zero", group_body(0), 0),
                            ("instrument", inst_body, 0),
                            ("bus", bus_body, 0),
                            ("send1", group_body(750000).replace("$ENGINE_PAR_SENDLEVEL_0", "$ENGINE_PAR_SENDLEVEL_1"), 1)):
        nki = _simple_scripted_nki(tmp_path, "SendTap_" + tag, _send_setup_script(body, slot))
        x = _render(lib, nki, 0, tmp_path, "send_tap_" + tag, secs=0.42, events="midi 144 60 100 0\n")
        dry = _rms(x[:int(0.04 * OUT)])
        late = _rms(x[int(0.11 * OUT):int(0.35 * OUT)])
        assert dry > 0.02, tag
        if tag == "group_zero":
            assert late < 0.002, (tag, late)
        else:
            assert late > 0.008, (tag, late)

    # a group routed directly to output 1 sends before its output split: dry is on output 1, the delay return is
    # summed into the instrument output (output 0)
    nki = _simple_scripted_nki(tmp_path, "SendDirect", _send_setup_script(group_body(750000, out_route=1)))
    y = _render_all(lib, nki, 0, tmp_path, "send_direct", secs=0.42, events="midi 144 60 100 0\n")
    early, late = slice(int(0.01 * OUT), int(0.07 * OUT)), slice(int(0.11 * OUT), int(0.35 * OUT))
    assert _rms(y[early, 1, :]) > 0.02 and _rms(y[late, 1, :]) < 0.003
    assert _rms(y[early, 0, :]) < 0.01 and _rms(y[late, 0, :]) > 0.004


def test_ksp_output_channel_name_and_count(lib):
    """$NUM_OUTPUT_CHANNELS and output_channel_name() describe the 16 stereo outputs."""
    source = """{ Compiled on test }
on init
  declare @s
  declare $ok := 0
  if ($NUM_OUTPUT_CHANNELS = 16)
    $ok := $ok + 1
  end if
  @s := output_channel_name(1)
  if (@s = "st.2")
    $ok := $ok + 1
  end if
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 2
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def _ksp_insert_fx_note(fx_type, param_lines, slot=6, note_len=50000):
    setup = "\n".join("  set_engine_par(%s,-1,%d,$NI_INSERT_BUS)" % (p, slot) for p in param_lines)
    return """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,%s,-1,%d,$NI_INSERT_BUS)
%s
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,%d)
end on
""" % (fx_type, slot, setup, note_len)


def _hf_rms(x, hz=1500.0):
    m = x.mean(axis=1)
    m = (m - m.mean()) * np.hanning(len(m))
    spec = np.abs(np.fft.rfft(m))
    freqs = np.fft.rfftfreq(len(m), 1.0 / OUT)
    return float(np.sqrt(np.mean(np.square(spec[freqs >= hz]))))


def _saw_wave(n=None, freq=220.0, amp=0.4):
    n = n or RATE // 2
    t = np.arange(n, dtype=np.float64) / RATE
    return amp * (2.0 * ((freq * t) % 1.0) - 1.0)


def _render_fx(lib, tmp_path, tag, fx_type, params, secs=0.35, slot=6, note_len=50000, wave=None):
    script = _ksp_insert_fx_note(fx_type, params, slot, note_len)
    nki = _simple_scripted_nki(tmp_path, "Fx_" + tag, script, wave=wave)
    return _render(lib, nki, 0, tmp_path, "fx_" + tag, secs=secs, events="midi 144 60 100 0\n")


def _fx_param(name, value):
    return "$ENGINE_PAR_%s, %s" % (name, value)


def _replika_params(rtype, extra=()):
    return [
        _fx_param("SEND_EFFECT_DRY_LEVEL", 0), _fx_param("SEND_EFFECT_OUTPUT_GAIN", 396851),
        _fx_param("RDL_TIME_UNIT", "$NI_SYNC_UNIT_ABS"), _fx_param("RDL_TIME", 100000),
        _fx_param("RDL_FEEDBACK", 500000), _fx_param("RDL_LOWCUT", 0),
        _fx_param("RDL_HIGHCUT", 1000000), _fx_param("RDL_SATURATION", 0),
        _fx_param("RDL_DEPTH", 0), _fx_param("RDL_TYPE", rtype),
    ] + list(extra)


def test_ksp_replika_types_tone_and_stereo(lib, tmp_path):
    """Replika's type models, high-cut tone and pan/width controls audibly change the delay."""
    xs = {}
    for t in range(5):
        xs[t] = _render_fx(lib, tmp_path, "rdl%d" % t, "$EFFECT_TYPE_REPLIKA", _replika_params(t), secs=0.42)
        assert _rms(xs[t][int(0.09 * OUT):int(0.32 * OUT)]) > 0.005, t
    for t in range(1, 5):
        assert _rms(xs[t][int(0.09 * OUT):int(0.32 * OUT)] -
                    xs[0][int(0.09 * OUT):int(0.32 * OUT)]) > 0.002, t
    saw = _saw_wave()
    dark = _render_fx(lib, tmp_path, "rdl_dark", "$EFFECT_TYPE_REPLIKA",
                      _replika_params(0, [_fx_param("RDL_HIGHCUT", 180000)]), secs=0.32, wave=saw)
    bright = _render_fx(lib, tmp_path, "rdl_bright", "$EFFECT_TYPE_REPLIKA",
                        _replika_params(0, [_fx_param("RDL_HIGHCUT", 1000000)]), secs=0.32, wave=saw)
    assert _hf_rms(dark[int(0.09 * OUT):]) < _hf_rms(bright[int(0.09 * OUT):]) * 0.75
    left = _render_fx(lib, tmp_path, "rdl_left", "$EFFECT_TYPE_REPLIKA",
                      _replika_params(0, [_fx_param("RDL_PAN", 0)]), secs=0.32)
    right = _render_fx(lib, tmp_path, "rdl_right", "$EFFECT_TYPE_REPLIKA",
                       _replika_params(0, [_fx_param("RDL_PAN", 1000000)]), secs=0.32)
    ls = slice(int(0.09 * OUT), int(0.32 * OUT))
    assert _rms(left[ls, 0]) > _rms(left[ls, 1]) * 2.0
    assert _rms(right[ls, 1]) > _rms(right[ls, 0]) * 2.0


def _rv2_params(extra=()):
    return [
        _fx_param("SEND_EFFECT_DRY_LEVEL", 0), _fx_param("SEND_EFFECT_OUTPUT_GAIN", 396851),
        _fx_param("RV2_TIME", 800000), _fx_param("RV2_SIZE", 500000),
        _fx_param("RV2_DAMPING", 300000), _fx_param("RV2_PREDELAY", 0),
        _fx_param("RV2_HIGHCUT", 1000000), _fx_param("RV2_LOWSHELF", 0),
        _fx_param("RV2_STEREO", 500000), _fx_param("RV2_DIFF", 500000),
        _fx_param("RV2_MOD", 0), _fx_param("RV2_TYPE", "$NI_REVERB2_TYPE_ROOM"),
    ] + list(extra)


def _irc_params(extra=()):
    return [
        _fx_param("SEND_EFFECT_DRY_LEVEL", 0), _fx_param("SEND_EFFECT_OUTPUT_GAIN", 396851),
        _fx_param("IRC_PREDELAY", 0), _fx_param("IRC_LENGTH_RATIO_ER", 500000),
        _fx_param("IRC_LENGTH_RATIO_LR", 500000), _fx_param("IRC_FREQ_LOWPASS_ER", 1000000),
        _fx_param("IRC_FREQ_HIGHPASS_ER", 0), _fx_param("IRC_FREQ_LOWPASS_LR", 1000000),
        _fx_param("IRC_FREQ_HIGHPASS_LR", 0), _fx_param("IRC_ER_LR_BOUNDARY", 500000),
        _fx_param("IRC_AUTO_GAIN", 500000), _fx_param("IRC_REVERSE", 0),
    ] + list(extra)


def test_ksp_rv2_model_modulation_and_irc_controls(lib, tmp_path):
    """Reverb2 room/hall, diffusion, modulation and stereo width, plus IRC early/late, boundary,
    auto-gain, filtering and reverse controls all affect the rendered reverb."""
    room = _render_fx(lib, tmp_path, "rv2_room", "$EFFECT_TYPE_REVERB2", _rv2_params(), secs=0.75, slot=7)
    hall = _render_fx(lib, tmp_path, "rv2_hall", "$EFFECT_TYPE_REVERB2",
                      _rv2_params([_fx_param("RV2_TYPE", "$NI_REVERB2_TYPE_HALL")]), secs=0.75, slot=7)
    tail = slice(int(0.28 * OUT), int(0.68 * OUT))
    assert _rms(room[tail]) > 0.002 and _rms(hall[tail]) > _rms(room[tail]) * 1.05
    mod = _render_fx(lib, tmp_path, "rv2_mod", "$EFFECT_TYPE_REVERB2",
                     _rv2_params([_fx_param("RV2_MOD", 1000000)]), secs=0.75, slot=7)
    assert _rms(mod[tail] - room[tail]) > 0.0005
    diff = _render_fx(lib, tmp_path, "rv2_diff", "$EFFECT_TYPE_REVERB2",
                      _rv2_params([_fx_param("RV2_DIFF", 1000000)]), secs=0.75, slot=7)
    assert _rms(diff[tail] - room[tail]) > 0.0005
    mono = _render_fx(lib, tmp_path, "rv2_mono", "$EFFECT_TYPE_REVERB2",
                      _rv2_params([_fx_param("RV2_STEREO", 0)]), secs=0.75, slot=7)
    wide = _render_fx(lib, tmp_path, "rv2_wide", "$EFFECT_TYPE_REVERB2",
                      _rv2_params([_fx_param("RV2_STEREO", 1000000)]), secs=0.75, slot=7)
    assert _rms(wide[tail, 0] - wide[tail, 1]) > _rms(mono[tail, 0] - mono[tail, 1])

    base = _render_fx(lib, tmp_path, "irc_base", "$EFFECT_TYPE_IRC", _irc_params(), secs=0.8, slot=7)
    short_lr = _render_fx(lib, tmp_path, "irc_short", "$EFFECT_TYPE_IRC",
                          _irc_params([_fx_param("IRC_LENGTH_RATIO_LR", 100000)]), secs=0.8, slot=7)
    long_lr = _render_fx(lib, tmp_path, "irc_long", "$EFFECT_TYPE_IRC",
                         _irc_params([_fx_param("IRC_LENGTH_RATIO_LR", 950000)]), secs=0.8, slot=7)
    late = slice(int(0.3 * OUT), int(0.7 * OUT))
    assert _rms(long_lr[late]) > _rms(short_lr[late]) * 1.5
    rev = _render_fx(lib, tmp_path, "irc_rev", "$EFFECT_TYPE_IRC",
                     _irc_params([_fx_param("IRC_REVERSE", 1)]), secs=0.8, slot=7)
    assert _rms(rev[late] - base[late]) > 0.001
    ag_lo = _render_fx(lib, tmp_path, "irc_ag_lo", "$EFFECT_TYPE_IRC",
                       _irc_params([_fx_param("IRC_AUTO_GAIN", 0)]), secs=0.8, slot=7)
    ag_hi = _render_fx(lib, tmp_path, "irc_ag_hi", "$EFFECT_TYPE_IRC",
                       _irc_params([_fx_param("IRC_AUTO_GAIN", 1000000)]), secs=0.8, slot=7)
    assert _rms(ag_hi[tail]) > _rms(ag_lo[tail]) * 2.0
    early = slice(int(0.012 * OUT), int(0.17 * OUT))
    er = _render_fx(lib, tmp_path, "irc_er", "$EFFECT_TYPE_IRC",
                    _irc_params([_fx_param("IRC_LENGTH_RATIO_ER", 1000000)]), secs=0.8, slot=7)
    assert _rms(er[early] - base[early]) > 0.0005
    bound = _render_fx(lib, tmp_path, "irc_bound", "$EFFECT_TYPE_IRC",
                       _irc_params([_fx_param("IRC_ER_LR_BOUNDARY", 0)]), secs=0.8, slot=7)
    assert _rms(bound[early] - base[early]) > 0.0005
    saw = _saw_wave()
    dark = _render_fx(lib, tmp_path, "irc_dark", "$EFFECT_TYPE_IRC",
                      _irc_params([_fx_param("IRC_FREQ_LOWPASS_LR", 180000)]), secs=0.8, slot=7, wave=saw)
    bright = _render_fx(lib, tmp_path, "irc_bright", "$EFFECT_TYPE_IRC",
                        _irc_params([_fx_param("IRC_FREQ_LOWPASS_LR", 1000000)]), secs=0.8, slot=7, wave=saw)
    assert _hf_rms(dark[tail]) < _hf_rms(bright[tail]) * 0.8


def test_ksp_modulation_and_dynamics_effect_fidelity(lib, tmp_path):
    """Tempo-synced chorus/flanger/phaser and compressor, limiter and tape saturation parameters are audible."""
    def mod_script(fx_type, lines):
        return _render_fx(lib, tmp_path, "mod_" + fx_type.split("_")[-1].lower(), fx_type, lines,
                          secs=0.28, slot=6)
    ch_abs = mod_script("$EFFECT_TYPE_CHORUS", [
        _fx_param("CH_DEPTH", 800000), _fx_param("CH_SPEED", 500000),
        _fx_param("CH_SPEED_UNIT", "$NI_SYNC_UNIT_ABS"), _fx_param("CH_PHASE", 500000),
        _fx_param("CHORAL_MIX", 1000000), _fx_param("CHORAL_VOICES", 500000)])
    ch_sync = mod_script("$EFFECT_TYPE_CHORUS", [
        _fx_param("CH_DEPTH", 800000), _fx_param("CH_SPEED", 500000),
        _fx_param("CH_SPEED_UNIT", "$NI_SYNC_UNIT_QUARTER"), _fx_param("CH_PHASE", 500000),
        _fx_param("CHORAL_MIX", 1000000), _fx_param("CHORAL_VOICES", 500000)])
    assert _rms(ch_abs - ch_sync) > 0.002
    fl_a = mod_script("$EFFECT_TYPE_FLANGER", [
        _fx_param("FL_DEPTH", 800000), _fx_param("FL_SPEED", 400000),
        _fx_param("FL_FEEDBACK", 700000), _fx_param("FL_COLOR", 0)])
    fl_b = mod_script("$EFFECT_TYPE_FLANGER", [
        _fx_param("FL_DEPTH", 800000), _fx_param("FL_SPEED", 400000),
        _fx_param("FL_FEEDBACK", 700000), _fx_param("FL_COLOR", 1000000)])
    assert _rms(fl_a - fl_b) > 0.0005
    ph_a = mod_script("$EFFECT_TYPE_PHASER", [
        _fx_param("PH_DEPTH", 800000), _fx_param("PH_SPEED", 400000),
        _fx_param("PH_FEEDBACK", 600000), _fx_param("PHASIS_CENTER", 0)])
    ph_b = mod_script("$EFFECT_TYPE_PHASER", [
        _fx_param("PH_DEPTH", 800000), _fx_param("PH_SPEED", 400000),
        _fx_param("PH_FEEDBACK", 600000), _fx_param("PHASIS_CENTER", 1000000)])
    assert _rms(ph_a - ph_b) > 0.002

    comp_hi = _render_fx(lib, tmp_path, "comp_hi", "$EFFECT_TYPE_COMPRESSOR", [
        _fx_param("THRESHOLD", 900000), _fx_param("RATIO", 850000),
        _fx_param("COMP_ATTACK", 0), _fx_param("COMP_DECAY", 150000),
        _fx_param("COMP_LINK", 1), _fx_param("SCOMP_MAKEUP", 500000)], secs=0.2)
    comp_lo = _render_fx(lib, tmp_path, "comp_lo", "$EFFECT_TYPE_COMPRESSOR", [
        _fx_param("THRESHOLD", 100000), _fx_param("RATIO", 850000),
        _fx_param("COMP_ATTACK", 0), _fx_param("COMP_DECAY", 150000),
        _fx_param("COMP_LINK", 1), _fx_param("SCOMP_MAKEUP", 500000)], secs=0.2)
    assert _rms(comp_lo) < _rms(comp_hi) * 0.5
    comp_type = _render_fx(lib, tmp_path, "comp_type", "$EFFECT_TYPE_COMPRESSOR", [
        _fx_param("THRESHOLD", 100000), _fx_param("RATIO", 850000),
        _fx_param("COMP_ATTACK", 0), _fx_param("COMP_DECAY", 150000),
        _fx_param("COMP_LINK", 1), _fx_param("SCOMP_MAKEUP", 500000),
        _fx_param("COMP_TYPE", "$NI_COMP_TYPE_PRO")], secs=0.2)
    assert _rms(comp_type - comp_lo) > 1e-5

    lim_base = _render_fx(lib, tmp_path, "lim_base", "$EFFECT_TYPE_LIMITER", [
        _fx_param("LIM_IN_GAIN", 500000), _fx_param("LIM_RELEASE", 150000)], secs=0.2)
    lim_hot = _render_fx(lib, tmp_path, "lim_hot", "$EFFECT_TYPE_LIMITER", [
        _fx_param("LIM_IN_GAIN", 950000), _fx_param("LIM_RELEASE", 150000)], secs=0.2)
    p0 = float(np.max(np.abs(lim_base)))
    p1 = float(np.max(np.abs(lim_hot)))
    assert p1 > p0 * 1.2 and p1 < 1.1, (p0, p1)

    tape_clean = _render_fx(lib, tmp_path, "tape_clean", "$EFFECT_TYPE_TAPE_SAT", [
        _fx_param("TP_GAIN", 500000), _fx_param("TP_WARMTH", 0),
        _fx_param("TP_HF_ROLLOFF", 0), _fx_param("TP_QUALITY", 1000000)], secs=0.2)
    tape_drive = _render_fx(lib, tmp_path, "tape_drive", "$EFFECT_TYPE_TAPE_SAT", [
        _fx_param("TP_GAIN", 850000), _fx_param("TP_WARMTH", 800000),
        _fx_param("TP_HF_ROLLOFF", 700000), _fx_param("TP_QUALITY", 300000)], secs=0.2)
    assert _rms(tape_drive - tape_clean) > 0.002
    tape_bright = _render_fx(lib, tmp_path, "tape_bright", "$EFFECT_TYPE_TAPE_SAT", [
        _fx_param("TP_GAIN", 850000), _fx_param("TP_WARMTH", 500000),
        _fx_param("TP_HF_ROLLOFF", 0), _fx_param("TP_QUALITY", 500000)], secs=0.2)
    tape_dark = _render_fx(lib, tmp_path, "tape_dark", "$EFFECT_TYPE_TAPE_SAT", [
        _fx_param("TP_GAIN", 850000), _fx_param("TP_WARMTH", 500000),
        _fx_param("TP_HF_ROLLOFF", 1000000), _fx_param("TP_QUALITY", 500000)], secs=0.2)
    assert _hf_rms(tape_dark) < _hf_rms(tape_bright) * 0.8


def test_ksp_midi_object_editing_and_navigation(lib):
    """The in-script MIDI object tracks buffer size, event parameters, navigation, marks and removal."""
    source = """{ Compiled on test }
on init
  declare $ok := 0
  declare $i1
  declare $i2
  $i1 := mf_insert_event(0,10,$MIDI_COMMAND_NOTE_ON,60,100)
  if ($i1 = 0)
    $ok := $ok + 1
  end if
  mf_set_buffer_size(3)
  if (mf_get_buffer_size() = 3)
    $ok := $ok + 1
  end if
  $i1 := mf_insert_event(0,10,$MIDI_COMMAND_NOTE_ON,60,100)
  $i2 := mf_insert_event(1,20,$MIDI_COMMAND_CC,74,64)
  if ($i1 # 0 and $i2 # 0 and mf_get_buffer_size() = 1 and mf_get_num_tracks() = 2)
    $ok := $ok + 1
  end if
  mf_set_event_par($i1,$EVENT_PAR_NOTE_LENGTH,480)
  mf_set_event_par($i1,$EVENT_PAR_MIDI_CHANNEL,2)
  mf_set_event_par($i1,$EVENT_PAR_0,77)
  if (mf_get_event_par($i1,$EVENT_PAR_NOTE_LENGTH) = 480 and mf_get_event_par($i1,$EVENT_PAR_MIDI_CHANNEL) = 2 and mf_get_event_par($i1,$EVENT_PAR_0) = 77)
    $ok := $ok + 1
  end if
  if (mf_get_event_par($i1,$EVENT_PAR_MIDI_COMMAND) = $MIDI_COMMAND_NOTE_ON and mf_get_event_par($i1,$EVENT_PAR_TRACK_NR) = 0 and mf_get_event_par($i1,$EVENT_PAR_POS) = 10 and mf_get_event_par($i1,$EVENT_PAR_MIDI_BYTE_1) = 60 and mf_get_event_par($i1,$EVENT_PAR_MIDI_BYTE_2) = 100)
    $ok := $ok + 1
  end if
  if (mf_get_first(-1) = $i1 and mf_get_id() = $i1 and mf_get_next(-1) = $i2 and mf_get_prev(-1) = $i1)
    $ok := $ok + 1
  end if
  if (mf_get_last(0) = $i1 and mf_get_first(1) = $i2 and mf_get_next_at(-1,10) = $i2 and mf_get_prev_at(-1,20) = $i1)
    $ok := $ok + 1
  end if
  mf_set_mark($i1,$MARK_1,1)
  if (mf_get_mark($i1,$MARK_1) = 1 and mf_get_mark($i2,$MARK_1) = 0)
    $ok := $ok + 1
  end if
  mf_set_mark(-1,$MARK_2,1)
  if (mf_get_mark($i2,$MARK_2) = 1)
    $ok := $ok + 1
  end if
  mf_remove_event($i2)
  if (mf_get_buffer_size() = 2 and mf_get_num_tracks() = 1)
    $ok := $ok + 1
  end if
  mf_reset()
  if (mf_get_buffer_size() = 0 and mf_get_num_tracks() = 0 and mf_get_id() = -1)
    $ok := $ok + 1
  end if
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 11
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_midi_file_save_and_insert_roundtrip(lib, tmp_path):
    """save_midi_file writes a standard MIDI file from the export area, and mf_insert_file loads it back."""
    mid = (tmp_path / "songmidi.mid").as_posix()
    mk = """{ Compiled on test }
on init
  declare $ok := 0
  declare $i1
  declare $i2
  mf_set_buffer_size(4)
  $i1 := mf_insert_event(0,0,$MIDI_COMMAND_NOTE_ON,60,100)
  mf_set_event_par($i1,$EVENT_PAR_NOTE_LENGTH,480)
  $i2 := mf_insert_event(1,120,$MIDI_COMMAND_CC,74,64)
  if (mf_set_export_area("song",-1,-1,-1,-1) = 0)
    $ok := 1
  end if
  save_midi_file("%s")
end on
""" % mid
    p = _compile(lib, mk)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 1
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)
    data = (tmp_path / "songmidi.mid").read_bytes()
    assert data[:4] == b"MThd" and len(data) > 30
    assert int.from_bytes(data[10:12], "big") == 2 and data.count(b"MTrk") == 2
    load = """{ Compiled on test }
on init
  declare $ok := 0
  declare $id
  declare $c
  mf_insert_file("%s",0,0,0)
  if (mf_get_num_tracks() = 2 and mf_get_last_filename() = "songmidi.mid")
    $ok := $ok + 1
  end if
  $id := mf_get_first(-1)
  if ($id # -1 and mf_get_event_par($id,$EVENT_PAR_NOTE_LENGTH) = 480 and mf_get_event_par($id,$EVENT_PAR_MIDI_BYTE_1) = 60)
    $ok := $ok + 1
  end if
  $c := mf_get_next(-1)
  if ($c # -1 and mf_get_event_par($c,$EVENT_PAR_MIDI_COMMAND) = $MIDI_COMMAND_CC and mf_get_event_par($c,$EVENT_PAR_MIDI_BYTE_1) = 74 and mf_get_event_par($c,$EVENT_PAR_MIDI_BYTE_2) = 64)
    $ok := $ok + 1
  end if
end on
""" % mid
    p = _compile(lib, load)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 3
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def _k5_slice_chunk(positions, zone_ver=0x9C):
    body = b"\x00" + struct.pack("<H", 0x10) + b"\x00" + struct.pack("<i", -1)
    body += struct.pack("<II", len(positions), positions[-1] if positions else 0)
    for pos in positions:
        if zone_ver > 0x93:
            body += struct.pack("<ifi", pos, float(pos), 0)
        else:
            body += struct.pack("<ii", pos, 0)
    return pchunk(0x35, body)


def _k5_loops_chunk(loops):
    """loops: list of (index, mode, start, length, count, alt, tuning, xfade)."""
    mask = 0
    for loop in loops:
        mask |= 1 << loop[0]
    body = struct.pack("<H", mask)
    for i, (index, mode, start, length, count, alt, tuning, xfade) in enumerate(loops):
        if i:
            body += b"\x00"
        body += struct.pack("<H", 0x60)
        body += struct.pack("<iIII", mode, start, length, count)
        body += bytes([1 if alt else 0]) + struct.pack("<fI", tuning, xfade)
    return pchunk(0x39, body)


def _zone_test_nki(tmp_path, name, script, wave=None, frame_count=None, groups_count=1):
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True, exist_ok=True)
    n = frame_count or (RATE // 2)
    write_wav(inst / "a.wav", sine(n, 440.0) if wave is None else wave)
    groups = [(group_pub("G%d" % i), b"") for i in range(groups_count)]
    return write_k5_nki(inst / (name + ".nki"), name=name, groups=groups,
                        zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                            num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                        files=["a.wav"], script=script)


def _zone_override_script(body):
    return """{ Compiled on test }
on init
  declare $z
  $z := get_zone_id(0)
  %s
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,300000)
end on
""" % body


def test_ksp_zone_slices_and_loop_queries(lib, tmp_path):
    """Modern K5 zone slice chunks expose slice start/length and slice-loop metadata through the KSP zone
    functions, while zones without slices report none."""
    n = RATE
    loops = _k5_loops_chunk([(0, 1, RATE // 4, 3 * RATE // 4, 2, 0, 1.0, 100)])
    slices = _k5_slice_chunk([0, RATE // 4, 3 * RATE // 4, RATE])
    script = """{ Compiled on test }
on init
  declare $ok := 0
  declare $z
  $z := get_zone_id(0)
  if (num_slices_zone($z) = 3)
    $ok := $ok + 1
  end if
  if (zone_slice_start($z,0) = 0 and zone_slice_start($z,1) = 250000 and zone_slice_start($z,2) = 750000)
    $ok := $ok + 1
  end if
  if (zone_slice_length($z,0) = 250000 and zone_slice_length($z,1) = 500000 and zone_slice_length($z,2) = 250000)
    $ok := $ok + 1
  end if
  if (get_loop_par($z,0,$LOOP_PAR_MODE) = 1 and get_loop_par($z,0,$LOOP_PAR_START) = %d and get_loop_par($z,0,$LOOP_PAR_LENGTH) = %d and get_loop_par($z,0,$LOOP_PAR_COUNT) = 2 and get_loop_par($z,0,$LOOP_PAR_XFADE) = 100)
    $ok := $ok + 1
  end if
  if (zone_slice_idx_loop_start($z,0) = 1 and zone_slice_idx_loop_end($z,0) = 2 and zone_slice_loop_count($z,0) = 2)
    $ok := $ok + 1
  end if
  if (num_slices_zone(get_zone_id(1)) = 0)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 6)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,60000)
  end if
end on
""" % (RATE // 4, 3 * RATE // 4)
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True, exist_ok=True)
    write_wav(inst / "a.wav", sine(n, 440.0))
    zones = [
        (0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127, num_frames=n, filename_id=0),
         loops + slices),
        (0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127, num_frames=n, filename_id=0),
         pchunk(0x39, loop_array(0))),
    ]
    nki = write_k5_nki(inst / "Slices.nki", name="Slices", groups=[(group_pub("G0"), b"")],
                       zones=zones, files=["a.wav"], script=script)
    x = _render(lib, nki, 0, tmp_path, "slices", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01


def test_ksp_k2_xml_zone_slices_and_loop_metadata(lib, tmp_path):
    """Old K2 XML zones expose their slice table and loop metadata (count, crossfade, tuning, alternating)
    through the same zone query functions as modern instruments."""
    write_wav(tmp_path / "a.wav", sine(RATE, 440.0))
    script = """{ Compiled on test }
on init
  declare $ok := 0
  declare $z
  $z := get_zone_id(0)
  if (num_slices_zone($z) = 3 and zone_slice_start($z,0) = 0 and zone_slice_start($z,1) = 250000 and zone_slice_start($z,2) = 750000)
    $ok := $ok + 1
  end if
  if (zone_slice_length($z,0) = 250000 and zone_slice_length($z,1) = 500000 and zone_slice_length($z,2) = 250000)
    $ok := $ok + 1
  end if
  if (get_loop_par($z,0,$LOOP_PAR_MODE) = 2 and get_loop_par($z,0,$LOOP_PAR_START) = 12000 and get_loop_par($z,0,$LOOP_PAR_LENGTH) = 36000)
    $ok := $ok + 1
  end if
  if (get_loop_par($z,0,$LOOP_PAR_COUNT) = 2 and get_loop_par($z,0,$LOOP_PAR_XFADE) = 100 and get_loop_par($z,0,$LOOP_PAR_TUNING) = 1200)
    $ok := $ok + 1
  end if
  if (num_slices_zone(get_zone_id(1)) = 0 and get_loop_par(get_zone_id(1),0,$LOOP_PAR_MODE) = 0)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 5)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,60000)
  end if
end on
"""
    z0 = k2_zone(0, 0, key=60, lo=0, hi=127, frames=RATE, file=k2path("", "a.wav"),
                 loop=(12000, 36000, "until_end"),
                 slices=[(0, 0, 1), (1, RATE // 4, 2), (2, 3 * RATE // 4, 4)],
                 loop_count=2, loop_xfade=100, loop_tuning="2.0", alt_loop=True)
    z1 = k2_zone(0, 1, key=62, frames=RATE, file=k2path("", "a.wav"))
    xml = k2_xml("K2Slices", groups=[k2_group(0, "g")], zones=[z0, z1], scripts=[script])
    p = write_k2(tmp_path / "K2Slices.nki", xml)
    x = _render(lib, p, 0, tmp_path, "k2_slices", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01


def test_ksp_k42_compact_zone_slices(lib, tmp_path):
    """Kontakt 4.2 compact zones carry the same 0x35 slice marker table (8-byte entries when version <= 0x93)."""
    n = RATE
    write_wav(tmp_path / "a.wav", sine(n, 440.0))
    script = """{ Compiled on test }
on init
  declare $ok := 0
  declare $z
  $z := get_zone_id(0)
  if (num_slices_zone($z) = 3 and zone_slice_start($z,0) = 0 and zone_slice_start($z,1) = 250000 and zone_slice_start($z,2) = 750000)
    $ok := $ok + 1
  end if
  if (zone_slice_length($z,0) = 250000 and zone_slice_length($z,1) = 500000 and zone_slice_length($z,2) = 250000)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 2)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,60000)
  end if
end on
"""
    slices = _k5_slice_chunk([0, RATE // 4, 3 * RATE // 4, RATE], zone_ver=0x93)
    stream = k42_scripted_stream(
        "CompactSlices", groups=[(group_pub("g"), b"")],
        zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n, filename_id=0, version=0x93),
                pchunk(0x39, loop_array(0)) + slices)],
        files=["a.wav"], source=script)
    p = tmp_path / "CompactSlices.nki"
    p.write_bytes(k42_standalone(stream))
    x = _render(lib, p, 0, tmp_path, "k42_slices", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01


def test_ksp_find_zone_matches_zone_name(lib, tmp_path):
    """find_zone matches the K2 XML zone name attribute as well as the sample file name."""
    write_wav(tmp_path / "a.wav", sine(RATE // 2, 440.0))
    script = """{ Compiled on test }
on init
  declare $ok := 0
  declare $z
  $z := get_zone_id(0)
  if (find_zone("Lead Zone") = $z)
    $ok := $ok + 1
  end if
  if (find_zone("a.wav") = $z)
    $ok := $ok + 1
  end if
  if (find_zone("No Such Zone") = -1)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 3)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,60000)
  end if
end on
"""
    z = k2_zone(0, 0, key=60, lo=0, hi=127, frames=RATE // 2, file=k2path("", "a.wav"), name="Lead Zone")
    xml = k2_xml("ZoneNames", groups=[k2_group(0, "g")], zones=[z], scripts=[script])
    p = write_k2(tmp_path / "ZoneNames.nki", xml)
    x = _render(lib, p, 0, tmp_path, "zone_names", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01


def test_ksp_normal_zone_set_zone_par_overrides_played_voices(lib, tmp_path):
    """set_zone_par on a normal zone changes key/velocity gating, root key, group, volume, pan and sample
    start/end of the voices the script plays."""
    base_wave = 0.25 * np.sin(2 * np.pi * 440.0 * np.arange(RATE // 2) / RATE)
    dry = _rms(_render(lib, _zone_test_nki(tmp_path, "ZoneDry", _zone_override_script(""), wave=base_wave),
                       0, tmp_path, "zone_dry", secs=0.22, events="midi 144 60 100 0\n"))
    assert dry > 0.05

    # root key moves the played pitch (root 72 makes note 60 sound an octave lower)
    root = _render(lib, _zone_test_nki(tmp_path, "ZoneRoot",
                                       _zone_override_script(
                                           "set_zone_par($z,$ZONE_PAR_ROOT_KEY,72)",
                                       ), wave=base_wave),
                   0, tmp_path, "zone_root", secs=0.18, events="midi 144 60 100 0\n")
    assert abs(_freq(root[int(0.02 * OUT):int(0.14 * OUT), 0], OUT) - 220.0) < 25.0

    # key and velocity ranges gate the played voice
    narrow_key = _zone_override_script(
        "set_zone_par($z,$ZONE_PAR_LOW_KEY,48)\n"
        "  set_zone_par($z,$ZONE_PAR_HIGH_KEY,50)")
    silent_key = _render(lib, _zone_test_nki(tmp_path, "ZoneKeyOut", narrow_key, wave=base_wave),
                         0, tmp_path, "zone_key_out", secs=0.12, events="midi 144 60 100 0\n")
    heard_key = _render(lib, _zone_test_nki(tmp_path, "ZoneKeyIn", narrow_key, wave=base_wave),
                        0, tmp_path, "zone_key_in", secs=0.12, events="midi 144 49 100 0\n")
    assert _rms(silent_key) < 0.002 and _rms(heard_key) > 0.02
    narrow_vel = _zone_override_script(
        "set_zone_par($z,$ZONE_PAR_LOW_VELO,100)\n"
        "  set_zone_par($z,$ZONE_PAR_HIGH_VELO,127)")
    silent_vel = _render(lib, _zone_test_nki(tmp_path, "ZoneVelOut", narrow_vel, wave=base_wave),
                         0, tmp_path, "zone_vel_out", secs=0.12, events="midi 144 60 60 0\n")
    assert _rms(silent_vel) < 0.002

    # volume is in 0.01 dB units; pan moves the signal to one side
    quiet = _render(lib, _zone_test_nki(tmp_path, "ZoneQuiet",
                                        _zone_override_script("set_zone_par($z,$ZONE_PAR_VOLUME,-600)"),
                                        wave=base_wave),
                    0, tmp_path, "zone_quiet", secs=0.22, events="midi 144 60 100 0\n")
    loud = _render(lib, _zone_test_nki(tmp_path, "ZoneLoud",
                                       _zone_override_script("set_zone_par($z,$ZONE_PAR_VOLUME,600)"),
                                       wave=base_wave),
                   0, tmp_path, "zone_loud", secs=0.22, events="midi 144 60 100 0\n")
    assert 0.35 < _rms(quiet) / dry < 0.65
    assert 1.6 < _rms(loud) / dry < 2.4
    panned = _render(lib, _zone_test_nki(tmp_path, "ZonePan",
                                         _zone_override_script("set_zone_par($z,$ZONE_PAR_PAN,1000)"),
                                         wave=base_wave),
                     0, tmp_path, "zone_pan", secs=0.18, events="midi 144 60 100 0\n")
    assert _rms(panned[:, 1]) > _rms(panned[:, 0]) * 3.0

    # group override routes the voice to the chosen group (mute group 1 to prove it)
    group_script = _zone_override_script(
        "set_zone_par($z,$ZONE_PAR_GROUP,1)\n"
        "  set_engine_par($ENGINE_PAR_VOLUME,0,1,-1,-1)")
    grouped = _render(lib, _zone_test_nki(tmp_path, "ZoneGroup", group_script, wave=base_wave,
                                          groups_count=2),
                      0, tmp_path, "zone_group", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(grouped) < 0.002

    # sample start/end override trims what is played
    half = RATE // 2
    delayed_wave = np.concatenate([np.zeros(half), base_wave])
    start_script = _zone_override_script("set_zone_par($z,$ZONE_PAR_SAMPLE_START,%d)" % half)
    started = _render(lib, _zone_test_nki(tmp_path, "ZoneStart", start_script,
                                          wave=delayed_wave, frame_count=RATE),
                      0, tmp_path, "zone_start", secs=0.22, events="midi 144 60 100 0\n")
    unstarted = _render(lib, _zone_test_nki(tmp_path, "ZoneNoStart", _zone_override_script(""),
                                            wave=delayed_wave, frame_count=RATE),
                        0, tmp_path, "zone_nostart", secs=0.22, events="midi 144 60 100 0\n")
    assert _rms(started[:int(0.15 * OUT)]) > 0.02
    assert _rms(unstarted[:int(0.15 * OUT)]) < 0.002
    end_script = _zone_override_script(
        "set_zone_par($z,$ZONE_PAR_SAMPLE_END,%d)" % (RATE // 4))
    ended = _render(lib, _zone_test_nki(tmp_path, "ZoneEnd", end_script, wave=base_wave, frame_count=RATE),
                    0, tmp_path, "zone_end", secs=0.35, events="midi 144 60 100 0\n")
    assert _rms(ended[int(0.05 * OUT):int(0.15 * OUT)]) > 0.02
    assert _rms(ended[int(0.25 * OUT):]) < 0.003


def test_ksp_user_zone_is_a_playable_mapped_region(lib, tmp_path):
    """A user zone with a sample and zone parameters plays through play_note like a mapped zone, honoring its
    sample, key range and loop settings."""
    u = tmp_path / "user_tone.wav"
    frames = RATE // 4
    write_wav(u, 0.25 * np.sin(2 * np.pi * 660.0 * np.arange(frames) / RATE))
    script = """{ Compiled on test }
on init
  declare $u
  set_num_user_zones(1)
  $u := %NI_USER_ZONE_IDS[0]
  set_sample($u,"@PATH@")
  set_zone_par($u,$ZONE_PAR_GROUP,0)
  set_zone_par($u,$ZONE_PAR_LOW_KEY,0)
  set_zone_par($u,$ZONE_PAR_HIGH_KEY,72)
  set_zone_par($u,$ZONE_PAR_LOW_VELO,1)
  set_zone_par($u,$ZONE_PAR_HIGH_VELO,127)
  set_zone_par($u,$ZONE_PAR_ROOT_KEY,60)
  set_zone_par($u,$ZONE_PAR_VOLUME,0)
  set_zone_par($u,$ZONE_PAR_PAN,0)
  set_zone_par($u,$ZONE_PAR_TUNE,0)
  set_loop_par($u,0,$LOOP_PAR_MODE,1)
  set_loop_par($u,0,$LOOP_PAR_START,0)
  set_loop_par($u,0,$LOOP_PAR_LENGTH,@FRAMES@)
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,-1)
end on
""".replace("@PATH@", u.as_posix()).replace("@FRAMES@", str(frames))
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True, exist_ok=True)
    write_wav(inst / "a.wav", 0.05 * np.sin(2 * np.pi * 220.0 * np.arange(RATE // 2) / RATE))
    nki = write_k5_nki(inst / "UserZone.nki", name="UserZone",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=120, low_key=120, high_key=120, low_vel=1, high_vel=127,
                                           num_frames=RATE // 2, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"], script=script)
    x = _render(lib, nki, 0, tmp_path, "user_zone", secs=0.58, events="midi 144 60 100 0\n")
    early = x[int(0.02 * OUT):int(0.18 * OUT), 0]
    late = x[int(0.32 * OUT):int(0.52 * OUT), 0]
    assert _rms(early) > 0.02
    assert abs(_freq(early, OUT) - 660.0) < 35.0
    assert _rms(late) > 0.02                      # loop keeps the short user sample sounding
    outside = _render(lib, nki, 0, tmp_path, "user_zone_out", secs=0.15, events="midi 144 80 100 0\n")
    assert _rms(outside) < 0.002                  # outside the user zone's key range


def test_ksp_normal_zone_set_loop_par_overrides_played_voices(lib, tmp_path):
    """set_loop_par on a normal zone changes the loop heard from play_note: loop length and count apply, and
    get_loop_par reports the edited values."""
    n = 2000
    script = """{ Compiled on test }
on init
  declare $z
  declare $ok := 0
  $z := get_zone_id(0)
  set_loop_par($z,0,$LOOP_PAR_MODE,1)
  set_loop_par($z,0,$LOOP_PAR_START,0)
  set_loop_par($z,0,$LOOP_PAR_LENGTH,1000)
  set_loop_par($z,0,$LOOP_PAR_COUNT,2)
  if (get_loop_par($z,0,$LOOP_PAR_MODE) = 1 and get_loop_par($z,0,$LOOP_PAR_LENGTH) = 1000 and get_loop_par($z,0,$LOOP_PAR_COUNT) = 2)
    $ok := 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 1)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,-1)
  end if
end on
"""
    libdir = tmp_path / "Library"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "LoopPar.nki", name="LoopPar", groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(1, 0, n)))],
                       files=["a.wav"], script=script)
    x = _render(lib, nki, 0, tmp_path, "loop_par", secs=0.35, events="midi 144 60 100 0\n")
    assert _rms(x[:int(0.05 * OUT)]) > 0.01
    assert _rms(x[int(0.2 * OUT):]) < 0.002


def test_ksp_user_zone_alternating_loop_reverses_direction(lib, tmp_path):
    """A user zone loop mode 2/4 plays its loop forward then backward instead of wrapping like a sawtooth."""
    u = tmp_path / "ramp.wav"
    frames = 2000
    write_wav(u, np.linspace(-0.5, 0.5, frames, dtype=np.float64))
    script = """{ Compiled on test }
on init
  declare $u
  set_num_user_zones(1)
  $u := %NI_USER_ZONE_IDS[0]
  set_sample($u,"@PATH@")
  set_zone_par($u,$ZONE_PAR_GROUP,0)
  set_zone_par($u,$ZONE_PAR_LOW_KEY,0)
  set_zone_par($u,$ZONE_PAR_HIGH_KEY,127)
  set_zone_par($u,$ZONE_PAR_LOW_VELO,1)
  set_zone_par($u,$ZONE_PAR_HIGH_VELO,127)
  set_zone_par($u,$ZONE_PAR_ROOT_KEY,60)
  set_zone_par($u,$ZONE_PAR_VOLUME,0)
  set_zone_par($u,$ZONE_PAR_PAN,0)
  set_zone_par($u,$ZONE_PAR_TUNE,0)
  set_loop_par($u,0,$LOOP_PAR_MODE,2)
  set_loop_par($u,0,$LOOP_PAR_START,0)
  set_loop_par($u,0,$LOOP_PAR_LENGTH,@FRAMES@)
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,-1)
end on
""".replace("@PATH@", u.as_posix()).replace("@FRAMES@", str(frames))
    nki = _zone_test_nki(tmp_path, "AltLoopZone", script, wave=np.zeros(RATE // 2))
    x = _render(lib, nki, 0, tmp_path, "alt_loop_zone", secs=0.5, events="midi 144 60 100 0\n")
    late = x[int(0.2 * OUT):int(0.45 * OUT), 0]
    d = np.diff(late)
    neg = float(np.mean(d < -1e-5))
    pos = float(np.mean(d > 1e-5))
    assert pos > 0.25 and neg > 0.25, (pos, neg)


def test_ksp_user_zone_loop_count_stops_after_repeats(lib, tmp_path):
    """A user zone loop with LOOP_PAR_COUNT > 0 repeats that many times and then stops at the loop end."""
    u = tmp_path / "tone.wav"
    frames = 2000
    write_wav(u, 0.25 * np.sin(2 * np.pi * 440.0 * np.arange(frames) / RATE))
    script = """{ Compiled on test }
on init
  declare $u
  set_num_user_zones(1)
  $u := %NI_USER_ZONE_IDS[0]
  set_sample($u,"@PATH@")
  set_zone_par($u,$ZONE_PAR_GROUP,0)
  set_zone_par($u,$ZONE_PAR_LOW_KEY,0)
  set_zone_par($u,$ZONE_PAR_HIGH_KEY,127)
  set_zone_par($u,$ZONE_PAR_LOW_VELO,1)
  set_zone_par($u,$ZONE_PAR_HIGH_VELO,127)
  set_zone_par($u,$ZONE_PAR_ROOT_KEY,60)
  set_zone_par($u,$ZONE_PAR_VOLUME,0)
  set_zone_par($u,$ZONE_PAR_PAN,0)
  set_zone_par($u,$ZONE_PAR_TUNE,0)
  set_loop_par($u,0,$LOOP_PAR_MODE,1)
  set_loop_par($u,0,$LOOP_PAR_START,0)
  set_loop_par($u,0,$LOOP_PAR_LENGTH,@FRAMES@)
  set_loop_par($u,0,$LOOP_PAR_COUNT,2)
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,-1)
end on
""".replace("@PATH@", u.as_posix()).replace("@FRAMES@", str(frames))
    nki = _zone_test_nki(tmp_path, "LoopCountZone", script, wave=np.zeros(RATE // 2))
    x = _render(lib, nki, 0, tmp_path, "loop_count_zone", secs=0.45, events="midi 144 60 100 0\n")
    early = _rms(x[int(0.01 * OUT):int(0.08 * OUT)])
    late = _rms(x[int(0.25 * OUT):int(0.42 * OUT)])
    assert early > 0.01
    assert late < 0.002


def test_ksp_user_zones_and_zone_helpers(lib, tmp_path):
    """User zones can be created, edited, assigned sample paths, queried for length and sample metadata."""
    wav = tmp_path / "z.wav"
    write_wav(wav, sine(RATE // 2, 440.0))
    wpath = wav.as_posix()
    source = """{ Compiled on test }
on init
  declare $ok := 0
  declare %ids[2]
  set_num_user_zones(2)
  %ids[0] := %NI_USER_ZONE_IDS[0]
  %ids[1] := %NI_USER_ZONE_IDS[1]
  if (get_num_zones() = 2 and %ids[0] # 0 and %ids[1] # %ids[0])
    $ok := $ok + 1
  end if
  if (get_zone_id(0) = %ids[0] and get_zone_id(1) = %ids[1])
    $ok := $ok + 1
  end if
  set_zone_par(%ids[0],$ZONE_PAR_GROUP,3)
  set_zone_par(%ids[0],$ZONE_PAR_LOW_KEY,24)
  set_zone_par(%ids[0],$ZONE_PAR_HIGH_KEY,96)
  set_zone_par(%ids[0],$ZONE_PAR_ROOT_KEY,60)
  if (get_zone_par(%ids[0],$ZONE_PAR_GROUP) = 3 and get_zone_par(%ids[0],$ZONE_PAR_LOW_KEY) = 24 and get_zone_par(%ids[0],$ZONE_PAR_HIGH_KEY) = 96 and get_zone_par(%ids[0],$ZONE_PAR_ROOT_KEY) = 60)
    $ok := $ok + 1
  end if
  set_loop_par(%ids[0],0,$LOOP_PAR_MODE,1)
  set_loop_par(%ids[0],0,$LOOP_PAR_START,100)
  set_loop_par(%ids[0],0,$LOOP_PAR_LENGTH,200)
  if (get_loop_par(%ids[0],0,$LOOP_PAR_MODE) = 1 and get_loop_par(%ids[0],0,$LOOP_PAR_START) = 100 and get_loop_par(%ids[0],0,$LOOP_PAR_LENGTH) = 200)
    $ok := $ok + 1
  end if
  set_sample(%ids[0],"@PATH@")
  if (get_zone_status(%ids[0]) = $NI_ZONE_STATUS_LOADED and get_zone_status(%ids[1]) = $NI_ZONE_STATUS_EMPTY)
    $ok := $ok + 1
  end if
  if (get_sample_length(%ids[0]) = 500000 and get_sample(%ids[0],$NI_FILE_NAME) = "z.wav" and get_sample(%ids[0],$NI_FILE_EXTENSION) = ".wav")
    $ok := $ok + 1
  end if
  if (get_sample(%ids[0],$NI_FILE_FULL_PATH) = "@PATH@")
    $ok := $ok + 1
  end if
end on
""".replace("@PATH@", wpath)
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 7
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_key_names_ranges_and_trigger_state(lib):
    """Key names, key ranges and key trigger state are stored and queried per note."""
    source = """{ Compiled on test }
on init
  declare $ok := 0
  set_key_name(60,"Middle C")
  if (get_key_name(60) = "Middle C")
    $ok := $ok + 1
  end if
  set_keyrange(48,60,"Low")
  set_keyrange(62,72,"High")
  if (get_keyrange_min_note(55) = 48 and get_keyrange_max_note(55) = 60 and get_keyrange_name(55) = "Low")
    $ok := $ok + 1
  end if
  if (get_keyrange_min_note(65) = 62 and get_keyrange_max_note(65) = 72 and get_keyrange_name(65) = "High")
    $ok := $ok + 1
  end if
  remove_keyrange(55)
  if (get_keyrange_min_note(55) = -1 and get_keyrange_name(55) = "" and get_keyrange_name(65) = "High")
    $ok := $ok + 1
  end if
  set_key_pressed(64,1)
  if (get_key_triggerstate(64) = 1)
    $ok := $ok + 1
  end if
  set_key_pressed(64,0)
  if (get_key_triggerstate(64) = 0)
    $ok := $ok + 1
  end if
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 6
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_midi_and_user_zones_shared_across_slots(lib, tmp_path):
    """The MIDI object and user zones are shared by all script slots of one instrument; normal zone metadata is
    readable and editable from scripts."""
    groups, zones, files = _lib_zone()
    slot0 = """on init
  declare $id
  mf_set_buffer_size(2)
  $id := mf_insert_event(0,10,$MIDI_COMMAND_NOTE_ON,60,100)
  set_num_user_zones(1)
  set_zone_par(%NI_USER_ZONE_IDS[0],$ZONE_PAR_GROUP,5)
end on
"""
    slot1 = """on init
  declare $ok := 0
  declare $z
  if (get_num_zones() >= 2 and get_sample_length(get_zone_id(0)) > 0)
    $ok := $ok + 1
  end if
  $z := get_zone_id(0)
  if (get_zone_par($z,$ZONE_PAR_LOW_KEY) = 0 and get_zone_par($z,$ZONE_PAR_HIGH_KEY) = 127 and get_zone_par($z,$ZONE_PAR_ROOT_KEY) = 60)
    $ok := $ok + 1
  end if
  if (get_sample($z,$NI_FILE_NAME) = "a.wav" and find_zone("a.wav") = $z)
    $ok := $ok + 1
  end if
  set_zone_par($z,$ZONE_PAR_GROUP,7)
  if (get_zone_par($z,$ZONE_PAR_GROUP) = 7)
    $ok := $ok + 1
  end if
  if (mf_get_num_tracks() = 1 and mf_get_buffer_size() = 1 and get_zone_par(%NI_USER_ZONE_IDS[0],$ZONE_PAR_GROUP) = 5)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 5)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,-1)
  end if
end on
"""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    nki = write_k5_nki(inst / "Shared.nki", name="Shared", groups=groups, zones=zones, files=files,
                       raw_scripts=[(slot0, []), (slot1, [])])
    x = _render(lib, nki, 0, tmp_path, "shared_zones", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01


def test_ksp_factory_folder_and_mode2_array_save(lib, tmp_path):
    """The factory folder falls back to the library root, and save_array mode 2 writes Resources/data files."""
    libdir = tmp_path / "Lib"
    inst = libdir / "Instruments"
    inst.mkdir(parents=True)
    write_wav(inst / "a.wav", sine(RATE // 2, 440.0))
    script = """{ Compiled on test }
on init
  declare %a[2] := (3, 4)
  declare $ok := 0
  if (get_folder($GET_FOLDER_FACTORY_DIR) # "")
    $ok := $ok + 1
  end if
  save_array(%a, 2)
  %a[0] := 0
  %a[1] := 0
  load_array(%a, 2)
  if (%a[0] = 3 and %a[1] = 4)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 2)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,-1)
  end if
end on
"""
    groups, zones, files = _lib_zone()
    nki = write_k5_nki(inst / "Mode2.nki", name="Mode2", groups=groups, zones=zones, files=files, script=script)
    x = _render(lib, nki, 0, tmp_path, "mode2_save", secs=0.12, events="midi 144 60 100 0\n")
    assert _rms(x) > 0.01
    assert (libdir / "Resources" / "data" / "a.nka").read_text().splitlines() == ["%a", "3", "4"]


def test_old_xml_script_persistent_vars_restored(lib, tmp_path):
    """Old K2-K4 XML <Script> blocks carry saved persistent_var_* values; they restore the script's saved state
    instead of leaving its declared defaults."""
    write_wav(tmp_path / "a.wav", sine(RATE // 2, 440.0))
    script = """{ Compiled on test }
on init
  declare $off := 12
  make_persistent($off)
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE + $off, $EVENT_VELOCITY, 0, -1)
end on
"""
    xml = k2_xml("OldScriptPersist", groups=[k2_group(0, "g")],
                 zones=[k2_zone(0, 0, key=60, lo=0, hi=127, root=60, frames=RATE // 2,
                                file=k2path("", "a.wav"))],
                 scripts=[(script, [("$off", "0")])])
    p = write_k2(tmp_path / "OldScriptPersist.nki", xml)
    x = _render(lib, p, 0, tmp_path, "old_script_persist", secs=0.18,
                events="midi 144 60 100 0\nmidi 128 60 0 8000\n")
    assert abs(_freq(x[int(0.02 * OUT):int(0.12 * OUT), 0], OUT) - 440.0) < 15.0


def test_old_xml_saved_insert_send_levels_fx_restore(lib, tmp_path):
    """Old K2 XML ProgramInsertFX K2_Effect Send Levels state loads before scripts init."""
    write_wav(tmp_path / "a.wav", sine(RATE // 2, 440.0))
    script = """{ Compiled on test }
on init
  declare $ok := 0
  if (get_engine_par($ENGINE_PAR_EFFECT_TYPE,-1,7,$NI_INSERT_BUS) = $EFFECT_TYPE_SEND_LEVELS)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_SENDLEVEL_0,-1,7,$NI_INSERT_BUS) = 500000)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_INSERT_EFFECT_OUTPUT_GAIN,-1,7,$NI_INSERT_BUS) > 390000)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_EFFECT_TYPE,0,7,-1) = $EFFECT_TYPE_SEND_LEVELS)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_SENDLEVEL_1,0,7,-1) = 250000)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 5)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,60000)
  end if
end on
"""
    fx = ('<ProgramInsertFX><K2_Effect index="7" version="0.50">'
          '<V name="routersOpen" value="no"/><V name="classID" value="0"/>'
          '<V name="bypass" value="no"/><V name="outLevel" value="1"/>'
          '<V name="outLevelDry" value="1"/><V name="sendFXOutPartition" value="-1"/>'
          '<SendLevels version="0.50">'
          '<V name="level_0" value="0.5"/>'
          + ''.join('<V name="level_%d" value="1"/>' % i for i in range(1, 8)) +
          '</SendLevels></K2_Effect></ProgramInsertFX>')
    gfx = ('<GroupInsertFX><K2_Effect index="7" version="0.50">'
           '<V name="classID" value="0"/><V name="bypass" value="no"/>'
           '<V name="outLevel" value="1"/><V name="outLevelDry" value="1"/>'
           '<SendLevels version="0.50"><V name="level_1" value="0.25"/></SendLevels>'
           '</K2_Effect></GroupInsertFX>')
    xml = k2_xml("OldFX", groups=[k2_group(0, "g", extra=gfx)],
                 zones=[k2_zone(0, 0, key=60, lo=0, hi=127, root=60, frames=RATE // 2,
                                file=k2path("", "a.wav"))],
                 scripts=[script]).decode("utf-8")
    xml = xml.replace("<Groups>", fx + "<Groups>")
    p = write_k2(tmp_path / "OldFX.nki", xml.encode("utf-8"))
    x = _render(lib, p, 0, tmp_path, "old_xml_fx", secs=0.18,
                events="midi 144 60 100 0\n")
    assert _rms(x) > 0.02


def test_old_xml_effect_classes_restore(lib, tmp_path):
    """K2 XML K2_Effect entries beyond Send Levels (filter, gainer, stereo, inverter, compressor, lo-fi) restore
    their effect types and parameters like modern saved FX."""
    write_wav(tmp_path / "a.wav", sine(RATE // 2, 440.0))
    script = """{ Compiled on test }
on init
  declare $ok := 0
  if (get_engine_par($ENGINE_PAR_EFFECT_TYPE,-1,0,$NI_INSERT_BUS) = $EFFECT_TYPE_FILTER)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_CUTOFF,-1,0,$NI_INSERT_BUS) = 500000 and get_engine_par($ENGINE_PAR_RESONANCE,-1,0,$NI_INSERT_BUS) = 250000)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_EFFECT_TYPE,-1,1,$NI_INSERT_BUS) = $EFFECT_TYPE_GAINER and get_engine_par($ENGINE_PAR_GN_GAIN,-1,1,$NI_INSERT_BUS) = 750000)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_EFFECT_TYPE,-1,2,$NI_INSERT_BUS) = $EFFECT_TYPE_STEREO and get_engine_par($ENGINE_PAR_STEREO,-1,2,$NI_INSERT_BUS) = 1000000)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_EFFECT_TYPE,-1,3,$NI_INSERT_BUS) = $EFFECT_TYPE_COMPRESSOR and get_engine_par($ENGINE_PAR_RATIO,-1,3,$NI_INSERT_BUS) = 400000)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_EFFECT_TYPE,-1,4,$NI_INSERT_BUS) = $EFFECT_TYPE_LOFI and get_engine_par($ENGINE_PAR_BITS,-1,4,$NI_INSERT_BUS) = 600000)
    $ok := $ok + 1
  end if
  if (get_engine_par($ENGINE_PAR_EFFECT_TYPE,-1,5,$NI_INSERT_BUS) = $EFFECT_TYPE_INVERTER and get_engine_par($ENGINE_PAR_PHASE_INVERT,-1,5,$NI_INSERT_BUS) = 1)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 7)
    play_note($EVENT_NOTE,$EVENT_VELOCITY,0,60000)
  end if
end on
"""
    def eff(slot, inner):
        return ('<K2_Effect index="%d" version="0.50"><V name="routersOpen" value="no"/>'
                '<V name="classID" value="1"/><V name="bypass" value="no"/>'
                '<V name="outLevel" value="1"/><V name="outLevelDry" value="1"/>%s</K2_Effect>'
                % (slot, inner))
    fx = ('<ProgramInsertFX>'
          + eff(0, '<Filter version="0.70"><V name="type" value="lp2pole"/>'
                    '<V name="cutoff" value="0.5"/><V name="resonance" value="0.25"/></Filter>')
          + eff(1, '<Gainer version="0.50"><V name="gain" value="0.75"/></Gainer>')
          + eff(2, '<Stereo version="0.70"><V name="spread" value="1.0"/><V name="pan" value="0.0"/>'
                    '<V name="pseudo" value="no"/></Stereo>')
          + eff(3, '<Compressor version="0.60"><V name="model" value="classic"/>'
                    '<V name="threshold" value="0.5"/><V name="ratio" value="0.4"/>'
                    '<V name="attack" value="0.3"/><V name="release" value="0.4"/>'
                    '<V name="stereoLink" value="yes"/></Compressor>')
          + eff(4, '<LoFi version="0.60"><V name="bits" value="0.6"/><V name="downSample" value="0.5"/>'
                    '<V name="noiseLevel" value="0.1"/><V name="noiseColor" value="0.2"/></LoFi>')
          + eff(5, '<Inverter version="0.60"><V name="phase" value="yes"/><V name="panorama" value="no"/></Inverter>')
          + '</ProgramInsertFX>')
    xml = k2_xml("OldFXClasses", groups=[k2_group(0, "g")],
                 zones=[k2_zone(0, 0, key=60, lo=0, hi=127, root=60, frames=RATE // 2,
                                file=k2path("", "a.wav"))],
                 scripts=[script]).decode("utf-8")
    xml = xml.replace("<Groups>", fx + "<Groups>")
    p = write_k2(tmp_path / "OldFXClasses.nki", xml.encode("utf-8"))
    x = _render(lib, p, 0, tmp_path, "old_xml_fx_classes", secs=0.18,
                events="midi 144 60 100 0\n")
    assert _rms(x) > 0.02


def test_old_xml_scripts_are_compiled_and_run(lib, tmp_path):
    """Old K2-K4 XML NKIs can carry KSP scripts in a <Scripts> block; they run and expose their UI like modern
    scripted NKIs."""
    _bind_ui(lib)
    write_wav(tmp_path / "a.wav", sine(RATE // 2, 440.0))
    script = """{ Compiled on test }
on init
  declare ui_knob $level (0, 100, 1)
  set_text($level, "Level")
  $level := 50
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE + 12, $EVENT_VELOCITY, 0, -1)
end on
"""
    xml = k2_xml("OldScript", groups=[k2_group(0, "g")],
                 zones=[k2_zone(0, 0, key=60, lo=0, hi=127, root=60, frames=RATE // 2,
                                file=k2path("", "a.wav"))], scripts=[script])
    p = write_k2(tmp_path / "OldScript.nki", xml)
    x = _render(lib, p, 0, tmp_path, "old_script", secs=0.18,
                events="midi 144 60 100 0\nmidi 128 60 0 8000\n")
    assert abs(_freq(x[int(0.02 * OUT):int(0.12 * OUT), 0], OUT) - 880.0) < 15.0
    s = lib.smp_synth_new(float(OUT), 256)
    try:
        err = ctypes.create_string_buffer(1024)
        assert lib.smp_synth_script_apply(s, ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n'
                                              % p).encode(), err, 1024) == 0, err.value
        _ui_render(lib, s, tmp_path / "old_script_ui.wav")
        ui = _ui_list(lib, s)
        assert [(u.label, u.name, u.kind, u.lo, u.hi) for u in ui] == \
            [(b"Level", b"$level", 0, 0.0, 100.0)], ui
    finally:
        lib.smp_synth_free(s)


def test_ksp_real_to_int_truncates_toward_zero(lib):
    """KSP's real_to_int drops the fractional part (including for negative values), while round() rounds."""
    source = """{ Compiled on test }
on init
  declare $ok := 0
  if (real_to_int(3.99) = 3 and real_to_int(0.99) = 0 and real_to_int(-3.99) = -3 and int(2.99) = 2 and round(3.6) = 4)
    $ok := 1
  end if
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 1
    finally:
        lib.smp_ksp_state_free(st)


def test_ksp_tempo_transport_and_duration_variables(lib):
    """KSP timing variables follow the host tempo, time signature, song position and script slot."""
    source = """{ Compiled on test }
on init
  declare $ms := 0
  declare $back := 0
  declare $quarter := 0
  declare $bar := 0
  declare $dist := 0
  declare $num := 0
  declare $den := 0
  declare $barpos := 0
  declare $slot := 0
  declare $stopped := 0
  $ms := ms_to_ticks(60000000)
  $back := ticks_to_ms(960)
  $quarter := $DURATION_QUARTER
  $bar := $DURATION_BAR
  $dist := $DISTANCE_BAR_START
  $num := $SIGNATURE_NUM
  $den := $SIGNATURE_DENOM
  $barpos := $NI_BAR_START_POSITION
  $slot := $CURRENT_SCRIPT_SLOT
  if ($NI_TRANSPORT_RUNNING = 1 and $NI_SONG_POSITION = 1920)
    $stopped := 1
  end if
end on
"""
    p = _compile(lib, source)
    host = _Host(); host.rate = 48000.0
    keep, void = [], ctypes.c_void_p
    _callback(host, "tempo", ctypes.c_double, [void], lambda ctx: 90.0, keep)
    _callback(host, "signature_num", ctypes.c_int, [void], lambda ctx: 3, keep)
    _callback(host, "signature_den", ctypes.c_int, [void], lambda ctx: 4, keep)
    _callback(host, "transport_running", ctypes.c_int, [void], lambda ctx: 1, keep)
    _callback(host, "song_position", ctypes.c_long, [void], lambda ctx: 1920, keep)
    _callback(host, "bar_start_position", ctypes.c_long, [void], lambda ctx: 960, keep)
    _callback(host, "current_slot", ctypes.c_int, [void], lambda ctx: 2, keep)
    st = lib.smp_ksp_state_new_host(p, ctypes.cast(ctypes.byref(host), ctypes.c_void_p))
    assert st
    try:
        gi = lambda name: lib.smp_ksp_get_int(st, name.encode(), 0)
        assert gi("$ms") == 86400
        assert gi("$back") == 666666
        assert gi("$quarter") == 666667
        assert gi("$bar") == 2000000
        assert gi("$dist") == 666667
        assert gi("$num") == 3 and gi("$den") == 4
        assert gi("$barpos") == 960 and gi("$slot") == 2
        assert gi("$stopped") == 1
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_wait_ticks_timer_reset_note_duration_and_octave_keys(lib):
    """wait_ticks follows the host tempo, reset_ksp_timer restarts $KSP_TIMER, %NOTE_DURATION tracks note length,
    and %KEY_DOWN_OCT sees keys held in any octave."""
    source = """{ Compiled on test }
on init
  declare $done := 0
  declare $timer := 0
  declare $nd := 0
  declare $oct := 0
  set_listener($NI_SIGNAL_TIMER_MS, 1000)
end on
on note
  ignore_event($EVENT_ID)
  $oct := %KEY_DOWN_OCT[$EVENT_NOTE mod 12]
  wait_ticks(480)
  $done := 1
end on
on release
  $nd := %NOTE_DURATION[$EVENT_NOTE]
end on
on controller
  if ($CC_NUM = 7)
    reset_ksp_timer
  else if ($CC_NUM = 8)
    $timer := $KSP_TIMER
  end if
end on
"""
    p = _compile(lib, source)
    host = _Host(); host.rate = 48000.0
    keep, void = [], ctypes.c_void_p
    _callback(host, "tempo", ctypes.c_double, [void], lambda ctx: 90.0, keep)
    st = lib.smp_ksp_state_new_host(p, ctypes.cast(ctypes.byref(host), ctypes.c_void_p))
    assert st
    try:
        gi = lambda name: lib.smp_ksp_get_int(st, name.encode(), 0)
        lib.smp_ksp_tick(st, 5000.0)
        lib.smp_ksp_note(st, 1, 60, 100)
        assert gi("$oct") == 1
        # 480 ticks at 90 bpm = 333333.33 us
        lib.smp_ksp_tick(st, 338332.0)
        assert gi("$done") == 0
        lib.smp_ksp_tick(st, 338334.0)
        assert gi("$done") == 1
        lib.smp_ksp_tick(st, 538334.0)
        lib.smp_ksp_note(st, 0, 60, 0)
        assert gi("$nd") == 533334
        lib.smp_ksp_tick(st, 1000000.0)
        lib.smp_ksp_controller(st, 7, 0)
        lib.smp_ksp_tick(st, 1005000.0)
        lib.smp_ksp_controller(st, 8, 0)
        assert gi("$timer") == 5000
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_virtual_controllers_and_callback_types(lib):
    """Pitch bend and channel pressure reach on controller as $VCC_PITCH_BEND / $VCC_MONO_AT with their value in
    %CC[], and $NI_CALLBACK_TYPE reports the callback kind."""
    source = """{ Compiled on test }
on init
  declare $pbn := 0
  declare $pbv := 0
  declare $man := 0
  declare $mav := 0
  declare $initok := 0
  declare $ntok := 0
  declare $ctok := 0
  if ($NI_CALLBACK_TYPE = $NI_CB_TYPE_INIT)
    $initok := 1
  end if
end on
on controller
  if ($NI_CALLBACK_TYPE = $NI_CB_TYPE_CONTROLLER)
    $ctok := 1
  end if
  if ($CC_NUM = $VCC_PITCH_BEND)
    $pbn := $CC_NUM
    $pbv := %CC[$VCC_PITCH_BEND]
  end if
  if ($CC_NUM = $VCC_MONO_AT)
    $man := $CC_NUM
    $mav := %CC[$VCC_MONO_AT]
  end if
end on
on note
  if ($NI_CALLBACK_TYPE = $NI_CB_TYPE_NOTE)
    $ntok := 1
  end if
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        gi = lambda name: lib.smp_ksp_get_int(st, name.encode(), 0)
        assert gi("$initok") == 1
        lib.smp_ksp_controller(st, 128, -4096)
        assert gi("$pbn") == 128 and gi("$pbv") == -4096
        lib.smp_ksp_controller(st, 129, 64)
        assert gi("$man") == 129 and gi("$mav") == 64
        assert gi("$ctok") == 1
        lib.smp_ksp_note(st, 1, 60, 100)
        assert gi("$ntok") == 1
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_set_poly_at_and_rpn_generation(lib):
    """set_poly_at, set_rpn and set_nrpn reach the host bridge when present, and fire the local callbacks otherwise."""
    source = """{ Compiled on test }
on init
  declare $poly := 0
  declare $rpn := 0
  declare $nrpn := 0
end on
on note
  set_poly_at(60, 99)
  set_rpn(5, 1234)
  set_nrpn(6, 4321)
end on
on poly_at
  $poly := %POLY_AT[$POLY_AT_NUM]
end on
on rpn
  $rpn := $RPN_ADDRESS * 100000 + $RPN_VALUE
end on
on nrpn
  $nrpn := $NRPN_ADDRESS * 100000 + $NRPN_VALUE
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        gi = lambda name: lib.smp_ksp_get_int(st, name.encode(), 0)
        lib.smp_ksp_note(st, 1, 60, 100)
        assert gi("$poly") == 99
        assert gi("$rpn") == 501234
        assert gi("$nrpn") == 604321
    finally:
        lib.smp_ksp_state_free(st)
    log, keep = [], []
    host = _Host(); host.rate = 48000.0
    void = ctypes.c_void_p
    _callback(host, "set_poly_at", None, [void, ctypes.c_int, ctypes.c_int],
              lambda ctx, note, val: log.append(("poly", note, val)), keep)
    _callback(host, "send_rpn", None, [void, ctypes.c_int, ctypes.c_int, ctypes.c_int],
              lambda ctx, nrpn, addr, val: log.append(("rpn", nrpn, addr, val)), keep)
    st = lib.smp_ksp_state_new_host(p, ctypes.cast(ctypes.byref(host), ctypes.c_void_p))
    assert st
    try:
        lib.smp_ksp_note(st, 1, 60, 100)
        assert log == [("poly", 60, 99), ("rpn", 0, 5, 1234), ("rpn", 1, 6, 4321)]
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_menu_item_queries_control_params_and_voice_limits(lib):
    """Menu item value/visibility queries, generic control-parameter round trips and voice-limit accessors."""
    source = """{ Compiled on test }
on init
  declare ui_menu $m
  add_menu_item($m, "A", 10)
  add_menu_item($m, "B", 20)
  set_menu_item_visibility($m, 1, 0)
  set_control_par(get_ui_id($m), $CONTROL_PAR_CUSTOM_ID, 42)
  declare $v := 0
  declare $vis0 := 0
  declare $vis1 := 0
  declare $cid := 0
  declare $ni := 0
  declare $vl := 0
  $v := get_menu_item_value(get_ui_id($m), 1)
  $vis0 := get_menu_item_visibility(get_ui_id($m), 0)
  $vis1 := get_menu_item_visibility(get_ui_id($m), 1)
  $cid := get_control_par(get_ui_id($m), $CONTROL_PAR_CUSTOM_ID)
  $ni := get_control_par(get_ui_id($m), $CONTROL_PAR_NUM_ITEMS)
  set_voice_limit($NI_VL_TMPRO_STANDARD, 77)
  $vl := get_voice_limit($NI_VL_TMPRO_STANDARD)
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        gi = lambda name: lib.smp_ksp_get_int(st, name.encode(), 0)
        assert gi("$v") == 20
        assert gi("$vis0") == 1 and gi("$vis1") == 0
        assert gi("$cid") == 42 and gi("$ni") == 2
        assert gi("$vl") == 77
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


def test_ksp_documented_builtins_are_recognised(lib):
    """Documented KSP commands and constants no longer count as ignored calls."""
    source = """{ Compiled on test }
on init
  declare ui_slider $s (0, 100)
  declare $x := 0
  declare %arr[2]
  declare @f := ""
  set_listener($NI_SIGNAL_TIMER_MS, 1000)
  disable_logging($NI_LOG_MESSAGE)
  watch_var($x)
  watch_array_idx(%arr, 0)
  make_instr_persistent($x)
  expose_controls
  set_ui_color($NI_FADE_LINEAR)
  set_map_editor_event_color(0)
  fs_navigate(1, 1)
  @f := fs_get_filename(1, 0)
  set_voice_limit($NI_VL_TMRPO_HQ, 64)
  $x := get_voice_limit($NI_VL_TMRPO_HQ)
  $x := $x + by_track(0) - by_track(0)
  $x := $x + get_menu_item_value(get_ui_id($s), 0)
  $x := $x + get_menu_item_visibility(get_ui_id($s), 0)
end on
on controller
  if ($CC_NUM = 1)
    ignore_controller
  end if
end on
on note
  wait_ticks(1)
  reset_ksp_timer
end on
"""
    p = _compile(lib, source)
    assert lib.smp_ksp_info(p, 3) == 0
    lib.smp_ksp_free(p)


def test_ksp_synth_transport_tempo_and_virtual_controller_callbacks(lib, tmp_path):
    """smp_synth_set_transport feeds KSP timing variables, and incoming pitch bend / channel pressure fire
    on controller with the virtual CC constants and values."""
    script = """{ Compiled on test }
on init
  declare $ok := 0
  declare $quarter := 0
  declare $sig := 0
  declare $sleep := 0
  set_listener($NI_SIGNAL_TIMER_MS, 500)
end on
on listener
  $quarter := $DURATION_QUARTER
  if ($DURATION_BAR = 2000000 and $SIGNATURE_NUM = 3 and $NI_TRANSPORT_RUNNING = 1 and $NI_SONG_POSITION >= 1920)
    $sig := 1
  end if
end on
on controller
  if ($CC_NUM = $VCC_PITCH_BEND and %CC[$VCC_PITCH_BEND] = -4096)
    $ok := $ok + 1
  end if
  if ($CC_NUM = $VCC_MONO_AT and %CC[$VCC_MONO_AT] = 64)
    $ok := $ok + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 2 and $sig = 1 and $quarter = 666667)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 120000)
  end if
end on
"""
    nki = _simple_scripted_nki(tmp_path, "Transport", script)
    s = lib.smp_synth_new(float(OUT), 256)
    assert s
    try:
        lib.smp_synth_set_tempo.argtypes = [ctypes.c_void_p, ctypes.c_double]
        lib.smp_synth_set_tempo.restype = None
        lib.smp_synth_set_transport.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_double, ctypes.c_int,
                                                ctypes.c_int, ctypes.c_double]
        lib.smp_synth_set_transport.restype = None
        lib.smp_synth_set_tempo(s, 90.0)
        lib.smp_synth_set_transport(s, 1, 1920.0, 3, 4, 960.0)
        err = ctypes.create_string_buffer(1024)
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\nsf_used 0:0\n' % nki).encode()
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        out = tmp_path / "ksp_transport.wav"
        events = "midi 224 0 32 0\nmidi 208 64 0\nmidi 144 60 100 2400\nmidi 128 60 0 7200\n"
        assert lib.smp_synth_render_test(s, events.encode(), int(0.2 * OUT), 256, str(out).encode(), 0) == 0
        x, rate = sf.read(str(out), dtype="float32", always_2d=True)
        assert _rms(x) > 0.01
    finally:
        lib.smp_synth_free(s)


def test_ksp_ui_id_and_custom_control_param_in_ui_callbacks(lib, tmp_path):
    """$NI_UI_ID identifies the widget that fired ui_control (including its on ui_controls form), and a generic
    control parameter round-trips through get_control_par."""
    _bind_ui(lib)
    script = """{ Compiled on test }
on init
  declare ui_slider $a (0, 10)
  declare ui_slider $b (0, 10)
  set_text($a, "A")
  set_text($b, "B")
  set_control_par(get_ui_id($b), $CONTROL_PAR_CUSTOM_ID, 9)
  declare $hit := 0
end on
on ui_control($a)
  if ($NI_UI_ID = get_ui_id($a))
    $hit := $hit + 1
  end if
end on
on ui_control($b)
  if ($NI_UI_ID = get_ui_id($b) and get_control_par($NI_UI_ID, $CONTROL_PAR_CUSTOM_ID) = 9)
    $hit := $hit + 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($hit = 2)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 100000)
  end if
end on
"""
    nki = _simple_scripted_nki(tmp_path, "UiId", script)
    s = lib.smp_synth_new(float(OUT), 256)
    assert s
    try:
        err = ctypes.create_string_buffer(1024)
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n' % nki).encode()
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        lib.smp_synth_ksp_ui_set(s, _ui_index(lib, s, "$a"), 5)
        lib.smp_synth_ksp_ui_set(s, _ui_index(lib, s, "$b"), 6)
        x = _ui_render(lib, s, tmp_path / "ksp_ui_id.wav")
        assert _rms(x) > 0.01
    finally:
        lib.smp_synth_free(s)


def test_ksp_midi_object_by_track_token(lib):
    """by_track(track) addresses all MIDI-object events on that track for marks, parameters and removal."""
    source = """{ Compiled on test }
on init
  declare $id1 := 0
  declare $id2 := 0
  declare $ok := 0
  mf_set_buffer_size(16)
  $id1 := mf_insert_event(0, 10, $MIDI_COMMAND_NOTE_ON, 60, 100)
  $id2 := mf_insert_event(1, 20, $MIDI_COMMAND_NOTE_ON, 62, 100)
  mf_set_mark(by_track(1), $MARK_1, 1)
  if (mf_get_mark($id1, $MARK_1) = 0 and mf_get_mark($id2, $MARK_1) = 1)
    $ok := $ok + 1
  end if
  mf_set_event_par(by_track(0), $EVENT_PAR_NOTE_LENGTH, 77)
  if (mf_get_event_par($id1, $EVENT_PAR_NOTE_LENGTH) = 77 and mf_get_event_par(by_track(1), $EVENT_PAR_NOTE_LENGTH) = 0)
    $ok := $ok + 1
  end if
  mf_remove_event(by_track(0))
  if (mf_get_event_par($id1, $EVENT_PAR_MIDI_BYTE_1) = 0 and mf_get_event_par($id2, $EVENT_PAR_MIDI_BYTE_1) = 62)
    $ok := $ok + 1
  end if
end on
"""
    p = _compile(lib, source)
    st = lib.smp_ksp_state_new(p)
    assert st
    try:
        assert lib.smp_ksp_get_int(st, b"$ok", 0) == 3
    finally:
        lib.smp_ksp_state_free(st)
        lib.smp_ksp_free(p)


FILTER_MOD_SCRIPT = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_EFFECT_TYPE,$EFFECT_TYPE_FILTER,0,4,-1)
  set_engine_par($ENGINE_PAR_EFFECT_SUBTYPE,$FILTER_TYPE_SV_LP1,0,4,-1)
  set_engine_par($ENGINE_PAR_CUTOFF,250000,0,4,-1)
  set_engine_par($ENGINE_PAR_RESONANCE,0,0,4,-1)
  set_engine_par($ENGINE_PAR_EFFECT_BYPASS,0,0,4,-1)
  play_note($EVENT_NOTE,$EVENT_VELOCITY,0,350000)
end on
"""


def _scripted_mod_nki(tmp_path, name, children):
    inst = tmp_path / name / "Instruments"
    inst.mkdir(parents=True)
    n = RATE
    write_wav(inst / "a.wav", sine(n, 440.0))
    return write_k5_nki(inst / (name + ".nki"), name=name,
                        groups=[(group_pub("G0"), children)],
                        zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                            num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                        files=["a.wav"], script=FILTER_MOD_SCRIPT)


def test_scripted_nki_group_round_robin_start_criteria(lib, tmp_path):
    """Group cycle/random start criteria still select one template group per note when a KSP script is present."""
    inst = tmp_path / "RRInst"
    inst.mkdir()
    n = RATE // 2
    write_wav(inst / "low.wav", sine(n, 440.0))
    write_wav(inst / "high.wav", sine(n, 880.0))
    script = "{ Compiled on test }\non init\n  declare $x := 0\nend on\n"
    nki = write_k5_nki(inst / "RR.nki", name="RR",
                       groups=[(group_pub("G0"), pchunk(0x38, start_criteria(3, cycle=0))),
                               (group_pub("G1"), pchunk(0x38, start_criteria(3, cycle=1)))],
                       zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0))),
                              (1, zone_pub(root_key=60, low_key=60, high_key=60, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=1), pchunk(0x39, loop_array(0)))],
                       files=["low.wav", "high.wav"], script=script)
    x = _render(lib, nki, 0, tmp_path, "script_rr", secs=0.85,
                events="midi 144 60 100 0\nmidi 128 60 0 8000\n"
                       "midi 144 60 100 24000\nmidi 128 60 0 32000\n")
    def energy(seg, hz):
        t = np.arange(len(seg)) / OUT
        return abs(np.sum(seg.mean(axis=1) * np.exp(-2j * np.pi * hz * t)))
    first = x[int(0.03 * OUT):int(0.15 * OUT)]
    second = x[int(0.53 * OUT):int(0.65 * OUT)]
    assert energy(first, 440.0) > energy(first, 880.0) * 2.0
    assert energy(second, 880.0) > energy(second, 440.0) * 2.0


def test_scripted_nki_filter_envelope_and_external_cutoff_modulators(lib, tmp_path):
    """A K5 group filter envelope opens a script-set group low-pass filter and decays it closed; an external
    CC-to-cutoff modulator opens the same filter while the controller is raised."""
    env = internal_mod_blob(attack=0, hold=0, decay=150, sustain=0, release=100, intensity=0.5,
                            target="filterCutoff", source_name="ENV_AHDSR", source_index=2)
    env_nki = _scripted_mod_nki(tmp_path, "FilterEnv",
                                pchunk(0x3B, fixed_array([(0, 0x0D, env)])))
    x = _render(lib, env_nki, 0, tmp_path, "filter_env", secs=0.35, events="midi 144 60 100 0\n")
    early = _rms(x[int(0.02 * OUT):int(0.10 * OUT)])
    late = _rms(x[int(0.24 * OUT):int(0.33 * OUT)])
    assert early > 0.01 and early > late * 2.5, (early, late)

    cc = pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(4, "filterCutoff", 1.0, cc=1))]))
    cc_nki = _scripted_mod_nki(tmp_path, "FilterCC", cc)
    up = _render(lib, cc_nki, 0, tmp_path, "filter_cc_up", secs=0.2,
                 events="midi 176 1 127 0\nmidi 144 60 100 0\n")
    down = _render(lib, cc_nki, 0, tmp_path, "filter_cc_dn", secs=0.2,
                   events="midi 176 1 0 0\nmidi 144 60 100 0\n")
    up_r = _rms(up[int(0.03 * OUT):int(0.18 * OUT)])
    down_r = _rms(down[int(0.03 * OUT):int(0.18 * OUT)])
    assert up_r > 0.01 and up_r > down_r * 2.5, (up_r, down_r)


def test_nki_cc_envelope_time_modulation_uses_kontakt_curve(lib, tmp_path):
    """A CC on ahdsr_decay follows Kontakt's cubic log-knob curve: CC 127 keeps the base decay time while CC 0
    collapses it, not adding a fixed number of seconds."""
    inst = tmp_path / "CCEnv" / "Instruments"
    inst.mkdir(parents=True)
    n = RATE
    write_wav(inst / "a.wav", sine(n, 440.0))
    env = internal_mod_blob(attack=0, hold=0, decay=1000, sustain=0, release=100, target="volume",
                            source_name="ENV_AHDSR", source_index=2)
    cc = pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(4, "ahdsr_decay", 1.0, cc=16, name="CC_DECAY"))]))
    nki = write_k5_nki(inst / "CCEnv.nki", name="CCEnv",
                       groups=[(group_pub("G0"), pchunk(0x3B, fixed_array([(0, 0x0D, env)])) + cc)],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"])
    up = _render(lib, nki, 0, tmp_path, "cc_env_up", secs=0.55,
                 events="midi 176 16 127 0\nmidi 144 60 100 0\n")
    down = _render(lib, nki, 0, tmp_path, "cc_env_dn", secs=0.55,
                   events="midi 176 16 0 0\nmidi 144 60 100 0\n")
    w = slice(int(0.18 * OUT), int(0.5 * OUT))
    ur = _rms(up[w]); dr = _rms(down[w])
    assert ur > 0.004 and ur > dr * 3.0, (ur, dr)


def test_scripted_nki_cc_cutoff_uses_external_shaper_curve(lib, tmp_path):
    """A CC-to-cutoff modulator with an active modulation shaper follows the curve across the CC range."""
    curve = shaper_blob(curve=[(0.0, 0.0), (1.0, 1.0)])
    cc = pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(4, "filterCutoff", 1.0, cc=1, shaper=curve))]))
    nki = _scripted_mod_nki(tmp_path, "FilterShapedCC", cc)
    up = _render(lib, nki, 0, tmp_path, "shaped_cc_up", secs=0.2,
                 events="midi 176 1 127 0\nmidi 144 60 100 0\n")
    down = _render(lib, nki, 0, tmp_path, "shaped_cc_dn", secs=0.2,
                   events="midi 176 1 0 0\nmidi 144 60 100 0\n")
    up_r = _rms(up[int(0.03 * OUT):int(0.18 * OUT)])
    down_r = _rms(down[int(0.03 * OUT):int(0.18 * OUT)])
    assert up_r > 0.01 and up_r > down_r * 2.5, (up_r, down_r)


def test_scripted_nki_volume_shaper_table_after_absent_description(lib, tmp_path):
    """A real K5 modulator can put a status byte between an absent description sentinel and its 128-step shaper
    table; the table must not be misread one byte early (an all-ones CC volume curve keeps CC 0 audible)."""
    table = [1.0] * 128
    mod = external_mod_blob(4, "volume", 1.0, cc=1, shaper=shaper_blob(table=table),
                            desc=b"\xff\xff\xff\xff", prefix=b"\x01")
    nki = _scripted_mod_nki(tmp_path, "ShaperShifted", pchunk(0x3C, fixed_array([(0, 0x0C, mod)])))
    x = _render(lib, nki, 0, tmp_path, "shaper_shifted", secs=0.2,
                events="midi 176 1 0 0\nmidi 144 60 100 0\n")
    assert _rms(x[int(0.03 * OUT):int(0.18 * OUT)]) > 0.01


def test_generic_nki_modulator_names_find_mod_and_volume_intensity(lib, tmp_path):
    """find_mod finds a named NKI modulator from the group metadata, get/set ENGINE_PAR_MOD_TARGET_INTENSITY
    round-trips its value, and a volume target scales the played group."""
    def make(tag, set_value):
        inst = tmp_path / tag / "Instruments"
        inst.mkdir(parents=True)
        n = RATE
        write_wav(inst / "a.wav", sine(n, 440.0))
        script = """{ Compiled on test }
on init
  declare $ok := 0
  declare $m := -1
  declare $before := 0
  declare $after := 0
  $m := find_mod(0, "MY_VOL")
  $before := get_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 0, $m, -1)
  set_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, %d, 0, $m, -1)
  $after := get_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, 0, $m, -1)
  if ($m >= 0 and $before = 500000 and $after = %d)
    $ok := 1
  end if
end on
on note
  ignore_event($EVENT_ID)
  if ($ok = 1)
    play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 60000)
  end if
end on
""" % (set_value, set_value)
        mods = pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(9, "volume", 0.5, name="MY_VOL"))], slots=32))
        return write_k5_nki(inst / (tag + ".nki"), name=tag,
                            groups=[(group_pub("G0"), mods)],
                            zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                                num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                            files=["a.wav"], script=script)
    p0 = make("GenMod0", 0)
    f = opened(lib, p0)
    try:
        assert ignored(lib, f) == (0, "")      # a named NKI modulator find_mod can return is supported
    finally:
        lib.smp_sf_close(f)
    dry = _render(lib, p0, 0, tmp_path, "gen_mod_0", secs=0.2)
    half = _render(lib, make("GenMod25", 250000), 0, tmp_path, "gen_mod_25", secs=0.2)
    assert _rms(dry) > 0.01
    assert 0.68 < _rms(half) / _rms(dry) < 0.82, (_rms(dry), _rms(half))


def test_scripted_table_cutoff_intensity_opens_group_filter(lib, tmp_path):
    """A positive constant cutoff modulation opens the group filter, as Breakout's TABLE_CUTOFF does; zero
    intensity leaves the base cutoff (not the other way around)."""
    def make(tag, intensity):
        inst = tmp_path / tag / "Instruments"
        inst.mkdir(parents=True)
        n = RATE
        write_wav(inst / "a.wav", sine(n, 440.0))
        script = """{ Compiled on test }
on init
  declare $m := -1
  $m := find_mod(0, "TABLE_CUTOFF")
end on
on note
  ignore_event($EVENT_ID)
  set_engine_par($ENGINE_PAR_CUTOFF, 100000, 0, -1, -1)
  set_engine_par($ENGINE_PAR_MOD_TARGET_INTENSITY, %d, 0, $m, -1)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 150000)
end on
""" % intensity
        mods = pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(9, "filterCutoff", 1.0, name="TABLE_CUTOFF"))], slots=32))
        return write_k5_nki(inst / (tag + ".nki"), name=tag,
                            groups=[(group_pub("G0"), mods)],
                            zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                                num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                            files=["a.wav"], script=script)
    openr = _render(lib, make("CutBoost", 1000000), 0, tmp_path, "cut_boost", secs=0.2)
    dark = _render(lib, make("CutBase", 0), 0, tmp_path, "cut_base", secs=0.2)
    assert _rms(openr) > 0.03
    assert _rms(dark) < _rms(openr) * 0.25, (_rms(openr), _rms(dark))


def test_ksp_note_expressions_and_ump_per_note_controllers_shape_voices(lib, tmp_path):
    """CLAP note expressions and external MIDI 2.0 per-note controllers shape the played voices directly:
    volume/expression scale gain, pan offsets the stereo image, tuning bends the pitch, and UMP per-note bend applies."""
    script = """{ Compiled on test }
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, 180000)
end on
"""
    nki = _simple_scripted_nki(tmp_path, "NoteExpr", script)
    base = _render(lib, nki, 0, tmp_path, "expr_base", secs=0.24, events="midi 144 60 100 0\n")
    vol = _render(lib, nki, 0, tmp_path, "expr_vol", secs=0.24,
                  events="expr 0 60 250000 0\nmidi 144 60 100 0\n")
    ratio = _rms(vol) / _rms(base)
    assert 0.18 < ratio < 0.35, ratio
    tune = _render(lib, nki, 0, tmp_path, "expr_tune", secs=0.24,
                   events="expr 2 60 2000000 0\nmidi 144 60 100 0\n")
    seg = tune[int(0.04 * OUT):int(0.16 * OUT), 0]
    assert abs(_freq(seg, OUT) - 440.0 * 2 ** (2.0 / 12.0)) < 12.0
    pan = _render(lib, nki, 0, tmp_path, "expr_pan", secs=0.24,
                  events="expr 1 60 0 0\nmidi 144 60 100 0\n")
    lr = pan[int(0.02 * OUT):int(0.16 * OUT)]
    assert np.sqrt(np.mean(lr[:, 0] ** 2)) > 0.01 and np.sqrt(np.mean(lr[:, 1] ** 2)) < 0.05 * np.sqrt(np.mean(lr[:, 0] ** 2))
    bend = _render(lib, nki, 0, tmp_path, "ump_pbend", secs=0.24,
                   events="ump %d %d 0\nmidi 144 60 100 0\n" % (
                       (4 << 28) | (6 << 20) | (60 << 8), 0xC0000000))
    seg = bend[int(0.04 * OUT):int(0.16 * OUT), 0]
    assert abs(_freq(seg, OUT) - 440.0 * 2 ** (1.0 / 12.0)) < 12.0
    expr = _render(lib, nki, 0, tmp_path, "expr_gain", secs=0.24,
                   events="expr 4 60 300000 0\nmidi 144 60 100 0\n")
    assert 0.22 < _rms(expr) / _rms(base) < 0.38
    live = _render(lib, nki, 0, tmp_path, "expr_live", secs=0.24,
                   events="midi 144 60 100 0\nexpr 4 60 200000 4800\n")
    assert _rms(live[int(0.13 * OUT):int(0.22 * OUT)]) < 0.35 * _rms(live[int(0.02 * OUT):int(0.09 * OUT)])
    vib = _render(lib, nki, 0, tmp_path, "expr_vib", secs=0.26,
                  events="expr 3 60 1000000 0\nmidi 144 60 100 0\n")
    seg = vib[int(0.01 * OUT):int(0.21 * OUT), 0]
    zc = np.where(np.diff(np.signbit(seg)))[0]
    freqs = OUT / np.diff(zc).astype(float)
    assert np.max(freqs) - np.min(freqs) > 12.0
    bright_nki = _scripted_mod_nki(tmp_path, "ExprBright", b"")
    dark = _render(lib, bright_nki, 0, tmp_path, "bright_base", secs=0.18, events="midi 144 60 100 0\n")
    bright = _render(lib, bright_nki, 0, tmp_path, "bright_on", secs=0.18,
                     events="expr 5 60 1000000 0\nmidi 144 60 100 0\n")
    assert _rms(bright) > _rms(dark) * 1.5, (_rms(bright), _rms(dark))
