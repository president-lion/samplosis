"""Native Instruments Kontakt (.nki): old zlib-XML instruments and modern unencrypted containers. Samples include
WAV and NCW files. The fixtures are written into tmp_path; encrypted containers are refused."""
import ctypes
import html
import math
import os
import random
import struct
import zlib

import numpy as np
import soundfile as sf

from test_sf2 import regions, sf_open, presets
from test_sfz import OUT, RATE, ignored, note, opened, peak_hz, sine, walk, write_wav


def k2path(folder, name):
    out = "@"
    for part in folder.split("/"):
        if part:
            out += "d%03d%s" % (len(part), part)
    return out + "F" + "0" * 11 + name


def k2_xml(name="Grand", program_version="0.80", prog=None, groups=(), zones=(), container_version="0.50",
           scripts=()):
    """The K2_Container XML of an old .nki. prog, groups and zones are lists of (name, value) pairs or XML."""
    prog = dict(prog or {})
    base = {"transpose": "0", "volume": "1.", "pan": "0.", "tune": "0.", "lowVelocity": "1",
            "highVelocity": "127", "lowKey": "0", "highKey": "127", "defaultKeyKeySwitch": "-1",
            "groupSolo": "no"}
    base.update(prog)
    x = '<?xml version="1.0"?>\n<K2_Container index="1" name="(null)" type="single_program" version="%s">\n' % container_version
    x += '<Programs><K2_Program index="0" name="%s" version="%s"><Parameters>' % (name, program_version)
    for k, v in base.items():
        x += '<V name="%s" value="%s"/>' % (k, v)
    x += '</Parameters><Groups>'
    for g in groups:
        x += g
    x += '</Groups><Zones>'
    for z in zones:
        x += z
    x += '</Zones>'
    if scripts:
        x += '<Scripts>'
        for i, s in enumerate(scripts):
            records = ()
            if isinstance(s, tuple):
                s, records = s
            esc = html.escape(s, quote=True).replace("\n", "&#010;").replace("\r", "&#013;").replace("\t", "&#009;")
            x += '<Script index="%d" version="0.50"><V name="sourceText" value="%s"/>' % (i, esc)
            for rn, rv in records:
                vesc = html.escape(str(rv), quote=True).replace("\n", "&#010;").replace("\r", "&#013;").replace("\t", "&#009;")
                x += '<V name="persistent_var_%s" value="%s"/>' % (html.escape(rn, quote=True), vesc)
            x += '</Script>'
        x += '</Scripts>'
    x += '</K2_Program></Programs></K2_Container>\n'
    return x.encode("utf-8")


def k2_group(index=0, name="g", params=None, criteria=(), intmods=(), extmods=(), extra=""):
    p = {"volume": "1.", "pan": "0.", "tune": "0.", "keyTracking": "yes", "reverse": "no",
         "releaseTrigger": "no", "voiceGroup": "-1", "muted": "no", "soloed": "no"}
    p.update(params or {})
    x = '<K2_Group index="%d" name="%s"><Parameters>' % (index, name)
    for k, v in p.items():
        x += '<V name="%s" value="%s"/>' % (k, v)
    x += '</Parameters>'
    if criteria:
        x += '<GroupStart>' + ''.join(criteria) + '</GroupStart>'
    if intmods:
        x += '<IntModulators>' + ''.join(intmods) + '</IntModulators>'
    if extmods:
        x += '<ExtModulators>' + ''.join(extmods) + '</ExtModulators>'
    x += extra
    x += '</K2_Group>'
    return x


def k2_start(mode="cycle_round_robin", cycle=0, key_min=None, key_max=None):
    x = '<StartCriteria index="0" version="0.70"><V name="mode" value="%s"/>' % mode
    if key_min is not None:
        x += '<V name="key_min" value="%d"/><V name="key_max" value="%d"/>' % (key_min, key_max)
    if cycle is not None:
        x += '<V name="cycleClass" value="%d"/>' % cycle
    return x + '</StartCriteria>'


def k2_env_mod(target="volume", attack=10.0, hold=0.0, decay=100.0, sustain=0.5, release=50.0, note_off_less="no"):
    return ('<K2_IntMod index="0" version="0.80"><Targets><Target index="0">'
            '<V name="target" value="%s"/><V name="intensity" value="1."/></Target></Targets>'
            '<V name="bypass" value="no"/><Envelope type="ahdsr" version="0.90">'
            '<V name="attack" value="%s"/><V name="hold" value="%s"/><V name="decay" value="%s"/>'
            '<V name="sustain" value="%s"/><V name="release" value="%s"/>'
            '<V name="noteOffLessMode" value="%s"/></Envelope></K2_IntMod>'
            % (target, attack, hold, decay, sustain, release, note_off_less))


def k2_ext_mod(source="velocity", target="volume", intensity="1.", cc=None):
    extra = '<V name="ccNumber" value="%d"/>' % cc if cc is not None else ""
    return ('<K2_ExtMod index="0" version="1.0"><Targets><Target index="0">'
            '<V name="target" value="%s"/><V name="intensity" value="%s"/></Target></Targets>'
            '<V name="source" value="%s"/><V name="bypass" value="no"/>%s</K2_ExtMod>'
            % (target, intensity, source, extra))


def k2_zone(group=0, index=0, key=60, lo=None, hi=None, vel=(0, 127), root=60, vol="1.", pan="0.", tune="1.",
            start=0, end=0, loop=None, file="", frames=0, sample_el=None, slices=None, loop_count=0,
            loop_xfade=0, loop_tuning="1.", alt_loop=False, name=None):
    lo = key if lo is None else lo
    hi = key if hi is None else hi
    p = {"sampleStart": str(start), "sampleEnd": str(end), "lowVelocity": str(vel[0]), "highVelocity": str(vel[1]),
         "lowKey": str(lo), "highKey": str(hi), "rootKey": str(root), "zoneVolume": str(vol),
         "zonePan": str(pan), "zoneTune": str(tune)}
    x = '<K2_Zone index="%d" groupIdx="%d" version="0.92"%s><Parameters>' % (
        index, group, ' name="%s"' % html.escape(name, quote=True) if name else '')
    for k, v in p.items():
        x += '<V name="%s" value="%s"/>' % (k, v)
    x += '</Parameters><Loops>'
    if loop:
        x += ('<Loop index="0"><V name="loopStart" value="%d"/><V name="loopLength" value="%d"/>'
              '<V name="mode" value="%s"/><V name="xfadeLength" value="%s"/><V name="loopCount" value="%d"/>'
              '<V name="loopTuning" value="%s"/><V name="alternatingLoop" value="%s"/></Loop>'
              % (loop[0], loop[1], loop[2], loop_xfade, loop_count, loop_tuning,
                 "yes" if alt_loop else "no"))
    x += '</Loops><Sample>'
    if sample_el is None:
        x += ('<V name="file_ex2" value="%s"/><V name="file_pbn" value="@"/>'
              '<V name="numFrames" value="%d"/><V name="numChannels" value="1"/>'
              '<V name="sampleRate" value="%d"/>' % (file, frames, RATE))
    else:
        x += sample_el
    x += '</Sample>'
    x += '<Slices>'
    for i, pos in enumerate(slices or ()):
        flags = 0
        if isinstance(pos, tuple):
            if len(pos) >= 3:
                idx, val, flags = pos
            else:
                idx, val = pos
        else:
            idx, val = i, pos
        x += '<Slice index="%d"><V name="pos" value="%d"/><V name="flags" value="%d"/></Slice>' % (idx, val, flags)
    x += '</Slices></K2_Zone>'
    return x


def write_k2(path, xml):
    raw = zlib.compress(xml, 6)
    path.write_bytes(bytes.fromhex("1290a87f") + bytes(0xA6) + raw)
    return path


def wav_bytes(data, rate=RATE):
    """A 16-bit mono WAV of float samples, as the embedded sample chunks of a K3 monolith store it."""
    pcm = np.clip(np.round(np.asarray(data) * 32767.0), -32768, 32767).astype("<i2").tobytes()
    fmt = struct.pack("<HHIIHH", 1, 1, rate, rate * 2, 2, 16)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(pcm)) + pcm
    return b"RIFF" + struct.pack("<I", len(body)) + body


def write_k3_monolith(path, xml, wavs):
    """An old Kontakt 3 monolith: header, embedded RIFF WAVs, then the zlib-compressed K2 XML at the end."""
    path.write_bytes(bytes.fromhex("1290a87f") + bytes(0xA6) + b"".join(wavs) + zlib.compress(xml, 6))
    return path


def write_k1(path, xml):
    """A Kontakt 1 NKI: 0x24-byte header (magic 5e e5 6e b3) then zlib-compressed NiSS XML."""
    raw = zlib.compress(xml.encode("utf-8"), 6)
    header = bytes.fromhex("5ee56eb3") + struct.pack("<IHHIIIIII", 0x24, 0x50, 2, 0, 0, 1, 1700000000, 0, 0)
    assert len(header) == 0x24
    path.write_bytes(header + raw)
    return path


# ---- modern containers ----

def block64(payload):
    return struct.pack("<Q", len(payload) + 8) + payload


def u16(v):
    return struct.pack("<H", v)


def u32(v):
    return struct.pack("<I", v)


def i32(v):
    return struct.pack("<i", v)


def f32(v):
    return struct.pack("<f", v)


def utf16(s):
    return u32(len(s)) + s.encode("utf-16le")


def ascii_u32(s):
    return u32(len(s)) + s.encode("ascii")


def dsin_chain(entries):
    """entries is a list of (type, data) from outermost to terminator; type 1 is the terminator."""
    if not entries:
        return b""
    typ, data = entries[0]
    rest = dsin_chain(entries[1:])
    payload = b"DSIN" + u32(typ) + u32(1) + (rest if typ != 1 else b"") + data
    return block64(payload)


def hsin_item(payload, chunks, children=()):
    # header: version, hsin, 1, 0, uuid
    body = u32(1) + b"hsin" + u32(1) + u32(0) + bytes(16) + dsin_chain(chunks) + u32(1) + u32(len(children))
    for idx, typ, child_payload in children:
        body += u32(idx) + b"4KIN" + u32(typ) + block64(child_payload)
    return body


def fastlz_literals(data):
    """FastLZ level 1 encoding using only literal runs (decodes to data)."""
    out = bytearray()
    for at in range(0, len(data), 32):
        chunk = data[at:at + 32]
        out.append(len(chunk) - 1)
        out += chunk
    return bytes(out)


def pchunk(cid, body, version=None):
    return u16(cid) + u32(len(body)) + body


def structured(version, pub, priv=b"", children=b""):
    return b"\x01" + u16(version) + u32(len(priv)) + priv + u32(len(pub)) + pub + u32(len(children)) + children


def array(chunks, ref=False):
    out = u32(len(chunks))
    for c in chunks:
        if ref:
            out += u32(c[0])
            out += c[1]
        else:
            out += c
    return out


def fixed_array(items, slots=16):
    """items: list of (slot, id, public_data), version 0x10 so no slot count follows; present flag per slot."""
    out = b"\x00" + u16(0x10)
    by = {s: (i, d) for s, i, d in items}
    for s in range(slots):
        if s in by:
            i, dd = by[s]
            out += b"\x01" + u16(i) + u32(len(dd)) + dd
        else:
            out += b"\x00"
    return out


def internal_mod_blob(attack=10.0, hold=20.0, decay=100.0, sustain=0.5, release=50.0, intensity=1.0,
                      target="volume", source_name="ENV_AHDSR", source_index=0, flags=0x10,
                      curve=-0.332, ahd=False, dbd=None):
    # first modulated parameter; envelope block2 offsets 34..58
    b1 = u32(1) + ascii_u32(target) + f32(intensity) + u16(0xFFFF) + bytes([flags]) + struct.pack("<h", 0)
    b1 += ascii_u32(source_name + "_" + target.upper()) + b"\x00"   # description, no modulation shaper
    trailer_off = len(b1)
    b1 += bytes([1, 0, 1]) + bytes(5) + ascii_u32(source_name) + u32(source_index)
    assert len(b1) > trailer_off
    if dbd is not None:
        d1, br, d2 = dbd
        b2 = bytes(34) + f32(d1) + f32(br) + f32(d2) + bytes(20)
    else:
        b2 = bytes(34) + f32(curve) + f32(attack) + f32(decay) + f32(hold) + f32(release) + f32(sustain)
        b2 += bytes([1 if ahd else 0])
    assert len(b2) >= 59
    pub = b"\x01" + u16(0x80) + u32(len(b1)) + b1 + u32(0) + u32(len(b2)) + b2
    return pub


def internal_lfo_blob(target="pitch", wave=0, freq=1.0, delay=0.0, phase=0.0, intensity=1.0, flags=0x10,
                      source_name="LFO_SINE", description=None):
    b1 = u32(1) + ascii_u32(target) + f32(intensity) + u16(0xFFFF) + bytes([flags]) + struct.pack("<h", 0)
    b1 += ascii_u32(description or (source_name + "_" + target.upper())) + b"\x00"
    b1 += bytes([1, 0, 1]) + bytes(5) + ascii_u32(source_name) + u32(1)
    b2 = bytearray(56)
    struct.pack_into("<I", b2, 9, wave)
    struct.pack_into("<f", b2, 13, delay)
    struct.pack_into("<f", b2, 17, freq)
    struct.pack_into("<f", b2, 25, phase)
    pub = b"\x01" + u16(0x80) + u32(len(b1)) + b1 + u32(0) + u32(len(b2)) + bytes(b2)
    return pub


def shaper_blob(curve=None, table=None, active=True):
    if curve is not None:
        return bytes([2, 1 if active else 0, len(curve)]) + b"".join(
            struct.pack("<3f", x, y, slope) for x, y, slope in
            [(p[0], p[1], p[2] if len(p) > 2 else 0.0) for p in curve])
    if table is not None:
        return bytes([1, 1 if active else 0]) + b"".join(struct.pack("<f", v) for v in table)
    return b"\x00"


def external_mod_target_blob(target, intensity=1.0, flags=0x10, shaper=None, desc=None, prefix=b""):
    b = ascii_u32(target) + f32(intensity) + u16(0xFFFF) + bytes([flags]) + struct.pack("<h", 0)
    b += ascii_u32("VEL_VOLUME") if desc is None else desc
    b += prefix + (shaper if shaper is not None else b"\x00")
    return b


def external_mod_blob(source_type, target="volume", intensity=1.0, cc=None, flags=0x10, name="SRC",
                      shaper=None, desc=None, prefix=b""):
    # block: count, first modulated parameter, source
    blk = u32(1) + external_mod_target_blob(target, intensity, flags, shaper, desc, prefix)
    blk += ascii_u32(name) + u32(1) + u32(source_type)
    if source_type == 4:
        blk += bytes([cc if cc is not None else 1])
    pub = b"\x01\x00\x00" + u32(len(blk)) + blk
    return pub


def external_mod_multi_blob(targets, source_type, cc=None, name="SRC"):
    """targets: list of (target, intensity, flags, shaper), using one common source."""
    blk = u32(len(targets)) + b"".join(
        external_mod_target_blob(t, i, f, sh) for t, i, f, sh in targets)
    blk += ascii_u32(name) + u32(1) + u32(source_type)
    if source_type == 4:
        blk += bytes([cc if cc is not None else 1])
    return b"\x01\x00\x00" + u32(len(blk)) + blk


def start_criteria(mode, key_min=0, key_max=127, cycle=0):
    entry = b"\x00" + u16(0x70) + u32(mode) + u32(0) + u16(key_min) + u16(key_max) + u32(0)
    entry += u16(0) + u16(cycle) + bytes(34 - len(entry))
    return bytes([1]) + entry


def program_pub(name="Synth", volume=1.0, pan=0.0, tune=1.0, transpose=0, default_ks=0xFFFF, group_solo=0):
    p = utf16(name) + struct.pack("<d", 0.0) + struct.pack("<b", transpose)
    p += f32(volume) + f32(pan) + f32(tune)
    p += bytes([0, 127, 0, 127]) + u16(default_ks) + u32(0) * 4 + bytes([1 if group_solo else 0])
    p += u32(0) + utf16("-") + utf16("-") + utf16("-") + u16(0) * 3 + bytes(8)
    return p


def group_pub(name="g", volume=1.0, pan=0.0, tune=1.0, keytrack=1, reverse=0, release=0, voice=-1, muted=0, solo=0):
    p = utf16(name) + f32(volume) + f32(pan) + f32(tune)
    p += bytes([keytrack, reverse, release, 1]) + i32(0) + struct.pack("<h", -1) + i32(voice) + i32(6)
    p += bytes([muted, solo]) + i32(0)
    return p


