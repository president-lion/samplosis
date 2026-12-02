"""The Mac's Update Samplosis (update.c's Mac half): a stand-in server plays GitHub's latest-release answer and the
Samplosis-macOS.zip download (the three bundles); the plugins are installed into a Plug-Ins folder of the test's."""
import ctypes
import http.server
import json
import os
import sys
import threading
import zipfile

import pytest

pytestmark = pytest.mark.skipif(sys.platform != "darwin", reason="the Mac's updater")

BUNDLES = {"CLAP": "Samplosis.clap", "VST3": "Samplosis.vst3", "Components": "Samplosis.component"}


@pytest.fixture
def up(lib):
    lib.smp_update_run.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
    lib.smp_update_run.restype = ctypes.c_int
    lib.smp_update_cleanup.argtypes = [ctypes.c_char_p]
    lib.smp_update_cleanup.restype = None

    def run(url, target):
        m = ctypes.create_string_buffer(600)
        r = lib.smp_update_run(url.encode(), str(target).encode(), m, 600)
        return r, m.value.decode()
    lib.run = run
    return lib


@pytest.fixture
def server():
    routes = {}

    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            st, body = routes.get(self.path, (404, b"not here"))
            self.send_response(st)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *a):
            pass
    s = http.server.HTTPServer(("127.0.0.1", 0), H)
    t = threading.Thread(target=s.serve_forever, daemon=True)
    t.start()
    yield "http://127.0.0.1:%d" % s.server_port, routes
    s.shutdown()


def release_zip(tmp_path, tag="new"):
    """a Samplosis-macOS.zip holding three bundles, each with a marker file saying tag"""
    z = tmp_path / "Samplosis-macOS.zip"
    with zipfile.ZipFile(z, "w") as f:
        for b in BUNDLES.values():
            f.writestr(b + "/Contents/Info.plist", "<plist/>")
            f.writestr(b + "/Contents/MacOS/marker", tag)
    return z.read_bytes()


def latest(base, tag, asset="Samplosis-macOS.zip"):
    return json.dumps({"tag_name": tag, "assets": [{"browser_download_url": base + "/d/" + asset}]}).encode()


def test_update_installs_a_newer_release(up, server, tmp_path):
    base, routes = server
    plugins = tmp_path / "Plug-Ins"
    old = plugins / "VST3" / "Samplosis.vst3" / "Contents" / "MacOS"
    old.mkdir(parents=True)
    (old / "marker").write_text("old")
    (old / "gone").write_text("only in the old bundle")
    routes["/latest"] = (200, latest(base, "v99.0.0"))
    routes["/d/Samplosis-macOS.zip"] = (200, release_zip(tmp_path))
    r, m = up.run(base + "/latest", plugins)
    assert (r, m) == (1, "Installed Samplosis 99.0.0. Restart the DAW to use it")
    for folder, b in BUNDLES.items():                      # every format, in its own folder
        assert (plugins / folder / b / "Contents" / "MacOS" / "marker").read_text() == "new"
    assert not (old / "gone").exists()                      # the old bundle replaced whole, not merged
    assert not [p for p in plugins.rglob("*.old")]          # and its .old removed


def test_update_already_newest(up, server, tmp_path):
    base, routes = server
    routes["/latest"] = (200, latest(base, "v0.0.1"))
    r, m = up.run(base + "/latest", tmp_path / "Plug-Ins")
    assert r == 0 and m.startswith("Samplosis ") and m.endswith(" is the newest"), m
    assert not (tmp_path / "Plug-Ins").exists()


@pytest.mark.parametrize("routes_set,want", [
    ({"/latest": (200, b'{"tag_name": "v99.0.0", "assets": []}')}, "Update failed: release v99.0.0 has no Mac version"),
    ({"/latest": "WINDOWS_ONLY"}, "Update failed: release v99.0.0 has no Mac version"),
    ({"/latest": "ZIP", "/d/Samplosis-macOS.zip": (200, b"MZ not a zip" * 100)}, "Update failed: the download isn't a Samplosis release"),
    ({"/latest": (500, b"oops")}, "Update failed: 127.0.0.1 answered 500"),
    ({"/latest": (200, b'{"no": "tag"}')}, "Update failed: the latest release has no version"),
])
def test_update_failures_leave_the_plugins(up, server, tmp_path, routes_set, want):
    base, routes = server
    for k, v in routes_set.items():
        routes[k] = (200, latest(base, "v99.0.0", "samplosis.clap")) if v == "WINDOWS_ONLY" else \
                    (200, latest(base, "v99.0.0")) if v == "ZIP" else v
    plugins = tmp_path / "Plug-Ins"
    b = plugins / "CLAP" / "Samplosis.clap"
    b.mkdir(parents=True)
    (b / "marker").write_text("old")
    r, m = up.run(base + "/latest", plugins)
    assert (r, m) == (-1, want)
    assert (b / "marker").read_text() == "old"


def test_update_unreachable(up, tmp_path):
    r, m = up.run("http://127.0.0.1:1/latest", tmp_path / "Plug-Ins")
    assert (r, m) == (-1, "Update failed: couldn't reach 127.0.0.1 (no internet connection?)")


def test_cleanup_removes_old_bundles(up, tmp_path):
    plugins = tmp_path / "Plug-Ins"
    for folder, b in BUNDLES.items():
        (plugins / folder / (b + ".old") / "Contents").mkdir(parents=True)
        (plugins / folder / b).mkdir(parents=True)
    up.smp_update_cleanup(str(plugins).encode())
    for folder, b in BUNDLES.items():
        assert sorted(os.listdir(plugins / folder)) == [b]
