COMPILER ?= clang++

BASE_CPPFLAGS += -std=c++17 -fno-exceptions -O2 -MD -MP -fpermissive
BASE_CPPFLAGS += -DUNICODE -DNO_EXCEPTIONS -DTARGET_CPU=\"AVX2\" -DUSER_ENGINE
BASE_CPPFLAGS += -Wall -Wextra
LDFLAGS += -lpthread

TEST_OBJDIR := ../../../test_obj/source/engine/user-engine/tests
COVERAGE_OBJROOT := ../../../test_obj/coverage
COVERAGE_OBJDIR := $(COVERAGE_OBJROOT)/source/engine/user-engine/tests
GTEST_DIR := ../../../third-party/googletest/googletest
GMOCK_DIR := ../../../third-party/googletest/googlemock
OUTDIR := out

# SANITIZE=thread で ThreadSanitizer 付きの単体テストを別ディレクトリへビルドする。通常の成果物は汚さない。
SANITIZE ?=
SANITIZE_OBJDIR := ../../../test_obj/sanitize-$(SANITIZE)/source/engine/user-engine/tests

# PRODUCT_FLAGS=1 で製品build（source/Makefile の DEBUG=OFF）と同じ最適化フラグ（-O3 -ffast-math -DNDEBUG）の単体テストを別ディレクトリへビルドする。
# 製品buildは -fno-rtti も付けるが、gtest が RTTI を使うため付けない。fast な make test には含めず、夜間検査が実行する。
PRODUCT_FLAGS ?=
PRODUCT_OBJDIR := ../../../test_obj/product-flags/source/engine/user-engine/tests

ifeq ($(COVERAGE_BUILD),1)
TEST_OBJDIR := $(COVERAGE_OBJDIR)
endif
ifeq ($(PRODUCT_FLAGS),1)
ifneq ($(SANITIZE)$(COVERAGE_BUILD),)
$(error PRODUCT_FLAGS cannot be combined with SANITIZE or COVERAGE_BUILD)
endif
TEST_OBJDIR := $(PRODUCT_OBJDIR)
endif
ifneq ($(SANITIZE),)
ifneq ($(SANITIZE),thread)
$(error SANITIZE must be empty or 'thread')
endif
ifeq ($(COVERAGE_BUILD),1)
$(error SANITIZE and COVERAGE_BUILD cannot be combined)
endif
TEST_OBJDIR := $(SANITIZE_OBJDIR)
endif

COMMON_SRCS := \
    ../../types.cpp \
    ../../bitboard.cpp \
    ../../misc.cpp \
    ../../movegen.cpp \
    ../../position.cpp \
    ../../usi.cpp \
    ../../usi_option.cpp \
    ../../thread.cpp \
    ../../tt.cpp \
    ../../movepick.cpp \
    ../../timeman.cpp \
    ../../book/book.cpp \
    ../../book/apery_book.cpp \
    ../../extra/bitop.cpp \
    ../../extra/long_effect.cpp \
    ../../extra/sfen_packer.cpp \
    ../../extra/super_sort.cpp \
    ../../mate/mate.cpp \
    ../../mate/mate1ply_without_effect.cpp \
    ../../mate/mate1ply_with_effect.cpp \
    ../../mate/mate_solver.cpp \
    ../../eval/evaluate_bona_piece.cpp \
    ../../eval/evaluate.cpp \
    ../../eval/evaluate_io.cpp \
    ../../eval/evaluate_mir_inv_tools.cpp \
    ../../eval/material/evaluate_material.cpp \
    ../../testcmd/unit_test.cpp \
    ../../testcmd/mate_test_cmd.cpp \
    ../../testcmd/normal_test_cmd.cpp \
    ../../testcmd/benchmark.cpp

.PHONY: clean test test-slow test-product-flags test-product-flags-locked run-test-product-flags test-assert-engine run-test-assert-engine test-pv-regressions lint-full lint-changed check-hooks run-test run-test-slow run-slow-gtests run-test-pv-regressions run-test-pv-regressions-heavy test-pv-regressions-heavy test-pv-regressions-construction run-test-pv-regressions-construction run-lint-full test-python test-binary pgo check-no-unit-test-code check-gtest-names coverage docs FORCE_TEST_BUILD_CONFIG

# -------------------------
# 単体テスト
# -------------------------

TEST_CPPFLAGS += -isystem $(GTEST_DIR)/include -isystem $(GMOCK_DIR)/include
TEST_CPPFLAGS += $(BASE_CPPFLAGS)
# VisitHistory の要約値を全件照合と突き合わせる診断を有効にする。
TEST_CPPFLAGS += -DKOMORI_VISIT_HISTORY_VERIFY_SNAPSHOT
TEST_CXXFLAGS += -pthread

# デバッグ情報（-g）は翻訳単位の compile を約3割遅くし、ccache の key に cwd を入れて worktree 間の命中も妨げる。
# 既定では付けない。gdb や lldb で test を追うときは TEST_DEBUG=1 を渡す（coverage と sanitizer では常に付ける）。
TEST_DEBUG ?= 0
ifneq ($(TEST_DEBUG)$(COVERAGE_BUILD)$(SANITIZE),0)
TEST_CPPFLAGS += -g
endif

