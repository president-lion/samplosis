"""The CLAP plugin, driven through tests\\host.exe (a stand-in host that loads samplosis.clap by clap_entry)."""
import ctypes
import os
import random
import subprocess

import numpy as np
import pytest
import soundfile as sf

from conftest import ROOT, write_wav
from test_cache import point_cache
from test_sfsynth import write_font as write_sf_font
from test_update import new_clap, release, server  # noqa: F401 (server: a fixture)

HOST = os.path.join(ROOT, "tests", "host.exe")
CLAP = os.path.join(ROOT, "samplosis.clap")
NP = 28         # the sampler's 31 less each sample's own 7 (Mode, the key, velocity and pitch ranges), and the
                # SoundFont player's 4
PER_SAMPLE = ("mode", "note_lo", "note_hi", "pitch_lo", "pitch_hi", "vel_lo", "vel_hi")   # not the instrument's
VOLUME = 3


def host(*args, timeout=120, env=None):
    r = subprocess.run([HOST, CLAP, *[str(a) for a in args]], capture_output=True, text=True, timeout=timeout,
                       env=dict(os.environ, **env) if env else None)
    return r.returncode, r.stdout, r.stderr


def lines(out):
    d = {}
    for ln in out.splitlines():
        if ": " in ln:
            k, v = ln.split(": ", 1)
            d.setdefault(k, v)
    return d


def saved_state(out):
    assert "--- state\n" in out, out
    return out.split("--- state\n", 1)[1]


@pytest.fixture
def P(lib, tmp_path):
    point_cache(lib, tmp_path / "cache")
    lib.smp_script_write.restype = ctypes.c_int
    lib.smp_script_write.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
    lib.smp_script_apply.restype = ctypes.c_int
    lib.smp_script_apply.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]

    class H:
        def sample(self, name="tone A3.wav", secs=0.8, rate=44100):
            f = tmp_path / name
            t = np.arange(int(secs * rate)) / rate
            write_wav(f, (0.4 * np.sin(2 * np.pi * 220 * t) + 0.1 * np.sin(2 * np.pi * 557 * t)).astype(np.float32), rate)
            return f

        def script(self, wav, extra=""):
            """A state text for wav, made by the library itself."""
            e = lib.smp_engine_new(48000.0, 256)
            r, err = self.apply(e, 'sample "%s"\nkeep_length off\nrelease 50 ms\n%s' % (wav, extra))
            assert r == 0, err
            n = lib.smp_script_write(e, None, 0)
            buf = ctypes.create_string_buffer(n + 1)
            lib.smp_script_write(e, buf, n + 1)
            lib.smp_engine_free(e)                      # closes its cache files
            # as the plugin writes it: each sample's own settings (these at their defaults) aren't instrument lines
            return "".join(ln for ln in buf.value.decode().splitlines(True) if ln.split(" ")[0] not in PER_SAMPLE)

        def apply(self, e, text):
            err = ctypes.create_string_buffer(512)
            return lib.smp_script_apply(e, text.encode(), err, 512), err.value.decode()

        def state_file(self, text, name="state.txt"):
            p = tmp_path / name
            p.write_bytes(text.encode())
            return p

        def reference(self, text, events, frames, rate=48000):
            """The same instrument and notes through smp_engine_render_test."""
            e = lib.smp_engine_new(float(rate), 256)
            r, err = self.apply(e, text)
            assert r == 0, err
            out = tmp_path / "ref.wav"
            lib.smp_engine_wait_renders.restype = ctypes.c_int
            lib.smp_engine_wait_renders.argtypes = [ctypes.c_void_p, ctypes.c_int]
            assert lib.smp_engine_wait_renders(e, 120000) == 0
            assert lib.smp_engine_render_test(e, events.encode(), frames, 256, str(out).encode()) == 0
            lib.smp_engine_free(e)
            y, _ = sf.read(str(out), dtype="float32")
            return y

        def play(self, text, events, frames, rate=None, all_outputs=False, env=None):
            st = self.state_file(text)
            ev = tmp_path / "events.txt"
            ev.write_text(events + "\nlength %d\n" % frames)
            out = tmp_path / "plug.wav"
            args = ["play", st, ev, out] + ([rate or 48000, "all"] if all_outputs else [rate] if rate else [])
            code, so, se = host(*args, env=env)
            assert code == 0, so + se
            y, r = sf.read(str(out), dtype="float32")
            assert y.shape == (frames, 32 if all_outputs else 2)
            return y, lines(so), r

        def sf_defaults(self):
            """The SoundFont player's lines with nothing loaded and nothing set, as a saved state ends."""
            s = lib.smp_synth_new(48000.0, 256)
            n = lib.smp_synth_script_write(s, None, 0)
            buf = ctypes.create_string_buffer(n + 1)
            lib.smp_synth_script_write(s, buf, n + 1)
            lib.smp_synth_free(s)
            return buf.value.decode()

        def font(self, name="gm.sf2"):
            f = tmp_path / name
            write_sf_font(f)
            return f

        def sf_reference(self, text, events, frames, all_outputs=0, rate=48000):
            """The same SoundFont state and MIDI through smp_synth_render_test (it waits for loads: exact)."""
            s = lib.smp_synth_new(float(rate), 256)
            err = ctypes.create_string_buffer(1024)
            assert lib.smp_synth_script_apply(s, text.encode(), err, 1024) == 0, err.value
            out = tmp_path / "sfref.wav"
            assert lib.smp_synth_render_test(s, events.encode(), frames, 256, str(out).encode(), all_outputs) == 0
            lib.smp_synth_free(s)
            y, _ = sf.read(str(out), dtype="float32", always_2d=True)
            return y

    return H()


def db(x):
    return 20 * np.log10(np.sqrt(np.mean(np.square(x, dtype=np.float64))) + 1e-12)


def test_descriptor(P):
    code, out, err = host("state", P.state_file("# Samplosis 0.1.0\n"))
    assert code == 0, out + err
    d = lines(out)
    assert d["name"] == "Samplosis"
    assert d["vendor"] == "audioskit"
    assert d["version"] == "0.3.3"
    assert d["id"] == "com.audioskit.samplosis"
    assert set(d["features"].split()) >= {"instrument", "sampler", "stereo"}
    assert d["params"] == str(NP)
    assert d["note ports"] == "1 in, clap midi, prefers midi"
    assert d["audio ports"] == "16 out, 2 channels"
    assert d["audio port names"] == ", ".join(["Output 1 (main)"] + ["Output %d" % i for i in range(2, 17)])
    assert d["latency"] == "0"


def test_param_info(P):
    code, out, err = host("state", P.state_file("# Samplosis 0.1.0\n"))
    assert code == 0, out + err
    params = [ln for ln in out.splitlines() if ln.startswith("param ")]
    assert len(params) == NP
    assert params[3].startswith("param 3 Volume -60 12 0 automatable") and "text 0.0 dB" in params[3]
    by_id = {int(x.split()[1]): x for x in params}
    assert "stepped" in by_id[18] and "text off" in by_id[18]              # loop: a choice
    assert "stepped" in by_id[24]                                          # reverse: on or off
    assert 11 not in by_id                                                 # mode: each sample's
    assert "stepped" not in params[3]
    assert "parse -6 dB = -6" in out


