
# === ビルドターゲット (build target) ===

# normal     : 通常使用用
# evallearn  : 教師局面からの学習用
# tournament : 大会で使う用
# gensfen    : 教師生成用(2019年版)

# === ビルドオプション (build options) ===

# やねうら王の使いたいエディションを指定する (select YaneuraOu Edition)
# YANEURAOU_ENGINE_NNUE          : NNUE型評価関数(halfKP256),標準NNUE型
# YANEURAOU_ENGINE_NNUE_KP256    : NNUE型評価関数(KP256)
# YANEURAOU_ENGINE_NNUE_HALFKPE9 : NNUE型評価関数(halfKPE9)
# YANEURAOU_ENGINE_NNUE_HALFKP_VM_256X2_32_32 : NNUE型評価関数(halfkp_vm_256x2-32-32)
# YANEURAOU_ENGINE_KPPT          : KPPT型評価関数
# YANEURAOU_ENGINE_KPP_KKPT      : KPP_KKPT型評価関数
# YANEURAOU_ENGINE_MATERIAL      : 駒得のみの評価関数(複数変種あり。MATERIAL_LEVELで選択できる)
# TANUKI_MATE_ENGINE             : tanuki- 詰め将棋solver  (2017/05/06～)
# YANEURAOU_MATE_ENGINE          : やねうら王 詰将棋solver (2020/12/29～)
# USER_ENGINE                    : USER定義エンジン

#YANEURAOU_EDITION = YANEURAOU_ENGINE_NNUE
#YANEURAOU_EDITION = YANEURAOU_ENGINE_NNUE_KP256
#YANEURAOU_EDITION = YANEURAOU_ENGINE_NNUE_HALFKPE9
#YANEURAOU_EDITION = YANEURAOU_ENGINE_NNUE_HALFKP_VM_256X2_32_32
#YANEURAOU_EDITION = YANEURAOU_ENGINE_KPPT
#YANEURAOU_EDITION = YANEURAOU_ENGINE_KPP_KKPT
#YANEURAOU_EDITION = YANEURAOU_ENGINE_MATERIAL
#YANEURAOU_EDITION = TANUKI_MATE_ENGINE
#YANEURAOU_EDITION = YANEURAOU_MATE_ENGINE
YANEURAOU_EDITION = USER_ENGINE


# ターゲットCPU (target cpu)

# 利用できるCPU拡張命令を指定する。
#
# AMDのRyzen(Zen/Zen2)はZEN1/ZEN2を選択するとBMI2命令が使わずに速くなる。(10%程度高速化)
# Ryzen Zen3シリーズはZEN3を選択。(clang/llvm 13.0.0以降、gcc 11.2以降)
#
# ARM系はGraviton2ならGRAVITON2、Apple SiliconはM1またはM2を指定する。
# ARM64は特定のCPUに依存しないLinux等のaarch64向け汎用設定(armv8-a基準)。
# M1はM1以降で動作する基準設定、M2はM2以降向けの最適化設定。
# OTHERは命令セット固有の最適化を行わない汎用設定。
# Windows x86(32bit環境)用はNO_SSEを指定する。
#
# AVX-512対応(サーバー向けSkylake以降)ならAVX512を指定する。
# AVX-512対応でさらにVNNI命令対応(Cascade Lake以降)なら、AVX512VNNIを指定する。


# --- Intel/AMD系 (x86/x64 Platform)
#TARGET_CPU = AVX512VNNI
#TARGET_CPU = AVX512
TARGET_CPU = AVX2
#TARGET_CPU = GRAVITON2
#TARGET_CPU = SSE42
#TARGET_CPU = SSE41
#TARGET_CPU = SSSE3
#TARGET_CPU = SSE2
#TARGET_CPU = NO_SSE
# --- AMD Ryzen
#TARGET_CPU = ZEN1
#TARGET_CPU = ZEN2
#TARGET_CPU = ZEN3
# -- ARMとか
#TARGET_CPU = OTHER
#TARGET_CPU = ARM64
#TARGET_CPU = GRAVITON2
#TARGET_CPU = M1
#TARGET_CPU = M2


# デバッガーを使用するか (debugger)
DEBUG = OFF
#DEBUG = ON


# 使用するコンパイラ (compiler)
# ※ clangでコンパイルしたほうがgccより数%速いっぽい。
#COMPILER = g++
COMPILER = clang++


# エンジンの表示名 (engine displayname)
# ("usi"コマンドに対して出力される)
#ENGINE_NAME =


