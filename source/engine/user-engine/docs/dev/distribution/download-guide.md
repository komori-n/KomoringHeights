<!-- 読者: 配布物の利用者。release 本文の末尾に script/package_release.py が足す。rc の断り書きは同 script が本文の先頭に足す。本文の見出しに合わせて h2 から始める。 -->
<!-- markdownlint-disable-file MD041 -->
## ダウンロード

お使いの環境に合うファイルを1つダウンロードしてください。zip は展開して使います。

| 環境 | ファイル |
| --- | --- |
| Windows | `KomoringHeights-{version}-windows-AVX2.zip`（古いPCでは `KomoringHeights-{version}-windows-SSE42.zip`） |
| Mac(Intel) | `KomoringHeights-{version}-mac-AVX2.zip` |
| Mac(M1) | `KomoringHeights-{version}-mac-M1.zip` |
| Mac(M2 以降) | `KomoringHeights-{version}-mac-M2.zip` |
| Linux(x86-64) | `KomoringHeights-{version}-linux-AVX2.zip`（古いPCでは `KomoringHeights-{version}-linux-SSE42.zip`） |
| Linux(ARM) | `KomoringHeights-{version}-linux-ARM64.zip` |
| Android(ShogiDroid2 向け、実験的) | `KomoringHeights-{version}-shogidroid2.apk` |
| Android(ShogiDroid 初代向け) | `KomoringHeights-{version}-android-arm64-v8a.zip` |
| WebAssembly(ShogiHome 向け、実験的) | `KomoringHeights-{version}-wasm.zip` |

配布するエンジンは GNU General Public License version 3(GPLv3)で提供します。全文は各 zip の `Copying.txt` と、APK を開いた画面にあります。
ソースコードは <https://github.com/{repository}/tree/{tag}> にあります。
リリース品に同梱の `banner.png`・`KomoringHeights.ico` は GPLv3 の対象外で、ライセンスはzip内の `LICENSE-brand.txt` に従います。
