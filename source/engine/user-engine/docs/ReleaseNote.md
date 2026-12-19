<!-- markdownlint-disable -->

つよつよAIエージェント連合 (claude, gemini, codex) の手を借りて PV 探索まわりを全面的に作り直したリリース候補バージョンです。
正式リリースではないため、若干のバグや不安定さが残っている可能性があります。

This is a release candidate in which the PV search has been rebuilt from the ground up with the help of a powerful alliance of AI agents (Claude, Gemini and Codex).
As this is not a final release, some bugs or instability may remain.

## 変更点

### 詰み探索

- 詰み探索のアルゴリズムを df-pn+ から df-wpn (weak proof number) に変更しました
- それに伴い、詰み探索全体のデータ構造やロジックが以前よりシンプルになりました
- マルチスレッド探索向けに、ロックなしの読み取りと、書き込み前のロックなしヘッダ確認を導入しました
- マルチスレッド探索で、他スレッドが探索中の局面をやんわりと避けるようにしました
- 高速1手詰ルーチンを高速化しました
- その他、探索速度を向上させる軽微な修正が多数入りました

### 手順構築

- Coding agent を用いてフルスクラッチで書き直しました
- PV 手順を反復的に改善して出力するようになりました
- 人間の直感になるべく近い無駄合除去をするようになりました
- 手順構築の失敗時に代替手順を返すようになりました

### リリース物

- WebAssembly 版を実験的な release 成果物に追加しました
- 配布エンジンの CPU アーキテクチャの選択肢を減らしました
  - Windows: `AVX2`、`SSE42`
  - Mac: `M1`、`M2`、`AVX2`（Intel）
  - Linux: `AVX2`、`SSE42`、`ARM64`
  - Android: `arm64-v8a`
- PGO (Profile-Guided Optimization) 適用済みエンジンを配布するようになりました
- banner 画像（`eval/banner.png`）および icon 画像（`KomoringHeights.ico`）を各配布物に同梱するようになりました

### その他

- ライセンス形態を一部変更しました
- エンジンオプションを整理しました
- 詰将棋探索 `go mate` で、`MultiPV` を無視するようになりました
- ディレクトリ構成や名前空間を整理しました

## Changes


### Mate Search

- Changed the mate search algorithm from df-pn+ to df-wpn (weak proof number)
- Simplified the data structures and logic of the mate search accordingly
- Introduced lock-free reads and lock-free header checks before writing for multi-threaded search
- Made multi-threaded search gently avoid positions being searched by other threads
- Sped up the fast 1-ply mate routine
- Made many other minor changes that improve search speed

### PV Construction

- Rewrote PV construction from scratch with coding agents
- PV sequences are now improved iteratively before output
- Redundant interpositions are now removed in a way closer to human intuition
- A fallback sequence is now returned when PV construction fails

### Release Artifacts

- Added an experimental WebAssembly build to the release artifacts
- Reduced the CPU architecture choices of the distributed engines
  - Windows: `AVX2`, `SSE42`
  - Mac: `M1`, `M2`, `AVX2` (Intel)
  - Linux: `AVX2`, `SSE42`, `ARM64`
  - Android: `arm64-v8a`
- Started distributing engines optimized with PGO (Profile-Guided Optimization)
- Bundled a banner image (`eval/banner.png`) and an icon image (`KomoringHeights.ico`) in each release package

### Other

- Partially changed the licensing terms
- Reorganized the engine options
- `MultiPV` is now ignored in tsume-shogi search (`go mate`)
- Reorganized the directory structure and namespaces