# compile だけを ccache 経由にして、同じ内容の翻訳単位を worktree をまたいで再利用する。
# COMPILER がすでに ccache への symlink なら二重に包まない。CCACHE= で無効にできる。
ifndef CCACHE
CCACHE := $(shell p=$$(command -v $(COMPILER)); { [ -n "$$p" ] && [ "$$(basename "$$(readlink -f "$$p")")" = ccache ]; } || command -v ccache)
endif
COMPILE := $(CCACHE) $(COMPILER)
TEST_LDFLAGS += $(LDFLAGS)

# %4m は全 process の結果を 4 個のファイルへ実行時に併合する指定。固定名だと並列の process が上書きし合う。
COVERAGE_PROFRAW_DIR := $(COVERAGE_OBJROOT)/profraw
COVERAGE_PROFILE_FLAG := -fprofile-instr-generate=$(COVERAGE_PROFRAW_DIR)/kh-test-%4m.profraw
COVERAGE_CPPFLAGS := -fcoverage-mapping $(COVERAGE_PROFILE_FLAG)
COVERAGE_LDFLAGS := $(COVERAGE_PROFILE_FLAG) -fcoverage-mapping

ifeq ($(COVERAGE_BUILD),1)
TEST_CPPFLAGS += $(COVERAGE_CPPFLAGS)
TEST_LDFLAGS += $(COVERAGE_LDFLAGS)
endif

ifeq ($(PRODUCT_FLAGS),1)
TEST_CPPFLAGS += -O3 -ffast-math -DNDEBUG
TEST_TARGET_SUFFIX := -product
endif

ifeq ($(SANITIZE),thread)
TEST_CPPFLAGS += -fsanitize=thread
TEST_LDFLAGS += -fsanitize=thread
TEST_TARGET_SUFFIX := -tsan
endif

GTEST_FLAGS :=
# 無負荷の make test の gtest は約5秒（実測。MateLengthOracle の長時間 gtest を test-slow へ移す前は約25秒）。
# 高負荷では数倍に伸びても 30 秒に収まる余裕を持たせてある。
TEST_TIMEOUT_SEC ?= 30
# make test-slow（重い gtest だけ）の時間上限。速い make test の TEST_TIMEOUT_SEC とは分ける。
# 無負荷で約65秒（実測）。以前の計測（無負荷13秒に対し busy loop 96本、load average 約90で約137秒＝約10倍）の倍率から
# 高負荷では約650秒と見積もり、余裕のため 900 秒とする。
TEST_SLOW_TIMEOUT_SEC ?= 900
ifeq ($(SANITIZE),thread)
# ThreadSanitizer は実行が数倍から十数倍遅くなるため、時間上限を広げる。
TEST_TIMEOUT_SEC := 600
TEST_SLOW_TIMEOUT_SEC := 600
# TSan の計装でアロケータの実容量と探索速度が変わり、data race と無関係に失敗する gtest。
# PvLedgerAllocatorAccounting は malloc_usable_size の値、PvOneLevelProof の 2 件は solver の仕事量上限に依存する。
TSAN_EXCLUDED_GTESTS := PvLedgerAllocatorAccountingTest.Synthetic128CaptureAndOtherMetadataCoverRealDefaultAllocations:PvOneLevelProofTest.FourFreshPrivateLeafApiUsesSharedLimitsAndNoSiblingSeed:PvOneLevelProofTest.NormalFiniteVirtualPathAdmitsCompleteSiblingRule
endif
# macOSにはtimeout(1)がないため、無い環境ではPythonのラッパを使う。
ifeq ($(shell command -v timeout 2>/dev/null),)
TEST_TIMEOUT_CMD ?= python3 script/run_test_with_timeout.py
else
TEST_TIMEOUT_CMD ?= timeout --kill-after=5s
endif

TEST_INCLUDE = -I../../../third-party/saturation_arithmetic \
               -Isrcs \
               -isystem ../.. \
               -Itests \
               -I.

TEST_TARGET := kh-test$(TEST_TARGET_SUFFIX)
COVERAGE_TARGET := kh-test-coverage

ifeq ($(COVERAGE_BUILD),1)
TEST_TARGET := $(COVERAGE_TARGET)
endif