# developing branch // 現状、非公開 (currently private)
# dev : 開発中のbranchならdevと指定する (developing branch) :
# abe : abe
#ENGINE_BRANCH = dev


# 標準的なコンパイルオプション (standard compile options)
ifeq ($(DEBUG),OFF)
  CPPFLAGS   = -std=c++17 -fno-exceptions -fno-rtti -Wunused-variable -Wextra -O3 -ffast-math -MMD -MP -fpermissive
else
  CPPFLAGS   = -std=c++17 -fno-exceptions -Wunused-variable -Wextra -O0 -MMD -MP
endif

CPPFLAGS += -I../third-party/saturation_arithmetic
WCPPFLAGS  =
LDFLAGS  = $(EXTRA_LDFLAGS)
LIBS     =
INCLUDE  = # -I../include
INCLUDE += -I.

# makeするときにCPPFLAGSを追加で指定したいときはこれを用いる。
EXTRA_CPPFLAGS =

# YANEURAOU_EDITION = YANEURAOU_ENGINE_MATERIALのときに指定できる、評価関数の通し番号
#  1 : 普通の駒得のみの評価関数
#  2 : …
# cf.【連載】評価関数を作ってみよう！その1 : http://yaneuraou.yaneu.com/2020/11/17/make-evaluate-function/
MATERIAL_LEVEL = 1

# evallearnで使用するBLASの種類を指定する。
BLAS = OPENBLAS
# BLAS = BLIS

# NNUE評価関数を実行ファイルに内蔵する。 `eval/nnue/embedded_nnue.cpp` が別途必要。
EVAL_EMBEDDING = OFF
# EVAL_EMBEDDING = ON

# === implementations ===

# 以下では、
#   ifneq (,$(findstring A,B))
# というイデオムが出てくる。
#
# findstringは文字列Bに文字列Aが含まれているかを判定し、含まれていればAを返す。含まれていなければ空の文字列を返す。
# なので、AがBに含まれている場合は、findstringはAを返し、ifneq(if not equal)でそれが空かどうかを判定した場合、空ではないから、ifneqは成立する。
# つまり、このイデオムは、「BにAが含まれているならば、以下を実行してください。」という意味である。
#
# ※ ifeq (A,B) は「AとBが等しいならば、以下を実行してください。」という意味。紛らわしいので気をつけよう。


# デバッガーを使わないなら、NDEBUGをdefineする。
ifeq ($(DEBUG),OFF)
	CPPFLAGS += -DNDEBUG
endif

# clang用にCPPFLAGSなどを変更
ifneq (,$(findstring clang++,$(COMPILER)))
	# stdlib
	# CPPFLAGS += -stdlib=libstdc++

	# C++17のfilesystem
	# LDFLAGS += -lstdc++fs

	# 関数の引数が関数本体で使われていないときに警告出るのうざすぎるので抑制。
	CPPFLAGS += -Wno-unused-parameter

	# static リンクを行う際に __cxa_guard_acquire __cxa_guard_release の生成を抑止
	#   undefined reference to `__imp___cxa_guard_acquire'
	#   undefined reference to `__imp___cxa_guard_release'
	# static 変数を初期化したかを pthread_mutex_t でロックを取って確認し、
	# 最初の実行なら初期化するスレッドセーフなコードを生成するためのもの。
	# → 本当に消してしまっても大丈夫か？

else
	ifneq (,$(findstring g++,$(COMPILER)))
		# mingw g++ で AVX512 向けビルドを行おうとするとエラーになる問題の回避
		# https://stackoverflow.com/questions/43152633/invalid-register-for-seh-savexmm-in-cygwin
		# https://gcc.gnu.org/bugzilla/show_bug.cgi?id=65782
		WCPPFLAGS += -fno-asynchronous-unwind-tables

		# C++17のfilesystem
		# LDFLAGS += -lstdc++fs

	endif
endif

TARGETDIR = .
ifeq ($(OS),Windows_NT)
	CPPFLAGS += $(WCPPFLAGS)
	LDFLAGS += -static -Wl,--stack,25000000
        TARGET = $(TARGETDIR)/kh-usi-engine.exe
else
	CPPFLAGS += -D_LINUX
	ifeq ($(DEBUG),OFF)
                TARGET = $(TARGETDIR)/kh-usi-engine
	else
                TARGET = $(TARGETDIR)/kh-usi-engine-debug
	endif
endif

