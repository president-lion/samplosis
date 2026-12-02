# Samplosis

An accessible, open-source sampler and instrument player for REAPER. It’s written in C as a CLAP plugin for Windows, and its user interface uses standard native Windows controls so screen readers like NVDA can read them out of the box.

* **Download the latest plugin:** [samplosis.clap](https://github.com/president-lion/samplosis/releases/latest/download/samplosis.clap)
* **Installation:** Drop the file into your CLAP folder (usually `C:\Program Files\Common Files\CLAP`) and rescan plugins in REAPER. Once installed, you can use the "Update Samplosis" button in the plugin settings to fetch future updates automatically.
* **Licence:** GPL v2.

---

## What It Is

Samplosis essentially packs two different instruments into one plugin, toggled via a main tab:

1. **The Sampler:** Maps raw audio files across your keyboard. It handles multi-samples, velocity layers, loops, envelopes, and time-stretching (so notes don't get cartoonishly high or low when you play them away from the root pitch).
2. **The SoundFont Player:** A multi-format instrument player. Beyond standard SoundFonts (`.sf2`, `.sf3`), it also opens SFZ files, Decent Sampler presets (`.dspreset` and `.dslibrary` bundles), Logic EXS24 instruments, DLS banks, and GigaStudio files. 

Every single parameter in the plugin maps to a REAPER automation parameter, and the entire instrument state can also be saved, read, or edited as plain text scripts.

---

## Key Features

### The Sampler
* **Format Support:** Loads WAV, FLAC, Ogg, MP3, Opus, WavPack, Monkey's Audio, and anything Windows Media Foundation natively handles (AAC, WMA, etc.). If you point it to FFmpeg, it will also handle DSF/DFF (DSD), TTA, and video container audio.
* **Smart Root Notes:** Automatically detects root notes from file names (e.g., `Guitar C3.wav`) or analyses the audio pitch if there isn't one.
* **Keep Length:** Uses time-stretching (choose between Signalsmith Stretch or Rubber Band) so that notes played across different keys retain their natural length instead of speeding up or slowing down.
* **Background Rendering:** Pitch-shifted copies are generated asynchronously in the background and cached to disk so they are ready instantly when you play.
* **Multi-Sample Support:** Load up to 128 samples per instance. Give each its own key range, velocity split, and playback mode.
* **Auto-Mapping by File Name:** Add files named for their notes and dynamics (e.g., `Ab3P.wav`, `Ab3MF.wav`, `C4_ff.wav`) and Samplosis maps them for you. Names without an octave work too (`Viola_A#.wav`, `Viola_A#2.wav`): the name gives the note and Samplosis listens to the audio for the octave, so packs that count octaves their own way still land on the right keys. Each sample plays only on its own note (keys with no sample stay silent), and a note's dynamics (ppp to fff) become velocity layers, softest lowest. The status tells you what it did, e.g. "mapped to 6 notes in up to 2 velocity layers". Files without a note in their name are left alone. Don't want it? Uncheck **Set start and end keys from file names** in the file browser (it's remembered).
* **Fast File Browser:** Add samples opens a quick, keyboard-first browser instead of the slow Windows dialog. Enter opens a folder, Backspace goes up, typing jumps to a name, and Ctrl+A (or Shift with the arrows) picks several sounds at once. Each item says where it is, like Explorer ("boom.wav, 6 of 7"), and **Preview while browsing** plays the sound under the cursor.
* **Explode to Tracks (REAPER):** One button splits your sample list into separate tracks: each sample gets a new track below, named after it, with its own Samplosis holding just that sample (with its key and velocity ranges and your settings). The original track feeds them all MIDI, so playing it still plays everything, but each sound now has its own fader and FX. Each new track's input is set to MIDI (all devices, all channels), so you can also arm one and play it on its own. It's a single undo step. Needs REAPER 6.80 or later.

### The SoundFont / Instrument Player
* **Streaming:** Instead of hogging RAM, large instruments stream audio directly from disk. Only the first quarter-second of a sample is kept in memory to eliminate latency on note-on; the rest streams seamlessly.
* **Full MIDI Integration:** Operates across 16 MIDI channels, respecting program changes, controllers, pitch bends, pressure, and GM/GS/XG resets.
* **Decent Sampler Knobs:** Automatically maps a preset's custom on-screen UI knobs to accessible sliders and MIDI CC bindings.
* **Outputs:** Provides 16 stereo outputs. You can route specific MIDI channels to separate plugin outputs in REAPER for external mixing.

---

## File Formats Supported

* **Audio/Samples:** `.wav`, `.flac`, `.mp3`, `.ogg`, `.aif`, `.w64`, `.caf`, `.opus`, `.wv`, `.ape`, `.m4a`, `.aac`, `.wma`, `.dsf`, `.tta`, and more.
* **SoundFonts & Instruments:** 
  * SoundFont 2 & 3 (`.sf2`, `.sf3`)
  * SF4 / SF2Pack / SoundFont 1 (`.sbk`)
  * Downloadable Sounds (`.dls`)
  * GigaStudio (`.gig`)
  * SFZ (`.sfz`)
  * Decent Sampler (`.dspreset`, `.dslibrary`)
  * Logic EXS24 (`.exs`)

---

## Settings & Configuration

Settings are stored locally in `%APPDATA%\Samplosis\settings.txt`. 

* **Cache Folder:** Where decoded audio, reversed files, and stretched pitch-copies live. You can clear this safely at any time; it will just rebuild what it needs.
* **Stretcher Engine:** Choose between **Signalsmith Stretch** (fast, default) and **Rubber Band** (higher quality, slower).
* **Declick:** Automatically applies 2-ms micro-fades to sample starts, ends, and imperfect loop points to prevent digital audio pops.
* **Pan Notes by Key:** Off by default. When checked, every instrument sounds as if you're sitting in front of it: low notes lean left, high notes lean right, and middle C stays in the centre. It works in the Sampler and with SoundFonts, SFZ, DLS, Decent Sampler and EXS instruments, on top of the instrument's own pan. Drum kits are left alone (drum banks, MIDI channel 10, and sounds whose pitch doesn't follow the key), as are samples with no pitch.
* **FFmpeg Path:** Optional. If pointed to an FFmpeg installation, Samplosis unlocks extra esoteric audio codecs and damaged file recovery.

---

## Building and Testing

If you want to build it from source:

1. Run `build.bat` to compile `samplosis.clap` (requires Visual Studio C++ tools and the CLAP SDK).
2. Run `build.bat test` to also build the test host.
3. Run `install.bat` to copy the plugin to your default CLAP directory.
4. Run python tests with: `python -m pytest tests -q`
---

## macOS

The same plugin for the Mac (Apple silicon and Intel, macOS 11 or later), in three formats from one build:
**Samplosis.clap** (REAPER and other CLAP hosts), **Samplosis.vst3** (Ableton Live, Cubase, Studio One, REAPER and
most others) and **Samplosis.component** (an Audio Unit, for Logic and GarageBand). Pro Tools isn't possible: AAX
needs Avid's own SDK. The Sampler, the SoundFont player and every setting work as they do on Windows; the
differences are below.

### Building and installing

It needs the Command Line Tools (`xcode-select --install`) and CMake and Ninja (`brew install cmake ninja`).
Double-click `build.command` in Finder, or run it in Terminal: it builds the three plugins into
`build/samplosis_assets`, signs them for this Mac and copies them to `~/Library/Audio/Plug-Ins` (CLAP, VST3 and
Components). Close the DAW first, or rescan its plugins after. By hand:

    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build build

The first build downloads clap-wrapper, the CLAP headers, the VST3 SDK and the AudioUnitSDK. `build/smp_smoke` checks
the engine, and `build/smp_gui_host build/samplosis_assets/Samplosis.clap [state.txt]` opens the window on its own,
without a DAW. The Python tests run against the Mac build too: the build also makes the tests' stand-ins
(`tests/host.exe`, `fakeff.exe` and `gigmake.exe`, under the names the tests use); link `samplosis.clap` in the
repository's folder to `build/samplosis_assets/Samplosis.clap/Contents/MacOS/Samplosis` and run pytest. The tests of
the Windows window, Media Foundation and the Windows updater are skipped there, each saying why; the Mac's updater has
`tests/test_update_mac.py`.

`release.command` adds the Mac plugins to the GitHub release of this version (`Samplosis-macOS.zip`), or makes the
release when `release.bat` hasn't. On the Mac, **Update Samplosis** installs that zip's three plugins into
`~/Library/Audio/Plug-Ins`; restart the DAW to use them.

### The window on the Mac

The same pages, controls, Tab order and words, made of native controls that VoiceOver reads as they are:

* Every control has its name for VoiceOver (the label before it); the labels themselves aren't read again.
* **Sliders** read their value in words, and VoiceOver's increment and decrement (VO-Up, VO-Down) step them. Up or
  Right and Down or Left step a value; Shift ten times as far; Option (or Control) a tenth. Page Up and Page Down
  (fn-Up and fn-Down) step ten times as far; Home and End (fn-Left and fn-Right) go to the limits. Return, or typing,
  puts an edit box in the slider's place, as on Windows.
* **Choices** are pop-up buttons: Up and Down change the choice without opening the menu, Space opens it. On the
  Sampler's File, Return adds the file shown to the samples (as Enter does on Windows).
* **Lists** (Samples, and the file browser's): Up and Down move, Shift with them picks a run, **Cmd+A** picks every
  row. Option+Up and Option+Down move without picking and Option+Space picks or unpicks the row (Control with the
  arrows switches desktops on the Mac, so Option stands in for Windows' Ctrl); VoiceOver says the row and whether it
  is picked. Delete on Samples removes the picked samples.
* **The file browser** (Add samples): Return opens a folder or adds the picked sounds, Delete (Backspace) or Cmd+Up
  goes up, Cmd+Down opens, typing jumps to a name, Escape goes back. Its top level lists places in place of Windows'
  drives: the home folder, Desktop, Documents, Downloads, Music and each disk. The Folder box takes a path (`~`
  works).
* **Player** is a two-part button (Sampler, SoundFont): Left and Right switch, and Ctrl+Tab or Ctrl+Shift+Tab switch
  from any control on a main page.
* Tab and Shift+Tab go through the page's controls in order whatever the Mac's keyboard navigation setting is; past
  either end they go round to the other end of the page.
* A file that won't load beeps, and its reason is said by VoiceOver as well as shown in Status. Drop files on the
  window, as on Windows. The SoundFont page's Browse opens the Mac's file panel.
* The window takes the keyboard focus when the host shows it, and again after a file panel closes.
* Ableton Live tells VoiceOver that the focus is on a control of its own main window whatever window is in front, so
  VoiceOver couldn't follow the focus into a plugin's window or a file panel. While Samplosis's window (or a panel it
  opened) is in front, Samplosis gives VoiceOver the real focus; otherwise Live's answer is left as it is.

### What else is different

* Settings are in `~/Library/Application Support/Samplosis/settings.txt` (or `$SAMPLOSIS_SETTINGS`), and the cache
  folder starts as `~/Library/Caches/Samplosis`.
* The Windows stage of the decode chain is the Mac's own Core Audio: it reads AAC and Apple Lossless (`.m4a`), CAF
  and the other formats macOS knows. Status says "(decoded by macOS)".
* FFmpeg is `ffmpeg` (and `ffprobe` beside it), found in Settings, on PATH, or in Homebrew's and MacPorts' folders;
  `brew install ffmpeg` puts it there.
* Explode to tracks needs REAPER (6.80 or later), as on Windows; in other hosts it says so in Status.
* GigaStudio: the last-resort guard against a crash inside libgig is Windows-only (it uses Windows' structured
  exceptions).

How it is built: `src/plat.h` is `windows.h` on Windows; on the Mac, `src/plat_posix.h` and `plat_posix.c` give the
Win32 calls the shared code uses on POSIX, so the engine compiles unchanged. The window is `src/mac/gui_mac.m`
(Cocoa), `src/mac/entry.c` exports the CLAP entry, and `update.c` has a Mac half (curl and ditto).
