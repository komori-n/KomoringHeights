# script/ ツール目録

`source/engine/user-engine/script/` にあるツールの一覧です。詳細な引数は各ツールの `--help` と `--print-schema` を正本とします。
パスは repo ルート基準の例のため、`python3 source/engine/user-engine/script/<名前>` の形で実行します。
「テスト」列の `○` は `<名前>_test.py` があることを示します。

## build・worktree

| ツール | 用途 | テスト |
| --- | --- | --- |
| `copy_worktree_build_artifacts.py` | linked worktree へ build 成果物をコピーする。`--auto-source` で再利用元を自動選択する。コピー元の binary が build 入力より古い（stamp だけ書き直した）ときは写さず、`--auto-source` では別候補へ移る | ○ |
| `build_artifact_manifest.py` | worktree 間で再利用する build 成功 stamp を記録・検証する。HEAD に加えて作業ツリーの `source/` tree hash を記録し、`make test-slow`・`make test-pv-regressions`・`make test SANITIZE=thread` の成功 stamp も同形で書く（検査を省く環境変数を指定した実行は `skipped_checks` に記録する）。`--remove` は stamp を消す | ○ |
| `build_pgo.py` | `make pgo` と CI の profile 取得の本体。`make normal PGO=generate` で計測版を build → 代表 5 局面を Threads=1 で実行 → `llvm-profdata merge` → `PGO=use` で再 build し、通常版とは別に `source/kh-usi-engine-pgo` を作る（中間物は `obj/pgo/`）。`--train-only` は profdata の作成まで、`--profdata` は既存 profile での再 build だけを行う（他 variant で取った profile の流用）。manifest に `pgo: true` を記録する | ○ |
| `measure_pgo_nps.py` | 複数の engine の nps を Threads=1・CPU 固定で交互に測り、先頭（通常版）に対する局面ごとの比と幾何平均を出す（通常版 vs PGO 版の比較用） | ○ |
| `job_limit.py` | 並列数の既定を環境変数 `MAX_JOBS` までに抑える。`Makefile` の `GTEST_JOBS` と、CPU 数か 3 以上の固定値を並列数の既定にする script が使う。明示した値（`--jobs` など）は抑えない | ○ |
| `normal_engine.py` | Python テストが使う通常 engine（`source/kh-usi-engine`）の有無と、ソースより古くないかを確認する | ○ |
| `run_python_tests.py` | `make test-python` の本体。Python テストをファイル単位（`usi_final_pv_test.py` だけはテスト単位）で並列実行し、skip された件数と理由を末尾に出す。`# run_python_tests: split=N` の行を持つ重いファイルは N 個に分けて流す。通常 engine が無い・ソースより古いときは `make normal` で build し直してから実行する（`KH_USI_ENGINE` 指定時は build せず、`KH_ALLOW_NO_ENGINE=1` で明示的に省く） | ○ |
| `run_test_with_timeout.py` | `timeout(1)` が無い環境（macOS）で、`Makefile` がテストコマンドを制限時間内に実行する。超過時は SIGTERM、5 秒後に SIGKILL をプロセスグループへ送り、終了コード 124 を返す | ○ |
| `check_slow_gtest_list.py` | `tests/slow_gtests.txt` を読み、`make test` / `make test-slow` 用の `--gtest_filter` を作る。一致するテストがない行があれば失敗する | ○ |
| `check_usi_options_ja.py` | 通常 engine の `usi` 出力（オプション名と combo の `var` 名）と、将棋所用の訳 `docs/usi_options_ja.txt` のキーが過不足なく一致するか、書式（UTF-8・BOM なし・LF・訳に空白なし）が正しいかを検査する。`--engine`・`--ja-file` で対象を変えられる。`check_usi_options_ja_test.py` 経由で `make test-python` が実行する | ○ |
| `check_usi_smoke.py` | USI エンジンを実行し、`usi`・`isready`・短い詰将棋の `go mate`・`quit` が正常終了するかを標準ライブラリのみで検査する。クラッシュ・無応答・不詰/timeout・非 0 終了で失敗する。CI（`.github/workflows/build.yml`）と `check_usi_smoke_test.py` から呼ぶ | ○ |
| `check_static_init.py` | 通常 build のオブジェクト（`obj/engine/user-engine/srcs/**/*.o`）に動的グローバルコンストラクタ（`_GLOBAL__sub_I_*`・`__cxx_global_var_init*`・`.init_array`・`@llvm.global_ctors`）が無いことを検査し、翻訳単位間の静的初期化順（SIOF）の回帰を防ぐ。`check_static_init_test.py` 経由で `make test-python` が実行する | ○ |
| `check_lint_baseline.py` | 抑制コメント（`NOLINT` 系・`check-file-lines: ignore`・`markdownlint-disable`・`shellcheck disable`・`noqa`・`TSAN_EXCLUDED_GTESTS`）の種類別件数を `lint-baseline.json` と比べ、増えていたら失敗する。pre-commit は `--staged --warn-only` で呼び、全体の超過は表示だけにして、基準値を上げずに抑制を増やす commit だけ失敗にする。`--update` で基準値を実測値に書き換える | ○ |
| `measure_search_metrics.py` | `srcs/komori/search` の行数・複雑度・メンバ数・include 依存・`NOLINT` などの指標を測る。`--check-baseline fast` は clang 不要の 5 指標を `lint-baseline.json` と比べ（pre-commit は `--warn-only` で呼び、表示だけにする）、`--check-baseline full` は全 23 指標を比べる（`make lint-full` から呼ぶ）。`--targets` で `targets.json` の目標値と照合する | ○ |
| `targets.json` | search と pv のリファクタ指標の目標値（23 指標）。`measure_search_metrics.py --targets` の入力 | |
| `kh_env_policy_test.py` | `srcs/komori` が環境変数を読まないことを検査する方針テスト。単独のテストで、対になるツールは無い | |
| `catalog_policy_test.py` | 方針テスト。`script/README.md` と子ディレクトリの README.md の目録と「テスト」列、直下の script と C++ テストが子ディレクトリのファイルを import も取り込みもしないこと、`docs/README.md` と、あれば `docs/dev/` の索引、文書の `make` ターゲットと path、`srcs/komori` の fixture 名・SFEN リテラルを検査する。違反を一時ディレクトリに作る単体テストを含む | |
| `check_hooks_installed.py` | git の hook 導入を検査する。`.pre-commit-config.yaml` が使う hook 種別（`pre-commit`、設定に `commit-msg` 段があれば追加）が共有 hooks ディレクトリ（`git rev-parse --git-path hooks`）に実行可能な pre-commit 生成の hook（目印行を持つ）として無ければ、導入コマンドを示して失敗する。`CI` 環境変数が空でないときだけ省く。`copy_worktree_build_artifacts.py --auto-source` と `make test` が呼ぶ | ○ |
| `heavy_lock.py` | ロックファイルを `fcntl.flock` で排他に取ってからコマンドを exec する(`flock -w <秒> -E <code>` の代わり。macOS には `flock(1)` がない)。待ちが上限を超えたら指定の終了コードで失敗する。`make test` などの重い検査の直列化に使う | ○ |
| `check_commit_msg.py` | `commit-msg` hook の本体。`subject-ascii` は件名が ASCII だけかを検査する。 | ○ |
| `check_glossary.py` | commit で足した行（staged diff の追加行）の Markdown 本文と C++ コメントに、`docs/dev/glossary.md` の「確定済みの完全一致リスト」にある禁止表記があれば、正式な表記を示して止める。インラインコードとコードフェンスは見ない。「完了後に有効化」付きの行は無効。既存の行は止めず、誤検知は用語集の表から外して直す。pre-commit の `check-glossary` から呼ぶ | ○ |
| `check_file_lines.py` | `srcs` 配下の C++ ファイルの行数が上限（p99）を超えていないか検査する。pre-commit は `--staged --warn-only` で呼び、全体の超過は表示だけにして、基準値を上げずに抑制を増やす commit だけ失敗にする。既存の超過ファイルは先頭10行以内の `// check-file-lines: ignore` 行コメントで除外する | ○ |
| `check_gtest_name_length.py` | `tests/` の gtest の test 名が 60 文字以内か検査する。既存の超過分は `lint-baseline.json` の `long_gtest_names` に載せ、一覧にない超過と、超過でなくなったのに残る項目を失敗にする。`make test` と pre-commit の `check-gtest-name-length` から呼ぶ | ○ |
| `check_include_layers.py` | `srcs/komori` のディレクトリ間の `#include "komori/..."` 依存を `srcs/komori/DEPENDENCIES` のルールに照らして検査する。pre-commit の `check-include-layers` hook から呼ぶ | ○ |
| `check_pv_duplication.py` | 手順構築の重複(`+ 3` 直書き、返却局面の詰みを読む入口、静的な無効合の条件、engine 層の構築の流れ、ResolveMate の OR/AND 共通処理、`ShortenWriteUndo` の手書き、表示の仕上げの呼び出し、`limit_hit` の名前)を名前と場所の表で数え、上限を超えたら失敗する。`--list` で場所を出す。pre-commit の `check-pv-duplication` hook は `--warn-only` で呼び、表示だけにする | ○ |
| `run_clang_tidy_full.py` | `make lint-full` と `make lint-changed` の本体。`--changed [BASE]` は BASE（既定 HEAD）から変更した `srcs`・`tests` のファイルだけを検査し、変更した `.hpp` はそれを include する `.cpp` を翻訳単位にする（`make lint-changed`）。optional-access の件数は `lint-baseline.json` と比べ、超過なら失敗する。一時 compile database を作り `run-clang-tidy` で `srcs`・`tests` の全 `.cpp` を検査する（約4分）。commit 時の clangd-tidy が実行しない `bugprone-use-after-move` と `bugprone-unchecked-optional-access` を補う。optional は PV 側に既知の件があるため基準値との比較だけで、`--fail-on-optional` で全件を失敗に数える | ○ |
| `build_kh_revision.py` | git revision を `git archive` で展開して KH をビルドし、ローカルキャッシュする。submodule が未初期化の worktree では `git rev-parse --git-common-dir` 下の `modules/<path>` から取り出す（無ければ path と commit を示して失敗し、fetch はしない） | ○ |
| `build_pv_mate1_scan.sh` | `pv_mate1_scan` helper をビルドする | |
| `pv_mate1_scan.cpp` | mate1 見逃しを走査する helper の C++ ソース | |