# リンク時最適化。
# CPPFLAGSとLDFLAGSの両方で-fltoを指定する必要がある。
# cf. https://gcc.gnu.org/onlinedocs/gcc-6.3.0/gcc/Optimize-Options.html#Optimize-Options
ifeq ($(DEBUG),OFF)
	LTOFLAGS = -flto
endif

# MSYS2 clang++ で -flto 指定時にリンクを行えない問題の回避
ifneq (,$(findstring clang++,$(COMPILER)))
	ifeq ($(OS),Windows_NT)
		LDFLAGS += -fuse-ld=lld -femulated-tls
		CPPFLAGS += -femulated-tls
	endif
endif

# wstringを使うためにこのシンボル定義が必要。
CPPFLAGS  += -DUNICODE

# stripの指示。(実行ファイルのサイズを小さく)
ifeq ($(DEBUG),OFF)
	# macOSのldでは完全strip形式の -s が廃止されているため、ローカルシンボルを削除する。
	ifeq ($(shell uname -s),Darwin)
		LDFLAGS += -Wl,-x
	else
		LDFLAGS += -Wl,-s
	endif
endif

# mingw64では-D_WIN64,-D_WIN32は環境に応じて自動で設定されるので指定すべきではない。
# CPPFLAGS += -D_WIN64

# これを指定していると、各CPU向けの実行ファイルが生成されないので指定すべきではない。
# CPPFLAGS   += -march=native

# デバッグ情報を付加
ifeq ($(DEBUG),ON)
	CPPFLAGS  += -g3 -ggdb
endif

# OpenMPを使うときにCPPFLAGSとして指定するオプション
# ※ 学習部ではOpenMpを用いるので、学習用のビルドではこのオプションを指定する。
# clangでOPENMPを有効にしてビルドする方法については、解説.txtを参照のこと。


ifneq (,$(findstring g++,$(COMPILER)))
	OPENMP   = -fopenmp
	OPENMP_LDFLAGS =
endif
ifneq (,$(findstring clang++,$(COMPILER)))
		ifeq ($(MSYSTEM),MINGW64)
		# MSYS2 MINGW64 env
		# libgompを指定した場合、ビルドは通るがOpenMPは無効化される？
		OPENMP = -fopenmp=libgomp
		OPENMP_LDFLAGS =
	else
		ifneq (,$(findstring w64-mingw32,$(COMPILER)))
			# Ubuntu mingw-w64 clang++ env (experimental)
			OPENMP = -fopenmp=libgomp
			OPENMP_LDFLAGS =
		else
			# Other (normal clang++/libomp env; MSYS2 CLANG64 もここを使う)
			OPENMP = -fopenmp
			OPENMP_LDFLAGS = -lomp
		endif
	endif
endif

# NNUE評価関数 学習バイナリ用 OpenBLAS
ifneq (,$(findstring YANEURAOU_ENGINE_NNUE,$(YANEURAOU_EDITION)))
	ifeq ($(BLAS),OPENBLAS)
		BLAS_CPPFLAGS = -DUSE_BLAS
		BLAS_LDFLAGS = -lopenblas
		ifeq ($(MSYSTEM),MINGW64)
			BLAS_CPPFLAGS += -I$(shell cygpath -aw /mingw64/include/OpenBLAS)
		else ifeq ($(MSYSTEM),CLANG64)
			BLAS_CPPFLAGS += -I$(shell cygpath -aw /clang64/include/OpenBLAS)
		endif
	endif

	ifeq ($(BLAS),BLIS)
		BLAS_CPPFLAGS = -DUSE_BLAS
		BLAS_CPPFLAGS += -I$(shell cygpath -aw /usr/local/include/blis)
		BLAS_LDFLAGS = -lblis.dll
		BLAS_LDFLAGS += -L$(shell cygpath -aw /usr/local/lib)
	endif
endif

CPPFLAGS += -DNO_EXCEPTIONS
LDFLAGS += -lpthread
LDFLAGS += -v

ifeq ($(DEBUG),OFF)
	OBJDIR   = ../obj
else
	OBJDIR   = ../debug_obj
endif
ifeq "$(strip $(OBJDIR))" ""
	OBJDIR = ..
endif