def zone_pub(root_key=60, low_key=60, high_key=60, low_vel=1, high_vel=127, root_note=60, num_frames=0,
             filename_id=0, version=0x9C, zone_vol=1.0, zone_pan=0.0, zone_tune=1.0, sample_start=0, sample_end=0,
             fade_low_vel=0, fade_high_vel=0, fade_low_key=0, fade_high_key=0):
    p = u32(sample_start) + u32(sample_end) + u32(0)
    p += u16(low_vel) + u16(high_vel) + u16(low_key) + u16(high_key)
    p += u16(fade_low_vel) + u16(fade_high_vel) + u16(fade_low_key) + u16(fade_high_key)
    p += u16(root_key) + f32(zone_vol) + f32(zone_pan) + f32(zone_tune)
    if version >= 0x9A:
        p += b"\x00\x01" + u32(0xFFFFFFFF)
    p += u32(filename_id) + u32(2) + u32(RATE) + bytes([1]) + u32(num_frames) + u32(0x2C)
    if version <= 0x93:
        p += u32(0)
    p += u32(root_note) + f32(1.0) + b"\x00" + u32(num_frames * 2)
    return p


def loop_array(mode=1, start=0, length=0, count=0, alt=False):
    if not mode:
        return b"\x00\x00"
    rec = i32(mode) + u32(start) + u32(length) + u32(count) + bytes([1 if alt else 0]) + f32(1.0) + u32(0)
    return u16(1) + u16(0x60) + rec


def filelist_v2(paths, irs=()):
    def encode(p):
        segs = []
        parts = p.replace("\\", "/").split("/")
        for part in parts[:-1]:
            segs.append(b"\x02" + utf16(part))
        segs.append(b"\x04" + utf16(parts[-1]))
        return u32(len(segs)) + b"".join(segs)
    out = u16(2)
    out += u32(0)                                            # special files
    out += u32(len(paths))
    for p in paths:
        out += encode(p)
    out += b"\x00" * (len(paths) * 8)                       # timestamps + padding
    out += u32(0) * len(paths)                              # unknown per file
    out += u32(len(irs)) + b"".join(encode(p) for p in irs) # IR sample file list
    return out


# ---- Kontakt 4.2 compact/monolith preset chunks ----

def k42_header(comp_len, declen, monolith=False, patch_type=1):
    h = bytearray(0xDE)
    h[0:4] = bytes.fromhex("1290a87f")
    h[4:8] = u32(comp_len)
    h[8:10] = u16(0x110)
    h[10:14] = u32(0xea37631a)
    h[14:16] = u16(patch_type)
    h[16:20] = bytes([0xff, 2, 2, 4])
    h[20:24] = b"4noK"
    h[42:46] = u32(1 if monolith else 0)
    h[0xBA:0xBE] = u32(declen)
    return bytes(h)


def filelist_k5_v3(paths, irs=(), stem="Test"):
    def encode(p):
        segs = []
        parts = p.replace("\\", "/").split("/")
        for part in parts[:-1]:
            segs.append(b"\x02" + utf16(part))
        segs.append(b"\x04" + utf16(parts[-1]))
        return u32(len(segs)) + b"".join(segs)
    entries = [stem + ".nkr", stem + ".nki"] + list(irs) + list(paths)
    out = u16(3)
    out += u32(len(entries) + 1)                            # one sentinel slot
    out += b"\x00" * 8
    for p in entries:
        out += encode(p) + b"\x00" * 28
    out += b"\x00" * 24
    return out


def filelist_k42(paths, irs=()):
    def encode(p):
        parts = p.replace("\\", "/").split("/")
        segs = b""
        for part in parts[:-1]:
            segs += b"\x02" + utf16(part)
        segs += b"\x04" + utf16(parts[-1])
        return u32(len(parts)) + segs
    out = u32(0)                                            # special files
    out += u32(len(paths))
    for p in paths:
        out += encode(p)
    out += u32(0) + u32(0)                                  # two empty lists
    out += u32(len(irs)) + b"".join(encode(p) for p in irs) # list 4: IR samples
    out += u32(0)
    return out


def k42_stream(name="Compact", prog_vol=1.0, transpose=0, groups=(), zones=(), files=(), irs=()):
    gchunks = [structured(0x90, gp, b"", gc) for gp, gc in groups]
    zchunks = [(gi, structured(0x93, zp, b"", zc)) for gi, zp, zc in zones]
    children = pchunk(0x33, array(gchunks)) + pchunk(0x34, array(zchunks, ref=True))
    prog = pchunk(0x28, structured(0x80, program_pub(name, volume=prog_vol, transpose=transpose), b"", children))
    return prog + pchunk(0x3D, filelist_k42(list(files), irs))


def k42_standalone(stream):
    comp = fastlz_literals(stream)
    return k42_header(len(comp), len(stream)) + comp


def _k42_entry_len(name):
    return 8 + 2 * (len(name) + 1)


def _k42_entry(name, typ, stored):
    nm = name.encode("utf-16le") + b"\x00\x00"
    return u16(8 + len(nm)) + u32(stored) + u16(typ) + nm


def _k42_table(entries):
    return u32(0x5e70ac54) + u16(0x110) + u32(0) + u32(0xff) + u32(len(entries)) + u32(0) + b"".join(entries)


def _k42_patch_payload(inner):
    return u32(0x4916e63c) + u16(0x110) + u32(0) + u32(0xff) + u32(1) + b"\x00" + u32(len(inner)) + u32(0) + inner


def _k42_sample_payload(wav):
    return (u32(0x16ccf80a) + u16(0x110) + u32(0) + u32(0xff) + u32(1) + b"\x00" +
            u32(len(wav)) + u32(0) + u32(0) + wav)


def k42_monolith(inner, samples, patch_name="Packed.nki", patch_type=1):
    """Wrap a standalone compact NKI in a compact monolith with one folder per sample path prefix."""
    folders = {}
    for rel, wav in samples:
        folder, base = rel.rsplit("/", 1) if "/" in rel else ("", rel)
        folders.setdefault(folder, []).append((base, wav))
    root_names = list(folders) + [patch_name]
    root_size = 22 + sum(_k42_entry_len(n) for n in root_names)
    child_sizes = {f: 22 + sum(_k42_entry_len(base) for base, _ in items) for f, items in folders.items()}
    child_off = 0xDE + root_size
    child_offsets = {}
    for folder, items in folders.items():
        child_offsets[folder] = child_off
        child_off += child_sizes[folder]
    payload_off = child_off
    patch_payload = _k42_patch_payload(inner)
    patch_off = payload_off
    payload_off += len(patch_payload)
    sample_offsets = {}
    sample_payloads = []
    for folder, items in folders.items():
        for base, wav in items:
            sample_offsets[(folder, base)] = payload_off
            payload = _k42_sample_payload(wav)
            sample_payloads.append(payload)
            payload_off += len(payload)
    root_entries = [_k42_entry(f, 1, child_offsets[f]) for f in folders]
    root_entries.append(_k42_entry(patch_name, 3, patch_off))
    root = _k42_table(root_entries)
    children = b""
    for folder, items in folders.items():
        entries = [_k42_entry(base, 2, sample_offsets[(folder, base)] ^ 0x1f4e0c8d) for base, _ in items]
        children += _k42_table(entries)
    outer = k42_header(struct.unpack_from("<I", inner, 4)[0], struct.unpack_from("<I", inner, 0xBA)[0], True,
                       patch_type=patch_type)
    return outer + root + children + patch_payload + b"".join(sample_payloads)


def k42_script_slot(source=None, desc="", records=()):
    """One script slot from a compact program's private block: version 0x60, source length, source,
    7 flag bytes, two length-prefixed description strings, saved persistent records, trailing flag."""
    if source is None:
        return u16(0x60) + u32(0xFFFFFFFF) + bytes(7) + u32(0xFFFFFFFF) + u32(0xFFFFFFFF) + u32(0) + b"\x00"
    sb = source.encode("utf-8") if isinstance(source, str) else source
    db = desc.encode("utf-8") if isinstance(desc, str) else desc
    out = u16(0x60) + u32(len(sb)) + sb + b"\x01" + bytes(6)
    out += u32(len(db)) + db + u32(len(db)) + db
    out += u32(len(records))
    for rec in records:
        rb = rec.encode("utf-8") if isinstance(rec, str) else rec
        out += u32(len(rb)) + rb
    return out + b"\x00"


def k42_scripted_program(name="Scripted", groups=(), zones=(), source=None, desc="", records=(), prog_extra=b""):
    gchunks = []
    for g in groups:
        gp, gc = g[:2]
        gpriv = g[2] if len(g) > 2 else b""
        gchunks.append(structured(0x90, gp, gpriv, gc))
    zchunks = [(gi, structured(0x93, zp, b"", zc)) for gi, zp, zc in zones]
    children = prog_extra + pchunk(0x33, array(gchunks)) + pchunk(0x34, array(zchunks, ref=True))
    slots = k42_script_slot(source, desc, records) + k42_script_slot() * 4
    priv = bytes(66) + slots + bytes(15)
    return structured(0x80, program_pub(name), priv, children)


def k42_scripted_stream(name="Scripted", groups=(), zones=(), files=(), source=None, desc="", records=(),
                        prog_extra=b"", irs=()):
    prog = pchunk(0x28, k42_scripted_program(name, groups, zones, source, desc, records, prog_extra))
    return prog + pchunk(0x3D, filelist_k42(list(files), irs))


def k42_program_struct(name, prog_vol=1.0, transpose=0, groups=(), zones=()):
    gchunks = [structured(0x90, gp, b"", gc) for gp, gc in groups]
    zchunks = [(gi, structured(0x93, zp, b"", zc)) for gi, zp, zc in zones]
    children = pchunk(0x33, array(gchunks)) + pchunk(0x34, array(zchunks, ref=True))
    return structured(0x80, program_pub(name, volume=prog_vol, transpose=transpose), b"", children)


def k42_nkm_stream(programs, files):
    """A compact Kontakt 5 multi stream: a BANK with a slot list holding one PROGRAM_CONTAINER per slot,
    plus the shared FILENAME_LIST."""
    containers = []
    for prog in programs:
        plist = u32(1) + prog
        cont_children = pchunk(0x2B, bytes(22)) + pchunk(0x36, plist)
        containers.append(pchunk(0x29, structured(0x50, bytes(12), bytes(29), cont_children)))
    mask = 0
    for i in range(len(containers)):
        mask |= 1 << i
    slots = struct.pack("<Q", mask) + b"".join(containers)
    bank_pub = f32(1.0) + f32(1.0) + u32(0) + utf16("Multi")
    bank_children = pchunk(0x3E, bytes(16)) + pchunk(0x37, slots)
    return pchunk(0x03, structured(0x71, bank_pub, b"\x00\x00\x01" + u32(0), bank_children)) + \
        pchunk(0x3D, filelist_k42(list(files)))


# ---- NI FC MTD single-file containers ----

FC_MTD_MAGIC = b"/\\ NI FC MTD  /\\"
FC_TOC_MAGIC = b"/\\ NI FC TOC  /\\"


def fc_toc(entries):
    """One FC TOC table: entries are (name, revision, data)."""
    rs = 0x280
    total = sum(len(d) for _, _, d in entries)
    header = bytearray(rs)
    header[0:4] = u32(1)
    header[4:8] = u32(0)
    header[8:16] = struct.pack("<Q", 0xf0f0f0f0f0f0f0f0)
    header[0x10:0x14] = u32(len(entries))
    header[0x14:0x18] = u32(0)
    header[0x18:0x20] = struct.pack("<Q", total)
    header[0x20:0x30] = FC_TOC_MAGIC
    records = []
    rel = 0
    for i, (name, rev, data) in enumerate(entries):
        rec = bytearray(rs)
        rec[0:8] = struct.pack("<Q", rel)
        rec[8:12] = u32(i + 1)
        rec[12:16] = u32(rev)
        nb = name.encode("utf-16le")
        rec[0x20:0x20 + len(nb)] = nb
        records.append(bytes(rec))
        rel += len(data)
    sentinel = bytearray(rs)
    sentinel[0:8] = struct.pack("<Q", total)
    sentinel[8:16] = struct.pack("<Q", 0xf1f1f1f1f1f1f1f1)
    sentinel[0x20:0x30] = FC_TOC_MAGIC
    return bytes(header) + b"".join(records) + bytes(sentinel) + b"".join(d for _, _, d in entries)


def fc_mtd(tocs):
    header = bytearray(0x100)
    header[0:16] = FC_MTD_MAGIC
    header[0x84:0x88] = u32(2)
    header[0x90:0x94] = u32(1)
    header[0x94:0x98] = u32(0)
    return bytes(header) + b"".join(tocs)


def preset_note(lib, f, preset, key, vel=100, n=24000):
    out = (ctypes.c_float * (2 * n))()
    nv = lib.smp_sf_test_note(f, preset, key, vel, float(OUT), n, -1, out)
    assert nv >= 0
    return np.frombuffer(out, dtype=np.float32).reshape(n, 2).copy(), nv


def write_k5_nki(path, name="Synth", groups=(), zones=(), files=(), encrypt=False, compressed=True, prog_vol=1.0,
                 stream_table=None, script=None, banked=False, raw_script=None, raw_records=(), raw_scripts=(),
                 raw_script_block=None, prog_extra=b"", irs=(), filelist_v3=False, prog_priv=b""):
    """groups: (group chunks children bytes, group public[, group private bytes]); zones: (group_index, public,
    children); files: paths. stream_table (65536 bytes) encrypts the compressed subtree stream with the library's
    resource table. script: embedded KSP source text (in a synthetic PAR_SCRIPT-like chunk). banked: wrap the
    program in a BANK/SLOT_LIST/PROGRAM_CONTAINER/PROGRAM_LIST like some newer instruments. raw_script/raw_records:
    an uncompiled PAR_SCRIPT (0x06) child with its saved persistent variable records. prog_extra: extra raw
    program child chunks (e.g. saved engine effect arrays)."""
    g_chunks = []
    for i, g in enumerate(groups):
        gp, children_xml = g[:2]
        gpriv = g[2] if len(g) > 2 else b""
        g_chunks.append(structured(0x96, gp, gpriv, children_xml))
    z_chunks = []
    for zi in zones:
        gi, zp, children = zi[:3]
        zpriv = zi[3] if len(zi) > 3 else b""
        z_chunks.append((gi, structured(0x9C, zp, zpriv, children)))
    prog_children = prog_extra + pchunk(0x33, array(g_chunks)) + pchunk(0x34, array(z_chunks, ref=True))
    if raw_script is not None:
        rb = raw_script.encode("utf-8") if isinstance(raw_script, str) else raw_script
        extra = b""
        for rec in raw_records:
            r = rec.encode("utf-8") if isinstance(rec, str) else rec
            extra += u32(len(r)) + r
        pub = b"\x60\x00" + u32(len(rb)) + rb + extra
        prog_children += pchunk(0x06, b"\x00" + pub)
    for src, recs in raw_scripts:
        rb = src.encode("utf-8") if isinstance(src, str) else src
        extra = b""
        for rec in recs:
            r = rec.encode("utf-8") if isinstance(rec, str) else rec
            extra += u32(len(r)) + r
        pub = b"\x60\x00" + u32(len(rb)) + rb + extra
        prog_children += pchunk(0x06, b"\x00" + pub)
    if raw_script_block is not None:
        src, desc, title, recs = raw_script_block
        rb = src.encode("utf-8") if isinstance(src, str) else src
        db = desc.encode("utf-8") if isinstance(desc, str) else desc
        tb = title.encode("utf-8") if isinstance(title, str) else title
        extra = bytes(7) + u32(len(db)) + db + u32(len(tb)) + tb + u32(len(recs))
        for rec in recs:
            r = rec.encode("utf-8") if isinstance(rec, str) else rec
            extra += u32(len(r)) + r
        pub = b"\x60\x00" + u32(len(rb)) + rb + extra
        prog_children += pchunk(0x06, b"\x00" + pub)
    fl = pchunk(0x4B, filelist_k5_v3(list(files), irs, stem=name) if filelist_v3 else filelist_v2(list(files), irs))
    if banked:
        prog_struct = structured(0x95, program_pub(name, volume=prog_vol), prog_priv, prog_children)
        plist = u32(1) + prog_struct
        container = pchunk(0x29, structured(0x50, b"\x00" * 12, b"", pchunk(0x2B, b"") +
                                                           pchunk(0x36, plist)))
        slots = pchunk(0x37, u32(1) + u32(0) + container)
        bank = pchunk(0x03, structured(0x71, b"\x00" * 42, b"", slots))
        preset = bank + fl
    else:
        prog = pchunk(0x28, structured(0x95, program_pub(name, volume=prog_vol), prog_priv, prog_children))
        preset = prog + fl
    if script is not None:
        sb = script.encode("utf-8") if isinstance(script, str) else script
        preset += pchunk(0x2A, b"1234567" + u32(len(sb)) + sb)
    preset_data = u32(1) + u32(1) + u32(1) + u32(len(preset)) + u32(0) + preset + u32(0) + u32(0x8565620D)
    inner_item_payload = hsin_item(b"", [(109, preset_data), (1, b"\x01\x00\x00\x00")], [])
    inner = block64(inner_item_payload)
    if compressed:
        c = fastlz_literals(inner)
        if stream_table is not None:
            c = bytes(b ^ stream_table[i & 0xFFFF] for i, b in enumerate(c))
        sub = u32(1) + b"\x01" + u32(len(inner)) + u32(len(c)) + c
    else:
        sub = u32(1) + b"\x00" + inner
    enc = 1 if (encrypt or stream_table is not None) else 0
    child_chunks = [(116, b"\x01\x00\x00\x00" + bytes([enc])), (115, sub), (1, b"\x01\x00\x00\x00")]
    child = hsin_item(b"", child_chunks, [])
    top = hsin_item(b"", [(118, b"\x00" * 8 + b"\x01\x00\x00\x00\x01\x00\x00\x00"), (106, b"\x01\x00\x00\x00\x01\x00\x00\x00"), (1, b"\x01\x00\x00\x00")],
                    [(0, 3, child)])
    path.write_bytes(block64(top))
    return path


