<!-- markdownlint-disable-next-line MD041 -->
![Build](https://github.com/komori-n/KomoringHeights/workflows/build/badge.svg?event=push)
![pre-commit](https://github.com/komori-n/KomoringHeights/workflows/pre-commit/badge.svg?event=push)

# KomoringHeights

[日本語](README.md)

KomoringHeights is a tsume-shogi (Shogi mate problem) engine based on [YaneuraOu](https://github.com/yaneurao/YaneuraOu/),
using the DF-WPN (Depth-First Weak Proof-Number) algorithm.
It implements search techniques specific to tsume-shogi, such as superior/inferior position relationships
and strict repetition detection, so it can decide quickly whether a position is a mate or not.

The KomoringHeights engine itself is stored in `source/engine/user-engine`.
Nearly everything else under `source/` comes from YaneuraOu (see "License" for details).

## How to use

Download one zip that matches your environment from [Releases](https://github.com/komori-n/KomoringHeights/releases) and extract it.
The zip is named `KomoringHeights-<version>-<os>-<arch>.zip`.

- Windows: try `windows-AVX2` first; if it does not start, use `windows-SSE42`
- Mac: `mac-M2` for M2 or later, `mac-M1` for M1, `mac-AVX2` for Intel
- Linux: on x86-64 try `linux-AVX2` first; if it does not start, use `linux-SSE42`. On ARM use `linux-ARM64`
- Android: `android-arm64-v8a`

Each zip contains the executable `KomoringHeights-<os>-<arch>` (with `.exe` on Windows), the Japanese option names for Shogidokoro `_ja.txt` (not in the Android zip), and the GPLv3 text `Copying.txt`.
Register the extracted executable as an engine in your GUI. Keep `_ja.txt` in the same folder as the executable.

The engine supports the USI protocol, so it works with USI-compatible GUIs such as [Shogidokoro](http://shogidokoro.starfree.jp/), [ShogiGUI](http://shogigui.siganus.com/),
[Electron Shogi](https://sunfish-shogi.github.io/electron-shogi/), and [ShogiDroid](http://shogidroid.siganus.com/).

It supports both the USI analysis command (`go ...`) and the tsume-shogi solving command (`go mate ...`).
Use whichever suits your GUI software.

For available engine options, see [EngineOptions](source/engine/user-engine/docs/EngineOptions.txt).

## How to Build

We recommend a PGO (Profile-Guided Optimization) build, which produces a faster binary than a normal build.
It requires clang and `llvm-profdata`.

```sh
git clone https://github.com/komori-n/KomoringHeights.git
cd KomoringHeights
git submodule update --init --recursive
cd source
make pgo TARGET_CPU=AVX2 COMPILER=clang++
```

The resulting binary is `source/kh-usi-engine-pgo` (next to the normal build in `source/`).
The command automatically builds an instrumented binary, collects a profile by running representative positions, and builds the optimized binary.
PGO works with clang only.

Replace `TARGET_CPU=` according to your CPU.
You can find the list of available `TARGET_CPU` values in `source/Makefile`.

For a normal build without PGO, run `make -j$(nproc) normal TARGET_CPU=AVX2 COMPILER=clang++` (the binary is `source/kh-usi-engine`).

A compiler supporting C++17 is required.
We have confirmed builds only with compilers newer than GCC 11 and Clang 14.
Older compilers are not supported.

## References

For the literature and other resources used to build the engine, see [References](source/engine/user-engine/docs/refs.md).

## License

This repository contains code from multiple copyright holders under different licenses.
If a file carries a copyright or license notice, that notice takes precedence.

- `source/engine/user-engine/**`: dual licensed under the MIT License or the GNU General Public License version 3 (GPLv3).
- Code derived from YaneuraOu: GPLv3. Follow the GPLv3 terms when modifying or redistributing it.
  The YaneuraOu-derived code is the following parts under `source/` (excluding `source/engine/user-engine`):
  - Files directly under `source/` (`*.cpp`, `*.h`, `Makefile`, etc.)
  - `source/book/`, `source/eval/`, `source/extra/`, `source/learn/`, `source/mate/`, `source/props/`, `source/testcmd/`
  - `source/engine/dlshogi-engine/`, `source/engine/tanuki-mate-engine/`, `source/engine/yaneuraou-engine/`, `source/engine/yaneuraou-mate-engine/`
  - `jni/`, `script/android_build.sh`, `script/build.sh`, and `script/msys2_build.sh` under the repository root
- `third-party/**`: follow the license file in each subdirectory or the license notice in each file.

If you distribute code from `source/engine/user-engine` combined with code provided under GPLv3, the combined work and the generated binaries are distributed under the GPLv3 terms. Keep the copyright and license notices of third-party code as well.

Binaries distributed as official releases are provided under the GPLv3 terms. Each release zip includes the full text (`Copying.txt`).

You do not need prior permission to use KomoringHeights in computer shogi tournaments, whether modified or not.
If you do use it, we would appreciate a mention in your promotional materials.