#SOURCES  = $(wildcard *.cpp)
SOURCES  = \
	main.cpp                                                                   \
	types.cpp                                                                  \
	bitboard.cpp                                                               \
	misc.cpp                                                                   \
	movegen.cpp                                                                \
	position.cpp                                                               \
	usi.cpp                                                                    \
	usi_option.cpp                                                             \
	thread.cpp                                                                 \
	tt.cpp                                                                     \
	movepick.cpp                                                               \
	timeman.cpp                                                                \
	book/book.cpp                                                              \
	book/apery_book.cpp                                                        \
	extra/bitop.cpp                                                            \
	extra/long_effect.cpp                                                      \
	extra/sfen_packer.cpp                                                      \
	extra/super_sort.cpp                                                       \
	mate/mate.cpp                                                              \
	mate/mate1ply_without_effect.cpp                                           \
	mate/mate1ply_with_effect.cpp                                              \
	mate/mate_solver.cpp                                                       \
	eval/evaluate_bona_piece.cpp                                               \
	eval/evaluate.cpp                                                          \
	eval/evaluate_io.cpp                                                       \
	eval/evaluate_mir_inv_tools.cpp                                            \
	eval/material/evaluate_material.cpp                                        \
	testcmd/unit_test.cpp                                                      \
	testcmd/mate_test_cmd.cpp                                                  \
	testcmd/normal_test_cmd.cpp                                                \
	testcmd/benchmark.cpp


#ifneq (,$(findstring evallearn,$@))
# →これこの時点で$@を取得できないのか…。なんぞこれ。

# 仕方ないので無条件で追加しておく。cppファイルのほうで、
#  if!defined(EVAL_LEARN)..とか書いてあるのでとりあえずいいや。

ifeq (,)
	SOURCES  +=                                                                \
		book/makebook.cpp                                                      \
		book/makebook2015.cpp                                                  \
		book/makebook2019.cpp                                                  \
		book/makebook2021.cpp                                                  \
		learn/learner.cpp                                                      \
		learn/learning_tools.cpp                                               \
		learn/multi_think.cpp
endif

ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_KPPT)
	SOURCES  +=                                                                \
		eval/kppt/evaluate_kppt.cpp                                            \
		eval/kppt/evaluate_kppt_learner.cpp                                    \
		engine/yaneuraou-engine/yaneuraou-search.cpp
endif

ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_KPP_KKPT)
	SOURCES  +=                                                                \
		eval/kppt/evaluate_kppt.cpp                                            \
		eval/kpp_kkpt/evaluate_kpp_kkpt.cpp                                    \
		eval/kpp_kkpt/evaluate_kpp_kkpt_learner.cpp                            \
		engine/yaneuraou-engine/yaneuraou-search.cpp
endif

ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_MATERIAL)
	SOURCES  +=                                                                \
		engine/yaneuraou-engine/yaneuraou-search.cpp

	CPPFLAGS += -DMATERIAL_LEVEL=$(MATERIAL_LEVEL)
endif

ifneq (,$(findstring YANEURAOU_ENGINE_DEEP,$(YANEURAOU_EDITION)))
	ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_DEEP)
	else
		# YANEURAOU_EDITIONがYANEURAOU_ENGINE_DEEPの後ろに文字が入っている名前なら、
		# とりあえず"YANEURAOU_ENGINE_DEEP"というシンボルを定義してやる。
		CPPFLAGS += -DYANEURAOU_ENGINE_DEEP

		ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_DEEP_TENSOR_RT)
			CPPFLAGS += -DTENSOR_RT
			LDFLAGS += -lnvinfer -lnvparsers -lnvonnxparser -lcudnn -lcudart -lcublas
			# CPPFLAGS += -I/usr/local/cuda/include
			# LDFLAGS += -L/usr/local/cuda/lib64

		else ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_DEEP_ORT_CPU)
			CPPFLAGS += -DORT_CPU

		else ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_DEEP_ORT_DML)
			CPPFLAGS += -DORT_DML

		else ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_DEEP_ORT_MKL)
			CPPFLAGS += -DORT_MKL

		else ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_DEEP_ORT_TRT)
			CPPFLAGS += -DORT_TRT

		endif
	endif

	# 大して大きなファイルではないので全部追加する。
	SOURCES += \
		eval/deep/nn_types.cpp                                          \
		eval/deep/nn.cpp                                                \
		eval/deep/nn_onnx_runtime.cpp                                   \
		eval/deep/nn_tensorrt.cpp                                       \
		engine/dlshogi-engine/dlshogi_searcher.cpp                      \
		engine/dlshogi-engine/PrintInfo.cpp                             \
		engine/dlshogi-engine/UctSearch.cpp                             \
		engine/dlshogi-engine/Node.cpp                                  \
		engine/dlshogi-engine/YaneuraOu_dlshogi_bridge.cpp              \
		engine/dlshogi-engine/yo_cluster.cpp
endif