def _k5_script_block(source, desc, title, recs):
    rb = source.encode("utf-8") if isinstance(source, str) else source
    db = desc.encode("utf-8") if isinstance(desc, str) else desc
    tb = title.encode("utf-8") if isinstance(title, str) else title
    extra = bytes(7) + u32(len(db)) + db + u32(len(tb)) + tb + u32(len(recs))
    for rec in recs:
        r = rec.encode("utf-8") if isinstance(rec, str) else rec
        extra += u32(len(r)) + r
    return b"\x60\x00" + u32(len(rb)) + rb + extra


def _k5_program_chunk(name, groups=(), zones=(), raw_script=None, raw_records=(), raw_script_block=None):
    g_chunks = [structured(0x96, g[0], g[2] if len(g) > 2 else b"", g[1]) for g in groups]
    z_chunks = [(gi, structured(0x9C, zp, b"", zc)) for gi, zp, zc in zones]
    prog_children = pchunk(0x33, array(g_chunks)) + pchunk(0x34, array(z_chunks, ref=True))
    if raw_script is not None:
        rb = raw_script.encode("utf-8") if isinstance(raw_script, str) else raw_script
        extra = b""
        for rec in raw_records:
            r = rec.encode("utf-8") if isinstance(rec, str) else rec
            extra += u32(len(r)) + r
        pub = b"\x60\x00" + u32(len(rb)) + rb + extra
        prog_children += pchunk(0x06, b"\x00" + pub)
    if raw_script_block is not None:
        pub = _k5_script_block(*raw_script_block)
        prog_children += pchunk(0x06, b"\x00" + pub)
    return structured(0x95, program_pub(name), b"", prog_children)


def write_k5_nkm(path, programs, files=()):
    """A modern multi (.nkm): BANK -> SLOT_LIST (an 8-byte slot bit mask and one PROGRAM_CONTAINER per set
    bit) around one or more programs sharing one FILENAME_LIST."""
    containers = []
    for pr in programs:
        prog = _k5_program_chunk(pr["name"], pr.get("groups", ()), pr.get("zones", ()),
                                 pr.get("raw_script"), pr.get("raw_records", ()), pr.get("raw_script_block"))
        plist = u32(1) + prog
        containers.append(pchunk(0x29, structured(0x50, b"\x00" * 12, b"",
                                                  pchunk(0x2B, b"") + pchunk(0x36, plist))))
    mask = (1 << len(containers)) - 1
    slots = pchunk(0x37, struct.pack("<Q", mask) + b"".join(containers))
    bank = pchunk(0x03, structured(0x71, b"\x00" * 42, b"",
                                   pchunk(0x3E, bytes(16)) + slots))
    preset = bank + pchunk(0x4B, filelist_v2(list(files)))
    preset_data = u32(1) + u32(1) + u32(1) + u32(len(preset)) + u32(0) + preset + u32(0) + u32(0x8565620D)
    inner_item_payload = hsin_item(b"", [(109, preset_data), (1, b"\x01\x00\x00\x00")], [])
    inner = block64(inner_item_payload)
    c = fastlz_literals(inner)
    sub = u32(1) + b"\x01" + u32(len(inner)) + u32(len(c)) + c
    child_chunks = [(116, b"\x01\x00\x00\x00\x00"), (115, sub), (1, b"\x01\x00\x00\x00")]
    child = hsin_item(b"", child_chunks, [])
    top = hsin_item(b"", [(118, b"\x00" * 8 + b"\x01\x00\x00\x00\x01\x00\x00\x00"),
                          (106, b"\x01\x00\x00\x00\x01\x00\x00\x00"), (1, b"\x01\x00\x00\x00")],
                    [(0, 3, child)])
    path.write_bytes(block64(top))
    return path


