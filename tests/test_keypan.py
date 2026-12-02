"""Pan by key (Settings: key_pan): low notes to the left, high to the right, as if in front of the instrument;
drums (drum banks, channel 10, regions that don't follow the key, unpitched samples) stay put."""
import ctypes
import os

import numpy as np
import pytest

from conftest import SmpSettings
from test_cache import get, point_cache
from test_engine import Engine, sine as esine, MODE
from test_sfsynth import write_font, OUT
from test_sfz import write_sfz, write_wav as sfz_wav, sine as zsine


def set_key_pan(lib, on):
    s = get(lib)
    s.key_pan = 1 if on else 0
    assert lib.smp_settings_set(ctypes.byref(s)) == 0


def lr(x, a=0.05, b=0.25, rate=OUT):
    seg = x[int(a * rate):int(b * rate)]
    return float(np.sqrt(np.mean(seg[:, 0] ** 2))), float(np.sqrt(np.mean(seg[:, 1] ** 2)))


@pytest.fixture
def keypan_off(lib):
    yield
    set_key_pan(lib, False)


def test_key_pan_curve(lib):
    lib.smp_key_pan.restype = ctypes.c_double
    lib.smp_key_pan.argtypes = [ctypes.c_int]
    assert lib.smp_key_pan(60) == 0
    assert lib.smp_key_pan(40) == pytest.approx(-0.3)
    assert lib.smp_key_pan(80) == pytest.approx(0.3)
    assert lib.smp_key_pan(21) == pytest.approx(-0.585)
    assert lib.smp_key_pan(0) == pytest.approx(-0.6)
    assert lib.smp_key_pan(100) == pytest.approx(0.6)
    assert lib.smp_key_pan(127) == pytest.approx(0.6)


def test_settings_key_pan(lib, settings_file, tmp_path, keypan_off):
    if os.path.exists(settings_file):
        os.remove(settings_file)
    assert get(lib).key_pan == 0                          # off by default
    set_key_pan(lib, True)
    assert get(lib).key_pan == 1
    assert "key_pan on" in open(settings_file).read().splitlines()
    set_key_pan(lib, False)
    assert "key_pan off" in open(settings_file).read().splitlines()
    for text, on in (("key_pan ON \n", 1), ("key_pan off\n", 0), ("key_pan maybe\n", 0)):   # by hand
        with open(settings_file, "w") as f:
            f.write("cache_dir %s\n%s" % (tmp_path, text))
        assert get(lib).key_pan == on, text
    point_cache(lib, tmp_path)


class Synth:
    def __init__(self, lib, tmp_path, path):
        self.lib, self.tmp, self.n = lib, tmp_path, 0
        err = ctypes.create_string_buffer(512)
        self.s = lib.smp_synth_new(float(OUT), 256)
        lib.smp_synth_set_param(self.s, 33, 0)            # no effects
        assert lib.smp_synth_load(self.s, str(path).encode(), err, 512) == 1, err.value

    def render(self, events, secs=0.3):
        import soundfile as sf
        self.n += 1
        out = self.tmp / ("k%d.wav" % self.n)
        assert self.lib.smp_synth_render_test(self.s, events.encode(), int(secs * OUT), 256, str(out).encode(), 0) == 0
        x, _ = sf.read(str(out), dtype="float32", always_2d=True)
        return x

    def free(self):
        self.lib.smp_synth_free(self.s)


def test_soundfont_melodic_panned_drums_not(lib, tmp_path, keypan_off):
    p = tmp_path / "gm.sf2"
    write_font(p)
    s = Synth(lib, tmp_path, p)
    try:
        set_key_pan(lib, False)
        l, r = lr(s.render("midi 144 36 100 0"))
        assert l == pytest.approx(r, rel=0.01)            # off: centred
        set_key_pan(lib, True)
        l, r = lr(s.render("midi 144 36 100 0"))          # channel 1's piano, low: to the left
        assert l > 1.5 * r, (l, r)
        l, r = lr(s.render("midi 144 90 100 0"))          # high: to the right
        assert r > 1.5 * l, (l, r)
        l, r = lr(s.render("midi 144 60 100 0"))          # middle C: centred
        assert l == pytest.approx(r, rel=0.01)
        l, r = lr(s.render("midi 153 36 100 0"))          # channel 10: drums, centred
        assert l == pytest.approx(r, rel=0.01)
        l, r = lr(s.render("midi 176 0 127 0\nmidi 192 0 0\nmidi 144 36 100 0"))   # a drum bank on channel 1
        assert l == pytest.approx(r, rel=0.01)
    finally:
        s.free()


def test_sfz_panned_unless_key_doesnt_track(lib, tmp_path, keypan_off):
    sfz_wav(tmp_path / "a.wav", zsine(48000, 440))
    pitched = write_sfz(tmp_path / "pitched.sfz", "<region> sample=a.wav pitch_keycenter=69\n")
    drum = write_sfz(tmp_path / "drum.sfz", "<region> sample=a.wav pitch_keycenter=69 pitch_keytrack=0\n")
    set_key_pan(lib, True)
    for path, panned in ((pitched, True), (drum, False)):
        s = Synth(lib, tmp_path, path)
        try:
            l, r = lr(s.render("midi 144 36 100 0"))
            if panned:
                assert l > 1.5 * r, (path, l, r)
            else:
                assert l == pytest.approx(r, rel=0.01), path
        finally:
            s.free()


def test_sampler_panned_unless_unpitched_or_sample_mode(lib, tmp_path, keypan_off):
    d = tmp_path / "tone"; d.mkdir()
    e = Engine(lib, d, esine(220, 1.0))                   # "tone A3.wav": a pitched sample
    try:
        set_key_pan(lib, True)
        l, r = lr(e.render("on 36 127 0", 0.3), rate=e.host_rate)
        assert l > 1.5 * r, (l, r)
        l, r = lr(e.render("on 90 127 0", 0.3), rate=e.host_rate)
        assert r > 1.5 * l, (l, r)
        set_key_pan(lib, False)
        l, r = lr(e.render("on 36 127 0", 0.3), rate=e.host_rate)
        assert l == pytest.approx(r, rel=0.01)
        set_key_pan(lib, True)
        e.set(MODE, 0)                                    # Sample mode ignores the key: not panned
        l, r = lr(e.render("on 36 127 0", 0.3), rate=e.host_rate)
        assert l == pytest.approx(r, rel=0.01)
    finally:
        e.free()
    d = tmp_path / "noise"; d.mkdir()
    rng = np.random.default_rng(1)
    e = Engine(lib, d, (0.3 * rng.standard_normal(44100)).astype(np.float32), name="hit.wav")
    try:
        assert e.lib.smp_engine_get_param(e.e, 0) == 60   # no pitch found: the default root
        set_key_pan(lib, True)
        l, r = lr(e.render("on 36 127 0", 0.3), rate=e.host_rate)
        assert l == pytest.approx(r, rel=0.01)
    finally:
        e.free()
