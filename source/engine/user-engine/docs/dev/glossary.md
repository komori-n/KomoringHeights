# 用語集

読者は開発者。kh の文書、設定、識別子、コメントで使う表記を定め、`script/check_glossary.py` が禁止表記の表を読む。

## 用語一覧

### 探索アルゴリズムと証明状態

| 正式な日本語表記 | 英語表記 | 識別子に使う語 | 定義 | 使わない揺れ |
| --- | --- | --- | --- | --- |
| DF-WPN | DF-WPN | `df_wpn` | KomoringHeights が採用する Depth-First Weak Proof-Number 探索手法 | 旧方式、文献、根の df-pn 以外で `df-pn` と混同する表記 |
| 根の df-pn | root df-pn | `RetSqDfpn`、`dfpn` | 証明の後に、根の返却則の最短手数を読む探索器。詰み探索の DF-WPN とは、問いも表も別である | `df-pn` 単独（文脈で分かるときを除く） |
| 前提 | premise | `premise` | 根の df-pn で、経路上の局面が詰まないことを仮定して得た不詰の、その局面。同じ局面が経路にあるときだけ、この不詰を使える | — |
| `pn` | proof number | `pn` | OR 局面を詰みと証明するために必要な最小評価コスト。日本語文中も `pn` を正式とし、初出だけ「証明数（`pn`）」を許す | `証明数`（初出説明を除く通常文中） |
| `dn` | disproof number | `dn` | AND 局面を不詰と反証するために必要な最小評価コスト。日本語文中も `dn` を正式とし、初出だけ「反証数（`dn`）」を許す | `反証数`（初出説明を除く通常文中） |
| `thpn` / `thdn` | threshold pn / threshold dn | `thpn` / `thdn` | DF-WPN で親から子へ渡す `pn` と `dn` のしきい値 | `PNしきい値`、`閾値` との混用 |
| しきい値 | threshold | `threshold` | 探索の打ち切りや TT 削除で基準にする境界値 | `閾値` |
| 詰み | mate | `mate` | 盤面と持駒から攻方が必ず詰ませられるという性質または結論 | 探索状態の意味で「証明」と混用する表記 |
| 不詰 | nomate | `nomate` | 盤面と持駒から攻方が詰ませられないという性質または結論 | 探索状態の「反証済み」と区別しない表記 |
| 証明済み | proven | `proven` | 詰み探索または TT 上で `pn == 0` として詰みが確定した状態 | 日本語文中の `proven`（「詰みが proven された」等） |
| 反証済み | disproven | `disproven` | 詰み探索または TT 上で `dn == 0` として不詰や千日手が確定した状態 | 日本語文中の `disproven` |
| 未解決 | unknown | `unknown` | 証明も反証も確定していない探索または TT 上の状態 | `未証明`、日本語文中の `unknown` |
| 詰み探索 | proof search | `search` | PV scope の外で DF-WPN により詰みを証明する前段の探索。手順構築や有限探索と区別する。やねうら王由来の `source/mate/`（n手詰め）や `docs/USI拡張コマンド.txt` の「詰み探索」とは別物であり、user-engine 外は改名しない | `通常探索`（TT の通常エントリ、`go` と `go mate` の対比、upstream 由来箇所を除く）、単独の「探索」で手順構築や有限探索と混ぜる表記 |
| 有限探索 | bounded search | `finite_search` | ノード上限または手数上限を付けて行う独立した補助探索 | `独立探索`、仮想捕獲確認を「局所探索」と呼ぶ混用 |
| TCA | Threshold Controlling Algorithm | `tca` | 無限ループを防ぐためしきい値を一時的に延長する制御 | `しきい値制御` などの独自訳 |
| 千日手 | repetition | `repetition` | 探索経路上で過去と同一または攻方持駒が劣る局面に戻ること | グラフ閉路と区別しない「ループ」 |
| 循環 | cycle | `cycle` | TT 証明や規則証拠の参照関係が閉路を作ること | TT の閉路を指す「ループ」（制御構造の「主ループ」「復元ループ」は別） |
| 優等 / 劣等 | superior / inferior | `superior` / `inferior` | 同一盤面で一方の攻方持駒が他方を包含する優劣関係 | `優越`（文献タイトル引用を除く） |