@pytest.mark.parametrize("rate", [48000, 44100])
def test_play_through_clap(P, rate):
    text = P.script(P.sample())
    frames = rate
    events = "on 60 100 0\noff 60 %d" % (rate // 2)
    ref = P.reference(text, events, frames, rate)
    y, d, r = P.play(text, events, frames, rate)
    assert r == rate
    assert db(ref) > -40
    assert db(y - ref) - db(ref) < -90, d
    # the same note as MIDI bytes
    y2, d, r = P.play(text, "midi 144 60 100 0\nmidi 128 60 0 %d" % (rate // 2), frames, rate)
    assert db(y2 - ref) - db(ref) < -90
    # MIDI note-on with velocity 0 is a note-off
    y3, d, r = P.play(text, "midi 144 60 100 0\nmidi 144 60 0 %d" % (rate // 2), frames, rate)
    assert db(y3 - ref) - db(ref) < -90


def test_pitch_bend_midi(P):
    text = P.script(P.sample())
    events = "on 57 100 0\nbend 0.5 4000\noff 57 30000"
    ref = P.reference(text, events, 48000)
    y, d, r = P.play(text, "on 57 100 0\nmidi 224 0 96 4000\noff 57 30000", 48000)   # 96 << 7 = 12288: +0.5
    assert db(y - ref) - db(ref) < -90


def test_state_roundtrip(lib, P):
    f = P.sample()
    rnd = random.Random(3)
    extra = []
    for i in (1, 2, 3, 4, 5, 8, 11, 18, 24, 26):
        info = lib.smp_param_info(i).contents
        v = ctypes.create_string_buffer(64)
        lib.smp_value_text(i, rnd.uniform(info.lo, info.hi), v, 64)
        extra.append("%s %s" % (info.name.decode(), v.value.decode()))
    text = P.script(f, "\n".join(extra))
    code, out, err = host("state", P.state_file(text))
    assert code == 0, out + err
    assert saved_state(out) == "plays sampler\n" + text + P.sf_defaults()
    assert lines(out)["status"].startswith("Ready")


def test_bad_state_refused(P):
    code, out, err = host("state", P.state_file("# Samplosis 0.1.0\nvolme -3\n"))
    assert code == 0, out + err
    d = lines(out)
    assert d["load"] == "refused"
    assert "line 2" in d["status"]
    for bad in ('sample "E:/nowhere/x.wav', 'sample "E:/nowhere/x.wav" key=12'):   # a broken sample line isn't "missing"
        code, out, err = host("state", P.state_file("# Samplosis 0.1.0\n%s\nvolume -3\n" % bad))
        d = lines(out)
        assert d["load"] == "refused", bad
        assert "line 2" in d["status"], bad


def test_param_events(P):
    text = P.script(P.sample(secs=0.8))
    frames = 12000
    ref = P.reference(text, "on 57 100 0", frames)
    y, d, r = P.play(text, "on 57 100 0\nparam 3 -12 1000", frames)    # frame 1000 is inside the block at 768
    assert np.max(np.abs(y[:1000] - ref[:1000])) == 0
    g = 10 ** (-12 / 20)
    assert db(y[1000:] - ref[1000:] * g) - db(ref[1000:] * g) < -90
    assert np.max(np.abs(y[999] - ref[999])) == 0 and abs(y[1000, 0]) < abs(ref[1000, 0]) * 0.3


def test_state_with_missing_file(P, tmp_path):
    f = P.sample("gone A3.wav")
    text = P.script(f)
    events = "on 57 100 0\noff 57 20000"
    ref = P.reference(text, events, 48000)
    f.unlink()
    # the file is gone but its copy is in the cache: it plays
    y, d, r = P.play(text, events, 48000)
    assert d["status"].startswith("Ready")
    assert db(y - ref) - db(ref) < -90
    # both gone: silent, the status says so, and saving keeps the path
    for p in (tmp_path / "cache").iterdir():
        if p.suffix == ".smpc":
            p.unlink()
    y, d, r = P.play(text, events, 48000)
    assert d["status"] == "Missing: %s" % f
    assert np.max(np.abs(y)) == 0
    code, out, err = host("state", P.state_file(text, "s2.txt"))
    assert code == 0, out + err
    assert lines(out)["status"] == "Missing: %s" % f
    assert saved_state(out) == "plays sampler\n" + text + P.sf_defaults()


def test_streamed_keep_length_start(P):
    # a sample longer than the cache head, keep length on (one key, so one copy), started half way in
    text = P.script(P.sample("long A3.wav", secs=3.0), "keep_length on\nnote_lo C4\nnote_hi C4\nstart 50")
    assert "keep_length on" in text
    events = "on 60 100 0\noff 60 60000"
    ref = P.reference(text, events, 72000)
    y, d, r = P.play(text, events, 72000)
    assert db(ref) > -40
    assert db(y - ref) - db(ref) < -90


def test_state_without_sample_clears_it(P, tmp_path):
    # an empty preset (no sample line) after one with a sample: silent, "No sample loaded"
    text = P.script(P.sample())
    empty = "# Samplosis 0.1.0\nvolume -3.0 dB\n"
    st2 = P.state_file(empty, "empty.txt")
    y, d, r = P.play(text, "on 57 100 0\nstate %s 0" % st2, 24000)
    assert d["status after"] == "No sample loaded"
    assert np.max(np.abs(y)) == 0


def test_reset_kills_hanging_voices(P):
    # a looping note held with no note-off; reset() between blocks ends it within 10 ms
    text = P.script(P.sample(), "loop forward")
    at = 19 * 256
    y, d, r = P.play(text, "on 57 100 0\nreset %d" % at, 24000)
    assert np.max(np.abs(y[at - 2000:at])) > 0.05
    assert np.max(np.abs(y[at + 480:])) == 0
    assert d["voices"] == "0"
    # obey note off off: the note ignores note-off, a reset still ends it
    text = P.script(P.sample(secs=3.0, name="long A3.wav"), "obey_note_off off")
    y, d, r = P.play(text, "on 57 100 0\noff 57 100\nreset %d" % at, 24000)
    assert np.max(np.abs(y[at - 2000:at])) > 0.05
    assert np.max(np.abs(y[at + 480:])) == 0


def test_reactivate_is_silent(P):
    text = P.script(P.sample(), "loop forward")
    at = 19 * 256
    y, d, r = P.play(text, "on 57 100 0\ncycle %d" % at, 24000)
    assert np.max(np.abs(y[at - 2000:at])) > 0.05
    assert np.max(np.abs(y[at:])) == 0
    assert d["voices"] == "0"


def test_note_at_block_end_clamped(P):
    # a note whose time is past the block (a sloppy host) still plays, on the block's last frame
    text = P.script(P.sample())
    y, d, r = P.play(text, "rawon 57 100 0 256", 4000)
    nz = np.nonzero(np.abs(y[:, 0]) > 0)[0]
    assert len(nz) and nz[0] >= 255 and nz[0] < 300


# ---- the SoundFont player ----
def first_sound(y, th=1e-6):
    idx = np.nonzero(np.max(np.abs(y), axis=1) > th)[0]
    return int(idx[0]) if len(idx) else None


def peak_hz(x, rate=48000):
    spec = np.abs(np.fft.rfft(x * np.hanning(len(x))))
    return np.argmax(spec) * rate / len(x)


def test_plugin_plays_soundfont(P):
    f = P.font()
    text = 'plays soundfont\nsoundfont "%s"\nsf_used 0:0 0:33 128:0\n' % f
    frames = 48000
    # program 33 (the bass) on channel 2, then a note there; the host's MIDI events carry 3 bytes, the reference 2
    ref = P.sf_reference(text, "midi 193 33 0\nmidi 145 57 100 0\nmidi 129 57 0 24000", frames)
    y, d, r = P.play(text, "midi 193 33 0 0\nmidi 145 57 100 0\nmidi 129 57 0 24000", frames)
    assert db(ref) > -40
    assert db(y - ref) - db(ref) < -90, d
    assert abs(peak_hz(y[4800:20000, 0]) - 110) < 3            # the bass an octave under the piano's 220 Hz
    assert d["status after"] == "Ready: gm.sf2, 6 presets"
    # a CLAP note goes to the player as MIDI on its channel (the host sends channel 0: MIDI channel 1)
    ref = P.sf_reference(text, "midi 144 57 100 0\nmidi 128 57 0 24000", frames)
    y, d, r = P.play(text, "on 57 100 0\noff 57 24000", frames)
    assert db(y - ref) - db(ref) < -90
    assert abs(peak_hz(y[4800:20000, 0]) - 220) < 3
    # at another rate, the player is made again with the same state
    ref = P.sf_reference(text, "midi 144 57 100 0\nmidi 128 57 0 22050", 44100, rate=44100)
    y, d, r = P.play(text, "on 57 100 0\noff 57 22050", 44100, rate=44100)
    assert r == 44100
    assert db(y - ref) - db(ref) < -90


def test_plugin_old_state_is_sampler(P):
    text = P.script(P.sample())                          # a stage 1 state: no plays line
    events = "on 57 100 0\noff 57 24000"
    ref = P.reference(text, events, 48000)
    y, d, r = P.play(text, events, 48000)
    assert db(ref) > -40
    assert db(y - ref) - db(ref) < -90
    assert d["status"] == "Ready: tone A3.wav"
    # with every output: the sampler writes output 1, the rest stay silent
    y, d, r = P.play(text, events, 48000, all_outputs=True)
    assert db(y[:, :2] - ref) - db(ref) < -90
    assert np.max(np.abs(y[:, 2:])) == 0
    code, out, err = host("state", P.state_file(text, "old.txt"))
    assert code == 0, out + err
    assert saved_state(out).startswith("plays sampler\n" + text)


def test_plugin_switch_fades(P, tmp_path):
    # switching players during playback: the old player's voices fade out (5 ms; its effect tails 10 ms) on
    # output 1 instead of stopping dead
    base = P.script(P.sample()) + 'soundfont "%s"\nsf_used 0:0\n' % P.font()
    sf_state = "plays soundfont\n" + base
    sampler_state = "plays sampler\n" + base
    P.state_file(sampler_state, "to_sampler.txt")
    P.state_file(sf_state, "to_sf.txt")
    at = 47 * 256
    for start, switch, note in ((sf_state, "to_sampler.txt", "midi 144 57 100 0"), (sampler_state, "to_sf.txt", "on 57 100 0")):
        y, d, r = P.play(start, "%s\nstate %s %d" % (note, tmp_path / switch, at), 24000)
        x = y[:, 0]
        assert np.max(np.abs(x[at - 256:at])) > 0.05, switch
        assert np.max(np.abs(x[at:at + 48])) > 0.02, switch               # still sounding, fading
        step = np.max(np.abs(np.diff(x[at - 8:at + 8])))
        assert step < 0.05, (switch, step)                                  # no click at the switch
        assert np.max(np.abs(y[at + 768:])) == 0, switch                  # gone after the fade


def test_plugin_note_off_any_channel(P):
    # a CLAP note-off with channel -1 (any) and a real key ends that key on every channel
    f = P.font()
    text = 'plays soundfont\nsoundfont "%s"\nsf_used 0:0 0:33 128:0\n' % f
    frames = 48000
    notes = "midi 145 57 100 0\nmidi 147 57 100 0\nmidi 144 60 100 0"     # channels 2 and 4 key 57, channel 1 key 60
    ref = P.sf_reference(text, "midi 193 33 0\n" + notes + "\nmidi 129 57 0 12000\nmidi 131 57 0 12000", frames)
    y, d, r = P.play(text, "midi 193 33 0 0\n" + notes + "\noff 57 12000 -1", frames)
    assert db(ref) > -40
    assert db(y - ref) - db(ref) < -90
    held = P.sf_reference(text, "midi 193 33 0\n" + notes, frames)   # without the note-off the two notes ring on
    assert db(held - ref) - db(ref) > -40


def test_plugin_outputs(P):
    f = P.font()
    text = 'plays soundfont\nsoundfont "%s"\nsf_used 0:0 0:33 128:0\nsf_output 2 3\n' % f
    frames = 24000
    ref = P.sf_reference(text, "midi 145 57 100 0", frames, all_outputs=1)
    y, d, r = P.play(text, "midi 145 57 100 0", frames, all_outputs=True)
    assert db(y[:, 4:6]) > -40
    assert db(y - ref) - db(ref) < -90
    others = [c for c in range(32) if c not in (4, 5)]
    assert np.max(np.abs(y[:, others])) == 0
    # a host that gives only the main output: channel 2 falls back to it
    y, d, r = P.play(text, "midi 145 57 100 0", frames)
    assert db(y) > -40


def test_plugin_offline_render_waits(P):
    f = P.font()
    text = 'plays soundfont\nsoundfont "%s"\n' % f        # nothing loaded ahead
    frames = 12000
    events = "midi 193 33 0 0\nmidi 145 57 100 0"
    ref = P.sf_reference(text, "midi 193 33 0\nmidi 145 57 100 0", frames)
    y, d, r = P.play(text, "render offline 0\n" + events, frames)
    assert first_sound(ref) is not None and first_sound(ref) < 64     # from frame 0 (the attack's first frames are tiny)
    assert first_sound(y) == first_sound(ref)
    assert db(y - ref) - db(ref) < -90
    # in real time the samples load while the audio runs on: the note starts late, at a later block
    y, d, r = P.play(text, events, frames)
    assert first_sound(y) is None or first_sound(y) >= 256


def test_plugin_offline_render_font_gone(P, tmp_path):
    # the font file goes away after the state loaded: an offline render with a program change still finishes
    # quickly, silent where the samples are missing, and the samples already loaded still play
    import time
    f = P.font()
    away = tmp_path / "away.sf2"
    text = 'plays soundfont\nsoundfont "%s"\n' % f            # the channels' power-on presets: piano and kit
    frames = 3 * 48000
    events = ("render offline 0\nrename %s %s 0\nmidi 193 33 0 0\nmidi 145 57 100 0\nmidi 144 57 100 48000\n"
              "midi 194 33 0 96000\nmidi 146 57 100 96000" % (f, away))
    try:
        t0 = time.time()
        y, d, r = P.play(text, events, frames)
        took = time.time() - t0
    finally:
        if away.exists():
            away.rename(f)
    assert took < 5, took
    assert d["status after"] == "Loading samples: 2 of 3", d     # the bass: still trying (its sample of the 3 in use)
    assert np.max(np.abs(y[:48000])) == 0                     # the bass on channel 2: its sample can't load
    assert db(y[48000:96000]) > -40                           # the piano on channel 1 was loaded before
    assert abs(peak_hz(y[52800:72000, 0]) - 220) < 3


def test_plugin_font_missing(P, tmp_path):
    f = P.font("gone.sf2")
    text = ('plays soundfont\nsoundfont "%s"\nsf_channel_preset 3 0 25\nsf_output 2 3\nsf_used 0:0 0:33\n'
            'sf_volume -3\n' % f)
    code, out, err = host("state", P.state_file(text))
    assert code == 0, out + err
    st = lines(out)["status"]
    assert st == "Ready: gone.sf2, 6 presets" or st.startswith("Loading samples")
    saved = saved_state(out)
    assert saved.startswith('plays soundfont\n# Samplosis 0.1.0\n')
    assert ('soundfont "%s"\n' % f) in saved and "\nsf_used 0:0 0:33" in saved and "sf_volume -3.0 dB\n" in saved
    f.unlink()
    code, out, err = host("state", P.state_file(saved, "s2.txt"))
    assert code == 0, out + err
    d = lines(out)
    assert d["load"] == "ok"
    assert d["status"] == "Missing: %s" % f
    assert saved_state(out) == saved
    y, d, r = P.play(saved, "midi 144 57 100 0", 4800)
    assert np.max(np.abs(y)) == 0


def test_plugin_reset_keeps_used_presets(P):
    # REAPER resets on stop, seek and loop. A reset just before the song must not let go of the state's sf_used
    # presets: a program change and a note right after it still sound on time, in real time
    f = P.font()
    text = 'plays soundfont\nsoundfont "%s"\nsf_used 0:0 0:33 128:0\n' % f
    for at in (0, 256):
        ref = P.sf_reference(text, "midi 193 33 %d\nmidi 145 57 100 %d" % (at, at), 24000)
        # samples nothing holds are freed after 20 ms here, and 300 ms pass after the reset
        y, d, r = P.play(text, "reset 0\nsleep 300 0\nmidi 193 33 0 %d\nmidi 145 57 100 %d" % (at, at), 24000,
                         env={"SAMPLOSIS_TEST_GRACE_MS": "20"})
        assert db(ref) > -40
        assert db(y - ref) - db(ref) < -90, at


def test_plugin_reactivate_is_silent_soundfont(P):
    # a held note with reverb and chorus on: deactivate and activate again, and nothing sounds after, tails included
    f = P.font()
    text = 'plays soundfont\nsoundfont "%s"\nsf_used 0:0 0:16 128:0\n' % f
    at = 19 * 256
    y, d, r = P.play(text, "midi 192 16 0 0\nmidi 144 69 100 0\ncycle %d" % at, 24000)   # the looping organ
    assert np.max(np.abs(y[at - 2000:at])) > 0.01
    assert np.max(np.abs(y[at:])) == 0
    assert d["voices"] == "0"


def test_plugin_loading_status(P):
    # with the loader paused, the status counts the presets still loading
    f = P.font()
    # one mode on channel 1: only the bass is in use; all mode: the channels' piano and kit, and the bass
    for extra, want in (("sf_mode one\nsf_preset 0 33\nsf_channel 1\nsf_used 0:33", "Loading samples for 1 preset"),
                        ("sf_used 0:33", "Loading samples for 3 presets")):
        st = P.state_file('plays soundfont\nsoundfont "%s"\n%s\n' % (f, extra), "load.txt")
        code, out, err = host("state", st, env={"SAMPLOSIS_TEST_PAUSE_LOADER": "1"})
        assert code == 0, out + err
        assert lines(out)["status"] == want


SF_PARAMS = ["param 31 SoundFont volume -60 12 0 automatable text 0.0 dB",
             "param 32 SoundFont voices 16 1024 256 automatable stepped text 256",
             "param 33 Reverb and chorus 0 1 1 automatable stepped text on",
             "param 34 SoundFont transpose -24 24 0 automatable stepped text +0 st"]


def test_plugin_params(P):
    code, out, err = host("state", P.state_file("# Samplosis 0.1.0\n"))
    assert code == 0, out + err
    params = [ln for ln in out.splitlines() if ln.startswith("param ")]
    assert params[-4:] == SF_PARAMS, params[-4:]
    assert not [x for x in params if x.split()[1] in ("11", "12", "13", "14", "15", "16", "23")]   # each sample's
    f = P.font()
    text = 'plays soundfont\nsoundfont "%s"\nsf_used 0:0 0:33 128:0\n' % f
    events = "midi 144 57 100 0"
    y0, d, r = P.play(text, events, 24000)
    y1, d, r = P.play(text, events + "\nparam 31 -6 0", 24000)
    assert abs((db(y1[256:]) - db(y0[256:])) - -6) < 0.1
    # transpose +12 through the host: an octave up
    y2, d, r = P.play(text, events + "\nparam 34 12 0", 24000)
    assert abs(peak_hz(y2[4800:20000, 0]) - 440) < 5


# ---- the window, driven by messages through host.exe's gui command ----
MAIN_ORDER = [
    ("Tab", "Player"), ("Edit", "Sample"), ("ComboBox", "File"),
    ("ListBox", "Samples"), ("Button", "Add samples"), ("Button", "Remove sample"), ("Button", "Explode to tracks"),
    ("Slider", "Start key"),
    ("Slider", "End key"), ("Edit", "Velocity"),
    ("ComboBox", "Keep length"), ("ComboBox", "Mode"),
    ("Slider", "Root note"), ("Slider", "Transpose"), ("Slider", "Fine tune"), ("Slider", "Volume"), ("Slider", "Pan"),
    ("Slider", "Attack"), ("Slider", "Decay"), ("Slider", "Sustain"), ("Slider", "Release"),
    ("Slider", "Velocity sensitivity"), ("Slider", "Minimum volume"), ("Slider", "Pitch at start key"),
    ("ComboBox", "Obey note off"), ("ComboBox", "Loop"), ("Slider", "Loop start"),
    ("Slider", "Start"), ("Slider", "End"), ("Slider", "Bend range"), ("Slider", "Pitch at end key"),
    ("ComboBox", "Reverse"), ("Slider", "Voices"), ("Slider", "Probability"), ("Slider", "Speed"), ("Slider", "Glide"),
    ("ComboBox", "Glide mode"), ("Edit", "Status"), ("Button", "Settings"),
]


def gui(P, tmp_path, text, actions, env=None):
    """Opens the window on a state and runs actions; returns the printed lines."""
    st = P.state_file(text, "gui_state.txt")
    sc = tmp_path / "gui_script.txt"
    sc.write_text("\n".join(actions) + "\n", encoding="utf-8")
    code, out, err = host("gui", st, sc, timeout=120, env=env)
    assert code == 0, out + err
    return out


def got(out, tag):
    """Each `tag: class | name | value` line, split."""
    return [ln[len(tag) + 2:].split(" | ") for ln in out.splitlines() if ln.startswith(tag + ": ")]


def test_gui_tab_order(P, tmp_path):
    text = P.script(P.sample())
    out = gui(P, tmp_path, text, ["say"] + ["key tab"] * len(MAIN_ORDER) +
              ["focus Player", "key tab shift", "focus Volume", "window", "say"])
    f = got(out, "focus")
    assert [x[:2] for x in f[:len(MAIN_ORDER)]] == [list(x) for x in MAIN_ORDER], out   # opens on the first control
    assert f[len(MAIN_ORDER)][:2] == ["Button", "after"], out
    assert f[len(MAIN_ORDER) + 1][:2] == ["Button", "before"], out
    assert f[-1][:2] == ["Slider", "Volume"], out        # the window focused: on to the last control used


def test_gui_values_in_words(P, tmp_path):
    text = P.script(P.sample("tone C3.wav"))
    out = gui(P, tmp_path, text, ["dump"])
    d = {x[1]: x[2] for x in got(out, "control")}
    assert d["Root note"] == "C3"
    assert d["Volume"] == "0.0 dB"
    assert d["Pan"] == "center"
    assert d["Attack"] == "0 ms"
    assert d["Glide"] == "off" and d["Glide mode"] == "Always"
    assert d["Keep length"] == "Off" and d["Mode"] == "Note"      # P.script turns keep length off
    assert d["Sample"] == "tone C3.wav, 0.80 s, root C3 from the file name"
    assert d["Status"] == "Ready: tone C3.wav"


def test_gui_up_down_limits(P, tmp_path):
    text = P.script(P.sample(), "volume 10\nvoices 1")
    out = gui(P, tmp_path, text, ["focus Volume"] + ["key up"] * 13 + ["param 3", "focus Voices", "key down",
              "key up shift", "focus Attack", "key up", "key up shift", "key up ctrl", "key down shift",
              "key down shift"])
    v = [x[2] for x in got(out, "focus")]
    assert v[:3] == ["11.0 dB", "12.0 dB", "12.0 dB"]
    assert v[12] == "12.0 dB"
    assert "param 3: 12" in out
    assert v[13:] == ["1", "11", "10 ms", "110 ms", "111 ms", "11 ms", "0 ms"]


def test_gui_typed_value(P, tmp_path):
    # Enter on a slider: an edit box in its place, holding the value; Enter reads it and goes back to the slider
    text = P.script(P.sample())
    out = gui(P, tmp_path, text, ["focus Volume", "key enter", "type -6", "key enter", "param 3", "flush", "counts",
                                  "key enter", "type loud", "key enter", "param 3", "counts",
                                  "key enter", "type -3", "key escape", "param 3",
                                  "char 2", "key enter", "param 3",
                                  "key enter", "type -3", "key tab", "param 3", "key tab shift"])
    f = got(out, "focus")
    assert f[0] == ["Edit", "Volume", "0.0 dB"]                           # the box, named like its slider
    assert f[1] == ["Slider", "Volume", "-6.0 dB"]
    assert "param 3: -6" in out
    assert "out: gesture_begin 3" in out and "out: value 3 -6" in out and "out: gesture_end 3" in out
    c = got(out, "counts")
    assert c[0][0] == "beeps 0" and c[0][1] != "request_flush 0"
    assert f[3] == ["Slider", "Volume", "-6.0 dB"] and c[1][0] == "beeps 1"    # "loud" beeps; the value stays
    assert f[5] == ["Slider", "Volume", "-6.0 dB"] and out.count("param 3: -6") == 3   # Escape: as it was
    assert f[6] == ["Edit", "Volume", "2"] and f[7] == ["Slider", "Volume", "2.0 dB"]  # typing starts the box
    assert "param 3: 2" in out
    assert f[9][:2] == ["Slider", "Pan"] and "param 3: -3" in out        # Tab out of the box applies it too
    assert f[10] == ["Slider", "Volume", "-3.0 dB"]                       # and the slider is back in its place


def test_gui_slider_keys(P, tmp_path):
    text = P.script(P.sample(), "attack 100 ms")
    out = gui(P, tmp_path, text, ["focus Attack", "key right", "key left", "key left", "key pageup", "key pagedown",
                                  "key end", "key up", "key home", "key down",
                                  "focus Glide", "key up", "key up shift", "key enter", "type 1.5 s", "key enter",
                                  "key home", "param 29"])
    v = [x[2] for x in got(out, "focus")]
    assert v[:9] == ["110 ms", "100 ms", "90 ms", "190 ms", "90 ms", "10.00 s", "10.00 s", "0 ms", "0 ms"]
    assert v[9:] == ["10 ms", "110 ms", "110 ms", "1.50 s", "off"]
    assert "param 29: 0" in out


def test_gui_file_combo(P, tmp_path):
    # the File combo box: the folder's audio files by name, the loaded one selected; choosing one loads it at once
    d = tmp_path / "files"
    d.mkdir()
    for n in ("a.wav", "B.wav", "c.wav"):
        P.sample(n)
        os.replace(tmp_path / n, d / n)
    (d / "notes.txt").write_text("not audio")
    (d / "bad.wav").write_bytes(b"not a wav at all")
    text = P.script(d / "B.wav")
    out = gui(P, tmp_path, text, ["read File", "list File", "focus File", "key down", "read Sample", "read Status",
                                  "counts", "key end", "read Sample", "key down", "key home", "read Sample",
                                  "key up", "state", "counts",
                                  # with its list open: the failed choice, then the list closes
                                  "key down", "dropdown open", "key down", "dropdown close", "say", "read Sample",
                                  "counts"])
    r = [x[1] for x in got(out, "read")]
    f = got(out, "focus")
    assert r[0] == "B.wav"
    assert got(out, "list")[0] == ["File", "a.wav", "B.wav", "bad.wav", "c.wav"]    # notes.txt isn't listed
    # bad.wav won't load: a beep, the reason in Status, and the combo box back on the loaded file
    assert f[0] == ["ComboBox", "File", "B.wav"] and r[1].startswith("B.wav, 0.80 s, root ")
    assert r[2].startswith("Can't load bad.wav: ") and got(out, "counts")[0][0] == "beeps 1"
    assert f[1] == ["ComboBox", "File", "c.wav"] and r[3].startswith("c.wav, ")
    assert f[2] == ["ComboBox", "File", "c.wav"]                     # Down at the last stays
    assert f[3] == ["ComboBox", "File", "a.wav"] and r[4].startswith("a.wav, ")
    assert f[4] == ["ComboBox", "File", "a.wav"]                     # Up at the first stays
    assert ('sample "%s"' % (d / "a.wav")) in out
    c = got(out, "counts")[1]
    assert c[0] == "beeps 1" and c[2] != "mark_dirty 0"
    # the list open: bad.wav chosen there fails; when the list closes the combo box is back on the loaded B.wav
    assert f[5] == ["ComboBox", "File", "B.wav"] and f[6] == ["ComboBox", "File", "bad.wav"]
    assert f[7] == ["ComboBox", "File", "B.wav"], out
    assert r[5].startswith("B.wav, ") and got(out, "counts")[2][0] == "beeps 2"


def test_gui_settings_page(P, tmp_path, settings_file):
    raw = tmp_path / "take.raw"                     # a raw sample: changing a raw setting says it applies next time
    raw.write_bytes((np.sin(np.arange(44100) / 20) * 8000).astype("<i2").repeat(2).tobytes())
    text = P.script(raw)
    with open(settings_file) as fh:
        before = fh.read()
    try:
        fake = tmp_path / "tools" / "ffmpeg.exe"
        fake.parent.mkdir()
        fake.write_bytes(b"MZ")
        out = gui(P, tmp_path, text, ["focus Settings", "key enter", "key down", "key down", "key tab", "key down",
                                      "key tab", "key up", "key down", "key tab", "key space",
                                      "key tab", "key tab", "key tab", "key enter", "type 5", "key enter",
                                      "key up", "key down",
                                      # the raw settings and FFmpeg, after Cache size limit
                                      "key tab", "key down", "key home", "key end", "key down", "key tab", "key up",
                                      "key tab", "key tab", "key down", "key tab", "key tab",
                                      "key tab", "key tab", "key tab", "key tab", "key tab",
                                      "key tab shift", "key tab shift", "key tab shift", "key tab shift",
                                      "key tab shift", "focus Back", "key tab",
                                      "focus Browse for FFmpeg", "dialog pick %s" % fake, "key enter", "read FFmpeg",
                                      "focus Back", "key enter", "read Status", "focus Back", "say",
                                      # the Settings page twice more: FFmpeg isn't searched for again
                                      "ffsearches", "focus Settings", "key enter", "focus Back", "key enter",
                                      "focus Settings", "key enter", "ffsearches"])
        f = got(out, "focus")
        assert f[0] == ["ComboBox", "Stretcher", "Signalsmith Stretch, fast"]
        assert f[1] == f[2] == ["ComboBox", "Stretcher", "Rubber Band, slower"]   # Down stops at the last
        assert f[3] == ["ComboBox", "Keep the tone", "Off"] and f[4] == ["ComboBox", "Keep the tone", "On"]
        assert f[5] == ["ComboBox", "Declick", "On"] and f[6][2] == "Off" and f[7][2] == "On"
        kp = f[8:10]                                       # Pan notes by key: Tab to it, Space checks it
        del f[8:10]
        assert [x[:2] for x in kp] == [["Button", "Pan notes by key, as if in front of the instrument"]] * 2, kp
        assert f[8][:3] == ["Edit", "Cache folder", str(tmp_path / "cache")]
        assert f[9][:2] == ["Button", "Browse folder"]
        assert f[10] == ["Slider", "Cache size limit", "10 GB"]
        assert f[11] == ["Edit", "Cache size limit", "10 GB"]
        assert f[12][2] == "5 GB" and f[13][2] == "6 GB" and f[14][2] == "5 GB"
        assert f[15] == ["ComboBox", "Raw sample rate", "44100 Hz"] and f[16][2] == "48000 Hz"
        assert f[17][2] == "8000 Hz" and f[18][2] == f[19][2] == "192000 Hz"   # Home, End; Down stops at the last
        assert f[20] == ["ComboBox", "Raw channels", "Stereo"] and f[21][2] == "Mono"
        assert f[22] == ["ComboBox", "Raw sample format", "16-bit integer"]
        assert f[23] == ["ComboBox", "Raw byte order", "Little endian"] and f[24][2] == "Big endian"
        assert f[25][:2] == ["Edit", "FFmpeg"]                               # the path found, or Not found
        assert f[25][2] == "Not found" or f[25][2].lower().endswith("ffmpeg.exe"), f[25]
        assert f[26][:2] == ["Button", "Browse for FFmpeg"]
        assert f[27][:2] == ["Edit", "Cache in use"] and f[27][2].endswith(" of 5 GB")
        assert [x[:2] for x in f[28:30]] == [["Button", "Clear cache"], ["Button", "Update Samplosis"]]
        assert f[30] == ["Edit", "Update", "This is Samplosis 0.3.3"]        # until it is pressed
        assert f[31][:2] == ["Button", "Back"]
        assert [x[:2] for x in f[32:37]] == [["Edit", "Update"], ["Button", "Update Samplosis"],
                                             ["Button", "Clear cache"], ["Edit", "Cache in use"],
                                             ["Button", "Browse for FFmpeg"]]          # Shift+Tab back up
        assert f[37][:2] == ["Button", "after"]                              # past the end: out of the plugin
        assert f[38][:2] == ["Button", "Browse for FFmpeg"]                  # the dialog returns to its button
        assert got(out, "read")[0] == ["FFmpeg", str(fake)]
        assert got(out, "read")[1] == ["Status", "Raw settings apply the next time a raw file loads"]
        assert f[39][:2] == ["Button", "Settings"]           # Back: on the Settings button again
        assert f[40][:2] == ["Button", "Settings"]           # Back is gone with its page: nothing to focus by that name
        n = [int(x[0]) for x in got(out, "ffsearches")]
        assert len(n) == 2 and n[0] >= 1 and n[1] == n[0], n               # searched on the first visit and after Browse only
        with open(settings_file) as fh:
            saved = fh.read()
        assert "raw_rate 192000\n" in saved and "raw_channels 1\n" in saved and "raw_endian big\n" in saved
        assert ("ffmpeg_path %s\n" % fake) in saved
        assert "cache_limit_gb 5\n" in saved and "stretcher rubberband\n" in saved and "keep_tone on\n" in saved and "declick on\n" in saved and "key_pan on\n" in saved
    finally:
        with open(settings_file, "w") as fh:
            fh.write(before)


def test_gui_keep_length_combo(P, tmp_path):
    text = P.script(P.sample(), "keep_length on")
    out = gui(P, tmp_path, text, ["focus Keep length", "say", "key up", "param 25", "flush",
                                  "focus Mode", "say", "key down", "key down", "state sample"])
    f = got(out, "focus")
    assert f[0] == ["ComboBox", "Keep length", "On"] and f[1] == ["ComboBox", "Keep length", "Off"]
    assert "param 25: 0" in out
    assert "out: value 25 0" in out
    assert [x[2] for x in f[2:]] == ["Note", "Free", "Free"]
    assert got(out, "state")[0][0].endswith(" mode=free")       # the sample's mode, not a host parameter
    assert "param 11:" not in out


def test_gui_closed_during_dialog(P, tmp_path, settings_file):
    # A file or folder dialog runs its own message loop: REAPER can close the window, or free the whole plugin,
    # before it returns. Nothing may load or touch freed memory then. (Dialogs stubbed: no real dialog opens.)
    d = tmp_path / "files"
    d.mkdir()
    for n in ("b.wav", "c.wav"):
        P.sample(n)
        os.replace(tmp_path / n, d / n)
    text = P.script(d / "b.wav")
    c = d / "c.wav"
    out = gui(P, tmp_path, text, ["focus Settings", "key enter", "dialog closegui %s" % c, "focus Browse for FFmpeg",
                                  "key enter", "pump 600", "state", "alive"])
    assert ('state: sample "%s"' % (d / "b.wav")) in out
    assert "alive: plugin\n" in out and "closed" in out
    out = gui(P, tmp_path, text, ["focus Settings", "key enter", "dialog destroy %s" % c, "focus Browse for FFmpeg",
                                  "key enter", "pump 600", "alive"])
    assert "alive: plugin destroyed" in out and "closed" in out
    # the Settings page's Browse folder
    new = tmp_path / "cache2"
    out = gui(P, tmp_path, text, ["focus Settings", "key enter", "dialog closegui %s" % new, "focus Browse folder",
                                  "key enter", "pump 600", "alive"])
    assert "alive: plugin\n" in out and "closed" in out
    with open(settings_file) as fh:
        assert str(new) not in fh.read()
    out = gui(P, tmp_path, text, ["focus Settings", "key enter", "dialog pick %s" % new, "focus Browse folder",
                                  "key enter", "say"])
    assert got(out, "focus")[-1][:2] == ["Button", "Browse folder"]
    with open(settings_file) as fh:
        assert ("cache_dir %s\n" % new) in fh.read()


# ---- the window's SoundFont tab ----
SF_ORDER = ([("Tab", "Player"), ("Edit", "SoundFont"), ("Button", "Browse"), ("ComboBox", "File"),
             ("ComboBox", "Mode")] +
            [x for n in range(1, 17) for x in (("ComboBox", "Channel %d" % n), ("ComboBox", "Channel %d output" % n))] +
            [("Slider", "SoundFont volume"), ("Slider", "SoundFont voices"), ("Slider", "SoundFont transpose"),
             ("ComboBox", "Reverb and chorus"), ("Edit", "Status"), ("Button", "Settings")])


def test_gui_soundfont_tab(P, tmp_path):
    f = P.font()
    text = "plays sampler\n" + P.script(P.sample()) + 'soundfont "%s"\n' % f
    out = gui(P, tmp_path, text, ["say", "key right", "state plays"] + ["key tab"] * (len(SF_ORDER) - 1) +
              ["key tab", "dump",
               "focus Mode", "key down", "state sf_mode", "dump",
               "focus Preset", "key down", "state sf_preset", "key up", "key up",
               "focus Channel", "key down", "state sf_channel", "key tab",
               "key up", "param 31",
               "key tab ctrl", "state plays", "focus Volume", "key tab ctrl shift", "key left", "key left",
               "key right", "focus Mode", "key up", "say",
               "focus Settings", "key enter", "key tab ctrl", "focus Back", "key enter", "key tab shift",
               "key tab shift"])
    f = got(out, "focus")
    st = [x[0] for x in got(out, "state")]
    assert f[0] == ["Tab", "Player", "Sampler"], out                 # opens on the tab that plays
    assert f[1] == ["Tab", "Player", "SoundFont"], out               # Right: the SoundFont tab, and it plays
    assert st[0] == "plays soundfont"
    n = len(SF_ORDER)
    assert [x[:2] for x in f[1:1 + n]] == [list(x) for x in SF_ORDER], out
    assert f[1 + n][:2] == ["Button", "after"]
    d = {x[1]: x[2] for x in got(out, "control")[:n]}
    assert d["SoundFont"] == "gm.sf2, 6 presets"
    assert d["Mode"] == "All channels" and d["Channel 1 output"] == "Output 1"
    assert d["Reverb and chorus"] == "On" and d["SoundFont volume"] == "0.0 dB"
    assert "Preset" not in d and "Channel" not in d
    k = n + 2
    assert f[k] == ["ComboBox", "Mode", "One preset"] and st[1] == "sf_mode one"
    d2 = [x[:2] for x in got(out, "control")[n:]]
    assert ["ComboBox", "Preset"] in d2 and ["ComboBox", "Channel"] in d2
    assert not [x for x in d2 if x[1].startswith("Channel ")], d2   # the 32 channel combos are hidden
    assert f[k + 1] == ["ComboBox", "Preset", "Stereo, bank 0 program 2"] and st[2] == "sf_preset 0 1"
    assert f[k + 2] == ["ComboBox", "Preset", "Piano, bank 0 program 1"]
    assert f[k + 3] == ["ComboBox", "Preset", "Piano, bank 0 program 1"]    # Up stops at the first
    assert f[k + 4] == ["ComboBox", "Channel", "Channel 1"] and st[3] == "sf_channel 1"
    assert f[k + 5][:2] == ["Slider", "SoundFont volume"]                   # Tab skips the hidden channel combos
    assert f[k + 6] == ["Slider", "SoundFont volume", "1.0 dB"] and "param 31: 1" in out
    assert f[k + 7] == ["Tab", "Player", "Sampler"] and st[4] == "plays sampler"     # Ctrl+Tab from any control
    assert f[k + 8] == ["Tab", "Player", "SoundFont"]                        # Ctrl+Shift+Tab from the sampler page
    assert f[k + 9] == f[k + 10] == ["Tab", "Player", "Sampler"]             # Left stops at the first tab
    assert f[k + 11] == ["Tab", "Player", "SoundFont"]
    assert f[k + 12] == ["ComboBox", "Mode", "All channels"] and f[k + 13] == f[k + 12]
    # Settings from the SoundFont page (Ctrl+Tab does nothing there), and Back to the SoundFont page's Settings
    assert f[k + 14][:2] == ["ComboBox", "Stretcher"] and f[k + 15] == f[k + 14]
    assert f[k + 16][:2] == ["Button", "Settings"] and f[k + 17][:2] == ["Edit", "Status"]
    assert f[k + 18] == ["ComboBox", "Reverb and chorus", "On"]


def test_gui_soundfont_browse_and_drop(P, tmp_path):
    d = tmp_path / "fonts"
    d.mkdir()
    for n in ("a.sf2", "B.sf2", "c.sf3"):
        write_sf_font(d / n)
    (d / "notes.txt").write_text("not a font")
    wav = P.sample("drop A3.wav")
    # a folder of every instrument kind: a real .sfz (one sample missing, one setting it can't play) and .dls; the
    # other kinds only need their names for the File combo box
    from test_dls import make_dls
    k = tmp_path / "kinds"
    k.mkdir()
    P.sample("s.wav")
    os.replace(tmp_path / "s.wav", k / "s.wav")
    (k / "kit.sfz").write_text("<region> sample=s.wav key=60 foo_bar=100\n<region> sample=gone.wav key=62\n")
    make_dls(k / "bank.dls")
    for n in ("g.gig", "h.dspreset", "hh.dslibrary", "i.sf4", "j.sf2pack", "k.exs", "l.sbk", "m.sf2", "n.sf3", "p.nki", "notes.txt", "o.wav"):
        (k / n).write_bytes(b"x")
    text = P.script(P.sample())
    out = gui(P, tmp_path, text, ["key right", "read SoundFont", "read File", "dialog pick %s" % (d / "a.sf2"),
                                  "focus Browse", "key enter", "read SoundFont", "list File", "focus File", "key down",
                                  "read SoundFont", "key down", "read SoundFont", "key down", "key up",
                                  "read SoundFont", "state soundfont",
                                  "drop %s" % wav, "say", "read Sample", "state plays",
                                  "drop %s" % (d / "B.sf2"), "say", "read SoundFont", "state plays", "counts",
                                  # each page's Browse loads its own kind, whatever the file
                                  "dialog pick %s" % wav, "focus Browse", "key enter", "read SoundFont",
                                  "read Status", "state sample", "counts",
                                  "key tab ctrl",
                                  # a dropped .sfz and .dls go to the SoundFont tab; File lists every instrument kind
                                  "drop %s" % (k / "kit.sfz"), "say", "read SoundFont", "list File",
                                  "read Status", "drop %s" % wav, "say", "drop %s" % (k / "bank.dls"), "say",
                                  "read SoundFont", "counts"])
    r = [x[1] for x in got(out, "read")]
    f = got(out, "focus")
    st = [x[0] for x in got(out, "state")]
    c = [x[0] for x in got(out, "counts")]
    assert r[0] == "No SoundFont loaded" and r[1] == "No file loaded"
    assert f[1][:2] == ["Button", "Browse"] and r[2] == "a.sf2, 6 presets"
    assert got(out, "list")[0] == ["File", "a.sf2", "B.sf2", "c.sf3"]          # notes.txt isn't listed
    assert f[2] == ["ComboBox", "File", "B.sf2"] and r[3] == "B.sf2, 6 presets"
    assert f[3] == ["ComboBox", "File", "c.sf3"] and r[4] == "c.sf3, 6 presets"
    assert f[4] == ["ComboBox", "File", "c.sf3"]                     # Down at the last stays
    assert f[5] == ["ComboBox", "File", "B.sf2"] and r[5] == "B.sf2, 6 presets"
    assert st[0] == 'soundfont "%s"' % (d / "B.sf2")
    assert f[6] == ["Tab", "Player", "Sampler"]                      # a dropped sample: the Sampler tab
    assert r[6].startswith("drop A3.wav, ") and st[1] == "plays sampler"
    assert f[7] == ["Tab", "Player", "SoundFont"]                    # a dropped font: the SoundFont tab
    assert r[7] == "B.sf2, 6 presets" and st[2] == "plays soundfont"
    assert c[0] == "beeps 0"
    # a wav through the SoundFont page's Browse: the SoundFont player's error; the sample stays
    assert r[8] == "B.sf2, 6 presets" and r[9].startswith("Can't load drop A3.wav: ") and c[1] == "beeps 1"
    assert st[3].startswith('sample "%s"' % wav)
    assert f[-3] == ["Tab", "Player", "SoundFont"], out              # a dropped .sfz: the SoundFont tab
    assert r[10] == "kit.sfz, SFZ, 1 preset", out
    assert got(out, "list")[1] == ["File", "bank.dls", "g.gig", "h.dspreset", "hh.dslibrary", "i.sf4", "j.sf2pack", "k.exs",
                                   "kit.sfz", "l.sbk", "m.sf2", "n.sf3", "p.nki"], out    # every kind; notes.txt and o.wav aren't
    assert r[11].startswith("Ready: kit.sfz, SFZ, 1 preset. ") or r[11].startswith("Loading samples")
    assert r[11].endswith(". Missing 1 sample (first: gone.wav). "
                          "Ignored 1 SFZ setting it doesn't support (first: foo_bar)"), out
    assert f[-2] == ["Tab", "Player", "Sampler"]
    assert f[-1] == ["Tab", "Player", "SoundFont"], out              # a dropped .dls: the SoundFont tab
    assert r[12] == "bank.dls, DLS, 5 presets", out
    assert c[2] == "beeps 1", out


def test_gui_sfz_loads_in_background(P, tmp_path):
    # A dropped .sfz loads on the window's worker (it probes every sample file's header): the drop returns at once
    # with "Loading big.sfz", and the instrument is swapped in on the main thread and plays
    import struct
    d = tmp_path / "big"
    d.mkdir()
    lines = []
    for i in range(2000):
        data = struct.pack("<4h", 0, 1000, 0, -1000)
        fmt = struct.pack("<HHIIHH", 1, 1, 44100, 88200, 2, 16)
        body = b"WAVE" + b"fmt " + struct.pack("<I", 16) + fmt + b"data" + struct.pack("<I", len(data)) + data
        (d / ("s%04d.wav" % i)).write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)
        lines.append("<region> sample=big/s%04d.wav key=%d lovel=%d hivel=%d" % (i, 20 + i % 80, i // 80, i // 80))
    sfz = tmp_path / "big.sfz"
    sfz.write_text("\n".join(lines) + "\n")
    text = P.script(P.sample())
    out = gui(P, tmp_path, text, ["async on", "clock", "drop %s" % sfz, "clock", "read Status", "wait", "say",
                                  "read SoundFont", "read Status", "state plays", "state soundfont", "counts"])
    r = [x[1] for x in got(out, "read")]
    ms = [int(ln.split(": ")[1].split()[0]) for ln in out.splitlines() if ln.startswith("clock: ")]
    assert ms[1] < 500, out                                          # the drop returned at once
    assert r[0].startswith("Loading big.sfz"), out
    assert r[1] == "big.sfz, SFZ, 1 preset", out
    assert r[2].startswith("Ready: big.sfz") or r[2].startswith("Loading samples"), out
    assert "state: plays soundfont" in out and ('state: soundfont "%s"' % sfz) in out
    assert got(out, "counts")[0][0] == "beeps 0"


def test_gui_channel_from_song(P, tmp_path):
    font = P.font()
    other = P.font("other.sf2")
    text = 'plays soundfont\nsoundfont "%s"\nsf_channel_preset 3 0 99\n' % font
    one = P.state_file('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 99\n' % font, "one.txt")
    out = gui(P, tmp_path, text, ["say", "read Channel 2", "read Channel 10", "read Channel 3", "midi 193 33 0",
                                  "pump 400",
                                  "read Channel 2", "focus Channel 2", "key down", "state sf_channel_preset 2",
                                  "key up", "state sf_channel_preset 2", "focus Channel 2 output", "key down",
                                  "state sf_output", "key end", "key down", "counts",
                                  # One preset chosen by a state while the focus is on a channel's combo box
                                  "focus Channel 2", "load %s" % one, "pump 400", "say", "read Preset",
                                  "focus SoundFont volume", "key tab shift",
                                  # the window closed while the SoundFont page's Browse dialog is open
                                  "dialog closegui %s" % other, "focus Browse", "key enter", "pump 600",
                                  "state soundfont", "alive"])
    r = [x[1] for x in got(out, "read")]
    f = got(out, "focus")
    st = [x[0] for x in got(out, "state")]
    assert f[0] == ["Tab", "Player", "SoundFont"]                    # opens on the tab that plays
    assert r[0] == "From the song (now Piano)" and r[1] == "From the song (now Kit)"
    assert r[2] == "Bank 0 program 100 (not in this font)"           # pinned to a preset the font lacks
    assert r[3] == "From the song (now Bass)"                        # program 33 on channel 2 played through
    assert f[1] == ["ComboBox", "Channel 2", "Piano, bank 0 program 1"] and st[0] == "sf_channel_preset 2 0 0"
    assert f[2] == ["ComboBox", "Channel 2", "From the song (now Bass)"] and st[1] == "(none)"
    assert f[3] == ["ComboBox", "Channel 2 output", "Output 2"] and st[2] == "sf_output 2 2"
    assert f[4] == f[5] == ["ComboBox", "Channel 2 output", "Output 16"]   # Down stops at the last
    assert got(out, "counts")[0][0] == "beeps 0"
    assert f[6] == ["ComboBox", "Mode", "One preset"], out           # the channel combo hid: the focus on Mode
    assert r[4] == "Bank 0 program 100 (not in this font)"
    assert f[7] == ["ComboBox", "Channel", "All channels"]           # Shift+Tab skips the hidden channel combos
    assert st[3] == 'soundfont "%s"' % font                          # not loaded: the window had gone
    assert "alive: plugin\n" in out and "closed" in out


# ---- the window loads in the background ----
FFMPEG = __import__("shutil").which("ffmpeg")


def fake_ff(tmp_path, mode):
    """tests\fakeff.exe as ffmpeg.exe and ffprobe.exe in a folder named mode (which says how it behaves)."""
    import shutil
    d = tmp_path / mode
    d.mkdir()
    for n in ("ffmpeg.exe", "ffprobe.exe"):
        shutil.copyfile(os.path.join(ROOT, "tests", "fakeff.exe"), d / n)
    return d


def set_ffmpeg(lib, path):
    from conftest import SmpSettings
    s = SmpSettings()
    lib.smp_settings_get(ctypes.byref(s))
    s.ffmpeg_path = str(path).encode()
    assert lib.smp_settings_set(ctypes.byref(s)) == 0


@pytest.mark.skipif(not FFMPEG, reason="ffmpeg isn't installed")
def test_gui_load_does_not_block(P, tmp_path):
    # Drop an FFmpeg-only file: the window's call returns at once with "Decoding ...", the old sample still plays,
    # and the new one is swapped in when FFmpeg is done (the test flag holds FFmpeg back 1.5 s)
    src = P.sample("src.wav")
    f = tmp_path / "tone A3.tta"
    subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-y", "-i", str(src), "-c:a", "tta", str(f)], check=True, timeout=60)
    junk = tmp_path / "junk.wav"
    junk.write_bytes(b" not a wav" * 200)
    text = P.script(P.sample())
    out = gui(P, tmp_path, text, ["async on", "clock", "drop %s" % f, "clock",
                                  "pump 300", "read Status", "read Sample", "wait", "read Status", "read Sample",
                                  "state", "counts", "drop %s" % junk, "wait",
                                  "status", "counts", "pump 6500", "status", "read Status"],
              env={"SAMPLOSIS_TEST_DECODE_FLAGS": "512"})
    r = [x[1] for x in got(out, "read")]
    ms = [int(ln.split(": ")[1].split()[0]) for ln in out.splitlines() if ln.startswith("clock: ")]
    assert ms[1] < 500, out                                         # the key returned at once
    assert r[0] == "Decoding tone A3.tta with FFmpeg", out
    assert r[1].startswith("tone A3.wav, "), out                    # the old sample until the new one is ready
    assert r[2] == "Ready: tone A3.tta (decoded by FFmpeg)", out
    assert r[3].startswith("tone A3.tta, "), out
    assert ('state: sample "%s"' % f) in out
    assert got(out, "counts")[0][0] == "beeps 0"
    # a load that fails: told in Status with a beep, and kept in the plugin's status for a window opened later
    assert ("status: Can't load junk.wav: it isn't a sound file Samplosis can read. Still playing tone A3.tta."
            in out), out
    assert got(out, "counts")[1][0] == "beeps 1"
    # and only for a while: then the status says how things are again (it doesn't hide them for good)
    assert "status: Ready: tone A3.tta (decoded by FFmpeg)" in out and r[4] == "Ready: tone A3.tta (decoded by FFmpeg)", out


@pytest.mark.skipif(not FFMPEG, reason="ffmpeg isn't installed")
def test_gui_load_of_other_kind_is_told(P, tmp_path):
    # a sample still decoding when a .sfz is dropped: the one worker stops the sample's load, and Status says so
    src = P.sample("src.wav")
    f = tmp_path / "tone A3.tta"
    subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-y", "-i", str(src), "-c:a", "tta", str(f)], check=True, timeout=60)
    (tmp_path / "s.wav").write_bytes(open(src, "rb").read())
    sfz = tmp_path / "kit.sfz"
    sfz.write_text("<region> sample=s.wav key=60\n")
    text = P.script(P.sample())
    out = gui(P, tmp_path, text, ["async on", "drop %s" % f, "pump 200", "drop %s" % sfz, "pump 300", "read Status",
                                  "wait", "read SoundFont", "counts"],
              env={"SAMPLOSIS_TEST_DECODE_FLAGS": "512"})
    r = [x[1] for x in got(out, "read")]
    assert r[0] == "Stopped loading tone A3.tta to load kit.sfz", out
    assert r[1] == "kit.sfz, SFZ, 1 preset", out
    assert got(out, "counts")[0][0] == "beeps 0"


def test_background_load_cancel(lib, P, tmp_path):
    # a second load while FFmpeg still works on the first: the first FFmpeg is killed and the second sample loads;
    # then the plugin is destroyed while a third decode runs, and nothing is left running
    d = fake_ff(tmp_path, "hang")
    junk = tmp_path / "first.tta"
    junk.write_bytes(b"nothing we read" * 100)
    third = tmp_path / "third.tta"
    third.write_bytes(b"nothing we read" * 100)
    second = P.sample("second A3.wav")
    text = P.script(P.sample())
    pids = d / "pids.txt"
    set_ffmpeg(lib, d / "ffmpeg.exe")
    try:
        out = gui(P, tmp_path, text, ["async on", "drop %s" % junk, "pump 1500",
                                      "read Status", "pids %s" % pids, "drop %s" % second,
                                      "wait", "pids %s" % pids, "read Status", "read Sample", "pump 600",
                                      "read Sample", "state", "drop %s" % third,
                                      "pump 1000", "pids %s" % pids, "alive"])
    finally:
        set_ffmpeg(lib, "")
    r = [x[1] for x in got(out, "read")]
    p = [ln for ln in out.splitlines() if ln.startswith("pids: ")]
    assert r[0] == "Decoding first.tta with FFmpeg", out
    assert p[0] == "pids: 1 of 2 running", out                     # ffprobe ended, ffmpeg hangs
    assert p[1] == "pids: 0 of 2 running", out                     # the newer load killed it
    assert r[1] == "Ready: second A3.wav" and r[2].startswith("second A3.wav, ") and r[3] == r[2], out
    assert ('state: sample "%s"' % second) in out
    assert p[2] == "pids: 1 of 4 running", out                     # the third decode, when the plugin goes
    assert "alive: plugin\n" in out and "closed" in out
    import time
    t = time.perf_counter()
    while time.perf_counter() - t < 5:
        n = sum(1 for x in pids.read_text().split() if _running(int(x)))
        if not n:
            break
        time.sleep(0.1)
    assert n == 0


def _running(pid):
    k32 = ctypes.WinDLL("kernel32")
    k32.OpenProcess.restype = ctypes.c_void_p
    k32.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    k32.CloseHandle.argtypes = [ctypes.c_void_p]
    h = k32.OpenProcess(0x00100000, False, pid)
    if not h:
        return False
    try:
        return k32.WaitForSingleObject(h, 0) == 0x102
    finally:
        k32.CloseHandle(h)


# ---- a Decent Sampler preset's knobs on the SoundFont page ----

KNOBS = ["Tone", "Pitch", "Texture", "Force", "Reverb", "Delay Mix", "Delay Time"]


def knob_kit(tmp_path):
    from test_ds_knobs import make_kit
    d = tmp_path / "kit"
    d.mkdir(exist_ok=True)
    return make_kit(d)


def test_gui_knobs_shown(P, tmp_path):
    kit = knob_kit(tmp_path)
    out = gui(P, tmp_path, P.script(P.sample()), ["drop %s" % kit, "say", "read Force", "read Pitch", "read Delay Time",
                                                  "read Tone", "focus SoundFont transpose"] + ["key tab"] * 8)
    r = {x[0]: x[1] for x in got(out, "read")}
    assert r["Force"] == "0 percent" and r["Pitch"] == "0 semitones" and r["Delay Time"] == "1/4", out
    assert r["Tone"] == "50 percent"
    names = [x[1] for x in got(out, "focus")][-8:]
    assert names == KNOBS + ["Reverb and chorus"], out


def test_gui_knob_keys_and_edit(P, tmp_path):
    kit = knob_kit(tmp_path)
    out = gui(P, tmp_path, P.script(P.sample()), ["drop %s" % kit, "say", "focus Force", "key right", "key end",
                                                  "key enter", "type 40", "key enter", "focus Pitch", "key enter",
                                                  "type -3", "key enter", "key up", "focus Delay Time", "key down",
                                                  "key enter", "type 1/4 triplet", "key enter", "counts"])
    v = [x[2] for x in got(out, "focus")]
    assert v[-10:] == ["1 percent", "100 percent", "100 percent", "40 percent", "0 semitones", "minus 3 semitones",
                       "minus 2 semitones", "1/8 dotted", "1/8 dotted", "1/4 triplet"], out   # Down from 1/4
    assert got(out, "counts")[0][0] == "beeps 0", out


def test_gui_knobs_hidden_without(P, tmp_path):
    kit = knob_kit(tmp_path)
    (tmp_path / "plain.sfz").write_text("<region> sample=%s key=60\n" % (tmp_path / "kit" / "natural.wav"))
    out = gui(P, tmp_path, P.script(P.sample()), ["drop %s" % kit, "say", "drop %s" % (tmp_path / "plain.sfz"), "say",
                                                  "read Force", "focus SoundFont transpose", "key tab"])
    r = {x[0]: x[1] for x in got(out, "read")}
    assert r["Force"] == "(none)", out
    assert got(out, "focus")[-1][1] == "Reverb and chorus", out


def test_gui_knob_follows_cc(P, tmp_path):
    kit = knob_kit(tmp_path)
    out = gui(P, tmp_path, P.script(P.sample()), ["drop %s" % kit, "say", "midi 176 11 127", "pump 400", "read Force",
                                                  "midi 176 1 0", "pump 400", "read Pitch"])
    r = {x[0]: x[1] for x in got(out, "read")}
    assert r["Force"] == "100 percent" and r["Pitch"] == "minus 24 semitones", out


# ---- knob positions in the project state ----

def test_state_knobs_round_trip(P, tmp_path):
    kit = knob_kit(tmp_path)
    text = 'plays soundfont\nsoundfont "%s"\nsf_knob 1 4 0.4\nsf_knob 1 7 10\n' % kit
    out = gui(P, tmp_path, text, ["read Force", "read Delay Time", "read Tone", "state sf_knob", "focus Pitch",
                                  "key down", "state sf_knob"])
    r = {x[0]: x[1] for x in got(out, "read")}
    assert r["Force"] == "40 percent" and r["Delay Time"] == "1/8" and r["Tone"] == "50 percent", out
    st = [x[0] for x in got(out, "state")]
    assert st[:2] == ["sf_knob 1 4 0.4", "sf_knob 1 7 10"], out          # only knobs away from their values
    assert st[2:] == ["sf_knob 1 2 -1", "sf_knob 1 4 0.4", "sf_knob 1 7 10"], out


def test_state_knobs_missing_font(P, tmp_path):
    kit = knob_kit(tmp_path)
    gone = tmp_path / "gone"
    os.replace(tmp_path / "kit", gone)
    text = 'plays soundfont\nsoundfont "%s"\nsf_used 0:0\nsf_knob 1 4 0.4\n' % kit
    out = gui(P, tmp_path, text, ["state sf_knob", "state sf_used"])
    st = [x[0] for x in got(out, "state")]
    assert st == ["sf_knob 1 4 0.4", "sf_used 0:0"], out                # kept for when the kit is back
    os.replace(gone, tmp_path / "kit")
    out = gui(P, tmp_path, text, ["read Force"])
    assert got(out, "read")[0][1] == "40 percent", out


def test_state_knob_bad_lines(P, lib, tmp_path):
    kit = knob_kit(tmp_path)
    text = 'plays soundfont\nsoundfont "%s"\nsf_knob 9 1 1\nsf_knob 1 99 1\nsf_knob 1 4 0.25\n' % kit
    out = gui(P, tmp_path, text, ["read Force", "read Status"])
    r = {x[0]: x[1] for x in got(out, "read")}
    assert r["Force"] == "25 percent" and "doesn't read" not in r["Status"], out
    e = lib_engine_apply(lib, 'plays soundfont\nsoundfont "%s"\nsf_knob x\n' % kit)
    assert e and "sf_knob" in e, e


def lib_engine_apply(lib, text):
    """the reason the player refuses a state's SoundFont lines, or ''"""
    import ctypes
    s = lib.smp_synth_new(48000.0, 256)
    err = ctypes.create_string_buffer(600)
    try:
        r = lib.smp_synth_script_apply(s, text.encode(), err, 600)
        return err.value.decode() if r else ""
    finally:
        lib.smp_synth_free(s)


def test_state_new_file_resets_knobs(P, tmp_path):
    kit = knob_kit(tmp_path)
    other = tmp_path / "kit" / "Other.dspreset"
    other.write_text(open(kit, encoding="utf-8").read(), encoding="utf-8")
    text = 'plays soundfont\nsoundfont "%s"\nsf_knob 1 4 0.4\n' % kit
    out = gui(P, tmp_path, text, ["read Force", "drop %s" % other, "say", "read Force", "drop %s" % kit, "say",
                                  "read Force"])
    assert [x[1] for x in got(out, "read")] == ["40 percent", "0 percent", "0 percent"], out


# ---- the Sampler's samples: several in one instrument ----
def browse_add(folder):
    """Add samples in the file browser: the Folder box goes to folder, Ctrl+A picks every sound there, Enter adds."""
    return ["focus Add samples", "key enter", "focus Folder", "type %s" % folder, "key enter", "key a ctrl", "key enter"]


def tone(tmp_path, name, freq, secs=0.8, rate=44100):
    f = tmp_path / name
    t = np.arange(int(secs * rate)) / rate
    write_wav(f, (0.5 * np.sin(2 * np.pi * freq * t)).astype(np.float32), rate)
    return f


def peak_hz(x, rate=48000):
    x = x[2000:14000]
    s = np.abs(np.fft.rfft(x * np.hanning(len(x))))
    return np.fft.rfftfreq(len(x), 1 / rate)[int(np.argmax(s))]


def two_samples(tmp_path, extra=""):
    a, b = tone(tmp_path, "low C3.wav", 220), tone(tmp_path, "high C5.wav", 880)
    return a, b, ('sample "%s" keys=C-1..B3\nsample "%s" keys=C4..G9 velocity=20..100\nkeep_length off\n'
                  'mode sample\nrelease 30 ms\n%s' % (a, b, extra))


def test_plugin_plays_samples_by_key(P, tmp_path):
    a, b, text = two_samples(tmp_path)
    y, _, _ = P.play(text, "on 50 100 0\noff 50 20000\non 70 100 24000\noff 70 44000\non 70 10 48000", 72000)
    assert peak_hz(y[:24000, 0]) == pytest.approx(220, abs=5)
    assert peak_hz(y[24000:48000, 0]) == pytest.approx(880, abs=5)
    assert np.abs(y[50000:, 0]).max() < 1e-6                 # velocity 10 is below the second sample's 20
    code, out, err = host("state", P.state_file(text))
    st = saved_state(out)
    assert 'sample "%s" key=' % a in st and " root=C3 keys=C-1..B3 mode=sample\n" in st   # the old mode line: each's
    assert " root=C5 keys=C4..G9 velocity=20..100 mode=sample\n" in st
    assert "\nmode " not in st


def test_gui_samples_list(P, tmp_path):
    a, b, text = two_samples(tmp_path)
    out = gui(P, tmp_path, text, ["list Samples", "read Sample", "read Root note", "focus Samples", "key down",
                                  "read Sample", "read Root note", "read Start key", "read End key", "read Velocity",
                                  "param 0", "key up", "read Velocity"])
    lines = ["low C3.wav, root C3, keys C-1 to B3, velocity 1 to 127, sample mode",
             "high C5.wav, root C5, keys C4 to G9, velocity 20 to 100, sample mode"]
    assert got(out, "list")[0] == ["Samples"] + lines
    r = [x[1] for x in got(out, "read")]
    assert r[0].startswith("low C3.wav, 0.80 s, root C3") and r[1] == "C3"
    assert got(out, "focus")[0] == ["ListBox", "Samples", lines[1]]
    assert r[2].startswith("high C5.wav, ") and r[3] == "C5"            # Root note is the selected sample's
    assert r[4:7] == ["C4", "G9", "20,100"]
    assert "param 0: 72" in out
    assert r[7] == "1,127"


def test_gui_sample_ranges(P, tmp_path):
    a, b, text = two_samples(tmp_path)
    out = gui(P, tmp_path, text, ["focus Start key", "key up", "key up shift", "focus End key", "key home",
                                  "read Start key", "focus Velocity", "type 15,80", "key enter", "say", "state sample",
                                  "type loud", "key enter", "say", "counts", "type 90 to 30", "key tab", "focus Velocity",
                                  "state sample"])
    v = [x[2] for x in got(out, "focus")]
    assert v[:4] == ["C#-1", "B-1", "C-1", "15,80"]          # End below Start takes Start down with it
    assert [x[1] for x in got(out, "read")] == ["C-1"]
    st = [x[0] for x in got(out, "state")]
    assert len(st) == 4 and st[0].endswith(" keys=C-1..C-1 velocity=15..80 mode=sample")
    assert v[4] == "15,80" and got(out, "counts")[0][0] == "beeps 1"   # "loud" doesn't read: beep, it stays
    assert st[2].endswith(" keys=C-1..C-1 velocity=30..90 mode=sample")            # leaving the box reads it; low first


def test_gui_add_and_remove_samples(P, tmp_path):
    a = tone(tmp_path, "a C3.wav", 220)
    (tmp_path / "more").mkdir()
    b, c = tone(tmp_path / "more", "b D3.wav", 330), tone(tmp_path / "more", "c E3.wav", 440)
    out = gui(P, tmp_path, P.script(a), browse_add(tmp_path / "more") + [
                                         "list Samples", "read Samples", "read Sample", "focus Remove sample",
                                         "key enter", "list Samples", "read Samples", "focus Samples", "key delete",
                                         "list Samples", "state sample", "counts"])
    names = lambda row: [x.split(",")[0] for x in row[1:]]
    ls = got(out, "list")
    assert names(ls[0]) == ["a C3.wav", "b D3.wav", "c E3.wav"]
    r = [x[1] for x in got(out, "read")]
    assert r[0].startswith("b D3.wav") and r[1].startswith("b D3.wav")   # the first one added is selected
    assert names(ls[1]) == ["a C3.wav"] and r[2].startswith("a C3.wav")  # both added were picked: both go
    assert names(ls[2]) == ["No samples loaded"]                          # Delete on the list removes it too
    assert got(out, "state")[0] == ["(none)"] and got(out, "counts")[0][2] != "mark_dirty 0"


def test_gui_no_samples(P, tmp_path):
    out = gui(P, tmp_path, "keep_length off\n", ["list Samples", "focus Remove sample", "key enter", "counts",
                                                 "focus Start key", "key up", "counts"])
    assert got(out, "list")[0] == ["Samples", "No samples loaded"]
    c = got(out, "counts")
    assert c[0][0] == "beeps 1" and c[1][0] == "beeps 2"


def test_gui_file_combo_replaces_selected(P, tmp_path):
    d = tmp_path / "kit"
    d.mkdir()
    a, b, c = tone(d, "a C3.wav", 220), tone(d, "b D3.wav", 330), tone(d, "c E3.wav", 440)
    text = 'sample "%s"\nsample "%s" keys=C4..G9\nkeep_length off\n' % (a, b)
    out = gui(P, tmp_path, text, ["focus Samples", "key down", "focus File", "key down", "list Samples", "state sample"])
    rows = got(out, "list")[0][1:]
    assert [x.split(",")[0] for x in rows] == ["a C3.wav", "c E3.wav"]
    assert rows[1].endswith("keys C4 to G9, velocity 1 to 127")         # its ranges stay
    st = [x[0] for x in got(out, "state")]
    assert st[1].startswith('sample "%s" key=' % c) and st[1].endswith(" keys=C4..G9")


def test_gui_drop_several(P, tmp_path):
    a, b = tone(tmp_path, "a C3.wav", 220), tone(tmp_path, "b D3.wav", 330)
    out = gui(P, tmp_path, P.script(P.sample()), ["drop %s|%s" % (a, b), "list Samples", "state plays"])
    assert [x.split(",")[0] for x in got(out, "list")[0][1:]] == ["a C3.wav", "b D3.wav"]


def test_gui_some_samples_fail(P, tmp_path):
    (tmp_path / "in").mkdir()
    a = tone(tmp_path / "in", "a C3.wav", 220)
    bad = tmp_path / "in" / "bad.wav"
    bad.write_bytes(b"not a wav")
    out = gui(P, tmp_path, "keep_length off\n", browse_add(tmp_path / "in") + ["list Samples", "read Status", "counts"])
    assert [x.split(",")[0] for x in got(out, "list")[0][1:]] == ["a C3.wav"]
    assert got(out, "read")[0][1].startswith("Can't load bad.wav: ")
    assert got(out, "counts")[0][0] == "beeps 1"


def test_gui_key_name_without_octave(P, tmp_path):
    a, b, text = two_samples(tmp_path)
    out = gui(P, tmp_path, text, ["focus End key", "key enter", "type c", "key enter", "read Start key",
                                  "list Samples", "state sample", "focus Start key", "key up", "read End key",
                                  "key enter", "type F#", "key enter", "key enter", "type Q", "key enter", "counts"])
    v = [x[2] for x in got(out, "focus")]
    r = [x[1] for x in got(out, "read")]
    assert v[1] == "every C" and r[0] == "every C"
    assert got(out, "list")[0][1].endswith("keys every C, velocity 1 to 127, sample mode")
    assert got(out, "state")[0][0].endswith(" keys=C mode=sample")
    assert v[2] == "C#-1" and r[1] == "C9"              # an arrow makes it a range again, from the lowest and highest C
    assert v[4] == "every F#"
    assert v[6] == "every F#" and got(out, "counts")[0][0] == "beeps 1"


def test_gui_velocity_keeps_every_octave(P, tmp_path):
    a = tone(tmp_path, "a C3.wav", 220)
    out = gui(P, tmp_path, 'sample "%s" keys=D\nkeep_length off\n' % a,
              ["focus Velocity", "type 10,50", "key enter", "list Samples"])
    assert got(out, "list")[0][1].endswith("keys every D, velocity 10 to 50")


def test_gui_several_note_names(P, tmp_path):
    a = tone(tmp_path, "a C3.wav", 220)
    out = gui(P, tmp_path, 'sample "%s"\nkeep_length off\n' % a,
              ["focus Start key", "key enter", "type d f", "key enter", "read End key", "list Samples",
               "state sample", "key enter", "type D# F", "key enter"])
    v = [x[2] for x in got(out, "focus")]
    assert v[1] == "every D and F" and got(out, "read")[0][1] == "every D and F"
    assert got(out, "list")[0][1].endswith("keys every D and F, velocity 1 to 127")
    assert got(out, "state")[0][0].endswith(" keys=D,F")
    assert v[3] == "every D# and F"


def test_gui_file_enter_adds(P, tmp_path):
    d = tmp_path / "kit"
    d.mkdir()
    a, b, c = tone(d, "a C3.wav", 220), tone(d, "b D3.wav", 330), tone(d, "c E3.wav", 440)
    out = gui(P, tmp_path, 'sample "%s" keys=C2..C3\nkeep_length off\n' % a,
              ["focus File", "key down", "key enter", "list Samples", "read Sample", "read File", "key down",
               "key down", "key enter", "list Samples", "state sample", "counts"])
    names = lambda row: [x.split(",")[0] for x in row[1:]]
    ls = got(out, "list")
    assert names(ls[0]) == ["a C3.wav", "b D3.wav"]                 # b tried in a's place, Enter: a back, b added
    assert ls[0][1].endswith("keys C2 to C3, velocity 1 to 127")     # a as it was
    r = [x[1] for x in got(out, "read")]
    assert r[0].startswith("a C3.wav") and r[1] == "a C3.wav"
    assert names(ls[1]) == ["a C3.wav", "b D3.wav", "c E3.wav"]
    assert len(got(out, "state")) == 3 and got(out, "counts")[0][0] == "beeps 0"


def three_samples(tmp_path):
    a, b, c = tone(tmp_path, "a C3.wav", 220), tone(tmp_path, "b D3.wav", 330), tone(tmp_path, "c E3.wav", 440)
    return 'sample "%s"\nsample "%s"\nsample "%s"\nkeep_length off\n' % (a, b, c)


def test_gui_samples_several_selected(P, tmp_path):
    out = gui(P, tmp_path, three_samples(tmp_path),
              ["focus Samples", "key down shift", "picked Samples", "read Sample", "focus Velocity", "type 10,50",
               "key enter", "focus End key", "key enter", "type D F", "key enter", "focus Start key", "key end",
               "list Samples"])
    assert got(out, "picked")[0] == ["Samples", "0 1"]
    assert got(out, "read")[0][1].startswith("b D3.wav")        # the one moved to is the Sample shown
    rows = got(out, "list")[-1][1:]
    assert rows[0].endswith("keys G9 to G9, velocity 10 to 50") and rows[1].endswith("keys G9 to G9, velocity 10 to 50")
    assert rows[2].endswith("keys C-1 to G9, velocity 1 to 127")  # not selected: as it was
    out = gui(P, tmp_path, three_samples(tmp_path),
              ["focus Samples", "key down shift", "focus End key", "key enter", "type D F", "key enter",
               "list Samples"])
    rows = got(out, "list")[0][1:]
    assert [r.split("keys ")[1].split(",")[0] for r in rows] == ["every D and F", "every D and F", "C-1 to G9"]


def test_gui_samples_select_all_and_remove(P, tmp_path):
    out = gui(P, tmp_path, three_samples(tmp_path),
              ["focus Samples", "key a ctrl", "picked Samples", "focus Remove sample", "key enter", "list Samples",
               "read Sample"])
    assert got(out, "picked")[0] == ["Samples", "0 1 2"]
    assert got(out, "list")[0] == ["Samples", "No samples loaded"]
    assert got(out, "read")[0][1] == "No sample loaded"


def test_gui_samples_ctrl_keys(P, tmp_path):
    out = gui(P, tmp_path, three_samples(tmp_path),
              ["focus Samples", "key down ctrl", "key down ctrl", "picked Samples", "read Sample", "key space ctrl",
               "picked Samples", "key space ctrl", "picked Samples", "key delete", "list Samples",
               "key down", "picked Samples"])
    p = [x[1] for x in got(out, "picked")]
    assert p[0] == "0"                                             # Ctrl+Down moves without selecting
    assert got(out, "read")[0][1].startswith("c E3.wav")
    assert p[1] == "0 2"                                           # Ctrl+Space adds the one it is on
    assert p[2] == "0"                                             # and takes it away again
    assert [x.split(",")[0] for x in got(out, "list")[0][1:]] == ["b D3.wav", "c E3.wav"]   # Delete: the picked
    assert p[3] == "1"                                             # Down alone: just the next one


def test_gui_add_selects_the_new_ones(P, tmp_path):
    a = tone(tmp_path, "a C3.wav", 220)
    (tmp_path / "more").mkdir()
    tone(tmp_path / "more", "b D3.wav", 330), tone(tmp_path / "more", "c E3.wav", 440)
    out = gui(P, tmp_path, P.script(a), browse_add(tmp_path / "more") + ["picked Samples"])
    assert got(out, "picked")[0] == ["Samples", "1 2"]


def test_gui_mode_is_each_samples(P, tmp_path):
    """Mode and the pitch sliders show the selected sample's and set every picked one's."""
    a, b, text = two_samples(tmp_path)                       # both in sample mode (the old instrument line)
    out = gui(P, tmp_path, text, ["focus Mode", "say", "key down", "list Samples",          # only the first is picked
                                  "focus Samples", "key down", "focus Mode", "say",       # the second: still sample
                                  "focus Samples", "key a ctrl", "focus Mode", "key down", "key down", "list Samples",
                                  "focus Pitch at start key", "key down", "list Samples"])
    f = got(out, "focus")
    lists = got(out, "list")
    assert f[0][:3] == ["ComboBox", "Mode", "Sample"]
    assert lists[0][1].endswith("velocity 1 to 127") and lists[0][2].endswith(", sample mode")   # note: no mode said
    assert [x[:3] for x in f if x[1] == "Mode"][2] == ["ComboBox", "Mode", "Sample"]
    assert all(", free mode, pitch " in x for x in lists[1][1:]), lists[1]
    assert all(", free mode, pitch -13" in x for x in lists[2][1:]), lists[2]


def test_gui_update_button(P, tmp_path, server):
    """Update Samplosis checks, downloads and swaps in the newer .clap; the result takes the focus to be read."""
    base, routes = server
    routes["/latest"] = (200, release(base, "v99.0.0"))
    routes["/dl/samplosis.clap"] = (200, new_clap())
    target = tmp_path / "plug" / "samplosis.clap"
    target.parent.mkdir()
    target.write_bytes(b"MZ old")
    out = gui(P, tmp_path, P.script(P.sample()),
              ["focus Settings", "key enter", "focus Update Samplosis", "key space", "pump 3000", "say",
               "focus Update Samplosis", "key space", "pump 3000", "say"],
              env={"SAMPLOSIS_UPDATE_URL": base + "/latest", "SAMPLOSIS_UPDATE_TARGET": str(target)})
    f = got(out, "focus")
    assert f[-3] == ["Edit", "Update", "Installed Samplosis 99.0.0. Restart REAPER to use it"], out
    assert f[-1] == f[-3]                                   # again: the same release, installed again
    assert target.read_bytes() == new_clap()
    assert (target.parent / "samplosis.clap.old").exists()


def _ksp_ui_nki(tmp_path):
    from test_nki import write_k5_nki, group_pub, zone_pub, pchunk, loop_array
    inst = tmp_path / "KspLib" / "Instruments"
    inst.mkdir(parents=True, exist_ok=True)
    n = 22050
    write_wav(inst / "a.wav", (0.5 * np.sin(2 * np.pi * 440 * np.arange(n) / 44100.0)).astype(np.float32), 44100)
    script = """{ Compiled on test }
on init
  set_script_title("Main")
  declare ui_slider $gain (0, 1000)
  set_text($gain, "Gain")
  declare ui_switch $mute
  set_text($mute, "Mute")
  declare ui_menu $mode
  set_text($mode, "Mode")
  add_menu_item($mode, "First", 10)
  add_menu_item($mode, "Second", 20)
  declare ui_knob $level (0, 100, 2)
  set_text($level, "Level")
  declare ui_slider $hidden (0, 10)
  hide_part($hidden, $HIDE_WHOLE_CONTROL)
  declare $calls := 0
end on
on ui_control($gain)
  $calls := $calls + 1
  $level := $gain / 10
end on
on ui_control($mute)
  $calls := $calls + 100
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE, $EVENT_VELOCITY, 0, -1)
end on
"""
    return write_k5_nki(inst / "KontaktUi.nki", name="KontaktUi",
                        groups=[(group_pub("G0"), b"")],
                        zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                            num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                        files=["a.wav"], script=script)


def test_gui_kontakt_script_controls(P, tmp_path):
    nki = _ksp_ui_nki(tmp_path)
    text = 'plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\n' % nki
    out = gui(P, tmp_path, text, [
        "dump", "focus Kontakt controls", "key enter", "say", "dump",
        "focus Main: Gain", "key up", "state sf_ksp_ui", "key enter", "type 500", "key enter", "say",
        "blocks 1", "pump 300", "focus Main: Level", "read Main: Level",
        "focus Main: Mute", "key enter", "state sf_ksp_ui",
        "focus Main: Mode", "key down", "state sf_ksp_ui", "read Main: Mode",
        "focus Back", "key enter", "say"])
    d0 = [x for x in got(out, "control") if x[0] in ("Slider", "Button", "ComboBox")]
    assert ["Button", "Kontakt controls", ""] in d0, d0
    f = got(out, "focus")
    assert f[0][:2] == ["Button", "Back"], f
    assert ["Slider", "Main: Gain", "0"] in d0 and ["Button", "Main: Mute", ""] in d0, d0
    assert ["ComboBox", "Main: Mode", ""] in d0 and ["Slider", "Main: Level", "0"] in d0, d0
    assert not any("hidden" in x[1] for x in d0), d0
    st = [x[0] for x in got(out, "state")]
    assert "sf_ksp_ui 1 $gain 10" in st and "sf_ksp_ui 1 $gain 500" in st, st
    r = {x[0]: x[1] for x in got(out, "read")}
    assert r["Main: Level"] == "50", r
    assert "sf_ksp_ui 1 $mute 1" in st and "sf_ksp_ui 1 $mode 10" in st, st
    assert r["Main: Mode"] == "First", r
    assert f[-1][:2] == ["Button", "Kontakt controls"], f


def test_state_ksp_ui_missing_font_is_kept(P, tmp_path):
    gone = tmp_path / "Missing.nki"
    text = 'plays soundfont\nsoundfont "%s"\nsf_ksp_ui 1 $gain 500\n' % gone
    out = gui(P, tmp_path, text, ["state sf_ksp_ui"])
    assert [x[0] for x in got(out, "state")] == ["sf_ksp_ui 1 $gain 500"], out
