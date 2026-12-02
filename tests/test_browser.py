"""The file browser that Add samples opens: folders and sound files, Enter, Backspace, typing, picking several,
Preview while browsing, and the folder and preview box remembered."""
import sys

import pytest

pytestmark = pytest.mark.skipif(sys.platform != "win32", reason="the Windows window (the Mac's: by accessibility, tests/mac_gui_host)")
import ctypes
import os

import re

from test_plugin import P, gui, tone  # noqa: F401 (P: a fixture)
from test_plugin import got as got_raw


def got(out, tag):
    """As test_plugin's, with the browser items' positions (", 3 of 8") taken off: the tests below are about names."""
    return [[re.sub(r", \d+ of \d+$", "", x) for x in row] for row in got_raw(out, tag)]


def music(tmp_path):
    """Music: two folders, sounds that sort as Explorer sorts them, and files that aren't listed."""
    m = tmp_path / "Music"
    (m / "Voices").mkdir(parents=True)
    (m / "Kits").mkdir()
    tone(m, "boom.wav", 220)
    tone(m, "10 b.wav", 330)
    tone(m, "2 b.wav", 440)
    tone(m, "LOUD.WAV", 550)
    tone(m / "Voices", "yell.wav", 660)
    (m / "notes.txt").write_text("x")
    hidden = tone(m, "hidden.wav", 110)
    ctypes.windll.kernel32.SetFileAttributesW(str(hidden), 2)        # FILE_ATTRIBUTE_HIDDEN
    return m


def opened(m):
    return ["focus Add samples", "key enter", "focus Folder", "type %s" % m, "key enter"]


def test_browser_lists_folders_then_sounds(P, tmp_path):
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + ["say", "list Music"])
    assert got(out, "focus")[-1][:3] == ["ListBox", "Music", "Up one folder"]   # named for the folder
    assert got(out, "list")[0] == ["Music", "Up one folder", "Kits, folder", "Voices, folder", "2 b.wav", "10 b.wav",
                                   "boom.wav", "LOUD.WAV"]                   # no notes.txt, no hidden file


def test_browser_enter_and_backspace(P, tmp_path):
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + ["key down", "key down", "key enter", "key backspace",
                                                             "key enter", "key down", "key enter", "list Samples",
                                                             "state sample"])
    f = got(out, "focus")
    assert f[-5][:3] == ["ListBox", "Voices", "Up one folder"]              # in: on the way up
    assert f[-4][:3] == ["ListBox", "Music", "Voices, folder"]              # back up: on the folder it left
    assert f[-2][:3] == ["ListBox", "Voices", "yell.wav"]
    assert f[-1][:2] == ["ListBox", "Samples"]                                # a sound added: on the Samples list
    assert [x.split(",")[0] for x in got(out, "list")[0][1:]] == ["yell.wav"]
    assert got(out, "state")[0][0].startswith('sample "%s"' % (m / "Voices" / "yell.wav"))


def test_browser_up_from_a_drive_lists_the_drives(P, tmp_path):
    root = os.path.splitdrive(str(tmp_path))[0] + "\\"
    out = gui(P, tmp_path, "keep_length off\n", opened(root) + ["key backspace", "list Drives", "key backspace",
                                                                "counts"])
    f = got(out, "focus")
    assert f[-3][1] == root[:2] and f[-3][2] == "Up one folder"
    assert f[-2][1] == "Drives" and f[-2][2].startswith(root[:2] + " ")      # on the drive it left
    assert f[-1] == f[-2]
    assert all(x.endswith(", drive") for x in got(out, "list")[0][1:])
    assert got(out, "counts")[0][0] == "beeps 1"                            # nothing above the drives


def test_browser_picks_several(P, tmp_path):
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + ["key end", "key up shift", "key up shift", "key enter",
                                                             "list Samples"] +
              opened(m) + ["key a ctrl", "key enter", "list Samples"])
    ls = got(out, "list")
    assert [x.split(",")[0] for x in ls[0][1:]] == ["10 b.wav", "boom.wav", "LOUD.WAV"]
    assert [x.split(",")[0] for x in ls[1][1:]] == ["10 b.wav", "boom.wav", "LOUD.WAV", "2 b.wav", "10 b.wav",
                                                    "boom.wav", "LOUD.WAV"]   # Ctrl+A: every sound, no folders


def test_browser_typing_jumps(P, tmp_path):
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + ["char b", "char o", "pump 1100", "char 1", "pump 1100",
                                                             "char v", "pump 1100", "char k", "char z", "pump 1100",
                                                             "char l", "char l", "counts"])
    v = [x[2] for x in got(out, "focus")[-8:]]
    assert v == ["boom.wav", "boom.wav", "10 b.wav", "Voices, folder", "Kits, folder", "Kits, folder",
                 "LOUD.WAV", "LOUD.WAV"]                                    # "bo"; "kz" beeps; "ll": no other L
    assert got(out, "counts")[0][0] == "beeps 1"