### 将棋の盤面、手番、持駒

| 正式な日本語表記 | 英語表記 | 識別子に使う語 | 定義 | 使わない揺れ |
| --- | --- | --- | --- | --- |
| 攻方 | attacker | `attacker` / `or_color` | 詰みを目指す側の手番 | `攻め方` |
| 玉方 | defender | `defender` / `and_color` | 詰みを逃れる側の手番 | `受け方`、`受方` |
| 局面 | position | `node` / `pos` | 盤面、手番、双方持駒からなる将棋の状態 | 探索数やグラフ頂点を指す用途での「局面」混用 |
| ノード | node | `node` | 探索木や証明グラフの頂点、および探索した局面の数え単位 | `節点` |
| OR局面 | OR node | `or_node` | 攻方が手を選ぶ局面 | `ORノード`、日本語文中の `OR node` |
| AND局面 | AND node | `and_node` | 玉方がすべての合法応手で逃れようとする局面 | `ANDノード`、日本語文中の `AND node` |
| 根 | root | `root` | 探索や証明木の起点となる局面（複合語では `root` 併用可） | `ルート`（`ルート局面`、`ルートノード`） |
| 持駒 | hand | `hand` | 盤上で取られ、盤外に保持されている駒 | `持ち駒` |
| 証明駒 | proof hand | `proof_hand` | 詰みを成立させるために必要な最小限の攻方持駒 | 不詰側の反証駒を誤って「証明駒」と呼ぶ表記 |
| 反証駒 | disproof hand | `disproof_hand` | 不詰を成立させるのに十分な攻方持駒 | 「証明駒」の誤用 |
| 駒余り | unused pieces | `unused` | 詰み手順の終端で攻方持駒に残る駒の数 | `余り駒`、識別子 `num_not_used`、`effective_not_used`（診断出力キー `num_not_used=`、`pv_num_not_used=`、`effective_not_used=`、`pv_effective_not_used=`、`previous_effective_not_used=`、および実験 script の JSON キーは保存済みログと `summary.jsonl` との互換を保つため残す） |
| 指し手 | move | `move` | 合法手 1 手 | 履歴や進行の意味を伴わない単なる手への `着手` |
| 王手 | check | `check` | 玉に迫る攻方の指し手 | — |
| 応手 | defense | `defense` / `evasion` | 王手に対する玉方の合法な受けの手 | 攻方の手に対する「応手」 |

### 置換表（TT）と保護