TEST_SOURCES := \
    $(COMMON_SRCS) \
    srcs/komori/search/core/search_core.cpp \
    srcs/komori/search/core/search_core_diagnostics.cpp \
    srcs/komori/search/construct/display/display_stage.cpp \
    srcs/komori/search/construct/display/memo_root_display.cpp \
    srcs/komori/search/construct/display/short_candidates_display.cpp \
    srcs/komori/search/construct/refine/refine_selection.cpp \
    srcs/komori/search/construct/refine/refine_iteration.cpp \
    srcs/komori/search/construct/refine/refine_stage.cpp \
    srcs/komori/search/construct/interposition/interposition_stage.cpp \
    srcs/komori/search/construct/interposition/redundancy_tighten.cpp \
    srcs/komori/search/construct/certified/certified_probe.cpp \
    srcs/komori/search/construct/certified/certified_repair.cpp \
    srcs/komori/search/construct/shorten/shorten_stage.cpp \
    srcs/komori/search/construct/resolve/resolve_mate.cpp \
    srcs/komori/search/construct/resolve/pv_witness.cpp \
    srcs/komori/search/pv/resolve/resolve_mate_lookup.cpp \
    srcs/komori/search/pv/certificate/canonical_pool.cpp \
    srcs/komori/search/pv/certificate/completed_owner.cpp \
    srcs/komori/search/pv/repair/certified_repair_state.cpp \
    srcs/komori/search/pv/repair/defense_audit.cpp \
    srcs/komori/search/pv/certificate/interposition_certificate.cpp \
    srcs/komori/search/pv/certificate/proof_certificate_reader.cpp \
    srcs/komori/search/pv/certificate/selection_compare.cpp \
    srcs/komori/search/pv/resolve/resolve_mate_candidates.cpp \
    srcs/komori/search/engine/search_coordinator.cpp \
    srcs/komori/search/report/search_info_reporter.cpp \
    srcs/komori/search/engine/komoring_heights.cpp \
    srcs/komori/diagnostic/pv_build_provenance.cpp \
    srcs/komori/search/engine/komoring_heights_fixture.cpp \
    srcs/komori/search/engine/komoring_heights_root_retsq.cpp \
    srcs/komori/search/params/evaluation_parameters.cpp \
    srcs/komori/search/params/evaluation_parameters_loader.cpp \
    srcs/komori/search/params/search_parameter_json.cpp \
    srcs/komori/search/params/search_settings_loader.cpp \
    srcs/dummy_engine.cpp \
    srcs/komori/ui/usi/usi_options.cpp \
    srcs/komori/ui/usi/usi_serializer.cpp \
    $(wildcard tests/common/*_test.cpp) \
    $(wildcard tests/shogi/*_test.cpp) \
    $(wildcard tests/tt/*_test.cpp) \
    $(wildcard tests/search/*_test.cpp) \
    $(wildcard tests/ui/usi/*_test.cpp) \
    tests/test_main.cpp

TEST_OBJECTS := $(addprefix $(TEST_OBJDIR)/, $(TEST_SOURCES:.cpp=.o))
# YaneuraOu 由来の翻訳単位は同ディレクトリのヘッダを相対 include するため -isystem が効かない。
# 自前コードではないので警告ごと抑制する。
YANEURAOU_TEST_OBJECTS := $(addprefix $(TEST_OBJDIR)/, $(COMMON_SRCS:.cpp=.o))
YANEURAOU_TEST_WARNING_FLAGS := -w
# 自前コードの翻訳単位は警告をエラーにする。
OWN_TEST_WARNING_FLAGS := -Werror
TEST_OBJECT_WARNING_FLAGS := $(OWN_TEST_WARNING_FLAGS)
$(YANEURAOU_TEST_OBJECTS): TEST_OBJECT_WARNING_FLAGS := $(YANEURAOU_TEST_WARNING_FLAGS)
TEST_DEPENDS := $(TEST_OBJECTS:.o=.d)
TEST_LIBS := $(TEST_OBJDIR)/gtest.a $(TEST_OBJDIR)/gmock.a
TEST_BUILD_CONFIG := $(TEST_OBJDIR)/.build-config

UNIT_TEST_MACRO := KOMORI_UNIT_TEST

FORCE_TEST_BUILD_CONFIG:

$(TEST_BUILD_CONFIG): FORCE_TEST_BUILD_CONFIG
	@mkdir -p $(dir $@)
	@printf '%s\n' \
		'HOST=$(shell uname -s -m)' \
		'COMPILER=$(COMPILER)' \
		'COMPILER_TARGET=$(shell $(COMPILER) -dumpmachine)' \
		'COMPILER_VERSION=$(shell $(COMPILER) --version | head -n 1)' \
		'AR=$(AR)' \
		'ARFLAGS=$(ARFLAGS)' \
		'TEST_CPPFLAGS=$(TEST_CPPFLAGS)' \
		'TEST_CXXFLAGS=$(TEST_CXXFLAGS)' \
		'YANEURAOU_TEST_WARNING_FLAGS=$(YANEURAOU_TEST_WARNING_FLAGS)' \
		'OWN_TEST_WARNING_FLAGS=$(OWN_TEST_WARNING_FLAGS)' \
		'TEST_LDFLAGS=$(TEST_LDFLAGS)' \
		'TEST_INCLUDE=$(TEST_INCLUDE)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

check-no-unit-test-code:
	@if grep -rn --fixed-strings -- "$(UNIT_TEST_MACRO)" srcs/komori; then \
		echo "test-only macro found under srcs/komori" >&2; \
		exit 1; \
	fi
	@if grep -n --fixed-strings -- "-D$(UNIT_TEST_MACRO)" Makefile; then \
		echo "test-only macro definition found in Makefile" >&2; \
		exit 1; \
	fi

# -------------------------
# 重い検査の直列化
# -------------------------
# 並列に走らせた検査どうしがメモリやCPUを食い潰さないよう、重い検査は git の共通dir 下の共有ロックを排他で取って実行する。
# ロックは2つあり、同じロックの検査どうしは1本ずつ、違うロックの検査は同時に動く。
#   BUILD_LOCK      : lint-full, test-product-flags
#   REGRESSION_LOCK : test-pv-regressions, test-pv-regressions-construction, test-assert-engine
# macOS には flock(1) がないため、script/heavy_lock.py（fcntl.flock）でロックを取る。
# 公開target がロック越しに run-<target> を呼ぶ。本体は run-<target> にある。
# 待ち時間の上限は HEAVY_LOCK_TIMEOUT 秒（既定1時間）で、超えると終了コード75で失敗する。
# ロックの場所は全worktree共通でなければならないため、git の共通dir の下に置く。
# ロックを持つ子processからの再入は KH_HEAVY_LOCK_HELD=1 で素通しにする（自己待ちのデッドロック防止）。
# この印はロックを区別しないため、片方のロックを持つ検査からもう片方の公開target を呼んではならない。
#
# ロックを残す理由:
#   lint-full           : clang-tidy が全論理CPUで約37 processを並べ、システム全体で約7 GiB を使う。
#   test-pv-regressions : engine を5つ前後並列に動かし約20 GiB を使う（test-slow の重い回帰局面も同じロックを取る）。回帰どうしを重ねると使用量が本数分増える。
#   test-assert-engine  : LTO の engine build（全CPU）のあとに test-pv-regressions と同じ回帰局面を流す。
#   test-product-flags  : 製品フラグの別 build（全CPU）のあとに gtest 全件（上限1800秒）を流す。
# 回帰用を分けるのは、回帰が長い lint-full などを待たないため。Threads=1 の回帰局面は node 数が時間に依存せず、
# 期限（既定120秒）は load average 40 の所要の約2倍あるので、CPUを取り合っても判定は揺れにくい。
# ロックを外した test、test-slow、test-product-flags の gtest は GTEST_JOBS 個の process に分けて流す。大部分が単一スレッドで動く。
# 成果物（test_obj 以下の binary と stamp）は worktree ごとにあり、worktree 間で共有する書込先はない。
HEAVY_LOCK_TIMEOUT ?= 3600
HEAVY_LOCK_DIR ?= $(shell d=$$(git rev-parse --path-format=absolute --git-common-dir 2>/dev/null) && printf '%s/kh-locks' "$$d")
BUILD_LOCK = $(HEAVY_LOCK_DIR)/heavy-build.lock
REGRESSION_LOCK = $(HEAVY_LOCK_DIR)/heavy-regression.lock

# $(1): run- を除いたtarget名。$(2): ロックファイル。
define RUN_HEAVY_LOCKED
+@if [ -n "$$KH_HEAVY_LOCK_HELD" ]; then \
	$(MAKE) --no-print-directory run-$(1); \
else \
	mkdir -p "$(HEAVY_LOCK_DIR)"; \
	python3 script/heavy_lock.py --timeout $(HEAVY_LOCK_TIMEOUT) --timeout-exit 75 "$(2)" env KH_HEAVY_LOCK_HELD=1 $(MAKE) --no-print-directory run-$(1); \
	status=$$?; \
	if [ $$status -eq 75 ]; then echo "heavy lock wait timed out after $(HEAVY_LOCK_TIMEOUT)s: $(2)" >&2; fi; \
	exit $$status; \
fi
endef

test: check-hooks run-test

test-slow: run-test-slow

test-assert-engine:
	$(call RUN_HEAVY_LOCKED,test-assert-engine,$(REGRESSION_LOCK))

# 製品と同じ最適化フラグの gtest（fast と slow を合わせた全件）。PRODUCT_FLAGS はビルド先を決める parse 時の変数なので、入れ直して実行する。
test-product-flags:
	$(MAKE) --no-print-directory PRODUCT_FLAGS=1 test-product-flags-locked

test-product-flags-locked:
	$(call RUN_HEAVY_LOCKED,test-product-flags,$(BUILD_LOCK))

test-pv-regressions:
	$(call RUN_HEAVY_LOCKED,test-pv-regressions,$(REGRESSION_LOCK))

test-pv-regressions-heavy:
	$(call RUN_HEAVY_LOCKED,test-pv-regressions-heavy,$(REGRESSION_LOCK))

test-pv-regressions-construction:
	$(call RUN_HEAVY_LOCKED,test-pv-regressions-construction,$(REGRESSION_LOCK))

lint-full:
	$(call RUN_HEAVY_LOCKED,lint-full,$(BUILD_LOCK))

# 重い gtest の一覧。make test は除外し、make test-slow はこれだけを実行する。
# GTEST_SELECT=all は全件実行する（coverage 用）。
SLOW_GTESTS_FILE := tests/slow_gtests.txt
GTEST_SELECT ?= fast
PYTHON_TEST_SELECT ?= fast

# gtest は gtest-parallel（third-party/gtest-parallel）で GTEST_JOBS 個の process に分けて流す（失敗 test の出力は gtest-parallel が出す）。
# coverage と TSan（memory を多く使う）は、fast では順次で流す。submodule が未取得でも順次。
# GTEST_JOBS の既定は 8 と環境変数 MAX_JOBS の小さいほう。明示した GTEST_JOBS は MAX_JOBS で抑えない。
# GTEST_JOBS=1 でも gtest-parallel を通る。完全に順次へ戻すには GTEST_RUNNER= を渡す。
GTEST_JOBS ?= $(shell python3 script/job_limit.py 8)
GTEST_PARALLEL := ../../../third-party/gtest-parallel/gtest-parallel
GTEST_RUNNER ?= $(if $(wildcard $(GTEST_PARALLEL)),python3 $(GTEST_PARALLEL) -w $(GTEST_JOBS))
FAST_GTEST_RUNNER = $(if $(SANITIZE)$(filter 1,$(COVERAGE_BUILD)),,$(GTEST_RUNNER))

# $(1): fast なら一覧を除外、slow なら一覧だけ、all なら全件を実行する。
define RUN_KH_TEST
@slow=$$(./$(TEST_TARGET) --gtest_list_tests | python3 script/check_slow_gtest_list.py $(SLOW_GTESTS_FILE)) || exit 1; \
case "$(1)" in \
	fast) filter="--gtest_filter=-$$slow$(if $(TSAN_EXCLUDED_GTESTS),:$(TSAN_EXCLUDED_GTESTS))" ;; \
	slow) filter="--gtest_filter=$$slow" ;; \
	*) filter="" ;; \
esac; \
$(TEST_TIMEOUT_CMD) $(TEST_TIMEOUT_SEC) $(if $(filter fast,$(1)),$(FAST_GTEST_RUNNER),$(GTEST_RUNNER)) ./$(TEST_TARGET) $$filter $(GTEST_FLAGS) || { \
	status=$$?; \
	if [ $$status -eq 124 ]; then \
		echo "$(TEST_TARGET) timed out after $(TEST_TIMEOUT_SEC)s"; \
	elif [ $$status -eq 137 ]; then \
		echo "$(TEST_TARGET) was killed (timeout or external SIGKILL)"; \
	fi; \
	exit $$status; \
}
endef

check-gtest-names:
	@python3 script/check_gtest_name_length.py

# hook未導入を失敗にする（CI環境変数があるときだけ省く）。
check-hooks:
	@python3 script/check_hooks_installed.py

run-test: check-no-unit-test-code check-gtest-names test-python
	rm -f $(TEST_OBJDIR)/.build-success
	$(MAKE) --no-print-directory $(TEST_TARGET)
	rm -rf $(TEST_OBJECTS:.o=.gcda)
	$(call RUN_KH_TEST,$(GTEST_SELECT))
	@if [ "$(COVERAGE_BUILD)" != "1" ] && { [ "$(GTEST_SELECT)" = "fast" ] || [ "$(GTEST_SELECT)" = "all" ]; } && [ -z "$(GTEST_FLAGS)" ]; then \
		python3 script/build_artifact_manifest.py --kind $(if $(SANITIZE),tsan,test) --write; \
	fi

# PV まわり（手順構築・検証・修復・PV 並列化など）を変えたときに make test に加えて通す。CI は push では動かないため、手元で実行する。
# 成功すると検査stampを書く（`build_artifact_manifest.py --kind slow --validate` で確かめる）。開始時に古いstampは消す。
# 通常 engine を作る引数（test-slow の Threads=1 の重い回帰局面と assert 版が使う）。
NORMAL_ENGINE_MAKE_ARGS ?= TARGET_CPU=AVX2 COMPILER=$(COMPILER)

run-slow-gtests: TEST_TIMEOUT_SEC := $(TEST_SLOW_TIMEOUT_SEC)
run-slow-gtests:
	$(call RUN_KH_TEST,slow)

# gtest と重い回帰局面は同時に流す。回帰側がロックを待つ間も gtest は進む。回帰の出力は gtest の後にまとめて出す。
SLOW_REGRESSION_LOG = $(TEST_OBJDIR)/pv-regressions-heavy.log

run-test-slow:
	@python3 script/build_artifact_manifest.py --kind slow --remove
	@python3 script/run_python_tests.py --select slow
	@$(MAKE) --no-print-directory test-binary
	$(MAKE) --no-print-directory $(TEST_TARGET)
	@if [ "$(COVERAGE_BUILD)" = "1" ] || [ -n "$(SANITIZE)" ]; then \
		$(MAKE) --no-print-directory run-slow-gtests; \
	else \
		$(MAKE) --no-print-directory -C ../.. normal $(NORMAL_ENGINE_MAKE_ARGS) || exit 1; \
		$(MAKE) --no-print-directory test-pv-regressions-heavy > $(SLOW_REGRESSION_LOG) 2>&1 & pid=$$!; \
		$(MAKE) --no-print-directory run-slow-gtests; gtest_status=$$?; \
		wait $$pid; regression_status=$$?; \
		cat $(SLOW_REGRESSION_LOG); \
		[ $$gtest_status -eq 0 ] && [ $$regression_status -eq 0 ] && \
		python3 script/build_artifact_manifest.py --kind slow --write; \
	fi

# PV 変更時に test-slow と合わせて実行する回帰局面（下の PV_REGRESSION_YAMLS と PV_REGRESSION_YAMLS_T1 の各ファイル）。
# 通常 engine（../../kh-usi-engine）が必要で、既定の engine はソースより古いと実行の前に失敗する。全局面が通り、既定の engine を使ったときだけ検査stampを書く。
# PV_REGRESSION_YAMLS_T1 は Threads=1 でだけ手順が決まる局面で、--threads 1 で実行する。
# 1件が特に長い Threads=1 の局面は PV_REGRESSION_YAMLS_T1_HEAVY に分け、make test-slow が実行する。
# 局面どうしは独立なので PV_REGRESSION_T1_JOBS 個の engine で並列に流す（engine ごとに USI_Hash 分の memory を使う）。
# Threads=1 の局面は、--threads 4 の局面（PV_REGRESSION_YAMLS）の実行と同時に流す。
PV_REGRESSION_ENGINE ?= ../../kh-usi-engine
# 局面の期待値はこの置換表の大きさで確かめたもの。engine の既定値に任せない。
PV_REGRESSION_HASH_MB := 4096
PV_REGRESSION_YAMLS := tests/integration/pv_budget_regressions.yaml tests/integration/pv_display_rule.yaml
PV_REGRESSION_YAMLS_T1 := tests/integration/pv_single_thread_regressions.yaml
PV_REGRESSION_YAMLS_T1_HEAVY := tests/integration/pv_single_thread_heavy.yaml
PV_REGRESSION_T1_JOBS ?= 4
# 局面の go mate は既定で120秒。負荷下では期限の後の手順の確定にも数秒以上かかるので、その分を足す。
PV_REGRESSION_T1_TIMEOUT_SEC ?= 180

# $(1): --threads 4 の yaml、$(2): --threads 1 の yaml。全件の出力を yaml の並びで出し、1件でも落ちたら失敗する。
define RUN_PV_REGRESSIONS
set -e; d=$$(mktemp -d); trap 'rm -rf $$d' EXIT; \
run() { id=$$1; case_file=$$2; shift 2; python3 script/run_usi_cases.py $$case_file -e $(PV_REGRESSION_ENGINE) --hash $(PV_REGRESSION_HASH_MB) "$$@" > $$d/$$id.out || touch $$d/$$id.rc; }; \
n=0; for f in $(2); do n=$$((n+1)); run t1_$$n $$f --threads 1 --jobs $(PV_REGRESSION_T1_JOBS) --timeout-sec $(PV_REGRESSION_T1_TIMEOUT_SEC) & done; \
n=0; for f in $(1); do n=$$((n+1)); run t4_$$n $$f --threads 4 --timeout-sec 120; done; \
wait; fails=$$d/fails; : > $$fails; \
n=0; for f in $(1); do n=$$((n+1)); echo "== $$f"; grep -v "\"status\": \"pass\"" $$d/t4_$$n.out || true; \
	python3 script/summarize_failed_cases.py $$f < $$d/t4_$$n.out >> $$fails; [ ! -e $$d/t4_$$n.rc ] || rc=1; done; \
n=0; for f in $(2); do n=$$((n+1)); echo "== $$f (threads 1)"; grep -v "\"status\": \"pass\"" $$d/t1_$$n.out || true; \
	python3 script/summarize_failed_cases.py $$f < $$d/t1_$$n.out >> $$fails; [ ! -e $$d/t1_$$n.rc ] || rc=1; done; \
if [ -n "$${rc:-}" ]; then cat $$fails; echo "test-pv-regressions failed: $$(wc -l < $$fails) failed case(s) (0 means the runner itself failed; see output above)"; exit 1; fi
endef

run-test-pv-regressions:
	@if [ "$(PV_REGRESSION_ENGINE)" = "../../kh-usi-engine" ]; then python3 script/build_artifact_manifest.py --kind pv-regressions --remove; fi
	@if [ "$(PV_REGRESSION_ENGINE)" = "../../kh-usi-engine" ]; then python3 script/build_artifact_manifest.py --kind pv-regressions --check-fresh; fi
	@$(call RUN_PV_REGRESSIONS,$(PV_REGRESSION_YAMLS),$(PV_REGRESSION_YAMLS_T1))
	@if [ "$(PV_REGRESSION_ENGINE)" = "../../kh-usi-engine" ]; then \
		python3 script/build_artifact_manifest.py --kind pv-regressions --write; \
	fi

# make test-slow が呼ぶ。stamp は書かない（make test-pv-regressions の stamp は PV_REGRESSION_YAMLS_T1_HEAVY を含まない）。
run-test-pv-regressions-heavy:
	@python3 script/build_artifact_manifest.py --kind pv-regressions --check-fresh
	@$(call RUN_PV_REGRESSIONS,,$(PV_REGRESSION_YAMLS_T1_HEAVY))

# 根の返却則の読み（root_retsq_line）を切り、Threads=1 の回帰局面を通常の手順構築だけで解く。
# 既定では短い問題の多くがその読みで終わり、構築を通らない。期待手数 +PV_CONSTRUCTION_MARGIN 手以内、
# 手順あり、origin=fallback なしを確かめる（run_usi_cases.py --construction-margin）。検査stampは書かない。
PV_CONSTRUCTION_YAMLS := $(PV_REGRESSION_YAMLS_T1) $(PV_REGRESSION_YAMLS_T1_HEAVY) tests/integration/short1000_exact_length.yaml
PV_CONSTRUCTION_MARGIN ?= 2

run-test-pv-regressions-construction:
	@set -e; out=$$(mktemp); fails=$$(mktemp); trap 'rm -f $$out $$fails' EXIT; for f in $(PV_CONSTRUCTION_YAMLS); do \
		echo "== $$f (threads 1, root_retsq_line=false)"; \
		python3 script/run_usi_cases.py $$f -e $(PV_REGRESSION_ENGINE) --hash $(PV_REGRESSION_HASH_MB) --threads 1 --jobs $(PV_REGRESSION_T1_JOBS) --timeout-sec $(PV_REGRESSION_T1_TIMEOUT_SEC) \
			--setting root_retsq_line=false --construction-margin $(PV_CONSTRUCTION_MARGIN) > $$out || rc=1; \
		grep -v "\"status\": \"pass\"" $$out || true; \
		python3 script/summarize_failed_cases.py $$f < $$out >> $$fails; \
	done; if [ -n "$${rc:-}" ]; then cat $$fails; echo "test-pv-regressions-construction failed: $$(wc -l < $$fails) failed case(s) (0 means the runner itself failed; see output above)"; exit 1; fi

# 全件を1回で流すため、時間上限は fast より広い。
run-test-product-flags: TEST_TIMEOUT_SEC := 1800
run-test-product-flags:
	@test "$(PRODUCT_FLAGS)" = "1" || { echo "use: make test-product-flags" >&2; exit 1; }
	$(MAKE) --no-print-directory $(TEST_TARGET)
	$(call RUN_KH_TEST,all)

# assert 有効（-UNDEBUG）の通常 engine を別 OBJDIR に作り、同じ回帰局面を流す。検査stampは書かない。
# source/Makefile は変更せず、OBJDIR・TARGET・EXTRA_CPPFLAGS をコマンドラインで上書きする。夜間検査が実行する。
# `normal` target は通常版の build stamp を書くため使わず、成果物を直接指定する（LTO は normal と同じ -flto を明示する）。
ASSERT_ENGINE ?= ../../../build_obj/assert/kh-usi-engine
ASSERT_ENGINE_OBJDIR ?= ../build_obj/assert/obj
ASSERT_ENGINE_MAKE_ARGS ?= $(NORMAL_ENGINE_MAKE_ARGS)

run-test-assert-engine:
	mkdir -p $(dir $(abspath $(ASSERT_ENGINE)))
	$(MAKE) -C ../.. $(abspath $(ASSERT_ENGINE)) $(ASSERT_ENGINE_MAKE_ARGS) OBJDIR=$(ASSERT_ENGINE_OBJDIR) TARGET=$(abspath $(ASSERT_ENGINE)) EXTRA_CPPFLAGS='-UNDEBUG -flto' EXTRA_LDFLAGS=-flto
	$(MAKE) --no-print-directory run-test-pv-regressions PV_REGRESSION_ENGINE=$(abspath $(ASSERT_ENGINE))

test-python:
	@python3 script/run_python_tests.py --select $(PYTHON_TEST_SELECT)

# 実binaryが要るPythonテスト。build に時間がかかるので `make test` には含めず、`make test-slow` がこれを呼ぶ。
test-binary:
	@bash script/build_pv_mate1_scan.sh >/dev/null
	@OUT=$(abspath out/exact_memo_probe) PROBE_SRC=$(abspath script/exact_memo_probe.cpp) EXTRA_CPPFLAGS=-O3 \
		bash script/build_pv_mate1_scan.sh >/dev/null
	@python3 script/run_python_tests.py tests/binary/test_real_final_checker.py tests/binary/test_exact_memo_probe.py

# clang-tidy 本体を全翻訳単位へ実行する (約4分)。commit 時の clangd-tidy が実行しない
# bugprone-use-after-move と bugprone-unchecked-optional-access を補う。PV 変更時や統合前に手動で回す。
run-lint-full:
	@python3 script/run_clang_tidy_full.py
	@python3 script/measure_search_metrics.py --check-baseline full
	@python3 script/check_lint_baseline.py
	@python3 script/check_pv_duplication.py
	@python3 script/check_file_lines.py

# 作業ツリーでHEADから変更した srcs・tests のファイルだけに clang-tidy を実行する(約10〜60秒)。
# commit時のhookで初めて見つかる複雑度などの上限超過を、commit前に確かめる。BASE=<rev> で比較元を変える。
LINT_CHANGED_BASE ?= HEAD
lint-changed:
	@python3 script/run_clang_tidy_full.py --changed $(LINT_CHANGED_BASE)

# PGO 版 kh-usi-engine を source/kh-usi-engine-pgo に作る（中間物は obj/pgo/。通常版の obj/ 直下には触れない）。
# 引数は PGO_MAKE_ARGS で変えられる（任意の TARGET_CPU / clang 系 COMPILER）。
# source/ 直下の `make pgo [TARGET_CPU=... COMPILER=...]` も同じ script を呼ぶ（引数はそのまま渡る）。
# flag は source/Makefile の PGO ブロックにある。PGO 版で Python テストを流すときは
# KH_USI_ENGINE=$(pwd)/../../kh-usi-engine-pgo make test-python。
PGO_MAKE_ARGS ?= TARGET_CPU=AVX2 COMPILER=clang++
pgo:
	python3 script/build_pgo.py $(PGO_MAKE_ARGS)

$(TEST_TARGET): $(TEST_OBJECTS) $(TEST_LIBS) $(TEST_BUILD_CONFIG)
	$(COMPILER) -o $@ $(filter-out $(TEST_BUILD_CONFIG),$^) $(TEST_LDFLAGS) $(TEST_CPPFLAGS)

$(TEST_OBJDIR)/%.o: %.cpp $(TEST_BUILD_CONFIG)
	@[ -d $(dir $@) ] || mkdir -p $(dir $@)
	$(COMPILE) $(TEST_CPPFLAGS) $(TEST_OBJECT_WARNING_FLAGS) $(TEST_INCLUDE) -o $@ -c $<

GTEST_SRCS_ = $(GTEST_DIR)/src/*.cc $(GTEST_DIR)/src/*.h $(GTEST_HEADERS)

$(TEST_OBJDIR)/gtest-all.o : $(GTEST_SRCS_) $(TEST_BUILD_CONFIG)
	$(COMPILE) $(TEST_CPPFLAGS) -I$(GTEST_DIR) $(TEST_CXXFLAGS) -c \
$(GTEST_DIR)/src/gtest-all.cc -o $@

$(TEST_OBJDIR)/gtest_main.o : $(GTEST_SRCS_) $(TEST_BUILD_CONFIG)
	$(COMPILE) $(TEST_CPPFLAGS) -I$(GTEST_DIR) $(TEST_CXXFLAGS) -c \
$(GTEST_DIR)/src/gtest_main.cc -o $@

$(TEST_OBJDIR)/gtest.a : $(TEST_OBJDIR)/gtest-all.o
	$(AR) $(ARFLAGS) $@ $^

$(TEST_OBJDIR)/gtest_main.a : $(TEST_OBJDIR)/gtest-all.o $(TEST_OBJDIR)/gtest_main.o
	$(AR) $(ARFLAGS) $@ $^

GMOCK_SRCS_ = $(GMOCK_DIR)/src/*.cc $(GMOCK_HEADERS)

$(TEST_OBJDIR)/gmock-all.o : $(GMOCK_SRCS_) $(TEST_BUILD_CONFIG)
	$(COMPILE) $(TEST_CPPFLAGS) -I$(GMOCK_DIR) $(TEST_CXXFLAGS) -c \
$(GMOCK_DIR)/src/gmock-all.cc -o $@

$(TEST_OBJDIR)/gmock_main.o : $(GMOCK_SRCS_) $(TEST_BUILD_CONFIG)
	$(COMPILE) $(TEST_CPPFLAGS) -I$(GMOCK_DIR) $(TEST_CXXFLAGS) -c \
$(GMOCK_DIR)/src/gmock_main.cc -o $@

$(TEST_OBJDIR)/gmock.a : $(TEST_OBJDIR)/gmock-all.o
	$(AR) $(ARFLAGS) $@ $^

$(TEST_OBJDIR)/gmock_main.a : $(TEST_OBJDIR)/gmock-all.o $(TEST_OBJDIR)/gmock_main.o
	$(AR) $(ARFLAGS) $@ $^

# 重い gtest を含む全件を流すため、時間上限は test-slow と同じにする。
# 残った profraw は実行時併合で次の結果に混ざるため、開始前に消す。
coverage:
	rm -rf $(COVERAGE_PROFRAW_DIR) kh-test.profdata
	$(MAKE) test COVERAGE_BUILD=1 GTEST_SELECT=all TEST_TIMEOUT_SEC=$(TEST_SLOW_TIMEOUT_SEC)
	mkdir -p $(OUTDIR)
	llvm-profdata merge -o kh-test.profdata $(COVERAGE_PROFRAW_DIR)/*.profraw
	llvm-cov show ./$(COVERAGE_TARGET) -instr-profile=kh-test.profdata -format=html -output-dir=$(OUTDIR)/coverage-html \
	--ignore-filename-regex="third-party/.*" \
	--ignore-filename-regex="source/[^e]" \
	--ignore-filename-regex="source/e[^n]" \
	--ignore-filename-regex="tests"

docs:
	@command -v doxygen >/dev/null
	@command -v dot >/dev/null
	rm -rf $(OUTDIR)/docs-html $(OUTDIR)/docs-xml
	mkdir -p $(OUTDIR)
	doxygen tests/Doxyfile
	test -s $(OUTDIR)/docs-xml/entry_8hpp.xml

clean:
	rm -rf $(TEST_OBJECTS) $(TEST_DEPENDS) $(TEST_TARGET) ${TEST_OBJECTS:.o=.gcda} $(TEST_OBJDIR)
	rm -rf $(COVERAGE_OBJROOT) $(COVERAGE_TARGET)
	rm -f kh-test.profraw kh-test.profdata

-include $(TEST_DEPENDS)

# 追加の検査 tool(*.slow.mk)があれば取り込む。既定の target を変えないよう末尾に置く。
-include $(wildcard *.slow.mk)