ifneq (,$(findstring YANEURAOU_ENGINE_NNUE,$(YANEURAOU_EDITION)))
	ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_NNUE)
	else
		# YANEURAOU_EDITIONがYANEURAOU_ENGINE_NNUEの後ろに文字が入っている名前なら、これは
		# 標準NNUE型の亜種なので、とりあえず"YANEURAOU_ENGINE_NNUE"というシンボルを定義してやる。
		CPPFLAGS += -DYANEURAOU_ENGINE_NNUE

		ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_NNUE_KP256)
			CPPFLAGS += -DEVAL_NNUE_KP256

		else ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_NNUE_HALFKPE9)
			CPPFLAGS += -DEVAL_NNUE_HALFKPE9

		else ifeq ($(YANEURAOU_EDITION),YANEURAOU_ENGINE_NNUE_HALFKP_VM_256X2_32_32)
			CPPFLAGS += -DEVAL_NNUE_HALFKP_VM_256X2_32_32

		endif
	endif

	# 大して大きなファイルではないので全部してしまう。
	SOURCES += \
		eval/nnue/evaluate_nnue.cpp                                     \
		eval/nnue/evaluate_nnue_learner.cpp                             \
		eval/nnue/nnue_test_command.cpp                                 \
		eval/nnue/features/k.cpp                                        \
		eval/nnue/features/p.cpp                                        \
		eval/nnue/features/half_kp.cpp                                  \
		eval/nnue/features/half_kp_vm.cpp                               \
		eval/nnue/features/half_relative_kp.cpp                         \
		eval/nnue/features/half_kpe9.cpp                                \
		eval/nnue/features/pe9.cpp                                      \
		engine/yaneuraou-engine/yaneuraou-search.cpp

	ifeq ($(EVAL_EMBEDDING),ON)
		SOURCES += \
			eval/nnue/embedded_nnue.cpp
		CPPFLAGS += -DEVAL_EMBEDDING
	endif
endif


ifeq ($(YANEURAOU_EDITION),TANUKI_MATE_ENGINE)
	SOURCES += \
		engine/tanuki-mate-engine/tanuki-mate-search.cpp
endif


ifeq ($(YANEURAOU_EDITION),YANEURAOU_MATE_ENGINE)
	SOURCES += \
		engine/yaneuraou-mate-engine/yaneuraou-mate-search.cpp
endif

ifeq ($(YANEURAOU_EDITION),USER_ENGINE)
       SOURCES += \
               engine/user-engine/srcs/komori/search/engine/komoring_heights.cpp \
               engine/user-engine/srcs/komori/diagnostic/pv_build_provenance.cpp \
               engine/user-engine/srcs/komori/search/engine/komoring_heights_fixture.cpp \
               engine/user-engine/srcs/komori/search/engine/komoring_heights_root_retsq.cpp \
               engine/user-engine/srcs/komori/search/core/search_core.cpp \
               engine/user-engine/srcs/komori/search/core/search_core_diagnostics.cpp \
               engine/user-engine/srcs/komori/search/construct/display/display_stage.cpp \
               engine/user-engine/srcs/komori/search/construct/display/memo_root_display.cpp \
               engine/user-engine/srcs/komori/search/construct/display/short_candidates_display.cpp \
               engine/user-engine/srcs/komori/search/construct/refine/refine_selection.cpp \
               engine/user-engine/srcs/komori/search/construct/refine/refine_iteration.cpp \
               engine/user-engine/srcs/komori/search/construct/refine/refine_stage.cpp \
               engine/user-engine/srcs/komori/search/construct/interposition/interposition_stage.cpp \
               engine/user-engine/srcs/komori/search/construct/interposition/redundancy_tighten.cpp \
               engine/user-engine/srcs/komori/search/construct/certified/certified_probe.cpp \
               engine/user-engine/srcs/komori/search/construct/certified/certified_repair.cpp \
               engine/user-engine/srcs/komori/search/construct/shorten/shorten_stage.cpp \
               engine/user-engine/srcs/komori/search/construct/resolve/resolve_mate.cpp \
               engine/user-engine/srcs/komori/search/construct/resolve/pv_witness.cpp \
               engine/user-engine/srcs/komori/search/pv/resolve/resolve_mate_lookup.cpp \
               engine/user-engine/srcs/komori/search/pv/resolve/resolve_mate_candidates.cpp \
               engine/user-engine/srcs/komori/search/pv/certificate/canonical_pool.cpp \
               engine/user-engine/srcs/komori/search/pv/certificate/completed_owner.cpp \
               engine/user-engine/srcs/komori/search/pv/repair/certified_repair_state.cpp \
               engine/user-engine/srcs/komori/search/pv/repair/defense_audit.cpp \
               engine/user-engine/srcs/komori/search/pv/certificate/interposition_certificate.cpp \
               engine/user-engine/srcs/komori/search/pv/certificate/proof_certificate_reader.cpp \
               engine/user-engine/srcs/komori/search/pv/certificate/selection_compare.cpp \
               engine/user-engine/srcs/komori/search/report/search_info_reporter.cpp \
               engine/user-engine/srcs/komori/search/engine/search_coordinator.cpp \
               engine/user-engine/srcs/komori/search/params/evaluation_parameters.cpp \
               engine/user-engine/srcs/komori/search/params/evaluation_parameters_loader.cpp \
               engine/user-engine/srcs/komori/search/params/search_parameter_json.cpp \
               engine/user-engine/srcs/komori/search/params/search_settings_loader.cpp \
               engine/user-engine/srcs/komori/ui/usi/usi_engine.cpp \
               engine/user-engine/srcs/komori/ui/usi/usi_options.cpp \
               engine/user-engine/srcs/komori/ui/usi/usi_serializer.cpp
    INCLUDE += -Iengine/user-engine/srcs