## USI ケース実行・比較

`run_usi_cases.py` は `--threads` が必須です。省略すると engine 既定値（4）で暗黙に動く代わりにエラー終了します。engine 本体の既定値は変えていません。

| ツール | 用途 | テスト |
| --- | --- | --- |
| `run_usi_cases.py` | YAML suite または `.sfen` を USI engine に流し、1 case 1 JSONL を出す。判定は `result`・`min_mate_len`・`max_mate_len`・手数の完全一致 `mate_len` | ○ (`usi_final_pv_test.py` も含む) |
| `exact_memo_probe.cpp` | メモ定義の最短手数と手順を厳密に求める helper の C++ ソース(`build_pv_mate1_scan.sh` に `PROBE_SRC` を渡してビルド)。`tests/search/mate_length_oracle_test.cpp` が取り込むため、子ディレクトリでなく直下に置く。`--rule` で無駄合の定義の候補に切り替えて比べられる。`--mode classify` は AND 節点の各応手の L と、合の T(P)、T(P返却)、規則の判定を出す。無効合の `T(P)` は根から `--capture-mate-cap`(既定は `--max-cap`)手の地平まで探す。`--mode within --cap M` は根の cap を小さい順に M まで `Within` で読み(証明できた詰みが出たら止める)、`verdict`(yes・no・unknown・cutoff)を返す。結論は地平(`--max-cap`)に依る | |
| `short1000_exact_length_test.py` | `tests/integration/short1000_exact_length.yaml`(short1000 で KH・DB・`exact_memo_probe` の手数が一致し、速く解ける問題)を通常 engine に流し、`mate_len` の完全一致で手数を固定する。9手以下の問題を `exact_memo_probe` の核と比べる gtest は `tests/search/mate_length_oracle_test.cpp` | |

