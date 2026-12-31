# VST History

English | [简体中文](README.zh-CN.md) | [繁體中文](README.zh-TW.md) | [日本語](README.ja.md)

Intro page with short demos: <https://cubays.github.io/cubays-vst-history/>

Records VST instrument edits in MixConsole History and makes Undo of a preset switch restore the whole preset.

## What it does

Since Cubase 13, parameter changes made in a VST instrument's window no longer appear in MixConsole History, although insert effects still do. VST History brings them back for Instrument, Drum and Sampler tracks and for the instruments in the F11 VST Instruments rack. Gesture merging, 10-second coalescing, naming (`<Instrument> / <Parameter>`) and value restoration are Cubase's own.

Try it: add an instrument, turn a knob in its window, open MixConsole History and see the entry; Undo puts the value back.

**Whole-preset Undo.** A preset switch changes dozens of parameters and also things that are not parameters (preset name, wavetables, effect chain, modulation routings). Cubase's own Undo would put only the parameter values back. With VST History, Undo and Redo of a preset switch restore the plug-in's whole state, including the preset name shown in the plug-in window, and a jump over several History steps ends in exactly the state you navigated to. This covers instruments and insert effects (VST3, and VST2 through Cubase's wrapper) on audio, instrument, group, FX and bus channels. An entry is a preset switch when the plug-in announced one, when Cubase itself loaded the preset, or when one edit changed at least two parameters (see Settings). A single knob keeps Cubase's exact value replay.

**Plug-in loads.** Loading or removing an instrument inside Kontakt changes no parameter, so Cubase makes no History entry. VST History adds one, titled `<Plug-in> / Sound change` (`<Plug-in> / 音色变更` in a Chinese UI), and Undo / Redo of it puts the whole plug-in state back. It only applies to a load made in the plug-in's own window, a moment after the plug-in has settled.

## Install

Needs Cubase 16.0.10 and Cubays 1.2.0 or later.

VST History is not affiliated with Steinberg. A licensed Cubase is required; neither VST History nor Cubays touches Cubase's licensing.

1. In Cubase, open Settings > Mods and install the VST History release zip (or unpack it into `%APPDATA%\Cubays\mods\`).
2. Restart Cubase: a mod that patches Cubase code takes effect at the next start, also when you disable or update it.

## Usage

- **Undo an instrument edit:** open MixConsole History and step back; edits within 10 seconds of each other on one parameter merge into one entry, as in stock Cubase.
- **Undo a preset switch:** step back in MixConsole History; the whole preset returns, not only the parameter values.
- **Undo a Kontakt load:** step back on the `Sound change` entry. After a restore wait about 2 seconds before loading the next sound.
- **Insert effects:** the whole preset is restored for an insert only while its plug-in window is open in Cubase, or when the preset came from Cubase's own preset menu or MediaBay. A switch made with the window closed, or inside an Insert Rack embedded editor, keeps Cubase's parameter-only Undo.
- **Plug-ins with their own Undo:** HALion and Groove Agent lose their internal Ctrl+Z history when a whole state is restored; Serum 2 keeps it, so Ctrl+Z in Serum after a Cubase Undo may step to a stale state. List such a plug-in in `optOutPlugins` (below) to leave it on stock behaviour. Plug-ins that keep document state outside the plug-in (ARA plug-ins such as Melodyne or SpectraLayers) should be listed there too, or switch the insert part off.

## Settings

In Settings > Mods > VST History, or in `settings\vst-history.json`. Changes take effect within a few seconds.

- **Whole-preset Undo for preset switches** (`wholePresetUndo`, on): master switch. Off: edits are still recorded, but Undo of a preset switch restores parameter values only.
- **Whole-preset Undo for insert effects** (`wholePresetUndoInserts`, on): off leaves insert effects on Cubase's parameter-only Undo; instruments are not affected.
- **Undo for instrument loads (Kontakt)** (`loadUndo`, on): the `Sound change` entries. Needs the master switch.
- **Parameters that make an edit a preset switch** (`wholeStateMinParams`, 2, 1 to 64): an edit changing at least this many parameters of one plug-in at once gets a whole-preset Undo even if the plug-in did not announce a switch. 1 = every edit, knobs included (heavier).
- **Largest plug-in state kept (MB)** (`capStateMB`, 8, 1 to 512): a larger state is not kept; that plug-in's switches fall back to parameter-only Undo.
- **All kept plug-in states together (MB)** (`capTotalMB`, 128, 8 to 4096): when reached, the oldest entries lose their stored state and fall back to parameter-only Undo (an entry that is currently undone is never dropped).

File only (`settings\vst-history.json`):

- `loadUndoPlugins`: comma-separated fragments of plug-in class ids (case-insensitive hex) that get `Sound change` entries. Default: Kontakt 7 and 8. A value replaces the default list. The class id is logged once per plug-in (`plug-in class id ...`). Before you add a plug-in, read the note on plug-ins with their own Undo under Usage.
- `optOutPlugins`: comma-separated class ids (or fragments) of plug-ins that never use whole-preset Undo, for plug-ins that do not tolerate a state being set while they process.

## Limits

- Only automatable VST parameters are recorded, as for Cubase's insert effects.
- Not covered: channel strip modules (Gate, Compressor, EQ, ...), sends and Control Room. A switch that changes no automatable parameter (a kit or impulse-response load) makes no History entry and stays non-undoable, except for the plug-ins in `loadUndoPlugins`.
- Rack instruments need at least one active audio output to appear in MixConsole History. Entries are bound to the instrument's first active output; if that output is deactivated while others stay active, its earlier entries disappear (Cubase's channel-lifetime rule) and later edits bind to the next output.
- Delete a track or instrument, edit another one, then Project Undo: the pre-delete edit is not recorded if another edit committed before the undo.
- A plug-in that starts an editing gesture and never ends it makes Cubase hold MixConsole History commits until the gesture ends or the transport stops. Stock Cubase has the same limit for insert effects; admitting instruments widens the exposure.
- A change a plug-in never announces (for example drawing a wavetable, or switching one in Serum 2 or Current) is not seen: Undo of a later switch also rolls it back, and an Undo then Redo of a switch loses such a change made after it.
- Restoring a whole state cuts sounding voices of that instrument, as loading a preset by hand does, and runs on the UI thread (7 to 130 ms measured with Serum 2, Retrologue and Groove Agent). A gesture that moves two or more parameters at once (an X/Y pad, a macro) also gets a whole-state Undo, which is correct but heavier.
- Quick successive switches within Cubase's 0.3 s commit window end up in one entry; a preset switch within 0.5 s after an Undo / Redo is recorded as an ordinary parameter-only entry.
- If a restored state changes a plug-in's latency, Cubase re-activates the insert: reverb and delay tails are cut and a short gap is possible (not triggered by the plug-ins tested).
- VST2 plug-ins without program chunks store only their parameter values and preset name as the state.
- Memory: one stored state per kept entry (about two for a switch made through Cubase's own preset load) plus one per plug-in whose window is open. Under the default caps that is for example about 16,000 entries of a 4 KB state or 185 of a 350 KB one. Stored states are freed within a couple of seconds after a project is closed.
- Kontakt `Sound change` entries: nothing is recorded while the plug-in window is closed, while the mod's own restore is being echoed back, for a GUI action that leaves the state (almost) unchanged (under 512 bytes), or for a plug-in that keeps announcing changes for over 5 seconds. Editing the entry's last automatable parameter by hand within about a second of a load can leave that parameter at the entry's value after an Undo / Redo round trip. A Kontakt change made with its window closed is not undoable on its own.
- Kontakt 8 itself can crash when Cubase quits after one of its library items failed to load ("File not found" / "Content Missing"); this happens without the mod too.
- For an insert effect, a preset switch made with its plug-in window closed, or inside an Insert Rack embedded editor, is undone in parameter values only (a preset from Cubase's preset menu or MediaBay is restored in full). Switch in the plug-in's own window instead.
- After a whole-preset Undo, HALion and Groove Agent have lost their own Ctrl+Z history, and Ctrl+Z inside Serum 2 may step to a stale state. List such a plug-in in `optOutPlugins` to keep Cubase's parameter-only Undo.
- ARA plug-ins such as Melodyne or SpectraLayers keep their edits outside the plug-in state: list them in `optOutPlugins`, or turn **Whole-preset Undo for insert effects** off.

If one of these gets in your way, [open an issue](https://github.com/Cubays/cubays-vst-history/issues). Fixes are welcome as a pull request; the [contribution guide](https://github.com/Cubays/cubays/blob/main/CONTRIBUTING.md) says what to send.

## Changelog

See [CHANGELOG.md](CHANGELOG.md).

## Building

Not affiliated with Steinberg. A licensed Cubase is required, and so is Cubays (the mod loader); this repository
contains neither, it builds only the mod. Cubays never touches Cubase's licensing.

Needs Windows x64, Visual Studio 2022 with the C++ workload (MSVC x64) and CMake 3.21 or newer. In an "x64 Native
Tools" prompt (or any shell where `cl` and `nmake` work):

```
cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```

The staged mod folder (`mod.json`, `vst-history.dll`, `CHANGELOG.md`, `CHANGELOG.zh-CN.md`) and `vst-history-1.2.1.zip` come out in `dist\`. To install, copy
`dist\vst-history` to `%APPDATA%\Cubays\mods\vst-history`, or use Cubays' "Install .zip". The mod is built against the Cubays mod
SDK in `sdk/` (MIT); `sdk/CUBAYS_VERSION` names the Cubays version that copy came from. The guide for mod authors is `sdk/docs/MODS.md` (task index: `sdk/docs/API-INDEX.md`).

The VST 3 interface headers (Steinberg's `vst3_pluginterfaces`, MIT) are not in this repository: the configure step fetches the pinned commit with git, or use `-DVST3_PLUGINTERFACES_DIR=<folder that contains pluginterfaces/>` for a copy you already have.