endif


ifneq ($(ENGINE_NAME),)
	CPPFLAGS += -DENGINE_NAME_FROM_MAKEFILE=$(ENGINE_NAME)
endif


# 開発用branch
ifneq (,$(findstring dev,$(ENGINE_BRANCH)))
	# SuperSort使ってみよう。
	CPPFLAGS += -DDEV_BRANCH
endif

# abe
ifneq (,$(findstring abe,$(ENGINE_BRANCH)))
	CPPFLAGS += -DPV_OUTPUT_DRAW_ONLY -DFORCE_BIND_THIS_THREAD
endif


# CPU判別

# TARGET_CPUシンボルを定義してやる。
CPPFLAGS += -DTARGET_CPU=\"$(TARGET_CPU)\"

# AMD Ryzenシリーズ

# ZEN1/ZEN2はBMI2命令を使わずPEXTはSoftware Emulationしたほうが速い。
# さらに、そのコードを使う代わりにMagic Bitboardを使うことで高速化を図る。
# (USE_BMI2が定義されていない時、自動的にmagic bitboardが用いられる)
# ZEN3でPEXTの速度がまともになったらしいのでZEN3以降ではBMI2命令を使うようにする。

ifeq ($(TARGET_CPU),ZEN1)
	CPPFLAGS += -DUSE_AVX2 -mbmi -mno-bmi2 -mavx2 -march=znver1

else ifeq ($(TARGET_CPU),ZEN2)
	CPPFLAGS += -DUSE_AVX2 -mbmi -mno-bmi2 -mavx2 -march=znver2

else ifeq ($(TARGET_CPU),ZEN3)
	CPPFLAGS += -DUSE_AVX2 -DUSE_BMI2 -mbmi -mbmi2 -mavx2 -march=znver3

# それ以外は、AVX512,AVX2,SSE4.2,SSE4.1,SSE2のように利用できるCPU拡張命令で振り分ける。
# AVX2より上位のCPUなら普通は(Intel系なら)BMI2命令を使ったほうが速いので"USE_BMI2"を指定しておく。

# メモ) AVX512について
#   skylake     : -DUSE_AVX512 -DUSE_AVX512VLBWDQ -march=skylake-avx512
#   cascadelake : -DUSE_AVX512 -DUSE_AVX512VLBWDQ -DUSE_VNNI -march=cascadelake
#   icelake     : -DUSE_AVX512 -DUSE_AVX512VLBWDQ -DUSE_VNNI -DUSE_AVX512VBMI -DUSE_AVX512IFMA -USE_GFNI -march=icelake-client

else ifeq ($(TARGET_CPU),AVX512VNNI)

	CPPFLAGS += -DUSE_AVX512 -DUSE_BMI2 -DUSE_VNNI -march=cascadelake
	# NNUEのコード、USE_VNNIが指定されているとVNNI対応のコードになる。
	# cascadelakeとicelakeとの違いがあるのかは知らないので、cascadelakeのみでいいや。

else ifeq ($(TARGET_CPU),AVXVNNI)
	CPPFLAGS += -DUSE_AVX2 -DUSE_BMI2 -DUSE_VNNI -march=alderlake
	# NNUEのコード、USE_VNNIが指定されているとVNNI対応のコードになる。
	# Intel Alder Lake、Sapphire Rapids 以降追加の命令群。LLVM12, GCC11 以降。
	# AVXVNNI (AVX2VNNI という表記も有り?) は AVX512VNNIの256bit幅以下限定版。

