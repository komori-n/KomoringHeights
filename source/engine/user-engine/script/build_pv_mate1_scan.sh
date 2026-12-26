#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
usage: source/engine/user-engine/script/build_pv_mate1_scan.sh [--help] [--print-schema]

Build the public PV mate1 scan helper.

Environment overrides:
  REPO             Repository root to build against.
  PROBE_SRC        Helper main source file.
  COMPILER         C++ compiler.
  TARGET_CPU       TARGET_CPU define.
  OUT              Output binary path.
  EXTRA_CPPFLAGS   Additional compiler flags.
  EXTRA_LDFLAGS    Additional linker flags.

examples:
  source/engine/user-engine/script/build_pv_mate1_scan.sh
  OUT=/tmp/pv_mate1_scan source/engine/user-engine/script/build_pv_mate1_scan.sh
  source/engine/user-engine/script/build_pv_mate1_scan.sh --print-schema
EOF
}

print_schema() {
  cat <<'EOF'
{
  "schema": "build_pv_mate1_scan_output",
  "version": 1,
  "stdout": {
    "format": "text",
    "description": "One line containing the output binary path."
  },
  "input_options": {
    "metadata_options": {
      "help": {
        "option": "--help",
        "description": "Print usage and examples."
      },
      "print_schema": {
        "option": "--print-schema",
        "description": "Print this build wrapper schema and exit."
      }
    },
    "environment_overrides": {
      "repo": {
        "env": "REPO",
        "description": "Repository root to build against."
      },
      "probe_src": {
        "env": "PROBE_SRC",
        "description": "Helper main source file."
      },
      "compiler": {
        "env": "COMPILER",
        "description": "C++ compiler."
      },
      "target_cpu": {
        "env": "TARGET_CPU",
        "description": "TARGET_CPU define."
      },
      "out": {
        "env": "OUT",
        "description": "Output binary path."
      },
      "extra_cppflags": {
        "env": "EXTRA_CPPFLAGS",
        "description": "Additional compiler flags."
      },
      "extra_ldflags": {
        "env": "EXTRA_LDFLAGS",
        "description": "Additional linker flags."
      }
    }
  },
  "environment": [
    "REPO",
    "PROBE_SRC",
    "COMPILER",
    "TARGET_CPU",
    "OUT",
    "EXTRA_CPPFLAGS",
    "EXTRA_LDFLAGS"
  ],
  "exit_codes": {
    "0": "Build completed, or metadata mode completed.",
    "1": "Compiler or build command failed.",
    "2": "Command-line usage error."
  }
}
EOF
}

case "${1:-}" in
  "")
    ;;
  -h | --help)
    usage
    exit 0
    ;;
  --print-schema)
    print_schema
    exit 0
    ;;
  *)
    echo "unexpected argument: $1" >&2
    usage >&2
    exit 2
    ;;
esac

repo="${REPO:-$(cd "$(dirname "$0")/../../../.." && pwd)}"
compiler="${COMPILER:-clang++}"
target_cpu="${TARGET_CPU:-AVX2}"
probe_src="${PROBE_SRC:-$repo/source/engine/user-engine/script/pv_mate1_scan.cpp}"
out="${OUT:-$repo/source/engine/user-engine/out/pv_mate1_scan}"
extra_cppflags=()
extra_ldflags=()
if [[ -n "${EXTRA_CPPFLAGS:-}" ]]; then
  # shellcheck disable=SC2206
  extra_cppflags=(${EXTRA_CPPFLAGS})
fi
if [[ -n "${EXTRA_LDFLAGS:-}" ]]; then
  # shellcheck disable=SC2206
  extra_ldflags=(${EXTRA_LDFLAGS})
fi

mkdir -p "$(dirname "$out")"
cd "$repo/source/engine/user-engine"

common_sources=(
  ../../types.cpp
  ../../bitboard.cpp
  ../../misc.cpp
  ../../movegen.cpp
  ../../position.cpp
  ../../usi.cpp
  ../../usi_option.cpp
  ../../thread.cpp
  ../../tt.cpp
  ../../movepick.cpp
  ../../timeman.cpp
  ../../book/book.cpp
  ../../book/apery_book.cpp
  ../../extra/bitop.cpp
  ../../extra/long_effect.cpp
  ../../extra/sfen_packer.cpp
  ../../extra/super_sort.cpp
  ../../mate/mate.cpp
  ../../mate/mate1ply_without_effect.cpp
  ../../mate/mate1ply_with_effect.cpp
  ../../mate/mate_solver.cpp
  ../../eval/evaluate_bona_piece.cpp
  ../../eval/evaluate.cpp
  ../../eval/evaluate_io.cpp
  ../../eval/evaluate_mir_inv_tools.cpp
  ../../eval/material/evaluate_material.cpp
  ../../testcmd/unit_test.cpp
  ../../testcmd/mate_test_cmd.cpp
  ../../testcmd/normal_test_cmd.cpp
  ../../testcmd/benchmark.cpp
  srcs/dummy_engine.cpp
)

# 翻訳単位ごとに compile するのは、並列に流し、ccache で worktree をまたいで再利用するため（まとめて渡すと ccache を通らない）。
compile=("$compiler")
if command -v ccache >/dev/null && [[ "$(basename "$(readlink -f "$(command -v "$compiler")")")" != ccache ]]; then
  compile=(ccache "$compiler")
fi
cppflags=(
  -std=c++17 -fno-exceptions -O2 -fpermissive
  -DUNICODE -DNO_EXCEPTIONS -DTARGET_CPU=\""$target_cpu"\" -DUSER_ENGINE
  -g -w -pthread
  "${extra_cppflags[@]}"
  -I../../../third-party/saturation_arithmetic
  -Isrcs
  -isystem ../..
  -Itests
  -I.
)

objdir="$(mktemp -d)"
trap 'rm -rf "$objdir"' EXIT
jobs="$(getconf _NPROCESSORS_ONLN)"
if [[ "${MAX_JOBS:-}" =~ ^[1-9][0-9]*$ ]] && ((MAX_JOBS < jobs)); then
  jobs="$MAX_JOBS"
fi
pids=()
objects=()
failed=0
for src in "$probe_src" "${common_sources[@]}"; do
  object="$objdir/${#objects[@]}.o"
  objects+=("$object")
  while (($(jobs -rp | wc -l) >= jobs)); do
    wait -n || failed=1
  done
  "${compile[@]}" "${cppflags[@]}" -c "$src" -o "$object" &
  pids+=("$!")
done
for pid in "${pids[@]}"; do
  wait "$pid" || failed=1
done
((failed == 0)) || exit 1

"$compiler" "${cppflags[@]}" -o "$out" "${objects[@]}" "${extra_ldflags[@]}" -lpthread

echo "$out"
