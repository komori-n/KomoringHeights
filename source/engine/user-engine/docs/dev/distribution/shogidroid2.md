# ShogiDroid2 向けの APK

読者は Android 版を作って配る開発者。ShogiDroid2 がエンジンを受け取る形と、APK の作り方、署名、入れ方を定める。
ShogiDroid(初代)向けの zip(`script/android_build.sh` で作る実行ファイル)とは別物で、そちらは変えない。
CI は未署名の APK までを作る。配布者が手元で署名し、公開前の release に足す。

## ShogiDroid2 がエンジンを受け取る形

ShogiDroid2 は実行ファイルを直接は受け取らない。エンジンを別の Android アプリ(OEX エンジン)として入れる。

- Android 10(API 29)以降を target とするアプリは、自分の data 領域のファイルを `execve()` できない(W^X)。APK に入れた native code だけを実行できる
- そのため、エンジンを `lib<名前>.so` という名前で APK の `lib/<ABI>/` に入れる。中身は通常の実行ファイル(PIE)のままでよい
- ShogiDroid2 は `intent.shogi.provider.ENGINE` の action を持つ activity を探し、その APK の `res/xml/enginelist.xml` を読む
- `enginelist.xml` の `<engine>` には `name`(表示名)、`filename`(`lib*.so` の名前)、`target`(`arm64-v8a|x86_64` の形)、`assets`(評価関数などを置く assets 内のフォルダ)を書く
- ShogiDroid2 は相手のアプリの `nativeLibraryDir` にある `filename` を実行する。`.so` を展開させるため、manifest で `android:extractNativeLibs="true"` を指定する
- 利用者は、ShogiDroid2 のエンジン選択画面で、入れたエンジンの右のコピーボタンを押す。assets は `Android/data/com.siganus.sdroid2/files/engines/<package 名>/` にコピーされる。KH は評価関数を持たないので、assets は空でよい