else ifeq ($(TARGET_CPU),AVX512)

	CPPFLAGS += -DUSE_AVX512 -DUSE_BMI2 -march=skylake-avx512

else ifeq ($(TARGET_CPU),AVX2)
	CPPFLAGS += -DUSE_AVX2 -DUSE_BMI2 -mbmi -mbmi2 -mavx2 -march=corei7-avx

else ifeq ($(TARGET_CPU),SSE42)
	CPPFLAGS += -DUSE_SSE42 -msse4.2 -march=corei7

else ifeq ($(TARGET_CPU),SSE41)
	CPPFLAGS += -DUSE_SSE41 -msse4.1 -march=core2

else ifeq ($(TARGET_CPU),SSSE3)
	CPPFLAGS += -DUSE_SSSE3 -msse3 -march=core2

else ifeq ($(TARGET_CPU),SSE2)
	CPPFLAGS += -DUSE_SSE2 -msse2 -march=core2

else ifeq ($(TARGET_CPU),NO_SSE)
	# 32bit用。-m32は、MSYS2 MinGW-64だと無視されるので、
	# MinGW-64の32bit環境用でコンパイルする必要がある。
	CPPFLAGS += -DNO_SSE -m32 -march=pentium3
else ifeq ($(TARGET_CPU),GRAVITON2)
	# for Amazon Web Servece EC2, the Graviton2 CPU [M6g/M6gd, C6g/C6gd/C6gn, R6g/R6gd, T4g, X2gd] instances
	# https://github.com/aws/aws-graviton-getting-started/blob/main/c-c++.md
	CPPFLAGS += -DIS_64BIT -DUSE_NEON -march=armv8.2-a+fp16+rcpc+dotprod+crypto
else ifeq ($(TARGET_CPU),ARM64)
	# 汎用aarch64(Linux等)。armv8-a基準で、dotprod等のオプション拡張に依存しない。NEONはarmv8-aで必須。
	CPPFLAGS += -DIS_64BIT -DUSE_NEON -march=armv8-a
else ifeq ($(TARGET_CPU),M1)
	# Apple M1。最低対応macOSとCPUターゲットを明示する。
	CPPFLAGS += -DIS_64BIT -DUSE_NEON -target arm64-apple-macos11 -mcpu=apple-m1
else ifeq ($(TARGET_CPU),M2)
	# Apple M2以降向け。M3以降でもこの設定を使用する。
	CPPFLAGS += -DIS_64BIT -DUSE_NEON -target arm64-apple-macos11 -mcpu=apple-m2

else ifeq ($(TARGET_CPU),OTHER)
	CPPFLAGS += -DNO_SSE

endif

# PGO（profile-guided optimization）。clang系（clang++ / em++）専用。user-engine 用の独立ブロック。
#   make normal PGO=generate OBJDIR=<dir> TARGET=<path>
#       計測コード付きでbuildする。実行すると LLVM_PROFILE_FILE に profraw を出す。
#   make normal PGO=use PGO_PROFILE=<file.profdata>
#       llvm-profdata merge で作った profile を使って最適化する。
# 通常版と成果物を分けたいときは OBJDIR と TARGET も指定する。
# PGO を指定した build は obj/.build-success（通常版の stamp）を書かない（`normal` の DIAG_BUILD を参照）。
PGO ?=
ifneq ($(PGO),)
  ifeq (,$(findstring clang,$(COMPILER))$(findstring em++,$(COMPILER)))
    $(error PGO は clang 系専用（clang++ / em++）: COMPILER=$(COMPILER))
  endif
  ifeq ($(PGO),generate)
    PGOFLAGS = -fprofile-instr-generate
  else ifeq ($(PGO),use)
    ifeq ($(PGO_PROFILE),)
      $(error PGO=use には PGO_PROFILE=<file.profdata> が必要)
    endif
    # out-of-date（source 変更で profile が合わなくなった関数）の警告は残して、陳腐化を検出できるようにする。
    PGOFLAGS = -fprofile-instr-use=$(abspath $(PGO_PROFILE)) -Wno-profile-instr-unprofiled
  else
    $(error PGO は generate か use: PGO=$(PGO))
  endif
  CPPFLAGS += $(PGOFLAGS)
  LDFLAGS += $(PGOFLAGS)
endif

