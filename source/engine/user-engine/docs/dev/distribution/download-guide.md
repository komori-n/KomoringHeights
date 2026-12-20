<!-- 読者: 配布物の利用者。release 本文の末尾に script/package_release.py が足す。本文の見出しに合わせて h2 から始める。 -->
<!-- markdownlint-disable-file MD041 -->
## ダウンロード

お使いの環境に合う zip を1つダウンロードして、展開してください。

| 環境 | ファイル |
| --- | --- |
| Windows | `KomoringHeights-{version}-windows-AVX2.zip`（古いPCでは `KomoringHeights-{version}-windows-SSE42.zip`） |
| Mac(Intel) | `KomoringHeights-{version}-mac-AVX2.zip` |
| Mac(M1) | `KomoringHeights-{version}-mac-M1.zip` |
| Mac(M2 以降) | `KomoringHeights-{version}-mac-M2.zip` |
| Linux(x86-64) | `KomoringHeights-{version}-linux-AVX2.zip`（古いPCでは `KomoringHeights-{version}-linux-SSE42.zip`） |
| Linux(ARM) | `KomoringHeights-{version}-linux-ARM64.zip` |
| Android | `KomoringHeights-{version}-android-arm64-v8a.zip` |
| WebAssembly(実験的) | `KomoringHeights-{version}-wasm.zip` |

配布するエンジンは GNU General Public License version 3(GPLv3)で提供します。全文は各 zip の `Copying.txt` にあります。
ソースコードは <https://github.com/{repository}/tree/{tag}> にあります。
リリース品に同梱の `banner.png`・`KomoringHeights.ico` は GPLv3 の対象外で、ライセンスはzip内の `LICENSE-brand.txt` に従います。