| 正式な日本語表記 | 英語表記 | 識別子に使う語 | 定義 | 使わない揺れ |
| --- | --- | --- | --- | --- |
| TT（初出は置換表） | transposition table | `tt` | 局面の探索結果を保持するハッシュ表。文中では `TT` と書く | `テーブル`（単独） |
| 通常TT | regular transposition table | `regular_table` | 詰み探索と手順構築の主経路で共有する置換表 | 対比文脈以外での `共有TT`、`shared TT` |
| 千日手表 | repetition table | `repetition_table` | 千日手と判定した経路のハッシュ値から、同じ局面が最初に現れた深さを引く置換表。`USI_Hash` を通常TT と分け合う | `千日手テーブル` |
| 専有TT | private transposition table | `private_tt` | 仮想捕獲や認証修復など、通常 TT を汚さないために隔離して使う一時的な置換表 | `専用TT`、日本語文中の `private TT` |
| TTエントリ | TT entry | `entry` | 置換表に記録する 1 局面分の証明、反証、未解決データ | `TTエントリー`、`エントリー`、`TT項目` |
| TTスロット | TT slot | `slot` | 置換表の内部配列における物理的な格納枠 | 論理データの意味での `slot`、物理枠の意味での `entry` |
| バケット | bucket | `bucket` | 連続した 4 件の TTスロット。通常TT では 128 バイト、千日手表では 64 バイトで、キャッシュ効率の単位になる | `組`、`クラスタ` |
| レベル | level | `CandidateRange::Level` / `level` | 盤面キーだけで決まる離れた 2 バケット（8 件）の TTスロット。最初がレベル 0 で、通常TT の entry はレベルの中だけに置く | `段`、`候補の段`、`バケット`（レベルの意） |
| あふれ先のレベル | spill level | `spill` | レベルがあふれた盤面が続けて使う、レベル 1 以降のレベル | `逃がし先`、`オーバーフロー領域` |
| あふれフラグ | spill flag | `spill_flag` | 盤面キーの 16 分類ごとに「次のレベルにも候補があるかもしれない」を表す 1 ビットのフラグ。レベルの先頭 3 件の TTスロットが 16 個を 1 組ずつ持ち、どれかの組で立っていれば次のレベルを読む | `印`、`逃がし先の印`、`リンク`、`link` |
| フラグの片付け | spill flag sweep | `sweep` | 混んだ通常TT のバケットを順に回り、使用中の TTエントリに要らなくなったあふれフラグを消す処理。1 周で 1 組だけを消す | `掃除`、`GC` |
| 追い出し | eviction | `evict` | 盤面キーや経路ハッシュ値で決まる候補の TTスロットが満杯のとき、既存の TTエントリを新しい TTエントリで置き換えること | `GC` |
| PV保護 | PV protection | `protection` | 手順構築中に TT エントリを追い出しや未保護の短い上書きから守る印 | `保護`、`protect`（容量管理の「保護対象」と混同するため）、識別子 `pv_protect` |
| PV保護世代 | PV protection generation | `protection_generation` | 現在の手順構築反復で有効な PV 保護の世代番号（0 は未保護） | `保護世代`、`protect_generation`、`pv_protect_generation` |

### 手順構築、手数尺度、証明データ

