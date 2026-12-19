[English](ROADMAP.md) | 简体中文 | [繁體中文](ROADMAP.zh-TW.md) | [日本語](ROADMAP.ja.md)

# VST History 更新路线图

这里记录 VST History 计划中的更新。内容仅为计划而非承诺，先后顺序与范围可能会调整。

已发布的功能见 [README](README.zh-CN.md) 与 [更新日志](CHANGELOG.zh-CN.md)。

## 已计划

- **关闭编辑器与嵌入界面下的预设撤销**：支持对在 Insert Rack 嵌入界面中切换插入效果预设进行整套预设撤销，并可选支持通过自动化或 MIDI Remote 在插件窗口关闭时触发的预设切换。
- **Channel Strip 模块**：评估为内置 Channel Strip 模块（Gate、Compressor、EQ 等）加入混音台历史记录与整套状态撤销。

## 远期 / 构想

- **扩展更多插件的载入与状态支持**：按需求将“音色变更”撤销或智能状态刷新扩展到更多乐器（如 HALion、Groove Agent 或 Serum 2 的波表编辑），同时避免破坏插件自身的 `Ctrl+Z` 撤销栈。
