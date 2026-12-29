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
* **Kontakt Instruments:** Reads `.nki` files, old zlib-XML instruments and modern Kontakt 5 to 8 containers, with samples in WAV, Kontakt's `.ncw` format, or unencrypted `.nkx` archives. Compact `.nkm` multis open with each program as a preset. Every `.nksn` snapshot in the library's Snapshots folder shows up as a preset (with its keyswitches, velocity layers, random round robin, release samples, dynamics, room noise, reverb send and mod-wheel level), and `.nksn` files open directly too. Protected and encrypted libraries are refused with a message.
* **Script-Driven Kontakt Snapshots:** Runs an instrument's KSP script when its snapshots store script variables, so script-triggered notes, group selection, tuning, volume and pan play, with group and instrument filters, stereo width, delay and reverb. KSP settings the runtime can't do are reported as ignored.
* **Kontakt Script Controls:** Shows the sliders, switches and menus built by an instrument's KSP scripts as accessible controls on a Kontakt controls page, with changes applied to the sound and saved with the project.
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
  * Native Instruments Kontakt (`.nki`, `.nksn`, compact `.nkm`; samples in WAV, `.ncw` or unencrypted `.nkx` archives)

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