| 正式な日本語表記 | 英語表記 | 識別子に使う語 | 定義 | 使わない揺れ |
| --- | --- | --- | --- | --- |
| 手順構築 | PV construction | `construct` | 詰み証明後に `ConstructPv` で手順を取り出し、短縮、修復、検証して返す後段の工程 | `PV構築`、`PVビルド`、`PV作成`、`BuildPv`、`build`（PV の文脈。コンパイルは「ビルド」で別概念） |
| fallback | fallback | `fallback` | 通常の手順構築が失敗したとき、TT の証明だけからたどって作る最後の手順 | `fail-safe`、`フェイルセーフ`、`フォールバック`（`exit=fail_safe` などの既存出力文字列は識別子として残す） |
| 手数 | mate length | `len` | 初期局面から詰み終端までの半手数（`MateLen`） | 識別子の `height`、`length`（外部出力や JSON の `plies` は別） |
| 実長 | actual length | `actual_len` | 全合法 AND 応手を含む完成木における実際の手数上界 | `実手数` |
| 手数の下界 | length bound | `length_bound` | 実長で「この手数以内には詰まない」と分かった手数。手数の上限つきの探索が作り、`LengthBoundTable` に残す | `返却則の下界` との混同、識別子の `floor` |
| 返却則の下界 | return-rule floor | `floor`、`retsq_floor` | 返却則の読みが、これより短い詰みは無いと示した手数。返却則の最短は実長以下なので、実長の下界としても正しい | `手数の下界` との混同（逆向きには使えない） |
| 上界の手順 | root bound line | `RootBoundLine`、`root_bound_line_`、`root_retsq_bound` | 根の返却則の読みが最短を決める前に尽きたとき、証明より短く詰むと示した手数で詰む手順。構築した手順より短いときに替える | `root_retsq_line`（最短と決まった手順）との混同 |
| 規則上界 | rule upper bound | `rule_upper` | 無駄合除外後の子証拠を合成して得る手数上界 | `規則手数`、`規則長` |
| 完成実長木 | proof certificate | `proof_certificate` | 記号 `H`。全合法 AND 応手と実履歴を検証した完成証明木（`PvProofCertificate`） | 一般の `証明木` や `規則証拠` との混同 |
| 完成木 / 実長木 | actual proof tree | `actual_tree` | `完成実長木`（記号 `H`、`PvProofCertificate`）を指す略称。TT 上の証明だけを指す一般の `証明木`（`search_core.hpp` の迂回探索）や、`H` に無駄合除外を合成した `規則証拠`（コードコメントの `規則証明`、`PvRuleProofNode`）とは区別する | `証明木`、`規則証明` との混同 |
| 規則証拠 | rule proof | `rule_proof` | 記号 `R`。完成した子の規則証拠を合成した証明構造（`PvRuleProofNode`）。コメントでは `規則証明` とも書く | `完成木`、`実長木`、`証明木` との混同 |
| witness | witness | `witness` | 記号 `W`。実履歴に結び付いた線形の手順鎖（`PvWitnessNode`） | `証人`、局面識別キーの用途での `Witness`（`PvWitnessContext`） |
| 完成鎖 | complete PV chain | `pv_chain_complete` / `complete_chain` | 手順構築で終端まで組み上がり、TT 上で `pv_chain_complete` の印と PV 保護が付いた手順の連鎖。未保護の短い証明では上書きされないが、全合法 AND 応手を独立検証した `完成実長木`（`H`）とは別である（`srcs/komori/tt/entry.hpp`、`srcs/komori/search/construct/resolve/pv_witness.cpp` の `ReadCompletePvChain`） | `完成実長木`（`H`）との混同 |
| `certified` | certified | `certified` | 実履歴、全合法 AND 応手、終端条件を独立検証して証拠として確定した状態や、その追加修復経路（`CertifiedRepairState`、`pv_certified_repair`） | TT 上の未検証な数値や線形手順との混同 |
| `canonical` | canonical | `canonical` | PV session 内の共有 pool で不変かつ一意に管理される正規の証明と witness の表現（`canonical PV pool`、`PvCanonicalPoolScope`、`MakePvCanonicalWitness`）、または環境に依らない正規化表現（`FixtureWriter::CanonicalHash`） | — |
| `frontier` | frontier | `frontier` | 手順構築の改善反復や追加修復で、現在の修復と探索の対象としている選択手順や未解決点の境界（`PvSelectedRepairFrontier`、`search_core.cpp` の `repeated_frontier`） | — |
| `restoring` | restoring / restoring loop | `restoring` / `restoring_loop` | 玉方の打合などで以前の局面へ戻り、実質的な進展なく攻方に駒を渡す復元ループ、および完全履歴を照合してそれを除外や表示整形する処理（`PvRestoringLoopHistory`、`PvRuleProofKind::kRestoringLoops`、`search_core.cpp` の `FinalizeRestoringDisplay`） | グラフ閉路を指す「循環」との混同 |
| 台帳 | ledger | `ledger` | 仮想捕獲の証明要求や消費量を一元管理する記録表（`PvVirtualProofLedger`）、または保存 PV 回帰の局面と期待値を管理する JSON 一覧 | — |
| 表示PV | display PV | `display_pv` | 記号 `S`。利用者や GUI へ返す最終の線形詰み手順 | 完成実長木 H や規則上界 R の意味での「表示PV」混用 |
| 短縮 | shorten | `shorten` | `ShortenMate` によって PV の手数を縮める探索 | `改善`（外側の反復全体を指すとき） |
| 祖先上限 | ancestor limit | `ancestor_limit_end_ply`、`stopped_by_ancestor_limit` | 祖先の AND から短縮と `ResolveMate` へ渡す、詰み終端の根からの半手数の上限。この手数以下で終わる手順は、これ以上縮めても祖先の AND の値を変えない。上限で止めた値は最短とは限らない | `sufficient_end`、`floor_cut`（旧名） |
| 修復 | repair | `repair` | 不健全な証明、循環、未認証の上界を補修する処理 | 短縮や改善反復全般を指す「修復」 |
| 改善反復 | refinement | `refinement` | 外側の PV 品質改善の繰り返し | 局所補修を指す「修復」との混用 |
| 読み戻し | line readback | `LineReadback`、`line_readback` | 構築を終えた手順を、終わりから根へ返却則で読み、局面ごとの手数の上界を求めて縮めること | `ShortenMate` の `短縮` との混用 |
| 再証明 | reproof | `reproof` | 構築に失敗した局面の証明を消し、探索し直して解決すること | 変数名や名詞用途での動詞形 `reprove` |
| 再生 | replay | `replay` | 保存済み fixture を読み込み、手順構築を再実行すること | 詰み探索のやり直しを指す「再生」 |
| strict終端 | strict terminal | `strict` | 最終局面で実際に王手が掛かり玉方に合法手がない詰み終端 | `物理詰み`、`実詰み`（合駒省略終端との比較説明時を除く） |

