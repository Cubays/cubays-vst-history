[English](ROADMAP.md) | [简体中文](ROADMAP.zh-CN.md) | [繁體中文](ROADMAP.zh-TW.md) | 日本語

# VST History ロードマップ

VST History で計画中の内容です。あくまで計画であり、お約束ではありません。順序や範囲は変わることがあります。

公開済みの内容は [README](README.ja.md) と[変更履歴](CHANGELOG.ja.md)をご覧ください。

## 計画中

- **エディターを閉じているときと埋め込み GUI でのプリセット Undo**：Insert Rack の埋め込み GUI 内で行ったインサートエフェクトのプリセット切り替えに対するプリセット全体の Undo に対応します。あわせて、プラグインのウィンドウを閉じている間にオートメーションや MIDI Remote から行われる切り替えへの対応も、任意で検討しています。
- **Channel Strip モジュール**：内蔵の Channel Strip モジュール（Gate、Compressor、EQ など）に対する MixConsole History とステート全体の Undo を検討します。

## 将来 / アイデア

- **より幅広いプラグインの読み込みとステートへの対応**：プラグイン自体の `Ctrl+Z` の Undo スタックを壊さない形で、Sound change の Undo やスマートなステート更新を、ほかのインストゥルメント（HALion、Groove Agent、Serum 2 のウェーブテーブル編集など）にも任意で広げます。