def make_ncw(samples, rate=48000, bits=16, stereo=False, mid_side=False, as_float=False, delta=False):
    """PCM samples (interleaved if stereo) in 16-bit ints, as a raw/truncated or delta-block NCW file."""
    n = len(samples) // (2 if stereo else 1)
    ch = 2 if stereo else 1
    vals = [int(v) for v in samples]
    if stereo and mid_side:
        left = vals[0::2]; right = vals[1::2]
        vals = []
        for l, r in zip(left, right):
            vals += [(l + r) // 2, (l - r) // 2]
    if stereo and as_float:
        # float bits of samples
        pass
    nb = (n + 511) // 512
    blocks = []
    for b in range(nb):
        group = b""
        for c in range(ch):
            data = []
            for k in range(512):
                i = b * 512 + k
                j = i * ch + c
                data.append(vals[j] if j < len(vals) else 0)
            if as_float:
                fb = b"".join(struct.pack("<f", v / 32768.0) for v in data)
                hdr = struct.pack(">I", 0x160C9A3E) + i32(0) + struct.pack("<h", 0) + u16(2) + u32(0)
                group += hdr + fb
            elif delta:
                vals16 = [max(-32768, min(32767, v)) for v in data]
                deltas = [vals16[i + 1] - vals16[i] for i in range(511)] + [0]
                payload = b"".join(struct.pack("<h", v) for v in deltas)
                hdr = struct.pack(">I", 0x160C9A3E) + i32(vals16[0]) + struct.pack("<h", bits) + u16(1 if mid_side else 0) + u32(0)
                group += hdr + payload
            else:
                payload = b"".join(struct.pack("<h", max(-32768, min(32767, v))) for v in data)
                hdr = struct.pack(">I", 0x160C9A3E) + i32(0) + struct.pack("<h", -bits) + u16(1 if mid_side else 0) + u32(0)
                group += hdr + payload
        blocks.append(group)
    offs = [0]
    for b in blocks:
        offs.append(offs[-1] + len(b))
    table = b"".join(u32(o) for o in offs)
    dataoff = 120 + len(table)
    hdr = bytes.fromhex("01a89ed631010000") + u16(ch) + u16(32 if as_float else bits) + u32(rate) + u32(n)
    hdr += u32(120) + u32(dataoff) + u32(offs[-1]) + bytes(88)
    return hdr + table + b"".join(blocks)


def test_nki_old_mapping_envelope_loop_and_playback(lib, tmp_path):
    write_wav(tmp_path / "a.wav", sine(RATE // 2, 440.0))
    write_wav(tmp_path / "b.wav", sine(RATE // 2, 660.0))
    g0 = k2_group(0, "main", {"volume": "0.5", "pan": "-0.5"},
                  criteria=[k2_start("always", None)],
                  intmods=[k2_env_mod("volume", attack=10, hold=20, decay=100, sustain=0.5, release=50)],
                  extmods=[k2_ext_mod("velocity", "volume", "0.4"),
                           k2_ext_mod("pitchBend", "pitch", "0.1666666667")])
    g1 = k2_group(1, "rr", {"volume": "1.", "pan": "0."}, criteria=[k2_start("cycle_round_robin", 1)])
    g2 = k2_group(2, "rr2", {"volume": "1.", "pan": "0."}, criteria=[k2_start("cycle_round_robin", 0)])
    g3 = k2_group(3, "muted", {"muted": "yes"})
    g4 = k2_group(4, "rev", {"reverse": "yes"})
    g5 = k2_group(5, "ks", {"volume": "1."}, criteria=[k2_start("on_key", None, key_min=24, key_max=25)])
    groups = [g0, g1, g2, g3, g4, g5]
    zones = [
        k2_zone(0, 0, key=60, lo=60, hi=64, root=60, vol="0.5", pan="0.", start=100, frames=RATE // 2,
                file=k2path("Samples", "a.wav")),
        k2_zone(0, 1, key=72, lo=72, hi=76, root=72, vel=(10, 127), loop=(1000, 2000, "until_end"),
                frames=RATE // 2, file=k2path("Samples", "b.wav")),
        k2_zone(1, 2, key=70, lo=70, hi=70, root=70, frames=RATE // 2, file=k2path("Samples", "a.wav")),
        k2_zone(2, 3, key=70, lo=70, hi=70, root=70, frames=RATE // 2, file=k2path("Samples", "b.wav")),
        k2_zone(3, 4, key=66, root=66, frames=RATE // 2, file=k2path("Samples", "a.wav")),
        k2_zone(4, 5, key=67, root=67, frames=RATE // 2, file=k2path("Samples", "a.wav")),
        k2_zone(5, 6, key=62, root=62, frames=RATE // 2, file=k2path("Samples", "a.wav")),
        k2_zone(5, 7, key=64, root=64, frames=RATE // 2, loop=(200, 500, "until_release"),
                file=k2path("Samples", "b.wav")),
    ]
    xml = k2_xml("Grand", "0.80", {"volume": "0.5", "pan": "0.", "tune": "0.", "transpose": "0",
                                   "defaultKeyKeySwitch": "24"}, groups, zones)
    p = write_k2(tmp_path / "Grand.nki", xml)
    f = opened(lib, str(p))
    try:
        assert presets(lib, f) == [(0, 0, "Grand")]
        r = regions(lib, f, 0)
        assert [(x.lokey, x.hikey) for x in r] == [(60, 64), (72, 76), (70, 70), (70, 70), (67, 67), (62, 62), (64, 64)]
        a = r[0]
        assert (a.lokey, a.hikey, a.lovel, a.hivel, a.gen[58]) == (60, 64, 1, 127, 60)
        assert a.gen[48] == 450                                  # 0.5 * 0.5 * 0.5 = -18 dB
        assert a.gen[17] == -250                                 # group -0.5 = -50% (SF2 pan units)
        assert a.gen[0] == 100                                   # sampleStart
        assert abs(a.gen[34] - 1200 * math.log2(0.010)) <= 1
        assert abs(a.gen[35] - 1200 * math.log2(0.020)) <= 1
        assert abs(a.gen[36] - 1200 * math.log2(0.100)) <= 1
        assert abs(a.gen[37] - round(-200 * math.log10(0.5))) <= 1
        assert abs(a.gen[38] - 1200 * math.log2(0.050)) <= 1
        assert a.cond.amp_veltrack == 100 and a.cond.amp_velcurve is not None
        assert abs(a.cond.amp_velcurve[64] - (64 / 127) ** (3 * 0.4)) < 1e-4
        b = r[1]
        assert b.lovel == 10 and b.gen[54] == 1
        assert b.gen[2] + 32768 * b.gen[45] == 1000
        assert b.gen[3] + 32768 * b.gen[50] == 3000
        assert r[2].cond.seq_len == 2 and r[2].cond.seq_pos == 2    # rr group 1, overlapping group 2 at pos 1
        assert r[3].cond.seq_len == 2 and r[3].cond.seq_pos == 1
        # group 3 is muted and left out; group 4 is reversed and plays its zone backwards
        assert len(r) == 7
        assert r[4].cond.reverse == 1
        assert r[-2].cond.sw_lokey == 24 and r[-2].cond.sw_hikey == 25 and r[-2].cond.sw_last == 24
        assert r[-2].cond.sw_default == 24
        assert r[-1].gen[54] == 3                              # until_release -> loop_sustain
        assert r[-1].gen[2] + 32768 * r[-1].gen[45] == 200
        assert r[-1].gen[3] + 32768 * r[-1].gen[50] == 700
        walk(lib, f)
        n, first = ignored(lib, f)
        assert n == 0, (n, first)
        assert lib.smp_sf_problem(f) in (None, b"")
        x, nv = note(lib, f, 60)
        assert nv == 1 and abs(peak_hz(x[4000:20000, 0], OUT) - 440) < 6
        x, nv = note(lib, f, 72)
        assert nv == 1 and abs(peak_hz(x[4000:20000, 0], OUT) - 660) < 6
    finally:
        lib.smp_sf_close(f)


def test_nki_k1_niss_mapping_envelope_mods_loop_and_playback(lib, tmp_path):
    """Kontakt 1 NiSS XML maps program/group/zone values, old 0..1 panning, envelopes, external mods,
    loops and sample paths; its envelope times and velocity depth match Kontakt 2 semantics."""
    write_wav(tmp_path / "a.wav", sine(RATE // 2, 440.0))
    xml = '''<?xml version="1.0"?>
<NiSS_Program index="0" name="Old Kontakt" version="0.50">
  <Parameters>
    <V name="midiChannel" value="0"/>
    <V name="transpose" value="0"/>
    <V name="masterVolume" value="0.5"/>
    <V name="masterPan" value="0.5"/>
    <V name="masterTune" value="1"/>
    <V name="lowVelocity" value="1"/>
    <V name="highVelocity" value="127"/>
    <V name="lowKey" value="0"/>
    <V name="highKey" value="127"/>
  </Parameters>
  <Groups>
    <NiSS_Group index="0" name="g" version="0.60">
      <Parameters>
        <V name="volume" value="0.5"/>
        <V name="pan" value="0.75"/>
        <V name="tune" value="1.0"/>
        <V name="keyTracking" value="yes"/>
        <V name="reverse" value="no"/>
        <V name="releaseTrigger" value="no"/>
        <V name="m_bMuted" value="no"/>
        <V name="m_bSolo" value="no"/>
        <V name="voiceGroup" value="-1"/>
      </Parameters>
      <GroupStart>
        <StartCriteria index="0" version="0.70"/>
        <StartCriteria index="1" version="0.70"/>
      </GroupStart>
      <IntModulators>
        <NiSS_IntMod index="0" version="0.50">
          <V name="target" value="volume"/>
          <V name="intensity" value="1"/>
          <V name="bypass" value="no"/>
          <Envelope type="ahdsr" version="0.60">
            <V name="atkCurving" value="0"/>
            <V name="attack" value="10.0"/>
            <V name="hold" value="20.0"/>
            <V name="decay" value="100.0"/>
            <V name="sustain" value="0.5"/>
            <V name="release" value="50.0"/>
          </Envelope>
        </NiSS_IntMod>
        <NiSS_IntMod index="1" version="0.50">
          <V name="target" value="filterCutoff"/>
          <V name="intensity" value="0.0"/>
          <V name="bypass" value="no"/>
          <Envelope type="ahdsr" version="0.60"/>
        </NiSS_IntMod>
      </IntModulators>
      <ExtModulators>
        <NiSS_ExtMod index="0" version="0.80">
          <V name="target" value="volume"/>
          <V name="intensity" value="0.4"/>
          <V name="bypass" value="no"/>
          <V name="source" value="velocity"/>
        </NiSS_ExtMod>
        <NiSS_ExtMod index="1" version="0.80">
          <V name="target" value="pitch"/>
          <V name="intensity" value="0.16666667"/>
          <V name="bypass" value="no"/>
          <V name="source" value="pitchBend"/>
        </NiSS_ExtMod>
      </ExtModulators>
      <FXFilter version="0.60">
        <V name="type" value="lp2pole"/>
        <V name="bypass" value="no"/>
        <V name="cutoff" value="0.983333"/>
        <V name="resonance" value="0.0"/>
      </FXFilter>
    </NiSS_Group>
  </Groups>
  <Zones>
    <NiSS_Zone index="0" groupIdx="0" version="0.60">
      <Parameters>
        <V name="sampleStart" value="100"/>
        <V name="sampleEnd" value="0"/>
        <V name="lowVelocity" value="0"/>
        <V name="highVelocity" value="127"/>
        <V name="lowKey" value="60"/>
        <V name="highKey" value="64"/>
        <V name="fadeLowVelo" value="0"/>
        <V name="fadeHighVelo" value="0"/>
        <V name="fadeLowKey" value="0"/>
        <V name="fadeHighKey" value="0"/>
        <V name="rootKey" value="60"/>
        <V name="zoneVolume" value="0.5"/>
        <V name="zonePan" value="0.5"/>
        <V name="zoneTune" value="1.0"/>
      </Parameters>
      <Loops>
        <Loop index="0">
          <V name="loopStart" value="1000"/>
          <V name="loopLength" value="2000"/>
          <V name="mode" value="until_release"/>
          <V name="xfadeLength" value="0"/>
          <V name="loopTuning" value="1."/>
          <V name="alternatingLoop" value="no"/>
        </Loop>
      </Loops>
      <Sample>
        <V name="file" value="a.wav"/>
      </Sample>
    </NiSS_Zone>
  </Zones>
</NiSS_Program>'''
    p = write_k1(tmp_path / "Old.nki", xml)
    f = opened(lib, str(p))
    try:
        assert presets(lib, f) == [(0, 0, "Old Kontakt")]
        r = regions(lib, f, 0)
        assert len(r) == 1
        a = r[0]
        assert (a.lokey, a.hikey, a.lovel, a.hivel, a.gen[58]) == (60, 64, 1, 127, 60)
        assert a.gen[48] == 450
        assert a.gen[17] == 250
        assert a.gen[0] == 100
        assert a.gen[54] == 3
        assert a.gen[2] + 32768 * a.gen[45] == 1000
        assert a.gen[3] + 32768 * a.gen[50] == 3000
        assert abs(a.gen[34] - 1200 * math.log2(0.010)) <= 1
        assert abs(a.gen[35] - 1200 * math.log2(0.020)) <= 1
        assert abs(a.gen[36] - 1200 * math.log2(0.100)) <= 1
        assert abs(a.gen[38] - 1200 * math.log2(0.050)) <= 1
        assert abs(a.gen[37] - round(-200 * math.log10(0.5))) <= 1
        assert a.cond.amp_veltrack == 100 and a.cond.amp_velcurve is not None
        assert abs(a.cond.amp_velcurve[64] - (64 / 127) ** (3 * 0.4)) < 1e-4
        walk(lib, f)
        n, first = ignored(lib, f)
        assert n == 0, (n, first)
        assert lib.smp_sf_problem(f) in (None, b"")
        x, nv = note(lib, f, 60)
        assert nv == 1 and abs(peak_hz(x[4000:20000, 0], OUT) - 440) < 6
    finally:
        lib.smp_sf_close(f)


def test_nki_k1_damage(lib, tmp_path):
    write_wav(tmp_path / "a.wav", sine(RATE // 4, 440.0))
    xml = ('<?xml version="1.0"?><NiSS_Program index="0" name="Dmg" version="0.50"><Parameters>'
           '<V name="masterVolume" value="1"/><V name="masterPan" value="0.5"/><V name="masterTune" value="1"/>'
           '</Parameters><Groups><NiSS_Group index="0" name="g" version="0.60"><Parameters>'
           '<V name="volume" value="1"/><V name="pan" value="0.5"/></Parameters></NiSS_Group></Groups>'
           '<Zones><NiSS_Zone index="0" groupIdx="0" version="0.60"><Parameters>'
           '<V name="rootKey" value="60"/><V name="lowKey" value="60"/><V name="highKey" value="60"/>'
           '<V name="zoneVolume" value="1"/><V name="zonePan" value="0.5"/><V name="zoneTune" value="1"/>'
           '</Parameters><Loops/><Sample><V name="file" value="a.wav"/></Sample></NiSS_Zone></Zones>'
           '</NiSS_Program>')
    raw = write_k1(tmp_path / "Good.nki", xml).read_bytes()
    p = tmp_path / "Dmg.nki"
    variants = [raw[:k] for k in (4, 0x10, 0x23, 0x24, 0x26, len(raw) - 1)]
    rng = random.Random(17)
    for _ in range(24):
        b = bytearray(raw)
        for _ in range(rng.randint(1, 6)):
            b[rng.randrange(len(b))] = rng.randrange(256)
        variants.append(bytes(b))
    for v in variants:
        p.write_bytes(v)
        f, err = sf_open(lib, p)
        if f:
            walk(lib, f)
            ignored(lib, f)
            lib.smp_sf_close(f)
        else:
            assert err


def test_nki_old_k3_monolith_embedded_samples(lib, tmp_path):
    """A Kontakt 3 monolith keeps its WAV samples inside the NKI before the trailing zlib XML; the XML's sample
    names map to the embedded chunks in order (including repeated references to one sample)."""
    # two chunks; the first is used twice in the XML, the second once
    w1 = wav_bytes(sine(RATE // 2, 440.0))
    w2 = wav_bytes(sine(RATE // 2, 660.0))
    groups = [k2_group(0, "g")]
    zones = [
        k2_zone(0, 0, key=60, lo=60, hi=60, root=60, frames=RATE // 2, file=k2path("Samples", "one.wav")),
        k2_zone(0, 1, key=61, lo=61, hi=61, root=60, frames=RATE // 2, file=k2path("Samples", "one.wav")),
        k2_zone(0, 2, key=72, lo=72, hi=72, root=72, frames=RATE // 2, file=k2path("Samples", "two.wav")),
    ]
    xml = k2_xml("Monolith", groups=groups, zones=zones)
    p = write_k3_monolith(tmp_path / "Monolith.nki", xml, [w1, w2])
    f, err = sf_open(lib, p)
    assert f, err
    try:
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
        r = regions(lib, f, 0)
        assert len(r) == 3
        x, nv = note(lib, f, 60)
        assert nv == 1 and abs(peak_hz(x[2000:20000, 0], OUT) - 440.0) < 10.0
        x, nv = note(lib, f, 72)
        assert nv == 1 and abs(peak_hz(x[2000:20000, 0], OUT) - 660.0) < 10.0
    finally:
        lib.smp_sf_close(f)


def test_nki_zone_loop_count_stops_after_repeats(lib, tmp_path):
    """A modern zone loop chunk's loop count is applied when the zone plays: after that many repeats the loop
    leaves off at its end instead of repeating forever."""
    n = 2000
    write_wav(tmp_path / "a.wav", 0.25 * np.sin(2 * np.pi * 440.0 * np.arange(n) / RATE))
    nki = write_k5_nki(tmp_path / "LoopCount.nki", name="LoopCount",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n, filename_id=0),
                               pchunk(0x39, loop_array(1, 0, n, 2)))],
                       files=["a.wav"])
    f = opened(lib, str(nki))
    try:
        x = note(lib, f, 60, n=24000)[0][:, 0]
        early = float(np.sqrt(np.mean(np.square(x[500:3000]))))
        late = float(np.sqrt(np.mean(np.square(x[15000:23000]))))
        assert early > 0.01
        assert late < 0.001
    finally:
        lib.smp_sf_close(f)


def test_nki_zone_alternating_loop_reverses_direction(lib, tmp_path):
    """A modern zone loop chunk marked alternating ping-pongs its loop region."""
    n = 2000
    write_wav(tmp_path / "a.wav", np.linspace(-0.5, 0.5, n, dtype=np.float64))
    nki = write_k5_nki(tmp_path / "AltLoop.nki", name="AltLoop",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n, filename_id=0),
                               pchunk(0x39, loop_array(1, 0, n, 0, alt=True)))],
                       files=["a.wav"])
    f = opened(lib, str(nki))
    try:
        x = note(lib, f, 60, n=24000)[0][:, 0]
        late = x[5000:15000]
        d = np.diff(late)
        assert float(np.mean(d > 1e-5)) > 0.25
        assert float(np.mean(d < -1e-5)) > 0.25
    finally:
        lib.smp_sf_close(f)


def test_nki_zone_key_and_velocity_fades_shape_playback(lib, tmp_path):
    """Kontakt zone fade ranges become SFZ key/velocity crossfades and attenuate notes across the fade."""
    n = RATE // 2
    write_wav(tmp_path / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(tmp_path / "Fades.nki", name="Fades",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=60, high_key=72, low_vel=1, high_vel=127,
                                           fade_high_key=4, fade_high_vel=20,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"])
    f = opened(lib, str(nki))
    try:
        r = regions(lib, f, 0)[0]
        assert (r.cond.xfout_lokey, r.cond.xfout_hikey) == (68, 72)
        assert (r.cond.xfout_lovel, r.cond.xfout_hivel) == (107, 127)
        rms = lambda x: float(np.sqrt(np.mean(np.square(x))))
        full = rms(note(lib, f, 66, vel=60)[0][:8000])
        mid = rms(note(lib, f, 70, vel=60)[0][:8000])
        edge = rms(note(lib, f, 72, vel=60)[0][:8000])
        assert full > 0.01
        assert 0.4 * full < mid < 0.9 * full
        assert edge < 1e-4
    finally:
        lib.smp_sf_close(f)


def test_nki_k42_compact_external_samples(lib, tmp_path):
    """Kontakt 4.2 compact NKIs hold a FastLZ-compressed chunk stream; groups, envelopes, external
    modulators, zones, loops and the sample file list all map like their old XML equivalents."""
    write_wav(tmp_path / "sine.wav", sine(RATE // 2, 440.0))
    gchildren = pchunk(0x3B, fixed_array([(0, 0x0D, internal_mod_blob(10, 20, 100, 0.5, 50))]))
    gchildren += pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(0, "volume", 0.4)),
        (1, 0x0C, external_mod_blob(1, "pitch", 0.1666666667)),
    ], slots=32))
    stream = k42_stream(
        "Compact42", prog_vol=0.5,
        groups=[(group_pub("g", volume=0.5, pan=0.25), gchildren)],
        zones=[
            (0, zone_pub(root_key=60, low_key=60, high_key=64, num_frames=RATE // 2, filename_id=0,
                         version=0x93, zone_vol=0.5), pchunk(0x39, loop_array(0))),
            (0, zone_pub(root_key=72, low_key=72, high_key=72, num_frames=RATE // 2, filename_id=0,
                         version=0x93), pchunk(0x39, loop_array(1, 1000, 2000))),
        ],
        files=["sine.wav"])
    p = tmp_path / "Compact.nki"
    p.write_bytes(k42_standalone(stream))
    f = opened(lib, str(p))
    try:
        assert presets(lib, f) == [(0, 0, "Compact42")]
        r = regions(lib, f, 0)
        assert len(r) == 2
        a, b = r
        assert (a.lokey, a.hikey, a.lovel, a.hivel, a.gen[58]) == (60, 64, 1, 127, 60)
        assert a.gen[48] == 450
        assert a.gen[17] == 125
        assert abs(a.gen[34] - 1200 * math.log2(0.010)) <= 1
        assert abs(a.gen[35] - 1200 * math.log2(0.020)) <= 1
        assert abs(a.gen[36] - 1200 * math.log2(0.100)) <= 1
        assert abs(a.gen[38] - 1200 * math.log2(0.050)) <= 1
        assert abs(a.gen[37] - round(-200 * math.log10(0.5))) <= 1
        assert a.cond.amp_veltrack == 100 and a.cond.amp_velcurve is not None
        assert abs(a.cond.amp_velcurve[64] - (64 / 127) ** (3 * 0.4)) < 1e-4
        assert b.gen[54] == 1
        assert b.gen[2] + 32768 * b.gen[45] == 1000
        assert b.gen[3] + 32768 * b.gen[50] == 3000
        walk(lib, f)
        n, first = ignored(lib, f)
        assert n == 0, (n, first)
        assert lib.smp_sf_problem(f) in (None, b"")
        x, nv = note(lib, f, 60)
        assert nv == 1 and abs(peak_hz(x[4000:20000, 0], OUT) - 440) < 6
    finally:
        lib.smp_sf_close(f)


def test_nki_k42_compact_monolith_embedded_samples(lib, tmp_path):
    """A Kontakt 4.2 compact monolith wraps a compact NKI plus embedded WAV samples in a table; the
    instrument's file list names map to the embedded samples extracted through the cache."""
    n = RATE // 4
    inner = k42_standalone(k42_stream(
        "Packed", groups=[(group_pub("g"), b"")],
        zones=[
            (0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0, version=0x93),
             pchunk(0x39, loop_array(0))),
            (0, zone_pub(root_key=72, low_key=72, high_key=72, num_frames=n, filename_id=1, version=0x93),
             pchunk(0x39, loop_array(0))),
        ],
        files=["Samples/one.wav", "Samples/two.wav"]))
    outer = k42_monolith(inner, [
        ("Samples/one.wav", wav_bytes(sine(n, 440.0))),
        ("Samples/two.wav", wav_bytes(sine(n, 660.0))),
    ])
    p = tmp_path / "Packed.nki"
    p.write_bytes(outer)
    f, err = sf_open(lib, p)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Packed")]
        r = regions(lib, f, 0)
        assert len(r) == 2
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
        x, nv = note(lib, f, 60)
        assert nv == 1 and abs(peak_hz(x[2000:10000, 0], OUT) - 440) < 10
        x, nv = note(lib, f, 72)
        assert nv == 1 and abs(peak_hz(x[2000:10000, 0], OUT) - 660) < 10
    finally:
        lib.smp_sf_close(f)


def test_nki_k42_compact_damage_and_missing_sample(lib, tmp_path):
    """Missing samples in a compact NKI are reported, and truncated or corrupted compact files are refused
    without crashing."""
    wav = tmp_path / "a.wav"
    write_wav(wav, sine(RATE // 4, 440.0))
    raw = k42_standalone(k42_stream(
        "Dmg", groups=[(group_pub("g"), b"")],
        zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=RATE // 4, filename_id=0,
                            version=0x93), pchunk(0x39, loop_array(0)))],
        files=["a.wav"]))
    p = tmp_path / "Dmg.nki"
    p.write_bytes(raw)
    wav.unlink()
    f, err = sf_open(lib, p)
    assert not f and "Missing 1 sample (first: a.wav)" in err, err
    write_wav(wav, sine(RATE // 4, 440.0))
    rng = random.Random(7)
    variants = [raw[:n] for n in (4, 20, 0x50, 0xDD, 0xDE, 0xE0, len(raw) - 1)]
    for _ in range(30):
        b = bytearray(raw)
        for _ in range(rng.randint(1, 6)):
            b[rng.randrange(len(b))] = rng.randrange(256)
        variants.append(bytes(b))
    for v in variants:
        p.write_bytes(v)
        f, err = sf_open(lib, p)
        if f:
            walk(lib, f); ignored(lib, f)
            lib.smp_sf_close(f)
        else:
            assert err


def test_nki_k42_compact_nkm_multi_monolith(lib, tmp_path):
    """A compact multi (.nkm) monolith holds embedded samples and a BANK with a slot list; each program
    becomes a preset and shares the multi's sample file list."""
    n = RATE // 4
    progs = [
        k42_program_struct(
            "Multi A",
            groups=[(group_pub("ga"), b"")],
            zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0,
                                version=0x93), pchunk(0x39, loop_array(0)))]),
        k42_program_struct(
            "Multi B",
            groups=[(group_pub("gb"), b"")],
            zones=[(0, zone_pub(root_key=72, low_key=72, high_key=72, num_frames=n, filename_id=1,
                                version=0x93), pchunk(0x39, loop_array(0)))]),
    ]
    stream = k42_nkm_stream(progs, ["Samples/one.wav", "Samples/two.wav"])
    comp = fastlz_literals(stream)
    inner = k42_header(len(comp), len(stream), patch_type=0) + comp
    outer = k42_monolith(inner, [
        ("Samples/one.wav", wav_bytes(sine(n, 440.0))),
        ("Samples/two.wav", wav_bytes(sine(n, 660.0))),
    ], patch_name="Multi.nkm", patch_type=0)
    p = tmp_path / "Multi.nkm"
    p.write_bytes(outer)
    f, err = sf_open(lib, p)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Multi A"), (0, 1, "Multi B")]
        ra = regions(lib, f, 0)
        rb = regions(lib, f, 1)
        assert [(x.lokey, x.hikey, x.gen[58]) for x in ra] == [(60, 60, 60)]
        assert [(x.lokey, x.hikey, x.gen[58]) for x in rb] == [(72, 72, 72)]
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
        x, nv = preset_note(lib, f, 0, 60)
        assert nv == 1 and abs(peak_hz(x[2000:12000, 0], OUT) - 440) < 10
        y, nv = preset_note(lib, f, 1, 72)
        assert nv == 1 and abs(peak_hz(y[2000:12000, 0], OUT) - 660) < 10
    finally:
        lib.smp_sf_close(f)


def test_nki_k42_compact_nkm_multi_external_samples(lib, tmp_path):
    """A compact multi without a monolith resolves its FILENAME_LIST samples next to the .nkm."""
    (tmp_path / "Samples").mkdir()
    n = RATE // 4
    write_wav(tmp_path / "Samples" / "one.wav", sine(n, 440.0))
    write_wav(tmp_path / "Samples" / "two.wav", sine(n, 660.0))
    progs = [
        k42_program_struct(
            "Ext A",
            groups=[(group_pub("ga"), b"")],
            zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0,
                                version=0x93), pchunk(0x39, loop_array(0)))]),
        k42_program_struct(
            "Ext B",
            groups=[(group_pub("gb"), b"")],
            zones=[(0, zone_pub(root_key=72, low_key=72, high_key=72, num_frames=n, filename_id=1,
                                version=0x93), pchunk(0x39, loop_array(0)))]),
    ]
    stream = k42_nkm_stream(progs, ["Samples/one.wav", "Samples/two.wav"])
    comp = fastlz_literals(stream)
    p = tmp_path / "MultiExt.nkm"
    p.write_bytes(k42_header(len(comp), len(stream), patch_type=0) + comp)
    f = opened(lib, str(p))
    try:
        assert presets(lib, f) == [(0, 0, "Ext A"), (0, 1, "Ext B")]
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
        x, nv = preset_note(lib, f, 0, 60)
        assert nv == 1 and abs(peak_hz(x[2000:12000, 0], OUT) - 440) < 10
        y, nv = preset_note(lib, f, 1, 72)
        assert nv == 1 and abs(peak_hz(y[2000:12000, 0], OUT) - 660) < 10
    finally:
        lib.smp_sf_close(f)


def test_nki_k42_compact_script_and_persistent_record(lib, tmp_path):
    """A compact Kontakt 4.2 program keeps its script slots in the private block; the source is compiled
    and its saved persistent records are restored."""
    (tmp_path / "Samples").mkdir()
    n = RATE // 2
    write_wav(tmp_path / "Samples" / "one.wav", sine(n, 440.0))
    source = """{ Compiled on test }
declare $off
on init
  read_persistent_var($off)
end on
on note
  ignore_event($EVENT_ID)
  play_note($EVENT_NOTE + $off, $EVENT_VELOCITY, 0, -1)
end on
"""
    stream = k42_scripted_stream(
        "Scripted K42",
        groups=[(group_pub("g"), b"")],
        zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, num_frames=n, filename_id=0, version=0x93),
                pchunk(0x39, loop_array(0)))],
        files=["Samples/one.wav"], source=source, desc="Transpose", records=["$off 12"])
    comp = fastlz_literals(stream)
    p = tmp_path / "Scripted.nki"
    p.write_bytes(k42_header(len(comp), len(stream)) + comp)
    f = opened(lib, str(p))
    try:
        assert presets(lib, f) == [(0, 0, "Scripted K42")]
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
    finally:
        lib.smp_sf_close(f)
    s = lib.smp_synth_new(float(OUT), 256)
    assert s
    try:
        err = ctypes.create_string_buffer(1024)
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 0\nsf_used 0:0\n' % p).encode()
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        wav = tmp_path / "scripted_k42.wav"
        events = "midi 144 60 100 0\nmidi 128 60 0 4800\n"
        assert lib.smp_synth_render_test(s, events.encode(), 12000, 256, str(wav).encode(), 0) == 0
        x, rate = sf.read(str(wav), dtype="float32", always_2d=True)
        assert rate == OUT
        assert abs(peak_hz(x[2000:12000, 0], OUT) - 880.0) < 15.0
    finally:
        lib.smp_synth_free(s)


def test_nki_fc_mtd_container_embedded_ncw_and_latest_revision(lib, tmp_path):
    """An NI FC MTD single-file container embeds an hsin instrument and NCW samples across FC TOCs; the
    newest instrument revision wins and its missing samples resolve to the embedded entries."""
    n = RATE // 4
    one = make_ncw([int(round(v * 20000)) for v in sine(n, 440.0)], rate=RATE, bits=16)
    wrong = make_ncw([int(round(v * 20000)) for v in sine(n, 660.0)], rate=RATE, bits=16)
    oldp = write_k5_nki(
        tmp_path / "rev0.nki", name="WrongRev", groups=[(group_pub("g"), b"")],
        zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0),
                pchunk(0x39, loop_array(0)))],
        files=["Samples/wrong.ncw"])
    newp = write_k5_nki(
        tmp_path / "rev1.nki", name="Kalimba", groups=[(group_pub("g"), b"")],
        zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0),
                pchunk(0x39, loop_array(0)))],
        files=["Samples/one.ncw"])
    toc1 = fc_toc([("one.ncw", 0, one), ("wrong.ncw", 0, wrong), ("patch.nki", 0, oldp.read_bytes())])
    toc2 = fc_toc([("patch.nki", 1, newp.read_bytes())])
    p = tmp_path / "Kalimba.nki"
    p.write_bytes(fc_mtd([toc1, toc2]))
    f = opened(lib, str(p))
    try:
        assert presets(lib, f) == [(0, 0, "Kalimba")]
        r = regions(lib, f, 0)
        assert len(r) == 1 and (r[0].lokey, r[0].hikey, r[0].gen[58]) == (60, 60, 60)
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
        x, nv = note(lib, f, 60)
        assert nv == 1 and abs(peak_hz(x[2000:12000, 0], OUT) - 440) < 10
    finally:
        lib.smp_sf_close(f)


def test_nki_fc_mtd_damage(lib, tmp_path):
    n = RATE // 8
    ncw = make_ncw([int(round(v * 20000)) for v in sine(n, 440.0)], rate=RATE, bits=16)
    inner = write_k5_nki(
        tmp_path / "good.nki", name="Good", groups=[(group_pub("g"), b"")],
        zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0),
                pchunk(0x39, loop_array(0)))],
        files=["Samples/a.ncw"])
    raw = fc_mtd([fc_toc([("a.ncw", 0, ncw), ("patch.nki", 0, inner.read_bytes())])])
    p = tmp_path / "Dmg.nki"
    variants = [raw[:k] for k in (4, 0x80, 0x100, 0x140, len(raw) - 1)]
    rng = random.Random(11)
    for _ in range(24):
        b = bytearray(raw)
        for _ in range(rng.randint(1, 6)):
            b[rng.randrange(len(b))] = rng.randrange(256)
        variants.append(bytes(b))
    for v in variants:
        p.write_bytes(v)
        f, err = sf_open(lib, p)
        if f:
            walk(lib, f)
            ignored(lib, f)
            lib.smp_sf_close(f)
        else:
            assert err