### 無駄合、無効合、評価基準

| 正式な日本語表記 | 英語表記 | 識別子に使う語 | 定義 | 使わない揺れ |
| --- | --- | --- | --- | --- |
| 合駒 | interposition | `interposition` | 飛び駒の王手を遮る玉方の指し手（打合と移動合の総称） | `合` 単独（略記時を除く） |
| 打合 | interposing drop | `drop_interposition` | 駒打ちによる合駒 | `打ち合`、`打ち合い` |
| 移動合 | moving interposition | `move_interposition` | 盤上の駒を動かして王手を遮る合駒 | — |
| 無効合 | invalid interposition | `invalid_interposition` | 捕獲駒を玉方へ返しても詰み手数が変わらない合駒（長さ条件は含めない） | `無駄合` との混同 |
| 無駄合 | redundant interposition | `redundant_interposition` | 無効合のうち、長さ条件（製品規則は `valid_len + 3`、メモ定義は `M + 2`）を満たし除外対象になる合駒 | `無駄合い`、`futile_interposition`、`無効合` との混同 |
| 有効合 | valid interposition | `valid_interposition` | 捕獲駒を使わなければ詰まない、または手数が伸びる合駒（無効合でない合駒） | — |
| 合流判定 | merge interposition check | `merge_interposition` | 捕獲後の局面が元の応手手順へ合流するかを確かめる T1 判定 | `合流検査` |
| 仮想捕獲 | virtual capture | `virtual_capture` | 合駒を王手駒で取り、捕獲駒を攻方から玉方へ返して比較する検査 | — |
| 固定捕獲 | fixed capture | `fixed_capture` | 即時捕獲などで基準上界として固定した捕獲手順 | — |
| メモ定義 | memo definition | `memo_definition` | 最短値に基づく無効合と無駄合の定義（製品規則とは別） | 製品規則との混同 |
| `airsqv` | AirSqValid | `airsqv` / `kAirSqValid` | メモ定義に「同じ升のそろえ」と「空中の合」を加えた独自規則 `AirSqValid` の略称（`memo_exact::ExactSolver::Rule::kAirSqValid`、`exact_memo_probe --rule airsqv`） | `メモ定義` との混同 |
| 同じ升のそろえ | same-square alignment | `square_align` | `airsqv` で同じ升への打合に無効合が1つでもあれば、その升の有効合をすべてその升の無効合の最小 `L` へそろえてみなす規則。無効合自身の `L` は保つ（`srcs/komori/search/construct/interposition/interposition_stage.cpp`） | — |
| 空中の合 | air interposition | `air_drop` / `IsAirDrop` | 玉から2升以上離れ（チェビシェフ距離 `δ >= 2`）、ピンされていない玉方の駒の利きが無い升への打合。`airsqv` では基準条件により有効と無効を問わず無駄合となりうる（`memo_exact_solver.hpp` の `IsAirDrop`） | — |
| 返却則 | return rule | `retsq` / `kRetSq` | 升の打合に `L > r(s)`（`r(s)` は取った駒を玉方へ返した局面の最短手数）のものがあれば升ごと無効合とし、`r(s) <= M` なら無駄合とする規則。空中の合は `L` の小さい升から順に、`r(s)` か、同じ升で取って駒を持ったまま詰む手数が基準 `B` 以下なら無駄合とする。`B` は `max(M, A)` から始め、残した空中の合の `L` に上げる（`exact_memo_probe --rule retsq`） | `airsqv` との混同 |
| 地平 | horizon | `horizon` / `capture_mate_horizon` | 無効合の判定や捕獲後の詰み探索で `T(P)` を探す手数上限（`memo_exact_solver.hpp` の `capture_mate_horizon_`） | — |
| メモ定義の厳密解 | memo-definition exact solution | `memo_exact` | メモ定義で求めた最短手数（`memo_plies`）と手順。`short1000` の主基準 | DB 手数との混同 |
| 定義手数 | definition length | `definition_len` | 定義と部分局面の実値で確定した個別問題の基準手数 | `short1000` 全体の主基準としての使用 |
| DB手数 | DB length | `db_plies` | 調査セット DB が持つ参考手数。正誤判定には使わない | 良否基準と誤認させる「期待手数」 |