def test_browser_folder_box_and_escape(P, tmp_path):
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m / "Voices" / "yell.wav") + [
        "key escape", "list Samples", "focus Add samples", "key enter",
        "focus Folder", "type %s" % (tmp_path / "nowhere"), "key enter", "counts"])
    f = got(out, "focus")
    assert f[0][1] == "Drives"                                              # nothing remembered yet: the drives
    assert f[1][:3] == ["ListBox", "Voices", "yell.wav"]                    # a file's path: its folder, on it
    assert f[2][:2] == ["Button", "Add samples"]                            # Escape: back, nothing added
    assert got(out, "list")[0][1:] == ["No samples loaded"]
    assert f[3][:3] == ["ListBox", "Voices", "Up one folder"]               # opens where it was last
    assert got(out, "counts")[0][0] == "beeps 1"                            # a folder that isn't there


def test_browser_tab_order(P, tmp_path):
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + ["key tab", "key tab", "key tab", "focus Cancel",
                                                             "key tab shift", "key tab shift", "key tab shift"])
    f = [x[:2] for x in got(out, "focus")]
    assert f[-6:] == [["Button", "Preview while browsing"], ["Button", "Set start and end keys from file names"],
                      ["Button", "Cancel"],
                      ["Button", "Set start and end keys from file names"], ["Button", "Preview while browsing"],
                      ["ListBox", "Music"]]


def test_browser_preview(P, tmp_path, settings_file):
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + [
        "key end", "blocks 40",                                   # preview off (the default): silence
        "key tab", "key space", "key tab shift", "key up", "blocks 40",   # on: the sound under the cursor plays
        "key home", "blocks 40",                                  # on the way up: it stops
        "key end", "blocks 5", "key escape", "blocks 40"])        # leaving the browser stops it
    peaks = [float(x[0]) for x in got(out, "blocks")]
    assert peaks[0] == 0 and peaks[1] > 0.3 and peaks[2] == 0 and peaks[-1] == 0, peaks
    lines = open(settings_file, encoding="utf-8").read().splitlines()
    assert "browse_preview on" in lines and ("browse_folder %s" % m) in lines   # both remembered


def test_browser_arrows_at_either_end_say_nothing(P, tmp_path):
    """Down on the last item, Up on the first (and End, Home, Page Down, Page Up there) don't move, so they tell a
    screen reader nothing: no item read again."""
    m = tmp_path / "One"
    m.mkdir()
    tone(m, "only.wav", 220)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + ["events", "key down", "events", "key down", "key down",
                                                             "key end", "key pagedown",
                                                             "events", "key up", "events", "key up", "key home",
                                                             "key pageup", "events"])
    e = [int(x[0]) for x in got(out, "events")]
    assert e[1] > 0 and e[3] > 0                                            # moving: told
    assert e[2] == 0 and e[4] == 0, e                                       # at an end: nothing


def test_samples_list_arrows_at_either_end_say_nothing(P, tmp_path):
    from test_plugin import two_samples
    a, b, text = two_samples(tmp_path)
    out = gui(P, tmp_path, text, ["focus Samples", "events", "key down", "events", "key down", "key end", "events",
                                  "key up", "events", "key up", "key home", "events"])
    e = [int(x[0]) for x in got(out, "events")]
    assert e[1] > 0 and e[3] > 0 and e[2] == 0 and e[4] == 0, e


def test_browser_items_say_where_they_are(P, tmp_path):
    """Each item ends with its place in the list, as Explorer's are read: "boom.wav, 6 of 7"."""
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + ["key down", "list Music"])
    assert got_raw(out, "focus")[-2][2] == "Up one folder, 1 of 7"
    assert got_raw(out, "focus")[-1][2] == "Kits, folder, 2 of 7"
    assert got_raw(out, "list")[0][1:] == ["Up one folder, 1 of 7", "Kits, folder, 2 of 7", "Voices, folder, 3 of 7",
                                           "2 b.wav, 4 of 7", "10 b.wav, 5 of 7", "boom.wav, 6 of 7", "LOUD.WAV, 7 of 7"]


def test_lists_get_their_ctrl_keys_in_reaper(P, tmp_path):
    """REAPER takes Ctrl+A for itself before a plugin's window sees it; the plugin's accelerator hook hands the
    lists their Ctrl keys while one has the focus, and leaves every other key to REAPER."""
    import os
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + [
        "accel a ctrl", "accel up ctrl", "accel down ctrl", "accel space ctrl", "accel a", "accel enter ctrl",
        "focus Folder", "accel a ctrl", "focus Cancel", "key enter", "focus Samples", "accel a ctrl"],
        env=dict(os.environ, SAMPLOSIS_TEST_REAPER="1"))
    assert [x[0] for x in got(out, "accel")] == ["-1", "-1", "-1", "-1", "0", "0", "0", "-1"]
    r = [ln for ln in out.splitlines() if "accelerator" in ln]
    assert r == ["reaper: register accelerator", "reaper: unregister accelerator"]   # closed with the window


def test_ctrl_a_beats_the_hosts_shortcuts(P, tmp_path):
    """REAPER takes Ctrl keys for its own shortcuts as it takes them from the queue; the plugin's lists get theirs
    first, so Ctrl+A picks every sound and Enter adds them all."""
    m = music(tmp_path)
    out = gui(P, tmp_path, "keep_length off\n", opened(m) + ["reaperkey a ctrl", "key enter", "list Samples"])
    assert got(out, "reaperkey")[0][0] == "ate 1"                           # REAPER still gets the key up
    assert [x.split(",")[0] for x in got(out, "list")[0][1:]] == ["2 b.wav", "10 b.wav", "boom.wav", "LOUD.WAV"]
