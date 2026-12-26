<!-- markdownlint-disable-next-line MD033 MD041 -->
<p align="center"><img src="assets/brand/banner-readme.png" alt="KomoringHeights" width="640"></p>

![Build](https://github.com/komori-n/KomoringHeights/workflows/build/badge.svg?event=push)
![pre-commit](https://github.com/komori-n/KomoringHeights/workflows/pre-commit/badge.svg?event=push)

# KomoringHeights

[English](README.en.md)

KomoringHeights は、DF-WPN（Depth-First Weak Proof-Number）アルゴリズムを用いた[やねうら王](https://github.com/yaneurao/YaneuraOu/)ベースの詰将棋エンジンです。
局面の優劣関係、厳密な千日手検出など、詰将棋特有の探索技法が実装されており、
詰み／不詰の判定を高速に行うことができます。

KomoringHeights 本体は `source/engine/user-engine` 以下に格納されています。
それ以外の `source/` 以下は、ほぼすべてやねうら王由来のファイルです（詳細は「Licenses」を参照）。

## How to Use

[Releases](https://github.com/komori-n/KomoringHeights/releases) からお使いの環境に合ったファイルをダウンロードしてください。

zip は展開し、中の実行ファイルを GUI にエンジンとして登録してください。
このエンジンは USI プロトコルに対応しているため、[将棋所](http://shogidokoro.starfree.jp/)、[ShogiGUI](http://shogigui.siganus.com/)、
[Electron将棋](https://sunfish-shogi.github.io/electron-shogi/)、[ShogiDroid](http://shogidroid.siganus.com/)などの USI 対応 GUI から利用できます。

Android 版は、使うアプリによってファイルが違います。

- ShogiDroid2: `KomoringHeights-<版>-shogidroid2.apk` をインストールし、ShogiDroid2 のエンジン選択画面で KomoringHeights の右のコピーボタンを押してください
- ShogiDroid（初代）: `KomoringHeights-<版>-android-arm64-v8a.zip` を展開し、中の実行ファイルを登録してください。ShogiDroid2 では利用できません

USIプロトコルの検討機能（`go ...`）および詰将棋解答機能（`go mate ...`）の両方に対応しています。
使用するGUIソフトの仕様に応じて使い分けてください。

詳細なエンジンオプションについては [EngineOptions](source/engine/user-engine/docs/EngineOptions.txt) を参照してください。

## How to Build

ビルドには C++17 対応のコンパイラが必要になります。
GCC 11、Clang 14 より新しいコンパイラのみ動作確認をしています。
これらより古い環境ではサポート対象外となります。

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

## References

詰将棋エンジンを作る上で参考にした文献等については[References](source/engine/user-engine/docs/refs.md)を参照してください。

## Licenses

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
- `assets/brand/**`: ロゴ・アイコン・バナーは MIT License・GPLv3 の対象外です。[`assets/brand/LICENSE`](assets/brand/LICENSE) に従ってください。

`source/engine/user-engine` のコードを、GPLv3 で提供されるコードと結合して配布する場合、結合物および生成されたバイナリは GPLv3 の条件に従って配布します。第三者コードの著作権表示およびライセンス表示も保持してください。

公式リリースのエンジンは、GPLv3 の条件に従って配布します。各配布 zip に全文（`Copying.txt`）を同梱します。
リリース品に同梱の `banner.png`・`KomoringHeights.ico` は GPLv3 の対象外で、ライセンスはzip内の `LICENSE-brand.txt` に従います。

KomoringHeightsを使用してコンピュータ将棋大会等へ参加する場合、改変の有無にかかわらず事前に許可を取る必要はありません。
もし使用していただける場合、アピール文書等で言及していただけると嬉しいです。

## 支援

開発を支援していただける場合は、[GitHub Sponsors](https://github.com/sponsors/komori-n) からお願いします。