## 上限、消費量、停止の命名規約

| 種類 | 規約 |
| --- | --- |
| 件数の上限 | `*_limit`。残りではなく上限そのものを指し、`cap`、`budget`、`allowance` は使わない |
| 絶対ノード位置 | `*_node_end`。監視中のノード数がこの値に達したら止める |
| 消費量 | `spent_*`。`used_*`、`consumed_*` は使わない |
| 自分の上限への到達 | `PvStopReasons` に `PvStopReason` の理由を立てる（`stops.Has(PvStopReason::kShorten)` など）。上限を広げれば続けられる。`*_limit_hit` の名前は作らない |
| 外部要因の停止 | stopped。時間切れ、`stop` コマンド、共有 monitor の停止要求 |

上限への到達も停止の理由の1つとして扱い、両方をまとめる局所の印は `stopped` とする。`interrupted` は使わない。
診断出力の key（`memo_limit_hit=`、`pv_node_limit_hit` など）は出力の互換のために残す。
例外の `stopped_by_ancestor_limit` は、祖先上限という手数条件で止めた印である。

## 機械検査に使う完全一致の禁止表記一覧

後続の機械検査では、インラインコード、コードフェンス、文字列リテラルの既存プロトコル識別子（`exit=fail_safe` など）、および参考文献タイトルの引用を除いた自然文（Markdown 本文と C++ 日本語コメント）を対象とする。

### 確定済みの完全一致リスト

文脈に依存せず完全一致で誤用と判定できる表記である。初出例外や既存の改名完了待ちが付いた項目は補足に従う。

