# 実験的なWebAssembly版

`shogihome-wasm-engine/1`のJavaScriptインターフェースを使い、USIコマンドを1行ずつ送受信するpthread版である。未解決の互換性制約があるため、配布・統合可能な完成版ではない。

## ビルド

Emscripten 6.0.6、GNU make 4.3以降、およびリポジトリの`third-party/saturation_arithmetic`サブモジュールが必要である。リポジトリ直下から実行する。

```sh
cd source
make -f engine/user-engine/wasm/Makefile wasm \
  COMPILER=em++ TARGET_CPU=OTHER WASM_OUT=/absolute/path/to/output -j3
```

指定先に`kh.js`、`kh.wasm`、`engine.json`、`LICENSE.txt`を生成する。`WASM_OUT`を省略すると`source/engine/user-engine/wasm/out/`に出力する。オブジェクトとビルド設定も同じ出力先に置く。既存のネイティブビルドとは分離している。

build CI(`.github/workflows/build.yml`の`wasm`ジョブ)は同じ手順でビルドだけを行い、4ファイル(`kh.js`、`kh.wasm`、`engine.json`、`LICENSE.txt`)を`KomoringHeights-wasm.zip`にまとめて`build-wasm`アーティファクトとして保存する。タグ付き(`kh-v<版>`)のRelease(`.github/workflows/release.yml`)では、この4ファイルにリポジトリ直下の`Copying.txt`を加えた5ファイルを`KomoringHeights-<版>-wasm.zip`にまとめて配布する。CIではスモークテストを実行しない。

ShogiHomeに組み込むときは生成した4ファイルを同じエンジンディレクトリに置く。評価関数ファイルの追加配置は不要である。結合物はGPLv3の条件に従う。

## 接続とスレッド

非同期ファクトリーが返すオブジェクトは`postMessage`、`addMessageListener`、`removeMessageListener`、`terminate`を提供する。`dataFiles`は使わないため`FS`は公開しない。USI行は制御Workerから専用pthreadのキューへ渡す。探索を実行するpthreadと制御Workerを分離し、`stop`と`gameover`は探索の停止フラグも直ちに設定する。`quit`と`terminate`以降の出力は抑止する。

ブラウザでは共有Wasmメモリと`SharedArrayBuffer`が必要で、配信側がcross-origin isolationを設定する。
例えばCOOPを`same-origin`、COEPを`require-corp`にする。
非isolated環境向けの単一スレッド版はない。
pthread poolは8、Wasm最大メモリは4 GiB(wasm32の上限)、pthreadごとのスタックは8 MiBでビルドする。
これらは検証用の設定であり、すべての局面で十分とは限らない。

`Threads`は1〜4、`USI_Hash`は16〜2000 MiBで、既定値はそれぞれ1と256 MiBである。
`USI_Hash`は総使用量ではない。
範囲外の値は`info string unsupported or invalid option`で拒否し、直前の値を保つ。
`USI_Hash`の上限はWasmの最大メモリ4 GiBから探索スタックなどの余裕を引いた値である。
置換表は1回の連続確保で、確保に失敗するとエンジンが終了する。
メモリの少ない端末では`USI_Hash`を下げる。
Node 26では`USI_Hash=2000`のisreadyが約0.5秒、プロセス全体のRSSが約2.2 GiBだった。
256 MiBまでは起動時間が32 MiBと変わらなかった。
Threadsの上限は、制御とタイマーのpthread2本に探索thread4本を足しても
pthread pool 8に収まる値である。
`Threads`は主探索の並列化である。
同一モジュールの探索は直列化する。
複数モジュールの長時間の並列実行と総メモリ量は未検証である。

## USIの対応範囲