def test_nki_old_refusals_and_damage(lib, tmp_path):
    write_wav(tmp_path / "a.wav", sine(RATE // 4, 440.0))
    p = tmp_path / "bad.nki"
    p.write_bytes(b"not an nki at all" * 10)
    f, err = sf_open(lib, p)
    assert not f and "bad.nki" in err and "Kontakt" in err, err
    missing = write_k2(p, k2_xml("M", groups=[k2_group(0)], zones=[k2_zone(0, 0, file=k2path("Samples", "gone.wav"))]))
    f, err = sf_open(lib, missing)
    assert not f and "Missing 1 sample (first: gone.wav)" in err, err
    good = k2_xml("G", groups=[k2_group(0)], zones=[k2_zone(0, 0, file=k2path("Samples", "a.wav"))])
    raw = bytes.fromhex("1290a87f") + bytes(0xA6) + zlib.compress(good)
    rng = random.Random(3)
    variants = [raw[:n] for n in (4, 20, 0xAA, len(raw) - 1)]
    for _ in range(40):
        b = bytearray(raw)
        for _ in range(rng.randint(1, 8)):
            b[rng.randrange(len(b))] = rng.randrange(256)
        variants.append(bytes(b))
    for v in variants:
        p.write_bytes(v)
        f, err = sf_open(lib, p)
        if f:
            walk(lib, f); ignored(lib, f)
            lib.smp_sf_close(f)
        else:
            assert err


def test_nki_modern_mapping_ncw_and_compression(lib, tmp_path):
    samp = tmp_path / "Samples"
    samp.mkdir()
    n = RATE // 2
    x1 = sine(n, 440.0)
    x2 = sine(n, 660.0)
    # a stereo mid/side raw NCW and a plain WAV, so both the decoder and probing are used
    left = sine(n, 330.0); right = sine(n, 550.0)
    st = np.empty(2 * n, dtype=np.int16)
    st[0::2] = np.round(left * 20000); st[1::2] = np.round(right * 20000)
    (samp / "a.ncw").write_bytes(make_ncw(st.tolist(), rate=RATE, bits=16, stereo=True, mid_side=True, delta=True))
    write_wav(samp / "b.wav", x2)
    g0_children = (pchunk(0x3B, fixed_array([(0, 0x0D, internal_mod_blob(20, 30, 100, 0.4, 200))]))
                   + pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(0, "volume", 0.5)),
                                               (1, 0x0C, external_mod_blob(1, "pitch", 0.1666666667))]))
                   + pchunk(0x38, start_criteria(3, cycle=0)))
    g1_children = pchunk(0x38, start_criteria(3, cycle=1))
    groups = [
        (group_pub("A", volume=1.0, pan=0.0, tune=1.0), g0_children),
        (group_pub("B", volume=1.0, pan=0.0, tune=1.0), g1_children),
        (group_pub("Muted", muted=1), b""),
    ]
    zones = [
        (0, zone_pub(root_key=62, low_key=60, high_key=64, num_frames=n, filename_id=0, zone_vol=1.0, zone_pan=0.0), pchunk(0x39, loop_array(1, 1000, 2000))),
        (1, zone_pub(root_key=62, low_key=60, high_key=64, num_frames=n, filename_id=1, zone_vol=1.0, zone_pan=0.0), pchunk(0x39, loop_array(3))),
        (2, zone_pub(root_key=62, low_key=62, high_key=62, num_frames=n, filename_id=0), pchunk(0x39, loop_array(0))),
    ]
    p = write_k5_nki(tmp_path / "Synth.nki", name="Synth", groups=groups, zones=zones,
                     files=["Samples/a.ncw", "Samples/b.wav"], prog_vol=0.5)
    f, err = sf_open(lib, p)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Synth")]
        r = regions(lib, f, 0)
        # the stereo NCW sample becomes a left and a right region; the WAV is one; the muted group has none
        assert len(r) == 3
        a, b = r[0], r[2]
        assert [(x.lokey, x.hikey, x.cond.seq_len, x.cond.seq_pos, x.gen[58]) for x in r] == \
            [(60, 64, 2, 1, 62), (60, 64, 2, 1, 62), (60, 64, 2, 2, 62)]
        assert (a.lokey, a.hikey, a.lovel, a.hivel, a.gen[58]) == (60, 64, 1, 127, 62)
        assert a.gen[48] == 150                                  # program volume 0.5 = -6 dB
        assert a.cond.seq_len == 2 and a.cond.seq_pos == 1 and b.cond.seq_pos == 2
        assert a.gen[54] == 1 and b.cond.one_shot == 1
        assert a.gen[2] + 32768 * a.gen[45] == 1000 and a.gen[3] + 32768 * a.gen[50] == 3000
        assert abs(a.gen[34] - 1200 * math.log2(0.020)) <= 1
        assert abs(a.gen[36] - 1200 * math.log2(0.100)) <= 1
        assert abs(a.gen[38] - 1200 * math.log2(0.200)) <= 1
        assert abs(a.gen[37] - round(-200 * math.log10(0.4))) <= 1
        assert a.cond.amp_velcurve is not None
        assert abs(a.cond.amp_velcurve[64] - (64 / 127) ** (3 * 0.5)) < 1e-4
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
    finally:
        lib.smp_sf_close(f)
    # a plain one-group instrument plays the stereo NCW sample and the WAV sample at their roots
    playgroups = [(group_pub("Play"), b"")]
    playzones = [
        (0, zone_pub(root_key=62, low_key=62, high_key=62, num_frames=n, filename_id=0), pchunk(0x39, loop_array(0))),
        (0, zone_pub(root_key=62, low_key=64, high_key=64, num_frames=n, filename_id=1), pchunk(0x39, loop_array(0))),
    ]
    pp = write_k5_nki(tmp_path / "Play.nki", name="Play", groups=playgroups, zones=playzones,
                      files=["Samples/a.ncw", "Samples/b.wav"])
    fp, err = sf_open(lib, pp)
    assert fp, err
    try:
        x, nv = note(lib, fp, 62)
        w = x[4000:20000]
        assert abs(peak_hz(w[:, 0], OUT) - 330) < 8 and abs(peak_hz(w[:, 1], OUT) - 550) < 8, (nv,)
        x2v, nv = note(lib, fp, 64)
        assert abs(peak_hz(x2v[4000:20000, 0], OUT) - 660 * 2 ** (2 / 12)) < 8
    finally:
        lib.smp_sf_close(fp)


def test_nki_modern_nkm_multi(lib, tmp_path):
    """A modern multi (.nkm): its slot list is an 8-byte bit mask over PROGRAM_CONTAINERs, each program
    becomes a preset, and all programs share the multi's FILENAME_LIST samples."""
    (tmp_path / "Samples").mkdir()
    n = RATE // 4
    write_wav(tmp_path / "Samples" / "one.wav", sine(n, 440.0))
    write_wav(tmp_path / "Samples" / "two.wav", sine(n, 660.0))
    p = write_k5_nkm(tmp_path / "Stack.nkm", [
        dict(name="Part A", groups=[(group_pub("A"), b"")],
             zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0),
                     pchunk(0x39, loop_array(0)))]),
        dict(name="Part B", groups=[(group_pub("B"), b"")],
             zones=[(0, zone_pub(root_key=72, low_key=72, high_key=72, num_frames=n, filename_id=1),
                     pchunk(0x39, loop_array(0)))]),
    ], files=["Samples/one.wav", "Samples/two.wav"])
    f, err = sf_open(lib, p)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Part A"), (0, 1, "Part B")]
        assert len(regions(lib, f, 0)) == 1 and len(regions(lib, f, 1)) == 1
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
        x, nv = preset_note(lib, f, 0, 60)
        assert nv >= 1 and abs(peak_hz(x[2000:12000, 0], OUT) - 440) < 10
        y, nv = preset_note(lib, f, 1, 72)
        assert nv >= 1 and abs(peak_hz(y[2000:12000, 0], OUT) - 660) < 10
    finally:
        lib.smp_sf_close(f)


def test_nki_library_root_relative_sample_path(lib, tmp_path):
    """A Kontakt 8 factory layout: the NKI is in Instruments/ and the file list uses a library-root-relative
    path to a sample in a sibling Samples/ folder several levels above the NKI."""
    root = tmp_path / "Content" / "Presets" / "Lib"
    inst = root / "Instruments"
    samp = root / "Samples" / "Sub"
    inst.mkdir(parents=True)
    samp.mkdir(parents=True)
    n = RATE // 4
    write_wav(samp / "a.wav", sine(n, 440.0))
    p = write_k5_nki(inst / "Lib.nki", name="Lib", groups=[(group_pub("G"), b"")],
                     zones=[(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0),
                             pchunk(0x39, loop_array(0)))],
                     files=["Content/Presets/Lib/Samples/Sub/a.wav"])
    f, err = sf_open(lib, p)
    assert f, err
    try:
        assert lib.smp_sf_problem(f) in (None, b"")
        assert len(regions(lib, f, 0)) == 1
        x, nv = note(lib, f, 60)
        assert nv >= 1 and abs(peak_hz(x[2000:12000, 0], OUT) - 440.0) < 10.0
    finally:
        lib.smp_sf_close(f)