| 禁止表記（完全一致） | 置き換え先の正式表記 | 補足と除外条件 |
| --- | --- | --- |
| `fail-safe` | `fallback` | インラインコード、既存設定キー、およびコマンド例（`--fail-safe`、`diag_pv_disable_fail_safe`、`fail_safe_pv.hpp`）を除く |
| `フェイルセーフ` | `fallback` | カタカナ表記 |
| `フォールバック` | `fallback` | カタカナ表記 |
| `PV構築` | `手順構築` | 手順構築の意味での表記 |
| `PV 構築` | `手順構築` | 空白の揺れ |
| `PVビルド` | `手順構築` | 手順構築の意味での表記 |
| `PV作成` | `手順構築` | 手順構築の意味での表記 |
| `BuildPv` | `ConstructPv` | 旧関数名 |
| `build_pv` | `construct_pv` | 既存の識別子変更完了後に有効化する |
| `無駄合い` | `無駄合` | 送り仮名の揺れ |
| `打ち合い` | `打合` | 送り仮名の揺れ |
| `打ち合` | `打合` | 送り仮名の揺れ |
| `futile_interposition` | `redundant_interposition` | 旧ディレクトリ名など過去記録のパス参照を除く |
| `閾値` | `しきい値` | 漢字表記の揺れ |
| `TTエントリー` | `TTエントリ` | 長音記号の揺れ |
| `エントリー` | `TTエントリ` | 長音記号の揺れ |
| `TT項目` | `TTエントリ` | 言い換えの揺れ |
| `優越` | `優等` | 参考文献タイトル「優越関係の効率的な利用」の引用を除く |
| `ルート局面` | `根` | カタカナ表記の揺れ |
| `ルートノード` | `根` | カタカナ表記の揺れ |
| `未証明` | `未解決` | 探索と TT の未確定状態 |
| `詰みが proven された` | `詰みが証明済み` | 日本語文中の `proven` 混用 |
| `証明数` | `pn` | 初出説明「証明数（`pn`）」を除く通常文中 |
| `反証数` | `dn` | 初出説明「反証数（`dn`）」を除く通常文中 |
| `攻め方` | `攻方` | 将棋当事者の表記揺れ |
| `受け方` | `玉方` | 将棋当事者の表記揺れ |
| `受方` | `玉方` | 将棋当事者の表記揺れ |
| `持ち駒` | `持駒` | 持駒の表記揺れ |
| `余り駒` | `駒余り` | 駒余りの表記揺れ |
| `num_not_used` | `unused` | インラインコード、既存の診断出力キー（`num_not_used=`、`pv_num_not_used=`）、および実験 script の既存 JSON キーを除く |
| `effective_not_used` | `effective_unused` | インラインコード、既存の診断出力キー（`effective_not_used=`、`pv_effective_not_used=`、`previous_effective_not_used=`）を除く |
| `ORノード` | `OR局面` | カタカナ表記の揺れ |
| `ANDノード` | `AND局面` | カタカナ表記の揺れ |
| `実手数` | `実長` | PV 尺度の表記揺れ |
| `規則手数` | `規則上界` | PV 尺度の表記揺れ |
| `規則長` | `規則上界` | PV 尺度の表記揺れ |
| `専用TT` | `専有TT` | 隔離用 TT の表記揺れ |
| `保護世代` | `PV保護世代` | `PV保護世代` の一部として使われる場合を除く |
| `protect_generation` | `protection_generation` | 既存の識別子変更完了後に有効化する |
| `pv_protect` | `protection` | `PV保護` の識別子として使わない |
| `pv_protect_generation` | `protection_generation` | `PV保護世代` の識別子として使わない |

### 完全一致の機械検査から外す語

次の語は正当な別意味や一般語と衝突するため、単純な完全一致では検査しない。

- `build` / `ビルド`: コンパイルとリンク（`make normal`、PGO ビルド）では正式語であり、手順構築の文脈だけ禁止する
- `protect` / `保護`: 容量管理の「保護対象（`protect`）」、および mutex 保護と衝突する
- `proven` / `disproven` / `unknown`: 英語文書と USI 出力（`unknown`）では正式語であり、日本語自然文中の混用だけを禁止する
- `期待手数`: テストの期待値（`expected_plies`）を指す正当な用法と、DB 手数の誤用を文字列だけで区別できない
- `節点`: 文献用語の「末端節点」など正当な引用と衝突するおそれがある
- `ループ`: 制御構造（「主ループ」）や `restoring loop`（「復元ループ」）とグラフ閉路（「循環」）を文字列だけで区別できない
- `height` / `length`: 幾何距離、配列長、文字列長などの一般名と衝突する
- `通常探索`: TT の通常エントリ、`go` と `go mate` の対比（通常の `go`）、および user-engine 外のやねうら王本体（`docs/USI拡張コマンド.txt` を含む）では別意味で使われるため、単純な完全一致では検査しない（前段の DF-WPN による探索を指す場合は `詰み探索` を使う）
