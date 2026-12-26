<!-- markdownlint-disable -->

つよつよAIエージェント連合 (claude, gemini, codex) の手を借りて、PV 探索まわりを全面的に作り直しました。

## 変更点

### 詰み探索

- 詰み探索のアルゴリズムを df-pn+ から df-wpn (weak proof number) に変更しました
- それに伴い、詰み探索全体のデータ構造やロジックが以前よりシンプルになりました
- 置換表を作り直し、`USI_Hash` のメモリをほぼ使い切れるようになりました
- その他、探索速度を向上させる軽微な修正が多数入りました

### 手順構築

- Coding agent を用いてフルスクラッチで書き直しました
- PV 手順を反復的に改善して出力するようになりました
- 人間の直感になるべく近い無駄合除去をするようになりました
- 手順構築の失敗時に代替手順を返すようになりました

### リリース物

- 実験的なリリース物を2つ追加しました
  - WebAssembly 版: 将棋 GUI [ShogiHome](https://github.com/sunfish-shogi/shogihome) の [WebAssembly エンジンの仕様](https://github.com/sunfish-shogi/shogihome/blob/main/specs/wasm-engine-abi.md)（`shogihome-wasm-engine/1`）に合わせたエンジンです
  - ShogiDroid2 版: Android の将棋アプリ ShogiDroid2 にエンジンを追加するための APK です
- 配布エンジンの CPU アーキテクチャの選択肢を減らしました
  - Windows: `AVX2`、`SSE42`
  - Mac: `M1`、`M2`、`AVX2`（Intel）
  - Linux: `AVX2`、`SSE42`、`ARM64`
  - Android: `arm64-v8a`（ShogiDroid 初代向け）
- PGO (Profile-Guided Optimization) 適用済みエンジンを配布するようになりました
- banner 画像（`banner.png`）および icon 画像（`KomoringHeights.ico`）を各配布物に同梱するようになりました

### その他

- ライセンス形態を一部変更しました
- エンジンオプションを整理しました
- 詰将棋探索 `go mate` で、`MultiPV` を無視するようになりました
- ディレクトリ構成や名前空間を整理しました