def test_nki_modern_uncompressed_and_encrypted(lib, tmp_path):
    write_wav(tmp_path / "a.wav", sine(RATE // 4, 440.0))
    groups = [(group_pub("A"), b"")]
    zones = [(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=RATE // 4, filename_id=0), pchunk(0x39, loop_array(0)))]
    p = write_k5_nki(tmp_path / "Plain.nki", name="Plain", groups=groups, zones=zones, files=["a.wav"], compressed=False)
    f, err = sf_open(lib, p)
    assert f, err
    try:
        r = regions(lib, f, 0)
        assert len(r) == 1 and r[0].gen[58] == 60 and lib.smp_sf_problem(f) in (None, b"")
    finally:
        lib.smp_sf_close(f)
    e = write_k5_nki(tmp_path / "Locked.nki", name="Locked", groups=groups, zones=zones, files=["a.wav"], encrypt=True)
    f, err = sf_open(lib, e)
    assert not f and "encrypted" in err.lower() and "protected" in err.lower(), err


# ---- Kontakt snapshots (.nksn) ----

SNAP_INACTIVE = 1000000


def snap_state(gvols, gpans, muted, records):
    """The 0x4f state blob: each group's block with its config (volume, pan, mute flag for the previous group),
    then the script's persistent variables as length-prefixed ASCII records."""
    state = bytearray()
    ng = len(gvols)
    for k in range(ng):
        cfg = bytearray(102)
        cfg[0] = 1 if k > 0 and muted[k - 1] else 0
        cfg[2:4] = u16(3)
        cfg[4:8] = f32(gvols[k])
        cfg[8:12] = f32(gpans[k])
        cfg[12:16] = f32(0.0)
        cfg[16:20] = bytes([1, 0, 0, 0])
        cfg[36:50] = bytes([1, 0x25, 0, 0x30, 0, 0, 0, 1, 0x50, 0, 0x16, 0, 0, 0])
        state += cfg
    state += bytes(8)
    for name, vals in records:
        s = name if vals is None else name + " " + " ".join(str(v) for v in vals)
        b = s.encode("ascii")
        state += u32(len(b)) + b
    return bytes(state)


def snap_records(hf=(), vc=(), inst_states=(1, 1), ks_number=36, dynamics=500000, table=None,
                 noise=None, reverb=None):
    """The script variables for a synthetic snapshot. hf/vc: slot dicts with art, start, end, rel_start, rel_end,
    rr, min_kr, max_kr, ks, vmin, vmax, vol, pan, pitch (only art and the ranges need naming)."""
    recs = []
    for pfx, slots in (("hf", hf), ("vc", vc)):
        keys = ("art", "start", "end", "rel_start", "rel_end", "rr", "min_kr", "max_kr")
        defs = (SNAP_INACTIVE, -1, -1, -1, -1, 0, 0, 127)
        arrays = {k: [d] * 6 for k, d in zip(keys, defs)}
        ks_vals = [24] * 6; vmin_vals = [1] * 6; vmax_vals = [127] * 6
        vols = [15000] * 6; pans = [0] * 6; pits = [0] * 6
        for i, sl in enumerate(slots):
            for k in keys:
                if k in sl: arrays[k][i] = sl[k]
            for nm, arr, dflt in (("ks", ks_vals, 24), ("vmin", vmin_vals, 1), ("vmax", vmax_vals, 127),
                                  ("vol", vols, 15000), ("pan", pans, 0), ("pitch", pits, 0)):
                if nm in sl: arr[i] = sl[nm]
        for k in keys:
            recs.append(("%%%s_active_%s" % (pfx, {"art": "arts", "start": "start_groups", "end": "end_groups",
                      "rel_start": "rel_start_groups", "rel_end": "rel_end_groups", "rr": "rr_count",
                      "min_kr": "min_kr", "max_kr": "max_kr"}[k]), arrays[k]))
        recs.append(("%%%s_art_vols" % pfx, vols))
        recs.append(("%%%s_art_pan" % pfx, pans))
        recs.append(("%%%s_art_pitch" % pfx, pits))
        for i in range(6):
            recs.append(("$builder_%s_ks_ks_%d" % (pfx, i + 1), [ks_vals[i]]))
            recs.append(("$builder_%s_ks_min_%d" % (pfx, i + 1), [vmin_vals[i]]))
            recs.append(("$builder_%s_ks_max_%d" % (pfx, i + 1), [vmax_vals[i]]))
    recs.append(("%inst_states", list(inst_states)))
    recs.append(("$ks_number", [ks_number]))
    recs.append(("$home_dynamics", [dynamics]))
    if noise is not None:
        recs.append(("$home_noise", [noise]))
    if reverb is not None:
        recs.append(("$home_reverb", [reverb]))
    if table is not None:
        recs.append(("%table", table))
    return recs


def write_nksn(path, state):
    """A snapshot HSIN container: a clear ENCRYPTION_ITEM, a FastLZ subtree with a PRESET_CHUNK_ITEM holding
    the 0x4f state chunk."""
    preset = pchunk(0x4F, state)
    preset_data = u32(1) + u32(1) + u32(1) + u32(len(preset)) + u32(0) + preset + u32(0) + u32(0x8565620D)
    inner_item = hsin_item(b"", [(109, preset_data), (1, b"\x01\x00\x00\x00")], [])
    inner = block64(inner_item)
    c = fastlz_literals(inner)
    sub = u32(1) + b"\x01" + u32(len(inner)) + u32(len(c)) + c
    child_chunks = [(116, b"\x01\x00\x00\x00\x00"), (115, sub), (1, b"\x01\x00\x00\x00")]
    child = hsin_item(b"", child_chunks, [])
    top = hsin_item(b"", [(118, b"\x00" * 8 + b"\x01\x00\x00\x00\x01\x00\x00\x00"),
                          (106, b"\x01\x00\x00\x00\x01\x00\x00\x00"), (1, b"\x01\x00\x00\x00")],
                    [(0, 3, child)])
    path.write_bytes(block64(top))
    return path


def test_nki_snapshots_as_presets(lib, tmp_path):
    """An NKI with Snapshots/Test/Default.nksn and Empty.nksn: the snapshots become presets; the script's
    articulation slot gives keyswitch, velocity, round robin, release groups, volume, pan, dynamics and mutes."""
    libdir = tmp_path / "Library"
    (libdir / "Instruments").mkdir(parents=True)
    (libdir / "Snapshots" / "Test").mkdir(parents=True)
    write_wav(libdir / "Instruments" / "a.wav", sine(RATE // 4, 440.0))
    ng = 6
    groups = []
    for gi in range(ng):
        children = pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(0, "volume", 0.5))]))
        groups.append((group_pub("G%d" % gi, volume=1.0), children))
    zones = []
    for gi in range(ng):
        zp = zone_pub(root_key=48, low_key=40, high_key=64, low_vel=1, high_vel=127, num_frames=RATE // 4, filename_id=0)
        zones.append((gi, zp, pchunk(0x39, loop_array(0))))
    nki = write_k5_nki(libdir / "Instruments" / "Test.nki", name="Snap Test", groups=groups, zones=zones, files=["a.wav"])
    slot = dict(art=35, start=0, end=3, rel_start=4, rel_end=5, rr=1, min_kr=48, max_kr=60, ks=36,
                vmin=1, vmax=127, vol=6000, pan=-1000, pitch=100000)
    records = snap_records(hf=[slot], inst_states=(1, 0), ks_number=36, dynamics=800000,
                           table=list(range(128)))
    write_nksn(libdir / "Snapshots" / "Test" / "Default.nksn",
               snap_state([0.25, 1.0, 1.0, 1.0, 1.0, 1.0], [0.0] * ng, [0, 0, 1, 0, 0, 0], records))
    empty_rec = snap_records(inst_states=(0, 0), ks_number=-1, dynamics=500000, table=list(range(128)))
    write_nksn(libdir / "Snapshots" / "Test" / "Empty.nksn",
               snap_state([1.0] * ng, [0.0] * ng, [0] * ng, empty_rec))
    f, err = sf_open(lib, nki)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Default"), (0, 1, "Empty")]
        r = regions(lib, f, 0)
        assert len(r) == 5          # groups 0, 1, 3 (full), 4, 5 (release); group 2 is muted
        # keys, velocity, keyswitch and release trigger
        for x in r:
            assert (x.lokey, x.hikey, x.lovel, x.hivel) == (48, 60, 1, 127)
            assert (x.cond.sw_lokey, x.cond.sw_hikey, x.cond.sw_last, x.cond.sw_default) == (36, 36, 36, 36)
            assert x.cond.locc_n == 1 and x.cond.locc[0].cc == 102
        assert [x.cond.trigger for x in r] == [0, 0, 0, 1, 1]
        assert [(x.cond.seq_len, x.cond.seq_pos) for x in r] == [(2, 1), (2, 2), (2, 2), (2, 1), (2, 2)]
        # snapshot group volume 0.25 (-12 dB) plus the articulation's +6 dB -> -6.04 dB attenuation
        assert r[0].gen[48] == 150
        # group 1 has snapshot volume 1.0, so the +6 dB is cond.gain
        assert abs(r[1].cond.gain - 10 ** (6.0 / 20)) < 1e-4
        assert all(x.gen[17] == -500 for x in r)            # slot pan -1000 = 100% left
        assert abs(r[0].cond.amp_velcurve[64] - (64 / 127) ** (3 * 0.8)) < 1e-4
        assert all(x.cond.amp_veltrack == 100 for x in r)
        # Empty is a silent preset with no regions
        assert regions(lib, f, 1) == []
        walk(lib, f)
        assert lib.smp_sf_problem(f) in (None, b"")
    finally:
        lib.smp_sf_close(f)
    # opening a .nksn file directly finds its NKI and gives that snapshot as the one preset
    f, err = sf_open(lib, libdir / "Snapshots" / "Test" / "Default.nksn")
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Default")]
        assert len(regions(lib, f, 0)) == 5
    finally:
        lib.smp_sf_close(f)
    f, err = sf_open(lib, libdir / "Snapshots" / "Test" / "Empty.nksn")
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Empty")]
        assert regions(lib, f, 0) == []
    finally:
        lib.smp_sf_close(f)


def test_nki_snapshot_velocity_map_and_sw_default(lib, tmp_path):
    """The snapshot's velocity table remaps incoming velocities (zone ranges and amp curve), and each preset
    keeps its own sw_default."""
    libdir = tmp_path / "Library"
    (libdir / "Instruments").mkdir(parents=True)
    (libdir / "Snapshots" / "Test").mkdir(parents=True)
    write_wav(libdir / "Instruments" / "a.wav", sine(RATE // 4, 440.0))
    groups = [(group_pub("A", volume=1.0), pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(0, "volume", 0.5))])))]
    zones = [(0, zone_pub(root_key=48, low_key=48, high_key=60, low_vel=1, high_vel=127, num_frames=RATE // 4, filename_id=0),
              pchunk(0x39, loop_array(0)))]
    nki = write_k5_nki(libdir / "Instruments" / "Test.nki", name="Map", groups=groups, zones=zones, files=["a.wav"])
    # velocity table raises the middle: table[v] = v for v <= 20, then v + 20 up to 127
    table = [0] + [min(127, v + 20) if v > 20 else v for v in range(1, 128)]
    slot = dict(art=11, start=0, end=0, rr=0, min_kr=48, max_kr=60, ks=36, vmin=1, vmax=100)
    recs = snap_records(hf=[slot], inst_states=(1, 0), ks_number=36, dynamics=500000,
                        table=table)
    write_nksn(libdir / "Snapshots" / "Test" / "Default.nksn",
               snap_state([1.0], [0.0], [0], recs))
    # a second snapshot with the same slot but a different initial keyswitch
    slot2 = dict(slot, ks=40)
    recs2 = snap_records(hf=[slot2], inst_states=(1, 0), ks_number=40, dynamics=500000, table=table)
    write_nksn(libdir / "Snapshots" / "Test" / "Other.nksn",
               snap_state([1.0], [0.0], [0], recs2))
    f, err = sf_open(lib, nki)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Default"), (0, 1, "Other")]
        r = regions(lib, f, 0)[0]
        # slot velocity 1..100 through the table: the largest input with table[v] <= 100 is v=80 (table[80]=100)
        assert (r.lovel, r.hivel) == (1, 80)
        # amp_velcurve at input 64 uses table[64] = 84
        assert abs(r.cond.amp_velcurve[64] - (84 / 127) ** (3 * 0.5)) < 1e-4
        assert r.cond.sw_default == 36
        r2 = regions(lib, f, 1)[0]
        assert (r2.cond.sw_last, r2.cond.sw_default) == (40, 40)
    finally:
        lib.smp_sf_close(f)


def test_nki_snapshot_ambient_noise_and_cc_volume(lib, tmp_path):
    """A snapshot's room-noise groups become ambient regions (trigger=ambient, key 120, velocity 1..5), and a
    CC-to-volume external modulator becomes an SFZ amplitude_oncc modulation."""
    libdir = tmp_path / "Library"
    (libdir / "Instruments").mkdir(parents=True)
    (libdir / "Snapshots" / "Test").mkdir(parents=True)
    write_wav(libdir / "Instruments" / "a.wav", sine(RATE // 4, 440.0))
    groups = [
        (group_pub("G0"), pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(4, "volume", 1.0, cc=86))]))),
        (group_pub("RM_M1_RR1.nkg"), b""),
    ]
    zones = [
        (0, zone_pub(root_key=48, low_key=48, high_key=60, low_vel=1, high_vel=127, num_frames=RATE // 4,
                     filename_id=0), pchunk(0x39, loop_array(0))),
        (1, zone_pub(root_key=120, low_key=120, high_key=120, low_vel=1, high_vel=5, root_note=120,
                     num_frames=RATE // 4, filename_id=0), pchunk(0x39, loop_array(1, 0, RATE // 4))),
    ]
    nki = write_k5_nki(libdir / "Instruments" / "Test.nki", name="Ambient", groups=groups, zones=zones,
                       files=["a.wav"])
    slot = dict(art=11, start=0, end=0, rr=0, min_kr=48, max_kr=60, ks=36, vmin=1, vmax=127)
    recs = snap_records(hf=[slot], inst_states=(1, 0), ks_number=36, dynamics=500000,
                        noise=412500, reverb=431250)
    write_nksn(libdir / "Snapshots" / "Test" / "Default.nksn",
               snap_state([1.0, 0.25], [0.0, 0.0], [0, 0], recs))
    f, err = sf_open(lib, nki)
    assert f, err
    try:
        r = regions(lib, f, 0)
        assert len(r) == 2
        a, amb = r
        assert a.cond.trigger == 0 and (a.lokey, a.hikey) == (48, 60)
        assert amb.cond.trigger == 4 and (amb.lokey, amb.hikey, amb.lovel, amb.hivel) == (120, 120, 1, 5)
        assert amb.gen[48] == round(-6.0 * math.log2(0.25) * 25)    # the snapshot's RM group volume
        # CC 86 to volume, depth 1.0: SF2's negative concave curve, 480 cB, at 0x0580|86
        assert any(a.imod[i].src == (0x0580 | 86) and a.imod[i].dest == 48 and a.imod[i].amount == 480
                   for i in range(a.nimod))
    finally:
        lib.smp_sf_close(f)


def test_nki_full_library_plain_nkx_resource_archive(lib, tmp_path):
    """A full (non-Player) library's .nkx samples are plain NCW in a 31-byte container, indexed under an
    ir_samples folder, with the NKI storing the author's absolute archive path on another drive."""
    libdir = tmp_path / "Library"
    (libdir / "Instruments").mkdir(parents=True)
    (libdir / "Samples").mkdir()
    n = 4800
    pcm = make_ncw([int(round(v * 20000)) for v in sine(n, 440.0, 48000)], rate=48000, bits=16)
    x = 100
    (libdir / "Samples" / "Test.nkx").write_bytes(bytes(x) + bytes(31) + pcm)
    name = "a.ncw"
    rec = (struct.pack("<IIHI", x, len(pcm), 2, 0x76E2) + bytes(6) + u32(len(name)) +
           name.encode("utf-16le"))
    (libdir / "Samples" / "Test.nkc").write_bytes(bytes(0x40) + "ir_samples".encode("utf-16le") + rec)
    groups = [(group_pub("A"), b"")]
    zones = [(0, zone_pub(root_key=60, low_key=60, high_key=60, num_frames=n, filename_id=0),
              pchunk(0x39, loop_array(0)))]
    nki = write_k5_nki(libdir / "Instruments" / "Test.nki", name="Full", groups=groups, zones=zones,
                       files=["F:/AUDIONEWS/RUTRACKER/Test Library/Samples/Test.nkxResources/ir_samples/a.NCW"])
    f, err = sf_open(lib, nki)
    assert f, err
    try:
        assert presets(lib, f) == [(0, 0, "Full")]
        r = regions(lib, f, 0)
        assert len(r) == 1 and r[0].gen[58] == 60
        assert lib.smp_sf_problem(f) in (None, b"")
        xout, nv = note(lib, f, 60)
        assert nv == 1
        assert float(np.sqrt(np.mean(xout[2000:8000, 0] ** 2))) > 0.01
    finally:
        lib.smp_sf_close(f)


def _mod_nki(tmp_path, name, children, secs=2.0, root=69, script=None):
    inst = tmp_path / name / "Instruments"
    inst.mkdir(parents=True)
    n = int(RATE * secs)
    write_wav(inst / "a.wav", sine(n, 440.0))
    groups = [(group_pub("G0"), children)]
    zones = [(0, zone_pub(root_key=root, low_key=0, high_key=127, low_vel=1, high_vel=127,
                          num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))]
    return write_k5_nki(inst / (name + ".nki"), name=name, groups=groups, zones=zones,
                        files=["a.wav"], script=script)


def test_nki_k5_envelopes_lfos_and_external_modulators(lib, tmp_path):
    """K5 internal pitch/cutoff/pan envelopes and LFOs become playable SFZ flex envelopes/LFOs, and external
    velocity/CC/key modulators become the matching SFZ modulators."""
    # pitch envelope: +1 octave at note-on, decaying to the root over 0.25 s
    env = internal_mod_blob(attack=0, hold=0, decay=250, sustain=0, release=200, intensity=1.0,
                            target="pitch", source_name="ENV_AHDSR", source_index=2)
    p = _mod_nki(tmp_path, "PitchEnv", pchunk(0x3B, fixed_array([(0, 0x0D, env)])))
    f = opened(lib, p)
    try:
        assert ignored(lib, f) == (0, "")
        r = regions(lib, f, 0)
        assert r[0].cond.nflex == 1
        x, nv = note(lib, f, 69, n=int(0.8 * OUT))
        assert nv == 1
        early = peak_hz(x[int(0.015 * OUT):int(0.10 * OUT), 0], OUT)
        late = peak_hz(x[int(0.35 * OUT):int(0.65 * OUT), 0], OUT)
        assert early > 620, early
        assert abs(late - 440) < 12, late
    finally:
        lib.smp_sf_close(f)

    # pitch LFO: square 2 Hz, half-octave intensity: +600 cents then -600 cents
    lfo = internal_lfo_blob("pitch", wave=1, freq=2.0, intensity=0.5)
    p = _mod_nki(tmp_path, "PitchLfo", pchunk(0x3B, fixed_array([(0, 0x0D, lfo)])))
    f = opened(lib, p)
    try:
        assert ignored(lib, f) == (0, "")
        assert regions(lib, f, 0)[0].cond.nflex == 1
        x, _ = note(lib, f, 69, n=int(0.8 * OUT))
        up = peak_hz(x[int(0.04 * OUT):int(0.19 * OUT), 0], OUT)
        down = peak_hz(x[int(0.30 * OUT):int(0.45 * OUT), 0], OUT)
        assert abs(up - 440 * 2 ** 0.5) < 18, up
        assert abs(down - 440 / 2 ** 0.5) < 18, down
    finally:
        lib.smp_sf_close(f)

    # volume LFO: square 2 Hz, intensity 0.5 -> 0 dB on the positive half, -6.02 dB on the negative half
    vlfo = internal_lfo_blob("volume", wave=1, freq=2.0, intensity=0.5)
    p = _mod_nki(tmp_path, "VolLfo", pchunk(0x3B, fixed_array([(0, 0x0D, vlfo)])))
    f = opened(lib, p)
    try:
        assert ignored(lib, f) == (0, "")
        r = regions(lib, f, 0)
        assert r[0].cond.nflex == 1
        x, _ = note(lib, f, 69, n=int(0.8 * OUT))
        hi = float(np.sqrt(np.mean(x[int(0.04 * OUT):int(0.19 * OUT), 0] ** 2)))
        lo = float(np.sqrt(np.mean(x[int(0.30 * OUT):int(0.45 * OUT), 0] ** 2)))
        assert 0.42 < lo / hi < 0.60, lo / hi
    finally:
        lib.smp_sf_close(f)

    # pan LFO: square 2 Hz, half-scale shifts the stereo image right then left
    plfo = internal_lfo_blob("pan", wave=1, freq=2.0, intensity=0.5)
    p = _mod_nki(tmp_path, "PanLfo", pchunk(0x3B, fixed_array([(0, 0x0D, plfo)])))
    f = opened(lib, p)
    try:
        assert ignored(lib, f) == (0, "")
        x, _ = note(lib, f, 69, n=int(0.8 * OUT))
        a = x[int(0.04 * OUT):int(0.19 * OUT)]
        b = x[int(0.30 * OUT):int(0.45 * OUT)]
        ar = [float(np.sqrt(np.mean(c ** 2))) for c in (a[:, 0], a[:, 1])]
        br = [float(np.sqrt(np.mean(c ** 2))) for c in (b[:, 0], b[:, 1])]
        assert ar[1] > ar[0] * 2 and br[0] > br[1] * 2, (ar, br)
    finally:
        lib.smp_sf_close(f)

    # external modulators: cutoff velocity/CC/key-position, pitch velocity/CC, pan CC and AHDSR CC
    ext = pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(6, "filterCutoff", 0.5)),
        (1, 0x0C, external_mod_blob(4, "filterCutoff", 1.0, cc=1)),
        (2, 0x0C, external_mod_blob(5, "filterCutoff", 0.5)),
        (3, 0x0C, external_mod_blob(6, "pitch", 0.5)),
        (4, 0x0C, external_mod_blob(4, "pitch", 0.5, cc=2)),
        (5, 0x0C, external_mod_blob(4, "pan", 0.5, cc=3)),
        (6, 0x0C, external_mod_blob(4, "ahdsr_attack", 1.0, cc=16)),
    ], slots=32))
    p = _mod_nki(tmp_path, "ExtMods", ext)
    f = opened(lib, p)
    try:
        assert ignored(lib, f) == (0, "")
        r = regions(lib, f, 0)[0]
        ms = [(r.imod[i].src, r.imod[i].dest, r.imod[i].amount) for i in range(r.nimod)]
        assert any(dest == 8 and src == 0x0002 and amt == 4800 for src, dest, amt in ms), ms
        assert any(dest == 8 and (src & 0x7F) == 1 and amt == 9600 for src, dest, amt in ms), ms
        assert any(dest == 8 and src == 0x0003 and amt == 6400 for src, dest, amt in ms), ms
        assert any(dest == 59 and src == 0x0002 and amt == 600 for src, dest, amt in ms), ms
        assert any(dest == 59 and (src & 0x7F) == 2 and amt == 600 for src, dest, amt in ms), ms
        assert any(dest == 17 and (src & 0x7F) == 3 and amt == 250 for src, dest, amt in ms), ms
        assert any(dest == 0x100 + 1 and (src & 0x7F) == 16 and amt == 1000 for src, dest, amt in ms), ms
    finally:
        lib.smp_sf_close(f)


