#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'USAGE'
usage: source/engine/user-engine/script/build_mate1ply_golden.sh [--help]

Build the mate1ply_golden helper (golden generation and comparison for Mate::mate_1ply).
Objects are cached incrementally under OBJDIR, so only changed translation units are rebuilt.

Environment overrides:
  REPO      Repository root to build against.
  COMPILER  C++ compiler (default clang++).
  OBJDIR    Object cache directory (default $REPO/obj/mate1ply-golden).
  OUT       Output binary path (default $REPO/source/engine/user-engine/out/mate1ply_golden).
  OPT       Optimization flags (default -O2).
  JOBS      Parallel jobs (default nproc, capped by MAX_JOBS).
  COVERAGE  Set to 1 to add LLVM source-based coverage instrumentation (mate/ and the helper only).
USAGE
}

case "${1:-}" in
  "") ;;
  -h | --help)
    usage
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
objdir="${OBJDIR:-$repo/obj/mate1ply-golden}"
out="${OUT:-$repo/source/engine/user-engine/out/mate1ply_golden}"
opt="${OPT:--O2}"
jobs="${JOBS:-}"
if [[ -z "$jobs" ]]; then
  jobs="$(nproc)"
  if [[ "${MAX_JOBS:-}" =~ ^[1-9][0-9]*$ ]] && ((MAX_JOBS < jobs)); then
    jobs="$MAX_JOBS"
  fi
fi
coverage_flags=""
if [[ "${COVERAGE:-0}" == "1" ]]; then
  coverage_flags="-fprofile-instr-generate -fcoverage-mapping"
fi

mkdir -p "$objdir" "$(dirname "$out")"
cd "$repo/source/engine/user-engine"

make -s -j"$jobs" -f - <<MAKEFILE
SRCS := \\
  ../../types.cpp ../../bitboard.cpp ../../misc.cpp ../../movegen.cpp ../../position.cpp ../../usi.cpp \\
  ../../usi_option.cpp ../../thread.cpp ../../tt.cpp ../../movepick.cpp ../../timeman.cpp \\
  ../../book/book.cpp ../../book/apery_book.cpp ../../extra/bitop.cpp ../../extra/long_effect.cpp \\
  ../../extra/sfen_packer.cpp ../../extra/super_sort.cpp ../../mate/mate.cpp \\
  ../../mate/mate1ply_without_effect.cpp ../../mate/mate1ply_with_effect.cpp ../../mate/mate_solver.cpp \\
  ../../eval/evaluate_bona_piece.cpp ../../eval/evaluate.cpp ../../eval/evaluate_io.cpp \\
  ../../eval/evaluate_mir_inv_tools.cpp ../../eval/material/evaluate_material.cpp \\
  ../../testcmd/unit_test.cpp ../../testcmd/mate_test_cmd.cpp ../../testcmd/normal_test_cmd.cpp \\
  ../../testcmd/benchmark.cpp srcs/dummy_engine.cpp script/mate1ply_golden.cpp
OBJS := \$(patsubst %.cpp,$objdir/%.o,\$(subst ../,,\$(SRCS)))
CXXFLAGS := -std=c++17 -fno-exceptions -fpermissive $opt -MD -MP -DUNICODE -DNO_EXCEPTIONS \\
  -DTARGET_CPU=\"AVX2\" -DUSER_ENGINE -g -w -pthread -I../../../third-party/saturation_arithmetic \\
  -Isrcs -isystem ../.. -Itests -I.
COVFLAGS := $coverage_flags
$out: \$(OBJS)
	$compiler $opt \$(COVFLAGS) -pthread -o \$@ \$^ -lpthread
$objdir/mate/%.o: ../../mate/%.cpp
	@mkdir -p \$(dir \$@)
	$compiler \$(CXXFLAGS) \$(COVFLAGS) -c -o \$@ \$<
$objdir/%.o: ../../%.cpp
	@mkdir -p \$(dir \$@)
	$compiler \$(CXXFLAGS) -c -o \$@ \$<
$objdir/srcs/%.o: srcs/%.cpp
	@mkdir -p \$(dir \$@)
	$compiler \$(CXXFLAGS) -c -o \$@ \$<
$objdir/script/%.o: script/%.cpp
	@mkdir -p \$(dir \$@)
	$compiler \$(CXXFLAGS) \$(COVFLAGS) -c -o \$@ \$<
-include \$(OBJS:.o=.d)
MAKEFILE

echo "$out"