# YANEURAOU_EDITION , CPUターゲット名 などのシンボルをコンパイル時に定義してやる。
CPPFLAGS += -D$(YANEURAOU_EDITION) -DTARGET_CPU=\"$(TARGET_CPU)\" $(EXTRA_CPPFLAGS)

OBJECTS  = $(addprefix $(OBJDIR)/, $(SOURCES:.cpp=.o))
DEPENDS  = $(OBJECTS:.o=.d)
BUILD_CONFIG = $(OBJDIR)/.build-config

# compile だけを ccache 経由にして、同じ内容の翻訳単位を worktree をまたいで再利用する（link は通さない）。
# COMPILER がすでに ccache への symlink なら二重に包まない。CCACHE= で無効にできる。engine に -g は付かないので cwd は key に入らない。
ifndef CCACHE
CCACHE := $(shell p=$$(command -v $(COMPILER)); { [ -n "$$p" ] && [ "$$(basename "$$(readlink -f "$$p")")" = ccache ]; } || command -v ccache)
endif

all: normal
.PHONY : all normal pgo clean FORCE_BUILD_CONFIG

FORCE_BUILD_CONFIG:

$(BUILD_CONFIG): FORCE_BUILD_CONFIG
	@mkdir -p $(dir $@)
	@printf '%s\n' \
		'COMPILER=$(COMPILER)' \
		'COMPILER_VERSION=$(shell $(COMPILER) --version | head -n 1)' \
		'CPPFLAGS=$(CPPFLAGS)' \
		'INCLUDE=$(INCLUDE)' \
		'LDFLAGS=$(LDFLAGS)' \
		'LIBS=$(LIBS)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

$(TARGET): $(OBJECTS) $(LIBS) $(BUILD_CONFIG) Makefile
	$(COMPILER) -o $@ $(filter-out $(BUILD_CONFIG) Makefile,$^) $(CPPFLAGS) $(LDFLAGS)

$(OBJDIR)/%.o: %.cpp $(BUILD_CONFIG)
	@[ -d $(dir $@) ] || mkdir -p $(dir $@)
	$(CCACHE) $(COMPILER) $(CPPFLAGS) $(INCLUDE) -o $@ -c $<

# https://gcc.gnu.org/onlinedocs/gcc/x86-Options.html


# ビルドターゲット

# 通常使用。
# DEBUG=ON は別 OBJDIR・別 TARGET に作るので、通常版の成功記録は付けない。
# 診断ビルドは通常版の stamp（obj/.build-success）とマニフェストを書き換えない。
# 診断ビルドの条件は、次のいずれかを満たすこと。
#   - PGO を指定した
#   - EXTRA_CPPFLAGS を指定した
#   - OBJDIR か TARGET をコマンドラインで指定し、かつ OBJDIR が既定（../obj）と異なる、
#     または TARGET を指定した
# 診断ビルドでは stamp の削除とマニフェストの書込を行わない。引数なしの make normal は従来どおり書く。
DIAG_BUILD =
ifneq ($(PGO)$(strip $(EXTRA_CPPFLAGS)),)
  DIAG_BUILD = 1
endif
ifeq ($(DEBUG),ON)
  DIAG_BUILD = 1
endif
ifeq ($(origin OBJDIR),command line)
  ifneq ($(abspath $(OBJDIR)),$(abspath ../obj))
    DIAG_BUILD = 1
  endif
endif
ifeq ($(origin TARGET),command line)
  DIAG_BUILD = 1
endif

normal:
ifeq ($(DIAG_BUILD),)
	rm -f $(OBJDIR)/.build-success
endif
	$(MAKE) CPPFLAGS='$(CPPFLAGS) $(LTOFLAGS)' LDFLAGS='$(LDFLAGS) $(LTOFLAGS)' $(TARGET)
ifeq ($(DIAG_BUILD),)
	python3 engine/user-engine/script/build_artifact_manifest.py --kind normal --write
endif

# PGO 版を source/kh-usi-engine-pgo に作る（中間物は obj/pgo/）（user-engine の `make pgo` と同じ）。user-engine 用の独立ターゲット。
# コマンドラインの変数（TARGET_CPU=... COMPILER=...）はそのまま渡す。省略時は AVX2・clang++。
#   make pgo TARGET_CPU=AVX2 COMPILER=clang++
pgo:
	python3 engine/user-engine/script/build_pgo.py $(MAKEOVERRIDES)

clean:
	rm -rf $(OBJECTS) $(DEPENDS) $(TARGET) ${OBJECTS:.o=.gcda} ${OBJDIR}

-include $(DEPENDS)