## mate1 走査

| ツール | 用途 | テスト |
| --- | --- | --- |
| `mate1ply_golden.cpp` | `Mate::mate_1ply` / `mate_1ply_for_pv` の golden データを作る・照合する helper。`fuzz`（詰将棋風のランダム局面）・`mutate`（既存局面の近傍）・`eval`（SFEN から golden TSV）・`check`（現在の実装との全件照合）・`stats`（結果の分類件数）・`select`（分類ごとの抜き取り）を持つ。高速化の前後で出力が変わらないことは、編集前の実装で `eval` した TSV を `check` で照合して確かめる | |
| `build_mate1ply_golden.sh` | `mate1ply_golden` を `out/mate1ply_golden` にビルドする。object は `obj/mate1ply-golden` に残し、変更した翻訳単位だけ再コンパイルする。`COVERAGE=1` で LLVM のカバレッジ計装を付ける | |

## PV 実験・安定性

| ツール | 用途 | テスト |
| --- | --- | --- |
| `summarize_failed_cases.py` | `run_usi_cases.py` の JSONL から失敗 case 名と理由を1行ずつ出す（test-pv-regressions 用） | ○ |
| `search_settings.py` | 診断系の旧 USI オプション・環境変数 `KH_PV_*` を `SearchParameterFile` の JSON へ、`FinalPvConstruction`・`PvCertifiedRepair` などの旧 USI オプションを `PvMode` と JSON キーへ変換して渡す共有ヘルパー | ○ |

## 内部ヘルパー

| ツール | 用途 | テスト |
| --- | --- | --- |
| `final_pv_checker.py` | `pv_mate1_scan` で最終 PV の合法性と終端、探索前の手順を保存 TT とは独立に検査する。`tests/binary/test_real_final_checker.py`(`make test-binary`)が使う | ○ |
| `tooling_paths.py` | tooling 共通のパスヘルパー | |
| `usi_process.py` | USI プロセスの送受信、info 行の解析、引数ヘルパーの共通部 | |