def test_nki_constant_modulators_and_zero_intensity(lib, tmp_path):
    """Constant type-9 external modulators apply static gain/pan/cutoff modulation; zero-intensity modulators
    with an unknown source are harmless and don't report ignored modulators."""
    base = _mod_nki(tmp_path, "ConstBase", b"")
    f = opened(lib, base)
    try:
        assert ignored(lib, f) == (0, "")
        ref, nv = note(lib, f, 69, n=int(0.3 * OUT))
        assert nv == 1 and np.max(np.abs(ref)) > 0.01
        base_rms = float(np.sqrt(np.mean(ref[int(0.02 * OUT):int(0.2 * OUT)] ** 2)))
    finally:
        lib.smp_sf_close(f)

    vol = _mod_nki(tmp_path, "ConstVol", pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(9, "volume", 0.5, name="TABLE_VOL")),
        (1, 0x0C, external_mod_blob(7, "volume", 0.0, name="UNKNOWN_ZERO")),
    ], slots=32)))
    f = opened(lib, vol)
    try:
        assert ignored(lib, f) == (0, "")
        x, nv = note(lib, f, 69, n=int(0.3 * OUT))
        assert nv == 1
        rms = float(np.sqrt(np.mean(x[int(0.02 * OUT):int(0.2 * OUT)] ** 2)))
        assert 0.4 * base_rms < rms < 0.65 * base_rms, (base_rms, rms)
    finally:
        lib.smp_sf_close(f)

    pan = _mod_nki(tmp_path, "ConstPan", pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(9, "pan", 0.5, name="TABLE_PAN")),
    ], slots=32)))
    f = opened(lib, pan)
    try:
        assert ignored(lib, f) == (0, "")
        x, _ = note(lib, f, 69, n=int(0.3 * OUT))
        seg = x[int(0.02 * OUT):int(0.2 * OUT)]
        l = float(np.sqrt(np.mean(seg[:, 0] ** 2))); r = float(np.sqrt(np.mean(seg[:, 1] ** 2)))
        assert r > l * 1.8, (l, r)
    finally:
        lib.smp_sf_close(f)

    cut = _mod_nki(tmp_path, "ConstCut", pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(9, "filterCutoff", 0.8, name="TABLE_CUTOFF")),
    ], slots=32)))
    f = opened(lib, cut)
    try:
        assert ignored(lib, f) == (0, "")
        x, _ = note(lib, f, 69, n=int(0.3 * OUT))
        rms = float(np.sqrt(np.mean(x[int(0.05 * OUT):int(0.25 * OUT)] ** 2)))
        assert rms > base_rms * 0.9, (base_rms, rms)
    finally:
        lib.smp_sf_close(f)

    cut_inv = _mod_nki(tmp_path, "ConstCutInv", pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(9, "filterCutoff", 0.8, flags=0x12, name="TABLE_CUTOFF")),
    ], slots=32)))
    f = opened(lib, cut_inv)
    try:
        assert ignored(lib, f) == (0, "")
        x, _ = note(lib, f, 69, n=int(0.3 * OUT))
        rms = float(np.sqrt(np.mean(x[int(0.05 * OUT):int(0.25 * OUT)] ** 2)))
        assert rms < base_rms * 0.2, (base_rms, rms)
    finally:
        lib.smp_sf_close(f)


def test_nki_kontakt_envelope_time_modulation(lib, tmp_path):
    """Key-position, velocity and CC external modulators on the volume envelope use Kontakt's cubic log-knob
    time scaling: positive intensity is longest at the source maximum."""
    env = internal_mod_blob(attack=0, hold=0, decay=2000, sustain=0, release=100, intensity=1.0,
                            target="volume", source_name="ENV_AHDSR", source_index=2)
    keydec = pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(5, "ahdsr_decay", 1.0, name="KP_DECAY"))]))
    nki = _mod_nki(tmp_path, "KeyDecay", pchunk(0x3B, fixed_array([(0, 0x0D, env)])) + keydec, root=127)
    f = opened(lib, nki)
    try:
        assert ignored(lib, f) == (0, "")
        r = regions(lib, f, 0)[0]
        ms = [(r.imod[i].src, r.imod[i].dest, r.imod[i].amount) for i in range(r.nimod)]
        assert (0x0003, 0x100 + 3, 1000) in ms, ms
        low, _ = note(lib, f, 100, n=int(0.45 * OUT))
        high, _ = note(lib, f, 127, n=int(0.45 * OUT))
        w = slice(int(0.12 * OUT), int(0.42 * OUT))
        lr = float(np.sqrt(np.mean(low[w] ** 2))); hr = float(np.sqrt(np.mean(high[w] ** 2)))
        assert hr > lr * 3.0, (lr, hr)
    finally:
        lib.smp_sf_close(f)

    att = internal_mod_blob(attack=1000, hold=0, decay=0, sustain=1, release=100, intensity=1.0,
                            target="volume", source_name="ENV_AHDSR", source_index=2)
    velatt = pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(6, "ahdsr_attack", 1.0, name="VEL_ATTACK"))]))
    nki = _mod_nki(tmp_path, "VelAttack", pchunk(0x3B, fixed_array([(0, 0x0D, att)])) + velatt)
    f = opened(lib, nki)
    try:
        assert ignored(lib, f) == (0, "")
        slow, _ = note(lib, f, 69, vel=127, n=int(0.3 * OUT))
        fast, _ = note(lib, f, 69, vel=48, n=int(0.3 * OUT))
        w = slice(int(0.04 * OUT), int(0.2 * OUT))
        sr = float(np.sqrt(np.mean(slow[w] ** 2))); fr = float(np.sqrt(np.mean(fast[w] ** 2)))
        assert fr > sr * 3.0, (sr, fr)
    finally:
        lib.smp_sf_close(f)


def test_nki_modulation_shaper_curves_and_multiple_targets(lib, tmp_path):
    """External modulation shaper curves/tables shape cutoff and envelope time modulation, and all targets in
    a multi-target external modulator are read."""
    # velocity -> cutoff with a flat curve at y=0 (bipolar -1 closes the filter); neutral y=0.5 leaves it open
    closed_curve = shaper_blob(curve=[(0.0, 0.0), (1.0, 0.0)])
    neutral_curve = shaper_blob(curve=[(0.0, 0.5), (1.0, 0.5)])
    closed = _mod_nki(tmp_path, "ShaperClosed", pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(6, "filterCutoff", 1.0, shaper=closed_curve)),
    ], slots=32)))
    neutral = _mod_nki(tmp_path, "ShaperNeutral", pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(6, "filterCutoff", 1.0, shaper=neutral_curve)),
    ], slots=32)))
    fc = opened(lib, closed); fn = opened(lib, neutral)
    try:
        assert ignored(lib, fc) == (0, "") and ignored(lib, fn) == (0, "")
        rc = regions(lib, fc, 0)[0]
        ms = [(rc.imod[i].dest, rc.imod[i].amount, rc.imod[i].trans) for i in range(rc.nimod)]
        assert any(dest == 8 and (trans & 0x8000) for dest, amt, trans in ms), ms
        xc, _ = note(lib, fc, 69, n=int(0.3 * OUT))
        xn, _ = note(lib, fn, 69, n=int(0.3 * OUT))
        w = slice(int(0.05 * OUT), int(0.25 * OUT))
        c_rms = float(np.sqrt(np.mean(xc[w] ** 2))); n_rms = float(np.sqrt(np.mean(xn[w] ** 2)))
        assert n_rms > 0.01 and c_rms < n_rms * 0.25, (c_rms, n_rms)
    finally:
        lib.smp_sf_close(fc); lib.smp_sf_close(fn)

    # 128-step shaper table works the same way
    flat_zero = [0.0] * 128
    tbl = _mod_nki(tmp_path, "ShaperTable", pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(6, "filterCutoff", 1.0, shaper=shaper_blob(table=flat_zero))),
    ], slots=32)))
    ft = opened(lib, tbl)
    try:
        assert ignored(lib, ft) == (0, "")
        x, _ = note(lib, ft, 69, n=int(0.3 * OUT))
        w = slice(int(0.05 * OUT), int(0.25 * OUT))
        assert float(np.sqrt(np.mean(x[w] ** 2))) < 0.005
    finally:
        lib.smp_sf_close(ft)

    # multi-target external modulator: shaped cutoff plus velocity-to-volume in one block
    multi = _mod_nki(tmp_path, "MultiTargetMod", pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_multi_blob([
            ("filterCutoff", 1.0, 0x10, neutral_curve),
            ("volume", 0.5, 0x10, None),
        ], 6)),
    ], slots=32)))
    fm = opened(lib, multi)
    try:
        assert ignored(lib, fm) == (0, "")
        rm = regions(lib, fm, 0)[0]
        ms = [(rm.imod[i].dest, rm.imod[i].amount, rm.imod[i].trans) for i in range(rm.nimod)]
        assert any(dest == 8 and (trans & 0x8000) for dest, amt, trans in ms), ms
        assert rm.cond.amp_veltrack == 100 and rm.cond.amp_velcurve is not None
    finally:
        lib.smp_sf_close(fm)

    # key-position -> envelope decay with shaper curve flat low (short) vs flat high (base 2 s)
    env = internal_mod_blob(attack=0, hold=0, decay=2000, sustain=0, release=100, intensity=1.0,
                            target="volume", source_name="ENV_AHDSR", source_index=2)
    short = _mod_nki(tmp_path, "ShaperEnvShort", pchunk(0x3B, fixed_array([(0, 0x0D, env)])) +
                     pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(
                         5, "ahdsr_decay", 1.0, shaper=shaper_blob(curve=[(0.0, 0.2), (1.0, 0.2)])))], slots=32)))
    long_ = _mod_nki(tmp_path, "ShaperEnvLong", pchunk(0x3B, fixed_array([(0, 0x0D, env)])) +
                     pchunk(0x3C, fixed_array([(0, 0x0C, external_mod_blob(
                         5, "ahdsr_decay", 1.0, shaper=shaper_blob(curve=[(0.0, 1.0), (1.0, 1.0)])))], slots=32)))
    fs = opened(lib, short); fl = opened(lib, long_)
    try:
        assert ignored(lib, fs) == (0, "") and ignored(lib, fl) == (0, "")
        xs, _ = note(lib, fs, 69, n=int(0.45 * OUT))
        xl, _ = note(lib, fl, 69, n=int(0.45 * OUT))
        w = slice(int(0.15 * OUT), int(0.42 * OUT))
        sr = float(np.sqrt(np.mean(xs[w] ** 2))); lr = float(np.sqrt(np.mean(xl[w] ** 2)))
        assert lr > 0.01 and sr < lr * 0.2, (sr, lr)
    finally:
        lib.smp_sf_close(fs); lib.smp_sf_close(fl)


