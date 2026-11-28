"""Explode to tracks: each sample in the list onto a new track below this one, in a Samplosis of its own with that
sample (its ranges and the instrument's settings), fed by a MIDI-only send from this track; this list then empties.
All of it one REAPER undo step. Tested on the host's stand-in for REAPER's API (SAMPLOSIS_TEST_REAPER)."""
import os

from test_plugin import P, got, gui, two_samples  # noqa: F401 (P: a fixture)


def reaper(out):
    return [ln[len("reaper: "):] for ln in out.splitlines() if ln.startswith("reaper: ") and "accelerator" not in ln]   # the window's key hook: test_browser


def explode(P, tmp_path, env):
    a, b, text = two_samples(tmp_path)
    out = gui(P, tmp_path, text, ["focus Explode to tracks", "key enter", "list Samples", "read Status",
                                            "counts", "state"], env=dict(os.environ, **env) if env else None)
    return a, b, out


def test_explode_makes_a_track_for_each_sample(P, tmp_path):
    a, b, out = explode(P, tmp_path, {"SAMPLOSIS_TEST_REAPER": "1"})
    r = [x for x in reaper(out) if x != "insert 0"]          # the stand-in's own track, Kit
    key = lambda s: [x for x in r if x.startswith("track %d state: sample " % s)][0].split(" key=")[1].split()[0]
    assert r == ["undo begin",
                 "insert 1", "name 1 low C3", "set 1 I_RECINPUT 6112", "fx 1 CLAPi: Samplosis -1",
                 "track 1 state: plays sampler", 'track 1 state: sample "%s" key=%s keys=C-1..B3 mode=sample' % (a, key(1)),
                 "track 1 state: root C3", "track 1 state: release 30 ms", "send 0 to 1", "send 0 0 0 I_SRCCHAN -1",
                 "insert 2", "name 2 high C5", "set 2 I_RECINPUT 6112", "fx 2 CLAPi: Samplosis -1",
                 "track 2 state: plays sampler",
                 'track 2 state: sample "%s" key=%s keys=C4..G9 velocity=20..100 mode=sample' % (b, key(2)),
                 "track 2 state: root C5", "track 2 state: release 30 ms", "send 0 to 2", "send 0 0 0 I_SRCCHAN -1",
                 "undo end Explode Samplosis samples to tracks -1"], r
    assert got(out, "list")[0][1:] == ["No samples loaded"]
    assert got(out, "read")[0][1] == "Exploded 2 samples to new tracks"
    assert got(out, "counts")[0][0] == "beeps 0"
    assert got(out, "state") == [["no sample"]]                         # this one's list is empty now


def test_explode_outside_reaper(P, tmp_path):
    a, b, out = explode(P, tmp_path, None)
    assert [x.split(",")[0] for x in got(out, "list")[0][1:]] == ["low C3.wav", "high C5.wav"]
    assert got(out, "read")[0][1] == "Explode to tracks works only in REAPER"
    assert got(out, "counts")[0][0] == "beeps 1"


def test_explode_in_an_old_reaper(P, tmp_path):
    a, b, out = explode(P, tmp_path, {"SAMPLOSIS_TEST_REAPER": "old"})
    assert [x for x in reaper(out) if x != "insert 0"] == []
    assert len(got(out, "list")[0]) == 3
    assert got(out, "read")[0][1] == "Explode to tracks needs REAPER 6.80 or later"
    assert got(out, "counts")[0][0] == "beeps 1"


def test_explode_with_no_samples(P, tmp_path):
    out = gui(P, tmp_path, "keep_length off\n", ["focus Explode to tracks", "key enter", "read Status", "counts"],
              env=dict(os.environ, SAMPLOSIS_TEST_REAPER="1"))
    assert got(out, "read")[0][1] == "No samples to explode"
    assert got(out, "counts")[0][0] == "beeps 1"