一次情報は [ShogiDroid2 マニュアル「外部エンジン」](https://sdroid2.siganus.com/manuals/ext_engine.html) と、そこから案内されるテンプレート [ai5/OEXEngine](https://github.com/ai5/OEXEngine)(MIT)である。

## build

```sh
python3 script/build_shogidroid2_apk.py --abi arm64-v8a --debug-sign
```

- 出力は `build/shogidroid2/KomoringHeights-<版>-shogidroid2-unsigned.apk`。`--debug-sign` で `...-debug.apk` も作る
- `--abi arm64-v8a,x86_64` で x86_64(エミュレータなど)も入れる。既定は実機向けの arm64-v8a だけ
- `--with-brand` で `assets/brand/icon.ico` の 256px を launcher のアイコンにする。配布する APK には使わない。付けないと Android の既定のアイコンになる
- `--pgo-profile <kh.profdata>` で PGO を使う
- APK には `Copying.txt` を入れ、launcher から開く画面に GPLv3 の表示と全文、版ごとのソースの場所を出す
- 版は `source/config.h` の `ENGINE_VERSION` から取る。`versionCode` は `major*1000000 + minor*10000 + patch*100 + (rc 番号、正式版は 99)` で、rc は同じ版の正式版より小さい
- 中間物は `build/shogidroid2/work-*` に置き、終わったら消す。初代向けの build が使う repo 直下の obj と libs のディレクトリには触れない

要るもの(Gradle と JDK は使わない):

| もの | 場所 | 用途 |
| --- | --- | --- |
| NDK r30 | `~/android/android-ndk-r30`(`--ndk` で変更) | `jni/Android.mk` で `USER_ENGINE` を build |
| Android SDK build-tools 36.0.0(固定) | `~/android/sdk`(`--sdk` か `ANDROID_HOME` で変更) | `aapt2`、`d8`、`zipalign`、`apksigner` |
| Android SDK platforms android-36(固定) | 同上 | `android.jar`。`targetSdkVersion` はこの API level になる |
| Java 17 以降 | `PATH` の `java` | `jdk.compiler` module で `InfoActivity.java` を compile |

SDK は Google の cmdline-tools で入れる。入れるときに Android SDK の利用規約への同意が要る。

```sh
~/android/sdk/cmdline-tools/latest/bin/android --no-metrics --sdk=$HOME/android/sdk \
  sdk install "build-tools;36.0.0" "platforms;android-36"
```

## CI が作る未署名の APK

`build.yml` の `shogidroid2-apk` job が、ほかの配布物と同じ commit から arm64-v8a の未署名 APK を作る。
tag の build では、同じ PGO の profile を `--pgo-profile` で渡す。

- 結果は workflow の artifact `shogidroid2-unsigned-apk` に残す。Android は未署名の APK を入れられないので、release の資産には入れない
- `release.yml` は `build-*` の artifact だけを集める。未署名の APK の artifact に `build-` で始まる名前を付けない
- SDK は Google の配布 zip を SHA-256 で固定して使う。版を変えるときは `build_shogidroid2_apk.py` の `BUILD_TOOLS_VERSION`、`TARGET_SDK` と、workflow の URL、SHA-256 をそろえる
- PR と手動実行でも作るが、PGO を使わないので配らない

## release 用の鍵

release 用の鍵は配布者が手元で持つ。鍵とパスワードは repo、CI の secret、ログに置かない。

### 最初に1回だけ作る

```sh
mkdir -p -m 700 <repo の外の保管場所>
keytool -genkeypair -storetype PKCS12 -keystore <保管場所>/komoringheights-release.p12 \
  -alias komoringheights -keyalg RSA -keysize 4096 -validity 10000 -dname "CN=KomoringHeights"
chmod 600 <保管場所>/komoringheights-release.p12
keytool -list -v -keystore <保管場所>/komoringheights-release.p12 -alias komoringheights
```

- パスワードは `keytool` が端末で尋ねる。`-storepass` で渡すと shell の履歴に残るので使わない
- `-dname` の内容は APK から誰でも読める。公開したくない氏名や住所を書かない
- 最後のコマンドが出す証明書の SHA-256 を記録する。署名のたびに、同じ鍵を使ったことをこの値で確かめる

### 控えを取る

鍵を失うと、同じ package 名の更新を出せなくなる。利用者は古い版を消して入れ直すことになり、作り直した鍵では元に戻せない。
鍵が漏れると、第三者が更新に見える APK を作れる。

- keystore の控えを、手元の PC とは別の場所2か所以上に置く。片方は端末から切り離せる媒体にする
- パスワードは keystore と別の場所(パスワード管理ソフトなど)に置く
- 控えから `keytool -list` で開き、証明書の SHA-256 が記録と同じことを、最初の配布の前に確かめる

## 署名して下書きの release に足す

release.yml は下書きまでを作る。公開すると資産を足せないので、署名済みの APK は公開の前に足す。
下の手順は通常の端末で打つ。`gh` は公開 repo に書き込める account で login しておく。

### 1. artifact を落とす

```sh
VER=<版>
REPO=komori-n/KomoringHeights
WORK=$(mktemp -d)
RUN=$(gh run list --repo "$REPO" --workflow build.yml --branch "kh-v$VER" --event push \
  --status success --limit 1 --json databaseId --jq '.[0].databaseId')
gh run view "$RUN" --repo "$REPO" --json headSha --jq .headSha
git rev-parse "kh-v$VER^{commit}"
gh run download "$RUN" --repo "$REPO" --name shogidroid2-unsigned-apk --dir "$WORK"
```

`headSha` と tag の commit が同じことを確かめる。artifact は既定で 90 日後に消える。

### 2. 署名する

```sh
python3 script/sign_shogidroid2_apk.py --tag "kh-v$VER" --keystore <keystore> --alias komoringheights \
  --out "$WORK" "$WORK/KomoringHeights-$VER-shogidroid2-unsigned.apk"
```

- パスワードは `apksigner` が端末で尋ねる
- script は package 名、版、`versionCode`、ABI を tag と照らし、署名と整列を検証する。合わないときと debug 鍵のときは、APK を出さずに失敗する
- 表示された鍵の証明書の SHA-256 が、記録した値と同じことを確かめる。違う鍵で配ると、利用者は更新できない

### 3. 実機で確かめて足す

署名済みの APK を実機に入れる。前の版があれば上書きで更新できること、ShogiDroid2 から詰みを解けることを確かめる。

```sh
gh release view "kh-v$VER" --repo "$REPO" --json isDraft --jq .isDraft
gh release upload "kh-v$VER" "$WORK/KomoringHeights-$VER-shogidroid2.apk" --repo "$REPO"
```

1行目が `true` を返すことを確かめてから、2行目を打つ。

### 4. 公開の前に確かめる

```sh
gh release view "kh-v$VER" --repo "$REPO" --json assets --jq '.assets[].name'
gh release download "kh-v$VER" --repo "$REPO" --pattern '*.apk' --dir "$WORK/check"
cmp "$WORK/KomoringHeights-$VER-shogidroid2.apk" "$WORK/check/KomoringHeights-$VER-shogidroid2.apk"
```

- `KomoringHeights-<版>-shogidroid2.apk` が1つあり、名前に `unsigned` や `debug` を含む資産が無い
- `cmp` が何も出さない
- 本文の表に ShogiDroid2 用の APK と初代 ShogiDroid 用の zip の両方があり、ファイル名が資産と合う

確かめたら release を公開する。下書きを作り直したときは、APK も足し直す。

## 実機の確認に使う debug 署名

`build_shogidroid2_apk.py --debug-sign` は、debug 鍵で署名した APK も作る。この APK は配らない。
鍵は `~/.android/debug.keystore`(無ければ作る)で、Android Studio の debug 鍵と同じ慣例の値を使う。
release 用の鍵の APK とは署名が違うので、入れ替えるときは端末から先に消す。

## 実機への入れ方と ShogiDroid2 での設定

1. 署名した APK を端末に送る(ブラウザで落とす、USB で転送する、または `adb install <apk>`)
2. ファイルを開き、そのアプリに「不明なアプリのインストール」を許可して入れる
3. ShogiDroid2 のエンジン選択画面を開き、`KomoringHeights <版>` の右のコピーボタンを押す
4. 一覧から `KomoringHeights <版>` を選ぶ。詰み探索として動くことを確かめる

ShogiDroid2 の作者が配る `com.siganus.oexengine.kh`(KomoringHeights v1.10)とは package 名が違うので、両方を入れられる。
一覧で区別できるよう、表示名に版を入れている。

## package 名

既定は `io.github.komori_n.komoringheights` とする。公開した後に変えると、既存の利用者は更新できず、入れ直しになる。

| 候補 | 判断 |
| --- | --- |
| `io.github.komori_n.komoringheights` | 採用。所有する GitHub の名前空間で、他者と衝突しない |
| `io.github.komori_n.komoringheights.oex` | 不採用。同じ名前空間に ShogiDroid2 以外の版を作る予定が無い |
| `com.siganus.oexengine.*` | 使わない。ShogiDroid2 の作者の名前空間 |

## 配布の前提(2027 年の開発者登録と Play)

ここは配布を決めるときに読み直す。

- Android の開発者登録は、2026-09-30 から一部の国(ブラジル、インドネシア、シンガポール、タイ)の対象ストアで始まり、2027 年に全地域へ広がる。登録の無いアプリは、認証済み端末(Android 8 以降)で入れられなくなる
- 登録は package 名と、署名鍵の公開鍵証明書の組で行う。鍵を失うとその package 名を登録できない。同じ package 名を別の開発者が先に使っていると、そのまま登録できない
- 登録しない場合、利用者は ADB で入れるか、一度だけの「advanced flow」(開発者モード、再起動、24 時間の待ち)を済ませる必要がある。更新も同じ
- 費用と本人確認: 全面配布の account は本人確認と 25 米ドル。身分証の要らない無料の限定配布 account は 50 台まで
- Play で配る場合: 2023-11-13 以降に作った個人の開発者 account は、12 人以上が 14 日続けて参加する非公開テストを済ませないと本番に出せない。2026-08-31 以降、新しいアプリと更新は API level 36 以上を target にする必要がある

一次情報: [Android developer verification](https://developer.android.com/developer-verification)、
[FAQ](https://developer.android.com/developer-verification/guides/faq)、
[個人 account のテスト要件](https://support.google.com/googleplay/android-developer/answer/14151465)、
[target API level の要件](https://support.google.com/googleplay/android-developer/answer/11926878)。
