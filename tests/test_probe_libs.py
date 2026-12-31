"""Checks for the standalone real-library probe set (tests/probe_libs.py)."""
import os
import numpy as np

from probe_libs import DEFAULT_TARGETS, Target, analyze_render, bind_library, probe_target, resolve_pattern

RATE = 48000.0


def _tone(frames, amp=0.2, hz=440.0):
    t = np.arange(frames) / RATE
    return (amp * np.sin(2 * np.pi * hz * t))[:, None]


def test_analyze_render_accepts_a_held_tone():
    x = _tone(int(1.2 * RATE))
    a = analyze_render(x, RATE, 800)
    assert a.failures == []
    assert 0.19 < a.peak < 0.21
    assert a.onset_ms is not None and a.onset_ms < 20
    assert a.clipped_samples == 0 and a.nonfinite_samples == 0


def test_analyze_render_flags_silence():
    a = analyze_render(np.zeros((int(1.2 * RATE), 2), np.float32), RATE, 800)
    assert a.failures == ["SILENT"]
    assert a.peak == 0


def test_analyze_render_flags_note_off_only_sound():
    hold = int(0.8 * RATE)
    tail = int(0.4 * RATE)
    x = np.zeros((hold + tail, 2), np.float32)
    x[hold:] = _tone(tail, amp=0.2)
    a = analyze_render(x, RATE, 800)
    assert "NOTE-OFF-ONLY" in a.failures
    assert "SILENT" not in a.failures
    assert a.hold_peak < 1e-4 and a.tail_peak > 0.1


def test_analyze_render_flags_clipping():
    x = _tone(int(1.2 * RATE), amp=2.0)
    a = analyze_render(x, RATE, 800)
    assert "CLIP" in a.failures
    assert a.clipped_samples > 0
    assert a.peak >= 2.0


def test_analyze_render_flags_late_onset():
    delay = int(0.5 * RATE)
    x = np.zeros((int(1.2 * RATE), 2), np.float32)
    x[delay:] = _tone(len(x) - delay, amp=0.2)
    a = analyze_render(x, RATE, 800, max_onset_ms=100)
    assert "LATE" in a.failures
    assert a.onset_ms is not None and a.onset_ms >= 500


def test_analyze_render_flags_non_finite_samples():
    x = _tone(int(1.2 * RATE))
    x[100, 0] = np.nan
    a = analyze_render(x, RATE, 800)
    assert "NAN" in a.failures
    assert a.nonfinite_samples == 1


def test_resolve_pattern_returns_first_existing_file(tmp_path):
    (tmp_path / "b.nki").write_bytes(b"")
    (tmp_path / "a.nki").write_bytes(b"")
    assert resolve_pattern(str(tmp_path / "*.nki")) == str(tmp_path / "a.nki")
    assert resolve_pattern(str(tmp_path / "*.missing")) is None


def test_default_targets_have_unique_names_and_valid_settings():
    names = [t.name for t in DEFAULT_TARGETS]
    assert len(names) == len(set(names))
    assert len(names) >= 10
    for t in DEFAULT_TARGETS:
        assert t.pattern and t.note in range(128)
        assert t.preset >= 0 and t.hold_ms > 0 and t.tail_ms > 0
        assert t.max_onset_ms > 0 and t.max_peak > 0


def test_probe_target_renders_and_reports_a_playable_nki(tmp_path):
    from test_nki import write_k5_nki, group_pub, zone_pub, pchunk, loop_array
    from test_sfz import RATE as SF_RATE, sine, write_wav

    inst = tmp_path / "Inst"
    inst.mkdir()
    n = SF_RATE // 2
    write_wav(inst / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "Plain.nki", name="Plain",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"])
    dll = bind_library(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "samplosis.clap"))
    target = Target("plain", str(nki), hold_ms=200, tail_ms=100)
    r = probe_target(dll, target, str(nki), str(tmp_path))
    assert r.failures == [], (r.failures, r.error)
    assert r.presets == 1 and r.peak > 0.01
    assert r.hold_peak > 0.01 and r.onset_ms is not None and r.onset_ms < 100
