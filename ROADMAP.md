English | [简体中文](ROADMAP.zh-CN.md) | [繁體中文](ROADMAP.zh-TW.md) | [日本語](ROADMAP.ja.md)

# VST History Roadmap

What is planned for VST History. These are plans, not promises; the order and scope may change.

For what is already shipped, see the [README](README.md) and the [changelog](CHANGELOG.md).

## Planned

- **Closed-editor & embedded-GUI preset Undo**: support whole-preset Undo for insert-effect preset switches made inside Insert Rack's embedded GUIs, and optionally for switches triggered via automation or MIDI remote while the plug-in window is closed.
- **Channel Strip modules**: evaluate MixConsole History and whole-state Undo for built-in Channel Strip modules (Gate, Compressor, EQ, and similar).

## Later / ideas

- **Broader plug-in load & state support**: optionally extend Sound-change Undo or smart state refresh to additional instruments (such as HALion, Groove Agent, or Serum 2 wavetable edits) without breaking plug-ins' own `Ctrl+Z` undo stacks.
