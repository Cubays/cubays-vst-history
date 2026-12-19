[English](ROADMAP.md) | [简体中文](ROADMAP.zh-CN.md) | 繁體中文 | [日本語](ROADMAP.ja.md)

# VST History 更新路線圖

這裡記錄 VST History 計畫中的更新。內容僅為計畫而非承諾，先後順序與範圍可能會調整。

已發布的功能見 [README](README.zh-TW.md) 與 [更新日誌](CHANGELOG.zh-TW.md)。

## 已計畫

- **編輯器關閉與內嵌介面下的預設集復原**：支援對在 Insert Rack 內嵌介面中切換插入效果預設集進行整套預設集復原，並可選擇支援在外掛視窗關閉時，透過自動化或 MIDI Remote 觸發的預設集切換。
- **Channel Strip 模組**：評估為內建 Channel Strip 模組（Gate、Compressor、EQ 等）加入混音台歷史與整套狀態復原。

## 遠期 / 構想

- **擴充更多外掛的載入與狀態支援**：視需求將「音色變更」復原或智慧狀態重新整理擴充到更多樂器（如 HALion、Groove Agent 或 Serum 2 的波表編輯），同時避免破壞外掛自身的 `Ctrl+Z` 復原堆疊。