`usi`、`setoption`、`isready`、`usinewgame`、`position startpos`、
`position sfen ... moves ...`、`go`、`go mate`、`stop`、`gameover`、`quit`を受け付ける。
変更できるオプションは`USI_Hash`、`Threads`、`MultiPV`、`NodesLimit`、`PvInterval`と、
falseのみ受理する`USI_Ponder`である。
`MultiPV`は1に限定する。`go depth`、`searchmoves`、ponderは未対応である。
未対応の`go`には診断行と`bestmove resign`または`checkmate timeout`を返すため、その指定での対局には使用できない。

通常`go`の時計指定は残時間・秒読み・加算から暫定の`movetime`を計算し、タイマーからも停止を要求する。
残時間を指定するときは`btime`と`wtime`の両方が必要であり、片方だけの指定と`go movetime 0`は無効入力として扱う。
探索側の停止確認には間隔があるため、厳密な時計期限は保証しない。
`go mate`はネイティブの時間指定と最終手順構築の猶予を維持する。
入力SFENの形式、駒数、履歴の合法手、玉捕獲、探索対象の玉を検査するが、
すべての局面不正を検出する完全な検証器ではない。

KHの0手詰は`info string mate 0 moves`に続き、手のない`checkmate`を返す。
同じ局面でx64ネイティブ版も同じ2行を出力する。
ShogiHome固定版`185c52c`の実Web GUIではこの応答後も詰探索が終了しないことを確認した。
同版のネイティブ受信処理に実x64エンジンを接続した試験でも、同じ応答を受信後に詰探索待ちが続いた。
どちらの受信処理も`checkmate`の直後に半角空白が続く行だけを受け付ける。
Web GUIでは末尾空白を付けても空文字を指し手として処理してエラーになる。
ネイティブ版GUIでの表示は未確認である。
0手詰の連携は未解決であり、不詰やタイムアウトに変換してはいけない。
証明済みで最終PVが未完成の場合は、ネイティブと同じ`kh_mate_proof`情報と`checkmate timeout`を返す。

## 検証

Node 26でのスモークテストは、ShogiHome v1.30.0のデスクトップ版と同じ`printErr`、`locateFile`、`mainScriptUrlOrBlob`、`thisProgram`、`arguments`をファクトリーへ渡す。
Emscriptenは`INCOMING_MODULE_JS_API`にないプロパティを渡されると起動時にabortするため、リンク設定はこれらを受け付ける必要がある。

```sh
node source/engine/user-engine/wasm/node-smoke.mjs /absolute/path/to/output/kh.js
```

Emscriptenを使わない設定の検査は`make test`の`tests/python/test_wasm_module_options.py`が行う。
`KH_WASM_OUT`に成果物のディレクトリを指定すると、同じテストが上のNodeスモークも実行する。

ChromiumのスモークテストにはPlaywrightが必要である。`KH_WASM_OUT`で成果物の場所を指定できる。

```sh
KH_WASM_OUT=/absolute/path/to/output node source/engine/user-engine/wasm/browser-smoke.mjs
```

複数モジュールの独立性を調べる追加テストは以下のように実行する。

```sh
node source/engine/user-engine/wasm/multi-node.mjs /absolute/path/to/output/kh.js
KH_WASM_MULTI=1 KH_WASM_OUT=/absolute/path/to/output node source/engine/user-engine/wasm/browser-smoke.mjs
```

スモークテストは詰み・不詰・0手詰・不正入力・停止・入力順序・Hash上限・4スレッドを確認する。
ShogiHomeの適合性テストは固定リビジョン`185c52c`で20件成功したが、0手詰と探索中のstopは含まれていない。
NodeとChromiumで2モジュールを同時に探索させ、一方のstop後と終了後にそれぞれ250 ms、
他方の終端が来ないことと、その後のstop・再探索を確認した。
この観察窓を超えて起きる干渉は除外できない。
Chromiumでは1 msの時計指定に約2.5秒かかった試行があり、同じ試験の再実行は成功した。
短時間指定の応答は安定していない。

実GUIでの0手詰の互換対応、長手数・千日手・強制終了競合・複数同時モジュール・メモリ不足・各ブラウザでの対応は別途検証が必要である。
