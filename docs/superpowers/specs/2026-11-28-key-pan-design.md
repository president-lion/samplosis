# Pan by key (short design)

**Intent.** A toggle in Settings that places notes as if the listener sits in front of the instrument: low notes to
the left, high notes to the right, for every melodic instrument (Sampler samples, SoundFonts, SFZ, DLS, Decent
Sampler, EXS). Drums stay where they are.

**Approaches.** (a) Add a key-dependent offset to each voice's pan at note start (picked: one place per engine, the
instrument's own pan and the Pan control still apply on top). (b) A stereo spread effect after the mix (can't tell
notes apart). (c) A per-preset option (more steps; asked for as one global toggle).

**Design (approved 2026-11-28).**
1. Setting: `key_pan on|off` in settings.txt, off by default; a check box on the Settings page, "Pan notes by key, as
   if in front of the instrument".
2. Offset: `smp_key_pan(key)` = (key - 60) / 40 * 0.6, clamped to -0.6..0.6 (middle C centred; the lowest piano key
   about 60 % left, the top keys 60 % right). Added to the voice's pan (SF2 units: x 500; Sampler: x 100 %), the sum
   clamped.
3. Not panned (drums): a SoundFont channel playing a drum bank (127 or 128, or MIDI channel 10 as it plays drums);
   any region that doesn't follow the key in pitch (scale tuning 0, SFZ's `pitch_keytrack=0`); in Sampler mode,
   a sample whose pitch wasn't found (root from the default) or a Mode that ignores the key (Sample mode).

**Builder's calls.** The flag is read on the audio thread from a global the settings reload sets, as declick is.