def test_nki_random_lfo_wave(lib, tmp_path):
    """Kontakt's random LFO wave is played as a sample-and-hold random value each cycle."""
    lfo = internal_lfo_blob("pitch", wave=4, freq=4.0, intensity=0.5)
    nki = _mod_nki(tmp_path, "RandomLfo", pchunk(0x3B, fixed_array([(0, 0x0D, lfo)])))
    f = opened(lib, nki)
    try:
        assert ignored(lib, f) == (0, "")
        r = regions(lib, f, 0)[0]
        assert r.cond.nflex == 1
        x, nv = note(lib, f, 69, n=int(1.1 * OUT))
        assert nv == 1
        hs = [peak_hz(x[int((0.05 + 0.25 * k) * OUT):int((0.2 + 0.25 * k) * OUT), 0], OUT)
              for k in range(4)]
        assert max(hs) - min(hs) > 40.0, hs
    finally:
        lib.smp_sf_close(f)


def test_nki_k2_xml_pitch_envelope_lfo_and_filter_mods(lib, tmp_path):
    """Old K2 XML pitch envelope/LFOs and external cutoff/pan/CC modulators map to the same SFZ modulators."""
    write_wav(tmp_path / "a.wav", sine(RATE * 2, 440.0))
    intmods = [
        k2_env_mod("pitch", 0, 0, 250, 0, 200),
        k2_env_mod("filterCutoff", 0, 0, 100, 0.5, 100),
        ('<K2_IntMod index="2" version="0.60"><Targets><Target index="0">'
         '<V name="target" value="pan"/><V name="intensity" value="0.5"/></Target></Targets>'
         '<V name="bypass" value="no"/><V name="frequency" value="2."/>'
         '<LFO type="square" version="0.50"><V name="delay" value="0."/></LFO></K2_IntMod>'),
    ]
    extmods = [k2_ext_mod("velocity", "filterCutoff", "0.5"),
               k2_ext_mod("keyPosition", "filterCutoff", "0.5"),
               k2_ext_mod("midiCC", "pan", "0.5", cc=1)]
    g = k2_group(0, "g", intmods=intmods, extmods=extmods)
    z = k2_zone(0, 0, key=69, lo=0, hi=127, root=69, frames=RATE * 2, file=k2path("Samples", "a.wav"))
    p = write_k2(tmp_path / "OldMods.nki", k2_xml("OldMods", groups=[g], zones=[z]))
    f = opened(lib, p)
    try:
        assert ignored(lib, f) == (0, "")
        r = regions(lib, f, 0)[0]
        assert r.cond.nflex == 3
        ms = [(r.imod[i].src, r.imod[i].dest, r.imod[i].amount) for i in range(r.nimod)]
        assert any(dest == 8 and src == 0x0002 and amt == 4800 for src, dest, amt in ms), ms
        assert any(dest == 8 and src == 0x0003 and amt == 6400 for src, dest, amt in ms), ms
        assert any(dest == 17 and (src & 0x7F) == 1 for src, dest, amt in ms), ms
        x, nv = note(lib, f, 69, n=int(0.8 * OUT))
        assert nv == 1
        early = peak_hz(x[int(0.015 * OUT):int(0.10 * OUT), 0], OUT)
        late = peak_hz(x[int(0.35 * OUT):int(0.65 * OUT), 0], OUT)
        assert early > 620 and abs(late - 440) < 12
    finally:
        lib.smp_sf_close(f)


def test_nki_k42_compact_lfo_and_cutoff_modulators(lib, tmp_path):
    """The Kontakt 4.2 compact parser shares the K5 modulator reader: pitch LFO and external cutoff modulators."""
    write_wav(tmp_path / "sine.wav", sine(RATE * 2, 440.0))
    gchildren = pchunk(0x3B, fixed_array([(0, 0x0D, internal_lfo_blob("pitch", wave=1, freq=2.0, intensity=0.5))]))
    gchildren += pchunk(0x3C, fixed_array([
        (0, 0x0C, external_mod_blob(4, "filterCutoff", 1.0, cc=1)),
        (1, 0x0C, external_mod_blob(5, "filterCutoff", 0.5)),
    ], slots=32))
    stream = k42_stream(
        "CompactMods",
        groups=[(group_pub("g"), gchildren)],
        zones=[(0, zone_pub(root_key=69, low_key=0, high_key=127, num_frames=RATE * 2, filename_id=0,
                            version=0x93), pchunk(0x39, loop_array(0)))],
        files=["sine.wav"])
    p = tmp_path / "CompactMods.nki"
    p.write_bytes(k42_standalone(stream))
    f = opened(lib, str(p))
    try:
        assert ignored(lib, f) == (0, "")
        r = regions(lib, f, 0)[0]
        assert r.cond.nflex == 1
        ms = [(r.imod[i].src, r.imod[i].dest, r.imod[i].amount) for i in range(r.nimod)]
        assert any(dest == 8 and (src & 0x7F) == 1 and amt == 9600 for src, dest, amt in ms), ms
        assert any(dest == 8 and src == 0x0003 and amt == 6400 for src, dest, amt in ms), ms
        x, nv = note(lib, f, 69, n=int(0.8 * OUT))
        assert nv == 1
        up = peak_hz(x[int(0.04 * OUT):int(0.19 * OUT), 0], OUT)
        down = peak_hz(x[int(0.30 * OUT):int(0.45 * OUT), 0], OUT)
        assert abs(up - 440 * 2 ** 0.5) < 18 and abs(down - 440 / 2 ** 0.5) < 18
    finally:
        lib.smp_sf_close(f)


def test_nki_k1_niss_pitch_envelope_lfo_and_filter_mods(lib, tmp_path):
    """Kontakt 1 NiSS XML pitch envelope/pan LFO and key-position-to-cutoff modulator map to playable SFZ mods."""
    write_wav(tmp_path / "a.wav", sine(RATE * 2, 440.0))
    xml = '''<?xml version="1.0"?>
<NiSS_Program index="0" name="OldMods" version="0.60">
  <Parameters>
    <V name="masterVolume" value="1"/><V name="masterPan" value="0"/><V name="masterTune" value="1"/>
    <V name="lowVelocity" value="1"/><V name="highVelocity" value="127"/><V name="lowKey" value="0"/><V name="highKey" value="127"/>
  </Parameters>
  <Groups>
    <NiSS_Group index="0" name="g" version="0.60">
      <Parameters>
        <V name="volume" value="1"/><V name="pan" value="0"/><V name="tune" value="1"/>
        <V name="keyTracking" value="yes"/><V name="reverse" value="no"/><V name="releaseTrigger" value="no"/>
        <V name="m_bMuted" value="no"/><V name="m_bSolo" value="no"/><V name="voiceGroup" value="-1"/>
      </Parameters>
      <GroupStart><StartCriteria index="0" version="0.70"/></GroupStart>
      <IntModulators>
        <NiSS_IntMod index="0" version="0.50">
          <V name="target" value="pitch"/><V name="intensity" value="1"/><V name="bypass" value="no"/>
          <Envelope type="ahdsr" version="0.60">
            <V name="atkCurving" value="0"/><V name="attack" value="0"/><V name="decay" value="250"/>
            <V name="hold" value="0"/><V name="release" value="200"/><V name="sustain" value="0"/>
          </Envelope>
        </NiSS_IntMod>
        <NiSS_IntMod index="1" version="0.50">
          <V name="target" value="pan"/><V name="intensity" value="0.5"/><V name="bypass" value="no"/>
          <V name="frequency" value="2"/><V name="retrigger" value="yes"/>
          <LFO type="square" version="0.50"><V name="delay" value="0"/></LFO>
        </NiSS_IntMod>
      </IntModulators>
      <ExtModulators>
        <NiSS_ExtMod index="0" version="0.80">
          <V name="target" value="filterCutoff"/><V name="intensity" value="0.5"/>
          <V name="bypass" value="no"/><V name="source" value="keyPosition"/>
        </NiSS_ExtMod>
      </ExtModulators>
    </NiSS_Group>
  </Groups>
  <Zones>
    <NiSS_Zone index="0" groupIdx="0" version="0.60">
      <Parameters>
        <V name="sampleStart" value="0"/><V name="sampleEnd" value="0"/>
        <V name="lowVelocity" value="1"/><V name="highVelocity" value="127"/>
        <V name="lowKey" value="0"/><V name="highKey" value="127"/>
        <V name="rootKey" value="69"/><V name="zoneVolume" value="1"/>
        <V name="zonePan" value="0"/><V name="zoneTune" value="1"/>
      </Parameters>
      <Loops/><Sample><V name="file" value="a.wav"/></Sample>
    </NiSS_Zone>
  </Zones>
</NiSS_Program>'''
    p = write_k1(tmp_path / "OldMods.nki", xml)
    f = opened(lib, str(p))
    try:
        assert ignored(lib, f) == (0, "")
        r = regions(lib, f, 0)[0]
        assert r.cond.nflex == 2
        ms = [(r.imod[i].src, r.imod[i].dest, r.imod[i].amount) for i in range(r.nimod)]
        assert any(dest == 8 and src == 0x0003 and amt == 6400 for src, dest, amt in ms), ms
        x, nv = note(lib, f, 69, n=int(0.8 * OUT))
        assert nv == 1
        early = peak_hz(x[int(0.015 * OUT):int(0.10 * OUT), 0], OUT)
        late = peak_hz(x[int(0.35 * OUT):int(0.65 * OUT), 0], OUT)
        assert early > 620 and abs(late - 440) < 12
    finally:
        lib.smp_sf_close(f)


def test_nki_k5_sample_name_with_windows_invalid_characters(lib, tmp_path):
    """Samples exported from another system can have * or ? replaced by _ on disk while the old path in the
    NKI still names them; the fallback search should still find the file by its name."""
    libdir = tmp_path / "Library"
    inst = libdir / "Kontakt"
    samples = libdir / "Audio" / "Sub"
    inst.mkdir(parents=True)
    samples.mkdir(parents=True)
    n = RATE // 2
    write_wav(samples / "bad_name_.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "Wild.nki", name="Wild",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["Users/old/Audio/bad*name?.wav"])
    f = opened(lib, nki)
    try:
        assert ignored(lib, f) == (0, "")
        x, nv = note(lib, f, 60)
        assert nv == 1 and np.max(np.abs(x)) > 0.01
    finally:
        lib.smp_sf_close(f)


def test_nki_k5_sample_in_similar_sibling_category_folder(lib, tmp_path):
    """An NKI in a category folder whose samples sit in a sibling category with a longer matching name
    (Modular Filter -> Modular Filters) resolves them from the package root."""
    libdir = tmp_path / "Library"
    inst = libdir / "Modular Filter"
    samples = libdir / "Modular Filters" / "00 Patch"
    inst.mkdir(parents=True)
    samples.mkdir(parents=True)
    n = RATE // 2
    write_wav(samples / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "Patch.nki", name="Patch",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["Users/old/a.wav"])
    f = opened(lib, nki)
    try:
        assert ignored(lib, f) == (0, "")
        x, nv = note(lib, f, 60)
        assert nv == 1 and np.max(np.abs(x)) > 0.01
    finally:
        lib.smp_sf_close(f)


def test_nki_k5_sample_in_ancestor_package_audio_folder(lib, tmp_path):
    """An NKI inside a converted Reason/NN-XT subfolder finds a sample in the package's Audio folder above it."""
    pkg = tmp_path / "Package"
    inst = pkg / "Modular" / "Reason" / "NN-XT"
    samples = pkg / "Modular" / "Audio" / "Multisamples" / "sub"
    inst.mkdir(parents=True)
    samples.mkdir(parents=True)
    n = RATE // 2
    write_wav(samples / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "Patch.nki", name="Patch",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["Users/old/a.wav"])
    f = opened(lib, nki)
    try:
        assert ignored(lib, f) == (0, "")
        x, nv = note(lib, f, 60)
        assert nv == 1 and np.max(np.abs(x)) > 0.01
    finally:
        lib.smp_sf_close(f)


def test_nki_snapshot_program_above_127_applies(lib, tmp_path):
    """Instruments with more than 128 snapshots number their presets past 127; sf_preset and sf_used must
    accept those program numbers and select the right snapshot."""
    libdir = tmp_path / "Library"
    (libdir / "Instruments").mkdir(parents=True)
    (libdir / "Snapshots" / "Many").mkdir(parents=True)
    n = RATE // 4
    write_wav(libdir / "Instruments" / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(libdir / "Instruments" / "Many.nki", name="Many",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["a.wav"])
    for k in range(130):
        write_nksn(libdir / "Snapshots" / "Many" / ("S%03d.nksn" % k),
                   snap_state([1.0], [0.0], [0], []))
    f = opened(lib, nki)
    try:
        assert lib.smp_sf_preset_count(f) == 130
        ps = presets(lib, f)
        assert ps[0] == (0, 0, "S000") and ps[129] == (0, 129, "S129"), ps[-1]
    finally:
        lib.smp_sf_close(f)
    s = lib.smp_synth_new(float(RATE), 256)
    assert s
    try:
        err = ctypes.create_string_buffer(1024)
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode one\nsf_preset 0 129\n'
                 'sf_used 0:129\n' % nki).encode()
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        out = tmp_path / "many.wav"
        events = "midi 144 60 100 0\nmidi 128 60 0 8000\n"
        assert lib.smp_synth_render_test(s, events.encode(), 12000, 256, str(out).encode(), 0) == 0
        x, _ = sf.read(out, dtype="float32", always_2d=True)
        assert np.max(np.abs(x)) > 0.01
        state = ('plays soundfont\nsoundfont "%s"\nsf_mode all\nsf_channel_preset 1 0 129\n'
                 'sf_used 0:129\n' % nki).encode()
        assert lib.smp_synth_script_apply(s, state, err, 1024) == 0, err.value
        assert lib.smp_synth_render_test(s, events.encode(), 12000, 256, str(out).encode(), 0) == 0
        x, _ = sf.read(out, dtype="float32", always_2d=True)
        assert np.max(np.abs(x)) > 0.01
    finally:
        lib.smp_synth_free(s)


def test_nki_k5_sample_in_sibling_package_folder_with_old_path(lib, tmp_path):
    """A K5 file list with the author's old machine path finds the sample by name in the package folder beside
    the instrument folder, as laid out by converted or relocated libraries."""
    libdir = tmp_path / "Library"
    inst = libdir / "Kontakt"
    samples = libdir / "Audio" / "Sub"
    inst.mkdir(parents=True)
    samples.mkdir(parents=True)
    n = RATE // 2
    write_wav(samples / "a.wav", sine(n, 440.0))
    nki = write_k5_nki(inst / "Sibling.nki", name="Sibling",
                       groups=[(group_pub("G0"), b"")],
                       zones=[(0, zone_pub(root_key=60, low_key=0, high_key=127, low_vel=1, high_vel=127,
                                           num_frames=n, filename_id=0), pchunk(0x39, loop_array(0)))],
                       files=["Users/rick/Music/Audio/a.wav"])
    f = opened(lib, nki)
    try:
        assert ignored(lib, f) == (0, "")
        x, nv = note(lib, f, 60)
        assert nv == 1 and np.max(np.abs(x)) > 0.01
    finally:
        lib.smp_sf_close(f)

