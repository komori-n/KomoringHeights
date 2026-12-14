<!-- markdownlint-disable-next-line MD041 -->
![Build](https://github.com/komori-n/KomoringHeights/workflows/build/badge.svg?event=push)
![pre-commit](https://github.com/komori-n/KomoringHeights/workflows/pre-commit/badge.svg?event=push)

# KomoringHeights

[English](README.en.md)

KomoringHeights は、DF-WPN（Depth-First Weak Proof-Number）アルゴリズムを用いた[やねうら王](https://github.com/yaneurao/YaneuraOu/)ベースの詰将棋エンジンです。
局面の優劣関係、厳密な千日手検出など、詰将棋特有の探索技法が実装されており、
詰み／不詰の判定を高速に行うことができます。

KomoringHeights 本体は `source/engine/user-engine` 以下に格納されています。
それ以外の `source/` 以下は、ほぼすべてやねうら王由来のファイルです（詳細は「ライセンス」を参照）。

## How to use

[Releases](https://github.com/komori-n/KomoringHeights/releases) からお使いの環境に合った zip を1つダウンロードして、展開してください。
zip 名は `KomoringHeights-<版>-<os>-<arch>.zip` です。

- Windows: まず `windows-AVX2`。起動しなければ `windows-SSE42`
- Mac: M2 以降は `mac-M2`、M1 は `mac-M1`、Intel は `mac-AVX2`
- Linux: x86-64 はまず `linux-AVX2`、起動しなければ `linux-SSE42`。ARM は `linux-ARM64`
- Android: `android-arm64-v8a`

zip には実行ファイル `KomoringHeights-<os>-<arch>`（Windows は `.exe` 付き）、将棋所用の日本語訳 `_ja.txt`（Android 版にはありません）、GPLv3 の全文 `Copying.txt` が入っています。
展開した実行ファイルを GUI にエンジンとして登録してください。`_ja.txt` は実行ファイルと同じフォルダに置いたままにしてください。

このエンジンは USI プロトコルに対応しているため、[将棋所](http://shogidokoro.starfree.jp/)、[ShogiGUI](http://shogigui.siganus.com/)、
[Electron将棋](https://sunfish-shogi.github.io/electron-shogi/)、[ShogiDroid](http://shogidroid.siganus.com/)などの USI 対応 GUI から利用できます。

USIプロトコルの検討機能（`go ...`）および詰将棋解答機能（`go mate ...`）の両方に対応しています。
使用するGUIソフトの仕様に応じて使い分けてください。

詳細なエンジンオプションについては [EngineOptions](source/engine/user-engine/docs/EngineOptions.txt) を参照してください。

## How to Build

PGO（Profile-Guided Optimization）を使ったビルドを推奨します。通常ビルドより高速なバイナリが得られます。
clang と `llvm-profdata` が必要です。

```sh
git clone https://github.com/komori-n/KomoringHeights.git
cd KomoringHeights
git submodule update --init --recursive
cd source
make pgo TARGET_CPU=AVX2 COMPILER=clang++
```

生成されるバイナリは `source/kh-usi-engine-pgo`（通常版と同じ `source/`）です。
計測版のビルド、代表局面での実行によるプロファイル採取、最適化ビルドまでを自動で行います。
PGO は clang 専用です。

お使いのCPUに合わせて `TARGET_CPU=` の部分を書き換えてください。
`TARGET_CPU` に指定可能な文字列の一覧は `source/Makefile` を参照してください。

PGO を使わない通常ビルドは `make -j$(nproc) normal TARGET_CPU=AVX2 COMPILER=clang++` です（生成物は `source/kh-usi-engine`）。

また、ビルドには C++17 対応のコンパイラが必要になります。
GCC 11、Clang 14 より新しいコンパイラのみ動作確認をしています。
これらより古い環境ではサポート対象外となるのでご注意ください。

## References

詰将棋エンジンを作る上で参考にした文献等については[References](source/engine/user-engine/docs/refs.md)を参照してください。

## ライセンス

本リポジトリには、複数の著作権者およびライセンスのコードが含まれています。
各ファイルに著作権表示またはライセンス表示がある場合は、その表示を優先します。

- `source/engine/user-engine/**`: MIT License または GNU General Public License version 3（GPLv3）のデュアルライセンスです。
- やねうら王由来のコード: GPLv3 です。改変・再配布時は、GPLv3 の条件に従ってください。
  やねうら王由来のコードは `source/` 以下の次の部分です（`source/engine/user-engine` を除く）。
  - `source/` 直下のファイル（`*.cpp`、`*.h`、`Makefile` など）
  - `source/book/`、`source/eval/`、`source/extra/`、`source/learn/`、`source/mate/`、`source/props/`、`source/testcmd/`
  - `source/engine/dlshogi-engine/`、`source/engine/tanuki-mate-engine/`、`source/engine/yaneuraou-engine/`、`source/engine/yaneuraou-mate-engine/`
  - リポジトリ直下の `jni/`、`script/android_build.sh`、`script/build.sh`、`script/msys2_build.sh`
- `third-party/**`: 各サブディレクトリのライセンスファイル、または各ファイルのライセンス表示に従ってください。

`source/engine/user-engine` のコードを、GPLv3 で提供されるコードと結合して配布する場合、結合物および生成されたバイナリは GPLv3 の条件に従って配布します。第三者コードの著作権表示およびライセンス表示も保持してください。

公式リリースとして配布するバイナリは、GPLv3 の条件に従って配布します。各配布 zip に全文（`Copying.txt`）を同梱します。

KomoringHeightsを使用してコンピュータ将棋大会等へ参加する場合、改変の有無にかかわらず事前に許可を取る必要はありません。
もし使用していただける場合、アピール文書等で言及していただけると嬉しいです。
