CXX      ?= g++
JEDIR    ?= /home/user/Projects/refs/jemalloc/_install
# jemalloc is optional: without it the tree still builds and runs, using the deterministic portable
# size-class table in alloc.h. Set JE=0 to force that path (useful for A/B-ing the allocator).
JE       ?= 1
ifeq ($(JE),1)
  # Prefer the system package; fall back to the copy built from refs/.
  ifneq ($(wildcard /usr/include/jemalloc/jemalloc.h),)
    JEFLAGS := -DTOMO_JEMALLOC
    JELIBS  := -ljemalloc
  else
    JEFLAGS := -DTOMO_JEMALLOC -I$(JEDIR)/include
    JELIBS  := $(JEDIR)/lib/libjemalloc.a -ldl
  endif
else
  JEFLAGS :=
  JELIBS  :=
endif
CXXFLAGS ?= -std=c++20 -O2 -g -Wall -Wextra -march=native -pthread
LDLIBS   ?= -luring -pthread
SRC      := src/main.cc src/net/tls.cc src/cmd/commands.cc src/cmd/glob.cc src/cmd/xshard.cc src/cmd/acl.cc src/cmd/hll.cc src/cmd/t_server.cc src/cmd/t_string.cc src/cmd/t_string_notify.cc src/cmd/t_hash.cc src/cmd/t_hash_ttl.cc \
            src/cmd/t_list.cc src/cmd/t_set.cc src/cmd/t_zset.cc src/cmd/t_zset_ops.cc src/cmd/geo.cc src/cmd/t_stream.cc src/cmd/t_stream_groups.cc src/cmd/scripting.cc src/cmd/functions.cc src/cmd/serialize.cc src/snapshot/snapshot.cc src/persist/aof.cc
SRC      += src/cmd/climon.cc src/cmd/tracking.cc src/cmd/clientcompat.cc
SRC      += src/cmd/server_tail.cc src/cmd/slowlog.cc src/cmd/lcs.cc src/cmd/info_stats.cc
SRC      += src/cmd/lbsignals.cc
# splitout: the FLIP controller is a split-build (tomokv-split) source.
ifeq ($(TOMO_SPLIT_BUILD),1)
SRC      += src/core/flipctl.cc
endif
SRC      += src/core/genthread.cc
SRC      += src/core/lbstall.cc
SRC      += src/core/lbplanner.cc
SRC      += src/cmd/l4prebuild.cc
SRC      += src/cmd/cmdgap.cc
SRC      += src/cmd/pfdebug.cc
SRC      += src/cmd/cmdmeta.cc
SRC      += src/cmd/t_sort.cc
SRC      += src/cmd/multidb.cc
SRC      += src/cmd/storesize.cc
SRC      += src/cmd/multi_admin.cc
# Preserve mainline weak-symbol selection; isolated R7 bodies link last.
SRC      += src/core/reorder.cc src/core/pass_requests.cc
SRC      += src/cmd/geo_store.cc
# Cold DEBUG observer links after existing objects to preserve weak-symbol selection.
SRC      += src/persist/aof_frame_debug.cc
SRC      += src/cmd/aclkeys.cc
# Keep the armed-only witness parser after ordinary objects (weak-symbol selection).
SRC      += src/cmd/blocking_debug.cc
SRC      += src/cmd/objectpread.cc src/cmd/hexpread.cc
SRC      += src/cmd/autharity.cc
# fliplisten.cc stays in every build: CONFIG SET port/bind/appendonly rebinds use its listener
# state in both modes; its FLIP-stage hooks are split-build only (#if TOMO_SPLIT_BUILD inside).
SRC      += src/core/fliplisten.cc
SRC      += src/core/shutdown.cc
SRC      += src/cmd/latency_tracking.cc
SRC      += src/cmd/eviction.cc
SRC      += src/store/flush.cc
SRC      += src/core/cfgfix.cc
SRC      += src/core/eof.cc
SRC      += src/net/uring_boot.cc
SRC      += src/net/napi.cc
# Boot-selected hash read views link after existing command objects.
SRC      += src/cmd/t_hash_readlocal.cc
# Strict-only mechanisms, kept outside existing translation-unit inline budgets.
SRC      += src/core/strict_order.cc
# The entry wrapper belongs only to server links using --wrap=main.
SERVER_ONLY_SRC := src/core/version.cc src/core/strict_boot.cc
ifeq ($(TOMO_STRICT_BUILD),1)
SRC += src/core/order_watermark.cc
endif
LDLIBS   += -lssl -lcrypto
# Test-only per-read image. Keep optimization flags and per-file budgets unchanged.
ifeq ($(TORNREG_PER_READ),1)
  JEFLAGS += -DTOMO_TORNREG_PER_READ
endif
ifeq ($(TORNREG_OFF),1)
  JEFLAGS += -DTOMO_TORNREG_OFF
endif
# Test-only receive images (scratch-msr): a smaller provided-buffer ring, or every IO thread on
# the single-shot fallback. Use a separate BUILD_ROOT; the product has no runtime switch.
ifneq ($(RECV_TEST_BUF_SIZE),)
  JEFLAGS += -DTOMO_RECV_BUF_SIZE=$(RECV_TEST_BUF_SIZE)
endif
ifneq ($(RECV_TEST_BUF_COUNT),)
  JEFLAGS += -DTOMO_RECV_BUF_COUNT=$(RECV_TEST_BUF_COUNT)
endif
ifeq ($(RECV_TEST_SINGLE_SHOT),1)
  JEFLAGS += -DTOMO_RECV_FORCE_SINGLE_SHOT
endif
# splitout: split mode (2s) and the FLIP controller live only in the tomokv-split TEST
# executable: TOMO_SPLIT_BUILD=1, its own build root (build/split), default engine only (the
# strict engine is fused-only), never installed. `make tomokv-split` builds it. The default
# build (TOMO_SPLIT_BUILD unset or 0) compiles split mode and FLIP out (src/core/config.h).
TOMO_SPLIT_BUILD ?= 0
ifeq ($(TOMO_SPLIT_BUILD),1)
  ifeq ($(TOMO_STRICT_BUILD),1)
    $(error tomokv-split has no strict engine: strict order is fused-only)
  endif
  BUILD_ROOT ?= build/split
  # A split-configured copy of the tree (tools/split_units.sh) owns its own build/ directory.
  ifneq ($(TOMO_SPLIT_TREE),1)
  ifeq ($(abspath $(BUILD_ROOT)),$(CURDIR)/build)
    $(error TOMO_SPLIT_BUILD=1 needs its own build root (default build/split), not build)
  endif
  endif
  override CXXFLAGS += -DTOMO_SPLIT_BUILD=1
  override TOMO_STRICT_ENGINE_LINK := 0
endif
# Opt-in diagnostics; use a separate BUILD_ROOT. The unset/0 recipes stay unchanged.
ifeq ($(TOMO_HELD_INFO),1)
  override CXXFLAGS += -DTOMO_HELD_INFO=1
endif
BUILD_ROOT ?= build
ifeq ($(TOMO_SPLIT_BUILD),1)
BIN      := $(BUILD_ROOT)/tomokv-split
else
BIN      := $(BUILD_ROOT)/tomokv
endif
# strict6single: one executable. The strict engine is the same sources compiled with
# TOMO_STRICT_BUILD=1 and compiler-default inline budgets (both database images) in their own
# namespaces, tomo_strict and tomo_strict_db0, linked into $(BIN) after every default object and
# selected at boot by --strict-order 1 (src/core/strict_boot.cc). Default objects compile exactly
# as before: their recipes expand to the same commands. ENGINE_NAMESPACE and DB0_NAMESPACE are
# set only by the strict-engine recursion below.
ifeq ($(TOMO_STRICT_BUILD),1)
  override CXXFLAGS += -DTOMO_STRICT_BUILD=1
endif
# The strict engine's MGET/EXISTS/TOUCH are always the lean optimistic reader (mkopt prototype A,
# src/cmd/scatter_engine.inc MKOPT; lean15 removed the TOMO_STRICT_MGET_LEAN switch). Its round 2
# runs on the reader's coordinator IO (STRICT14 R2IO), and a reader of at least
# order::kLeanWindowMinKeys = 16 keys is admitted through the per-IO window with an admission-only
# slot (STRICT14 LEANWIN, threshold from win19): rel21 removed the TOMO_STRICT14_R2IO,
# TOMO_STRICT14_LEANWIN and TOMO_STRICT14_LEANWIN_MINKEYS switches (strict objects only; the default
# engine never saw them).
ifeq ($(TOMO_STRICT_ENGINE),1)
  ifneq ($(TOMO_STRICT_BUILD),1)
    $(error the strict engine requires TOMO_STRICT_BUILD=1)
  endif
  override CXXFLAGS += -DTOMO_STRICT_ENGINE=1 -Dtomokv_multidb_main=tomokv_strict_multidb_main \
                       -Dtomokv_multidb_boot=tomokv_strict_multidb_boot
  ENGINE_NAMESPACE := -Dtomo=tomo_strict
  DB0_NAMESPACE := tomo_strict_db0
else
  ENGINE_NAMESPACE :=
  DB0_NAMESPACE := tomo_db0
endif
# The primary build root links the strict engine; so do the asan/tsan targets (explicit 1).
# Other roots (copied-tree fixtures, test images) link only the default engine unless asked:
# there --strict-order 1 is refused at boot, as the missing tomokv-strict sibling was before.
ifeq ($(abspath $(BUILD_ROOT)),$(CURDIR)/build)
  TOMO_STRICT_ENGINE_LINK ?= 1
endif
TOMO_STRICT_ENGINE_LINK ?= 0
OBJ      := $(SRC:%.cc=$(BUILD_ROOT)/%.o)
# Redis 7.4's permissively licensed helpers share the existing Lua VM between
# the two database variants. Compile as C, including the caller's sanitizer flags.
LUA_HELPER_SRC := $(addprefix third_party/lua/helpers/,lua_cjson.c lua_cmsgpack.c lua_bit.c lua_struct.c strbuf.c fpconv.c)
OBJ      += $(LUA_HELPER_SRC:%.c=$(BUILD_ROOT)/%.o)
DB0_OBJ  := $(SRC:%.cc=$(BUILD_ROOT)/db0/%.o)
SERVER_ONLY_OBJ := $(SERVER_ONLY_SRC:%.cc=$(BUILD_ROOT)/%.o)
DB0_SERVER_ONLY_OBJ := $(SERVER_ONLY_SRC:%.cc=$(BUILD_ROOT)/db0/%.o)
# Split capped traversal calls parsers emitted by main.cc, excluded from unit links.
# splitout: split-build (tomokv-split) objects only; the default main emits no split parser.
ifeq ($(TOMO_SPLIT_BUILD),1)
SERVER_ONLY_OBJ += $(BUILD_ROOT)/src/core/pass_requests_split.o
DB0_SERVER_ONLY_OBJ += $(BUILD_ROOT)/db0/src/core/pass_requests_split.o
endif


ASSERT_MAP := $(BUILD_ROOT)/tomokv.asserts.tsv
ASSERT_SOURCES := $(shell find src third_party/lua/helpers -type f \( -name '*.h' -o -name '*.cc' -o -name '*.inc' -o -name '*.c' -o -name '*.def' \))

ASSERT_DIRS := $(shell find src third_party/lua/helpers -type d)

ifeq ($(TOMO_STRICT_RECURSION),1)
  ifneq ($(TOMO_STRICT_BUILD),1)
    $(error recursive strict build lost TOMO_STRICT_BUILD=1)
  endif
  ifneq ($(TOMO_STRICT_ENGINE),1)
    $(error recursive strict build lost TOMO_STRICT_ENGINE=1)
  endif
endif
ifeq ($(TOMO_STRICT_ENGINE),1)
# Inside the strict-engine recursion: objects only; there is no strict executable to link.
all: strict-engine-objects
else
all: $(BIN) $(ASSERT_MAP)
endif
.PHONY: tomokv install
# Explicit single-image target for sanitizer/fixture roots.
tomokv: $(BIN)
PREFIX ?= /usr/local
# Installs tomokv only: tomokv-split is a test executable and is never installed.
install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m755 $(BIN) $(DESTDIR)$(PREFIX)/bin/

# splitout: the split-mode/FLIP TEST executable, build/split/tomokv-split (release flags, default
# engine only, its own objects compiled with TOMO_SPLIT_BUILD=1). Not part of `all`; not installed.
# asan-split / tsan-split are its sanitizer images for the tests that need them.
.PHONY: tomokv-split asan-split tsan-split
ifneq ($(TOMO_SPLIT_BUILD),1)
tomokv-split:
	$(MAKE) -C $(CURDIR) BUILD_ROOT=$(abspath build/split) TOMO_SPLIT_BUILD=1 tomokv
asan-split:
	$(MAKE) -C $(CURDIR) BUILD_ROOT=$(abspath build/split-asan) TOMO_SPLIT_BUILD=1 JE=0 CXXFLAGS='$(CXXFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -O1' tomokv
	ln -sfn split-asan/tomokv-split build/tomokv-split-asan
tsan-split:
	$(MAKE) -C $(CURDIR) BUILD_ROOT=$(abspath build/split-tsan) TOMO_SPLIT_BUILD=1 JE=0 CXXFLAGS='-std=c++20 -O1 -g -Wall -Wextra -pthread -fsanitize=thread' tomokv
	ln -sfn split-tsan/tomokv-split build/tomokv-split-tsan
build/split/tomokv-split: tomokv-split
build/tomokv-split-asan: asan-split
build/tomokv-split-tsan: tsan-split
endif

# The strict engine's objects: compiled by a recursion of this Makefile with TOMO_STRICT_BUILD=1,
# so every object gets exactly the strict build's flags (compiler-default inline budgets, both
# database images), plus TOMO_STRICT_ENGINE=1 for the namespaces. The Lua VM, its helpers, the
# entry wrapper and the boot selector are not compiled for it: the default objects own them.
# Link order: every default object first (first-wins COMDAT selection keeps every default copy),
# then the strict objects in the order the former strict executable linked them.
STRICT_ENGINE_ROOT := $(BUILD_ROOT)/strict-engine
STRICT_ENGINE_SRC := $(SRC) $(if $(filter src/core/order_watermark.cc,$(SRC)),,src/core/order_watermark.cc)
# splitout: the strict engine is fused-only and compiles split mode and FLIP out like the
# default engine (no split traversal objects).
STRICT_ENGINE_OBJ := $(STRICT_ENGINE_SRC:%.cc=$(STRICT_ENGINE_ROOT)/db0/%.o) \
                     $(STRICT_ENGINE_SRC:%.cc=$(STRICT_ENGINE_ROOT)/%.o)
ifeq ($(TOMO_STRICT_ENGINE),1)
.PHONY: strict-engine-objects
strict-engine-objects: $(filter-out $(LUA_HELPER_SRC:%.c=$(BUILD_ROOT)/%.o),$(OBJ)) $(DB0_OBJ)
endif
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
LINK_STRICT_ENGINE_OBJ := $(STRICT_ENGINE_OBJ)
.PHONY: strict-engine
strict-engine:
	$(MAKE) -C $(CURDIR) BUILD_ROOT=$(abspath $(STRICT_ENGINE_ROOT)) TOMO_STRICT_BUILD=1 TOMO_STRICT_ENGINE=1 TOMO_STRICT_RECURSION=1 strict-engine-objects
# make re-reads each object's time after this empty recipe: $(BIN) relinks only on a change.
$(STRICT_ENGINE_OBJ): strict-engine ;
else
LINK_STRICT_ENGINE_OBJ :=
endif

$(BUILD_ROOT)/strict-plumbing-bench: tools/strict_plumbing_bench.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $< -o $@ -pthread
.PHONY: strict-plumbing-bench
strict-plumbing-bench: $(BUILD_ROOT)/strict-plumbing-bench

# Standalone STRICTORDER2 instruments; no server objects or server link flags.
include tools/strictorder_tools.mk

$(BUILD_ROOT)/src/core/pass_requests.o $(BUILD_ROOT)/db0/src/core/pass_requests.o: override CXXFLAGS += -DTOMO_PASS_REQUESTS_FUSED

ifeq ($(TOMO_SPLIT_BUILD),1)
$(BUILD_ROOT)/src/core/pass_requests_split.o: src/core/pass_requests.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_PASS_REQUESTS_SPLIT $(ENGINE_NAMESPACE) -I. -c $< -o $@
$(BUILD_ROOT)/db0/src/core/pass_requests_split.o: src/core/pass_requests.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_PASS_REQUESTS_SPLIT -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE) -I. -c $< -o $@
endif

$(BUILD_ROOT)/perpass-unit: tests/perpass_unit.cc $(wildcard src/*/*.h) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I. $< -o $@ $(LDLIBS)
.PHONY: perpass-units
perpass-units: $(BUILD_ROOT)/perpass-unit
	./$(BUILD_ROOT)/perpass-unit
unit: perpass-units

$(BUILD_ROOT)/napi-unit: tests/napi_unit.cc src/net/napi.cc src/net/napi.h src/core/config.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I. tests/napi_unit.cc src/net/napi.cc -o $@

# One formatter for the maintained first-party sources, independent of PATH.
FORMAT_VENV := build/clang-format-18.1.8
$(FORMAT_VENV)/.installed: tools/format-requirements.txt
	python3 -m venv --without-pip $(FORMAT_VENV)
	python3 -m pip --python $(FORMAT_VENV)/bin/python install -r $<
	@touch $@

.PHONY: format-setup format format-check
format-setup: $(FORMAT_VENV)/.installed
format: format-setup
	$(FORMAT_VENV)/bin/python tools/format.py
format-check: format-setup
	$(FORMAT_VENV)/bin/python tools/format.py --check

# Directed atomfix6 record schedules; no server or worker threads.
ATOMFIX6_UNIT_SRC := tests/atomfix6_unit.cc src/store/flush.cc src/cmd/storesize.cc src/cmd/multidb.cc
ATOMFIX6_ASAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie
build/atomfix6-unit build/atomfix6-db0-unit build/atomfix6-asan build/atomfix6-db0-asan build/atomfix6-tsan build/atomfix6-db0-tsan: $(ATOMFIX6_UNIT_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -O1 -ffunction-sections -fdata-sections $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring asan,$@),$(ATOMFIX6_ASAN_FLAGS)) $(if $(findstring tsan,$@),-fsanitize=thread -fno-omit-frame-pointer -no-pie) -I. $(ATOMFIX6_UNIT_SRC) -Wl,--gc-sections -o $@

build/atomfix6-park-unit: tests/atomfix6_park_unit.cc $(filter-out build/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/atomfix6-park-db0-unit: tests/atomfix6_park_unit.cc $(filter-out build/db0/src/main.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# mset8fix: credit-doorbell schedules on real rings (uring and epoll engines); no server or worker.
build/atomwake-unit: tests/atomwake_unit.cc $(filter-out build/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/atomfix6-queue-asan build/atomfix6-queue-tsan: tests/atomfix6_queue_unit.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) -O1 $(if $(findstring asan,$@),$(ATOMFIX6_ASAN_FLAGS),-fsanitize=thread -fno-omit-frame-pointer -no-pie) -I. $< -o $@

# Cold INFO identity only: leave execution translation units and their flags alone.
# A frozen release can pin these two INFO fields across binary-neutral edits.
# Defaults retain ordinary developer-build identity; comparison arms use the same values.
TOMO_INFO_GIT_SHA1 ?= $(shell git rev-parse --short=8 HEAD 2>/dev/null || echo 00000000)
TOMO_INFO_GIT_DIRTY ?= $(shell git diff --quiet -- src Makefile && echo 0 || echo 1)
$(BUILD_ROOT)/src/cmd/info_stats.o $(BUILD_ROOT)/db0/src/cmd/info_stats.o: CXXFLAGS += -DTOMO_INFO_GIT_SHA1='"$(TOMO_INFO_GIT_SHA1)"' -DTOMO_INFO_GIT_DIRTY='"$(TOMO_INFO_GIT_DIRTY)"'

# The source map is a build artifact: duplicate ids or a Python/C++ hash mismatch
# fail make all. Its mtime also participates in make -q freshness checks.
$(ASSERT_MAP): tools/assert_map.py $(ASSERT_SOURCES) $(ASSERT_DIRS) Makefile
	python3 tools/assert_map.py --output $@ --cxx "$(CXX)"



# Opt-in lottery observation arm. Production sources and default objects remain
# untouched; the copied tree adds only DEBUG-armed counters, never pause points.
build/lottery/tomokv: tools/lottery_build.py tools/assert_map.py tests/lottery_hooks.h $(SRC) $(SERVER_ONLY_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	python3 tools/lottery_build.py build/lottery/source
	$(MAKE) -C build/lottery/source BUILD_ROOT=$(abspath build/lottery/objects) all
	cp build/lottery/objects/tomokv $@

build/lottery/tomokv-asan: build/lottery/tomokv
	$(MAKE) -C build/lottery/source BUILD_ROOT=$(abspath build/lottery/asan) JE=0 CXXFLAGS='$(CXXFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -O1' all
	cp build/lottery/asan/tomokv $@

# NT4.2: no server/listener; frozen PRE can compile the same witness with
# -DTOMO_RESPRESUME_PRE and its source root first on the include path.
build/respresume-unit: tests/respresume_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

# AOF ordering schedule control: production contains no fragment-parking hook.
build/aoforder-scheduled: tools/aoforder_schedule.py $(BIN) tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	TOMO_BIN_NAME=$(notdir $(BIN)) python3 tools/aoforder_schedule.py --objects build --output build/aoforder/scheduled
	cp build/aoforder/scheduled/tomokv $@

# SV4.10: the DEBUG parser and pre-store hook exist only in this copied test
# tree. Default production objects never contain a hook, branch or test state.
build/racefix-climon: tools/racefix_build.py tools/assert_map.py tests/racefix_hook.h $(SRC) $(SERVER_ONLY_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	python3 tools/racefix_build.py build/racefix-climon-source
	$(MAKE) -C build/racefix-climon-source BUILD_ROOT=$(abspath build/racefix-climon-objects) all
	cp build/racefix-climon-objects/$(notdir $(BIN)) $@

# Optional teardown-only diagnostics; no code or storage in normal binaries.
.PHONY: connreset-trace
connreset-trace:
	$(MAKE) BUILD_ROOT=build/connreset/trace CXXFLAGS='$(CXXFLAGS) -DTOMO_CONNRESET_TRACE' all

# PS1/PS2/PS14 schedules call the actual AOF implementation without starting a
# listener or ring. Controls are throwaway source copies with one fix removed.
PERSISTFIX_CONTROLS := old-ack old-close no-refusal
PERSISTFIX_CORE = $(filter-out build/src/main.o build/src/persist/aof.o,$(OBJ))
build/persistfix/aof-test.o: src/persist/aof.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_PERSISTFIX_TEST -I. -c $< -o $@
build/persistfix/unit.o: tests/persistfix_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_PERSISTFIX_TEST -I. -c $< -o $@
build/persistfix-unit: build/persistfix/unit.o build/persistfix/aof-test.o $(PERSISTFIX_CORE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
build/persistfix-controls/%/aof.cc: tools/persistfix_controls.py src/persist/aof.cc Makefile tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 tools/persistfix_controls.py $* $@
build/persistfix-controls/%/aof.o: build/persistfix-controls/%/aof.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_PERSISTFIX_TEST -Isrc/persist -I. -c build/persistfix-controls/$*/aof.cc -o $@
build/persistfix-controls/%/db0-aof.o: build/persistfix-controls/%/aof.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_PERSISTFIX_TEST -Isrc/persist -I. -c $< -o $@
build/persistfix-controls/%/unit: build/persistfix-controls/%/aof.o build/persistfix/unit.o $(PERSISTFIX_CORE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: persistfix-units
persistfix-units: build/persistfix-units
build/persistfix-units: build/persistfix-unit $(foreach arm,$(PERSISTFIX_CONTROLS),build/persistfix-controls/$(arm)/unit)
	@mkdir -p $(dir $@)
	@touch $@
.SECONDARY: $(foreach arm,$(PERSISTFIX_CONTROLS),build/persistfix-controls/$(arm)/aof.o)
.SECONDARY: $(foreach arm,$(PERSISTFIX_CONTROLS),build/persistfix-controls/$(arm)/aof.cc)
build/persistfix-controls/%/tomokv: build/persistfix-controls/%/aof.o build/persistfix-controls/%/db0-aof.o $(filter-out build/src/persist/aof.o,$(OBJ)) $(filter-out build/db0/src/persist/aof.o,$(DB0_OBJ))
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: persistfix-live-controls
persistfix-live-controls: build/persistfix-controls/old-ack/tomokv build/persistfix-controls/old-close/tomokv

# The link script is the toolchain's own default script, patched by tools/strict_engine_ldscript.py
# to place the boot selector (db0 strict_boot.o) and every strict-engine section after the
# corresponding default output sections, each strict block a whole number of pages: every default
# function and data object keeps its page offset, and the strict thread-locals form a page-sized
# prefix of the TLS block, so every default %fs offset is unchanged.
# With the engine, the link runs twice: first without the strict objects (debug info stripped,
# $@.default-layout, the default image's layout) to measure the .got size the default engine
# alone needs, so the strict RELRO block can absorb the GOT slots only the strict engine adds;
# then the executable. tools/strict_engine_layout.py check compares the two (release builds).
ifneq ($(TOMO_STRICT_BUILD),1)
STRICT_ENGINE_LDSCRIPT := $(BUILD_ROOT)/strict_engine.ld
STRICT_ENGINE_LAYOUT := -Wl,-T,$(STRICT_ENGINE_LDSCRIPT)
$(STRICT_ENGINE_LDSCRIPT): tools/strict_engine_ldscript.py Makefile
	@mkdir -p $(dir $@)
	echo 'int main() { return 0; }' | $(CXX) -x c++ - $(CXXFLAGS) -Wl,--verbose -o $@.probe > $@.verbose
	rm -f $@.probe
	python3 tools/strict_engine_ldscript.py $@.verbose $@
$(BIN): $(STRICT_ENGINE_LDSCRIPT) tools/strict_engine_layout.py
endif
$(BIN): $(OBJ) $(SERVER_ONLY_OBJ) $(DB0_OBJ) $(DB0_SERVER_ONLY_OBJ) $(LINK_STRICT_ENGINE_OBJ)
	@mkdir -p $(dir $@)
ifneq ($(LINK_STRICT_ENGINE_OBJ),)
	$(CXX) $(CXXFLAGS) $(DB0_OBJ) $(DB0_SERVER_ONLY_OBJ) $(OBJ) $(SERVER_ONLY_OBJ) -o $@.default-layout -Wl,--wrap=main $(STRICT_ENGINE_LAYOUT) -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm
	python3 tools/strict_engine_layout.py got-size $@.default-layout --script $@.default-got.ld
	$(CXX) $(CXXFLAGS) $(DB0_OBJ) $(DB0_SERVER_ONLY_OBJ) $(OBJ) $(SERVER_ONLY_OBJ) $(LINK_STRICT_ENGINE_OBJ) $@.default-got.ld -o $@ -Wl,--wrap=main $(STRICT_ENGINE_LAYOUT) $(JELIBS) $(LDLIBS) -lm
	$(if $(findstring -fsanitize,$(CXXFLAGS)),,python3 tools/strict_engine_layout.py check $@.default-layout $@ --json $@.layout.json || { rm -f $@; exit 1; })
else
	$(CXX) $(CXXFLAGS) $(DB0_OBJ) $(DB0_SERVER_ONLY_OBJ) $(OBJ) $(SERVER_ONLY_OBJ) -o $@ -Wl,--wrap=main $(STRICT_ENGINE_LAYOUT) $(JELIBS) $(LDLIBS) -lm
endif

ifneq ($(TOMO_STRICT_BUILD),1)
$(BUILD_ROOT)/src/cmd/climon.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=28900
$(BUILD_ROOT)/db0/src/cmd/climon.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=29459

# The clean string family intentionally excludes the armed instantiations, but its parsed template
# bodies still move GCC just past the default large-unit threshold. 10600 restores the same inlining
# decisions as the base-420b4d492 translation unit; the objdump gate locks cmd_get/cmd_set to base.
$(BUILD_ROOT)/src/cmd/t_string.o: override CXXFLAGS += --param large-unit-insns=10626
$(BUILD_ROOT)/db0/src/cmd/t_string.o: override CXXFLAGS += --param large-unit-insns=14099
# Armed handlers include the same implementation; incremental builds must see its edits.
$(BUILD_ROOT)/src/cmd/t_string_notify.o $(BUILD_ROOT)/db0/src/cmd/t_string_notify.o: src/cmd/t_string.cc
$(BUILD_ROOT)/src/cmd/t_list.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=25633
$(BUILD_ROOT)/src/cmd/t_server.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=34338
$(BUILD_ROOT)/db0/src/cmd/t_server.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=34607 --param max-inline-insns-auto=16
$(BUILD_ROOT)/src/persist/aof.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=38716
$(BUILD_ROOT)/db0/src/persist/aof.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=40652
$(BUILD_ROOT)/src/snapshot/snapshot.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=16899
$(BUILD_ROOT)/db0/src/snapshot/snapshot.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=16339
$(BUILD_ROOT)/src/cmd/t_set.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=26445
# The live intset limit adds cold collection code; retain the ordinary FlatStore body.
$(BUILD_ROOT)/db0/src/cmd/t_set.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=26685
$(BUILD_ROOT)/src/cmd/t_zset.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=33472
$(BUILD_ROOT)/db0/src/cmd/t_zset.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=33458
# CD7/CD13's cold GEO text needs its own budget. The audit still reports the three
# remaining GEO-helper differences; these settings do not claim that strict check passes.
$(BUILD_ROOT)/src/cmd/geo.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=14751
$(BUILD_ROOT)/db0/src/cmd/geo.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=16462
$(BUILD_ROOT)/src/cmd/xshard.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=168498 --param max-inline-insns-auto=14 --param early-inlining-insns=5
$(BUILD_ROOT)/db0/src/cmd/xshard.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=171965 --param max-inline-insns-auto=18 --param early-inlining-insns=10
$(BUILD_ROOT)/src/cmd/acl.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=36195
$(BUILD_ROOT)/db0/src/cmd/acl.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=36137
# The isolated prebuild TU reuses the string parser text without emitting its public handlers.
$(BUILD_ROOT)/src/cmd/l4prebuild.o: src/cmd/t_string.cc

$(BUILD_ROOT)/src/main.o: override CXXFLAGS += -DTOMO_DUAL_DATABASE --param inline-unit-growth=0 --param large-unit-insns=153277
$(BUILD_ROOT)/src/core/genthread.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=158294
# Protofix late-listener bounds, subject to wave9 compile-only re-derivation.
$(BUILD_ROOT)/src/core/fliplisten.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=49063
$(BUILD_ROOT)/db0/src/core/fliplisten.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=48797
$(BUILD_ROOT)/src/core/reorder.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=153669
$(BUILD_ROOT)/db0/src/main.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=151152 --param max-inline-insns-auto=18
$(BUILD_ROOT)/db0/src/core/genthread.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=169891 -Wa,--defsym,tomo_rlfence_text_pad=16
# Keep PRE's first (rather than second) tombstone-compaction call inlined in the
# R7 fused sweep; the cold miss body otherwise changes GCC's tied call ordering.
$(BUILD_ROOT)/db0/src/core/reorder.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=155087 --param max-inline-insns-auto=14
else
$(BUILD_ROOT)/src/main.o: override CXXFLAGS += -DTOMO_DUAL_DATABASE
$(BUILD_ROOT)/src/cmd/t_string_notify.o $(BUILD_ROOT)/db0/src/cmd/t_string_notify.o: src/cmd/t_string.cc
$(BUILD_ROOT)/src/cmd/l4prebuild.o: src/cmd/t_string.cc
endif # default inline budgets
$(BUILD_ROOT)/db0/src/cmd/l4prebuild.o: src/cmd/t_string.cc

# Separate C++ namespaces prevent accidental cross-variant inline/COMDAT binding.
# The only shared code is third-party Lua; all database state is variant-private.
$(BUILD_ROOT)/third_party/lua/helpers/%.o: third_party/lua/helpers/%.c $(wildcard third_party/lua/*.h) $(wildcard third_party/lua/helpers/*.h) src/base/tomo_assert_c.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -std=c++20,$(CXXFLAGS)) -std=c11 -DENABLE_CJSON_GLOBAL -Ithird_party/lua -c $< -o $@

$(BUILD_ROOT)/db0/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) $(wildcard third_party/lua/*) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE) -I. -c $< -o $@

# A C++ branch here changes GCC's unrelated inline decisions in this very large
# unit. Preserve its original compilation, then wrap only main's existing
# validation CALL relocation. The checked adapter fails closed on shape changes.
# Keep the raw object for the PRE-behaviour / POST-layout PAD control.
ifneq ($(TOMO_STRICT_BUILD),1)
$(BUILD_ROOT)/db0/src/main.o: src/main.cc tools/strict_boot_link.py tools/lbstall_artifacts.py $(wildcard src/*/*.h) $(wildcard src/*/*.inc) $(wildcard third_party/lua/*) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. -c $< -o $@.unwrapped
	python3 tools/strict_boot_link.py $@.unwrapped $@
endif
# The strict engine's entry is the former strict executable's main, compiled unchanged (GCC
# treats a function named main specially) and renamed in the object to tomokv_strict_main.
ifeq ($(TOMO_STRICT_ENGINE),1)
$(BUILD_ROOT)/db0/src/main.o: src/main.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) $(wildcard third_party/lua/*) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE) -I. -c $< -o $@.entry
	objcopy --redefine-sym main=tomokv_strict_main $@.entry $@
endif

$(BUILD_ROOT)/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) $(wildcard third_party/lua/*) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(ENGINE_NAMESPACE) -I. -c $< -o $@

# Sanitizer images: one executable with both engines, like the release build.
asan:
	$(MAKE) -C $(CURDIR) BUILD_ROOT=build/asan JE=0 TOMO_STRICT_ENGINE_LINK=1 CXXFLAGS='$(CXXFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -O1' tomokv
	ln -sfn asan/tomokv build/tomokv-asan

tsan:
	$(MAKE) -C $(CURDIR) BUILD_ROOT=build/tsan JE=0 TOMO_STRICT_ENGINE_LINK=1 CXXFLAGS='-std=c++20 -O1 -g -Wall -Wextra -pthread -fsanitize=thread' tomokv
	ln -sfn tsan/tomokv build/tomokv-tsan

.PHONY: asan tsan
build/tomokv-asan: asan
build/tomokv-tsan: tsan

# The armed-write block cache's ownership laws as assertions: the cache and the QSBR retire ring
# are owner-private (one thread, no lock), each cached block is resident exactly once, each class
# list matches its counter, and every shard's retire sink names its CURRENT owner. Debug-only: the
# residency set and the sampled list walk cost far more than the path they guard.
rlcachedbg:
	$(MAKE) BUILD_ROOT=build/rlcachedbg CXXFLAGS='$(CXXFLAGS) -DTOMO_RL_CACHE_DEBUG' all
	cp build/rlcachedbg/tomokv build/tomokv-rlcachedbg

# NEGATIVE-CONTROL BUILD for the row above: the same assertions with the ownership-edge rebind
# removed, i.e. the pre-fix behaviour. tests/rlcache_churn.py MUST fail against this binary; a
# detector that cannot report failure proves nothing about the runs that pass.
rlcache-nofix:
	$(MAKE) BUILD_ROOT=build/rlcache-nofix CXXFLAGS='$(CXXFLAGS) -DTOMO_RL_CACHE_DEBUG -DTOMO_RL_CACHE_NO_EAGER_ADOPT' all
	cp build/rlcache-nofix/tomokv build/tomokv-rlcache-nofix

# NEGATIVE-CONTROL BUILD for the cross-owner script reservation sub-wave. Identical to the release
# build except that ScriptPhase::Pin arms nothing, so tests/xscript.py counterexample MUST fail
# against it. A detector that cannot report failure proves nothing about the runs that pass.
noreserve:
	$(MAKE) BUILD_ROOT=build/noreserve CXXFLAGS='$(CXXFLAGS) -DTOMO_XSCRIPT_NO_RESERVE' all
	cp build/noreserve/tomokv build/tomokv-noreserve

# Server-less unit binaries: the config parser and the flip controller. `make unit` builds and
# runs both (neither boots a server). tests/gate.sh's parser row is the same program.
# Live NET2 witness: connects only to a maintainer/gate-owned TLS listener.
build/ktls-keyupdate: tests/ktls_keyupdate.cc Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. $< -o $@ -lssl -lcrypto

build/ktls-keyupdate-unit: tests/ktls_keyupdate_unit.cc src/net/tls.cc src/net/tls.h src/core/config.h Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I. tests/ktls_keyupdate_unit.cc src/net/tls.cc -o $@ \
	  -Wl,--wrap=BIO_ctrl -Wl,--wrap=setsockopt -lssl -lcrypto
build/splitlocal-unit.cc: tests/splitlocal_checks.py tests/r7shadow_sync.py tools/reorder_sync.py src/core/io_loop.h src/core/reorder.cc src/core/genthread_pipeline.h tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 tests/splitlocal_checks.py emit $@
build/splitlocal-unit: build/splitlocal-unit.cc Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $< -o $@
build/config-parser-test-db0: override CXXFLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
build/config-parser-test build/config-parser-test-db0: tests/config_parser_test.cc tests/boot_support_checks.inc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. tests/config_parser_test.cc -o $@
build/climon-mask-unit: tests/climon_mask_unit.cc src/core/climon_mask.h Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. $< -o $@
build/climon-mask-old-unit: tests/climon_mask_unit.cc src/core/climon_mask.h Makefile tools/build_source_controls.py tools/source_tokens.py tools/source_anchors.json
	@mkdir -p build/climon-mask-old/src/core
	python3 tools/build_source_controls.py climon-mask src/core/climon_mask.h build/climon-mask-old/src/core/climon_mask.h
	$(CXX) $(CXXFLAGS) -Ibuild/climon-mask-old -I. $< -o $@

build/flipctl-unit: tests/flipctl_unit.cc tests/signalacct_checks.h src/core/flipctl.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. tests/flipctl_unit.cc src/core/flipctl.cc -o $@
# The fused owner's deferred-reclaim ring (QSBR batches) against a per-entry reference model.
build/read-local-ring-unit: tests/read_local_ring_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. tests/read_local_ring_unit.cc -o $@
build/read-local-write-ring-unit: tests/read_local_write_ring_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. tests/read_local_write_ring_unit.cc -o $@
build/rlfence-unit: tests/rlfence_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. tests/rlfence_unit.cc -o $@
STORE_REGRESSION_SRC := tests/store_regression.cc src/cmd/t_hash.cc src/cmd/t_hash_readlocal.cc src/cmd/t_hash_ttl.cc src/cmd/hexpread.cc src/cmd/storesize.cc src/store/flush.cc
build/wave15-idle-unit build/wave15-idle-db0-unit: tests/wave15_idle_unit.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. \
	  tests/wave15_idle_unit.cc $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) $(if $(findstring db0,$@),src/cmd/multidb.cc) -Wl,--gc-sections -o $@
build/store-regression: $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -I. \
	  $(STORE_REGRESSION_SRC) -Wl,--gc-sections -o $@
build/store-regression-tsan: $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -O1 -fsanitize=thread -fno-omit-frame-pointer -no-pie \
	  -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -I. \
	  $(STORE_REGRESSION_SRC) -Wl,--gc-sections -o $@
build/waits-unit: tests/waits_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. tests/waits_unit.cc -o $@
unit: build/atomhot-unit build/atomhot-db0-unit
unit: build/valcost-unit build/valcost-db0-unit build/reorder-unit build/r7shadow-unit build/config-parser-test build/flipctl-unit build/read-local-ring-unit build/read-local-write-ring-unit build/rlfence-unit build/waits-unit
unit: build/lightload-unit build/lightload-db0-unit build/reorder-unit build/r7shadow-unit build/config-parser-test build/flipctl-unit build/read-local-ring-unit build/read-local-write-ring-unit build/rlfence-unit build/waits-unit
unit: build/s1b-tls-eof-unit build/s1b-tls-eof-db0-unit build/reorder-unit build/r7shadow-unit build/config-parser-test build/flipctl-unit build/read-local-ring-unit build/read-local-write-ring-unit build/rlfence-unit build/waits-unit
	./build/reorder-unit
	./build/r7shadow-unit
	./build/config-parser-test
	./build/flipctl-unit
	./build/rlalloc-unit
	./build/rlalloc-db0-unit
	./build/read-local-ring-unit
	./build/read-local-write-ring-unit
	./build/rlfence-unit
	./build/waits-unit
	./build/valcost-unit
	./build/valcost-db0-unit
	./build/lightload-unit
	./build/lightload-db0-unit
	./build/unitweave-unit
	./build/unitweave-db0-unit
	./build/ex-weave-unit
	./build/ex-weave-db0-unit
	./build/ex-weave-gate-unit
	./build/ex-weave-gate-db0-unit
	./build/ex-chain-unit
	./build/ex-chain-db0-unit
	./build/s1b-tls-eof-unit
	./build/s1b-tls-eof-db0-unit
	./build/s2a-config-unit
	./build/meshlazy-unit
	./build/meshlazy-db0-unit
	./build/atomhot-unit
	./build/atomhot-unit lifetime
	./build/atomhot-db0-unit
	./build/atomhot-db0-unit lifetime

# Deterministic core regressions: the test TU instantiates the real executor/IO methods
# with ASAN/UBSAN and test-only interleaving hooks. No server or ring is started.
CORE_TEST_OBJ := $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ))
build/tomo-assert-fail: tests/tomo_assert_fail.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

ASSERT_LINT_JOBS ?= 1
.PHONY: source-identity-check
source-identity-check:
	python3 tools/source_identity.py --cxx "$(CXX)" --cc "$(CC)" --flags "$(CXXFLAGS) $(JEFLAGS)" --jobs $(ASSERT_LINT_JOBS) --sources $(SRC) $(SERVER_ONLY_SRC) --c-sources $(LUA_HELPER_SRC)

build/rlfix3-info-unit: build/tests/rlfix3_info_unit.o $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=clock_gettime,--wrap=getpid,--wrap=getrandom,--wrap=realpath,--wrap=mallctl,--wrap=time
build/expire-notify-unit: tests/expire_notify_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/ktls-lifetime-unit: tests/ktls_lifetime_unit.cc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/respresume-migration: tests/respresume_migration.cc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/encodingfix-unit: build/tests/encodingfix_unit.o $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
DB0_TEST_OBJ := $(filter-out $(BUILD_ROOT)/db0/src/main.o,$(DB0_OBJ))

# Exercise the production drain with virtual monotonic time. Strict tests use the
# release engine objects and share the default Lua VM, just like the combined link.
FUSED_DRAIN_UNITS := $(BUILD_ROOT)/fused-drain-budget-unit $(BUILD_ROOT)/fused-drain-budget-db0-unit
$(BUILD_ROOT)/fused-drain-budget-db0-unit: private DRAIN_TEST_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(BUILD_ROOT)/fused-drain-budget-db0-unit: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
FUSED_DRAIN_STRICT_UNITS := $(BUILD_ROOT)/fused-drain-budget-strict-unit $(BUILD_ROOT)/fused-drain-budget-strict-db0-unit
FUSED_DRAIN_UNITS += $(FUSED_DRAIN_STRICT_UNITS)
$(FUSED_DRAIN_STRICT_UNITS): private DRAIN_TEST_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(BUILD_ROOT)/fused-drain-budget-strict-unit: private DRAIN_TEST_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/fused-drain-budget-strict-db0-unit: private DRAIN_TEST_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(FUSED_DRAIN_STRICT_UNITS): $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(FUSED_DRAIN_UNITS): tests/fused_drain_budget_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(DRAIN_TEST_FLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,--wrap=clock_gettime $(JELIBS) $(LDLIBS) -lm
.PHONY: fused-drain-budget-units
fused-drain-budget-units: $(FUSED_DRAIN_UNITS)
	@set -e; for unit in $^; do "$$unit"; done

# Production owner code embedded so the commit/notification gap is deterministic.
$(BUILD_ROOT)/wave15-stream-unit: tests/wave15_stream_unit.cc tests/atomic_survivors_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/xshard.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/*/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/wave15-stream-db0-unit: tests/wave15_stream_unit.cc tests/atomic_survivors_unit.cc $(filter-out $(BUILD_ROOT)/db0/src/main.o $(BUILD_ROOT)/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/*/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out $(BUILD_ROOT)/db0/src/main.o $(BUILD_ROOT)/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/wave15-flip-eof-unit build/wave15-flip-eof-db0-unit: tests/wave15_flip_eof_unit.cc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) $(DB0_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. $< $(if $(findstring db0,$@),$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/rlfix3-info-db0-unit: build/db0/tests/rlfix3_info_unit.o $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=clock_gettime,--wrap=getpid,--wrap=getrandom,--wrap=realpath,--wrap=mallctl,--wrap=time
# ACL range audit and real permission checks; never starts the server.
$(BUILD_ROOT)/aclkeys-unit: tests/aclkeys_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $^ -o $@ $(JELIBS) $(LDLIBS) -lm
# Directed blocked-XREAD schedule using production bodies; no listener or worker.
$(BUILD_ROOT)/aclkeys-wake-unit: tests/aclkeys_wake_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $^ -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/aclkeys-wake-db0-unit: tests/aclkeys_wake_unit.cc $(filter-out $(BUILD_ROOT)/db0/src/main.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $^ -o $@ $(JELIBS) $(LDLIBS) -lm
# ST2 cost witness: only the two cold census walks are instrumented. The fixture
# dispatches real commands and counts work; it never boots a listener or workers.
STORESIZE_CORE_OBJ := $(filter-out build/src/cmd/xshard.o build/src/cmd/multidb.o build/db0/src/cmd/xshard.o build/db0/src/cmd/multidb.o,$(CORE_TEST_OBJ) $(DB0_TEST_OBJ))
build/storesize/multidb.cc: tests/storesize_checks.py src/cmd/multidb.cc tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 $< src/cmd/multidb.cc $@
build/storesize/multidb.o: build/storesize/multidb.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Isrc/cmd -I. -c $< -o $@
build/storesize/db0-multidb.o: build/storesize/multidb.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -Isrc/cmd -I. -c $< -o $@
build/storesize-unit: build/tests/storesize_unit.o build/db0/tests/storesize_unit.o build/storesize/multidb.o build/storesize/db0-multidb.o $(STORESIZE_CORE_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
# AT15: production transaction routing, no listener or worker threads.
build/at15-unit: build/tests/at15_unit.o $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
build/at15-db0-unit: build/db0/tests/at15_unit.o $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
# EXECABORT/WATCH: same serverless witness linked against real production bodies.
build/execabort-watch-unit: build/tests/execabort_watch_unit.o $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
build/execabort-watch-db0-unit: build/db0/tests/execabort_watch_unit.o $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
# EX1/EX3/EX6 use production objects without opening a listener or IO ring.
build/exbatch-unit: build/tests/exbatch_unit.o $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
build/exbatch-db0-unit: build/db0/tests/exbatch_unit.o $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
# Lane-only frozen baseline fixture; PRE/source and PRE/build come from cd02ecbab.
# The ordinary gate never depends on this artifact.
build/exbatch/PRE/unit.o: tests/exbatch_unit.cc Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Wno-mismatched-new-delete -Ibuild/exbatch/PRE/source -I. -c $< -o $@
build/exbatch/PRE/unit: build/exbatch/PRE/unit.o $(patsubst build/%,build/exbatch/PRE/build/%,$(CORE_TEST_OBJ))
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
# ST1/ST10 serverless proofs. PRE objects are kept by the lane before editing;
# the control target substitutes just the two command objects in both images.
FLUSHFIX_UNIT_OBJ := build/tests/flushfix_unit.o build/db0/tests/flushfix_unit.o
FLUSHFIX_COMMAND_OBJ := build/src/cmd/t_server.o build/src/cmd/multidb.o build/db0/src/cmd/t_server.o build/db0/src/cmd/multidb.o
build/flushfix-unit: $(FLUSHFIX_UNIT_OBJ) $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
build/flushfix-pre-unit: $(FLUSHFIX_UNIT_OBJ) $(filter-out $(FLUSHFIX_COMMAND_OBJ),$(DB0_TEST_OBJ) $(CORE_TEST_OBJ)) $(addprefix build/flushfix/pre/,$(patsubst build/%,%,$(FLUSHFIX_COMMAND_OBJ)))
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
build/flushfix/pre-source/.emitted: tests/flushfix_checks.py tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 tests/flushfix_checks.py emit-pre build/flushfix/pre-source
build/flushfix/pre/src/cmd/%.o: build/flushfix/pre-source/.emitted
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -c build/flushfix/pre-source/src/cmd/$*.cc -o $@
build/flushfix/pre/db0/src/cmd/%.o: build/flushfix/pre-source/.emitted
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. -c build/flushfix/pre-source/src/cmd/$*.cc -o $@
build/kvobj-header-unit: tests/kvobj_header_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS)
build/kvobj-header-db0-unit: tests/kvobj_header_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@ $(JELIBS)
FLUSHFIX_HEADER_SITES := raw int string typeval embedded reheader
build/flushfix-header-controls/%/unit: tests/kvobj_header_unit.cc tests/flushfix_checks.py $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p build/flushfix-header-controls/$*/source
	python3 tests/flushfix_checks.py emit-header $* build/flushfix-header-controls/$*/source
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/flushfix-header-controls/$*/source -I. $< -o $@ $(JELIBS)
build/flushfix-units: build/flushfix-unit build/kvobj-header-unit build/kvobj-header-db0-unit $(addprefix build/flushfix-header-controls/,$(addsuffix /unit,$(FLUSHFIX_HEADER_SITES)))
	@mkdir -p $(dir $@)
	@touch $@
# Link-only witnesses: no allocation/metadata counters enter production objects.
MDBSTAMP_WRAP := -Wl,--wrap=_ZN4tomo24command_metadata_resolveERNS_2OpEj \
  -Wl,--wrap=_ZN4tomo29command_metadata_collect_keysERNS_2OpEjRKNS_15CommandMetadataERSt6vectorINS_18CommandKeyMetadataESaIS6_EE \
  -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc \
  -Wl,--wrap=aligned_alloc -Wl,--wrap=posix_memalign
build/tests/multidb_unit.o: src/cmd/xshard.cc tests/sortstore_checks.inc
build/tests/multidb_unit.o build/db0/tests/multidb_db0_unit.o build/rehash-waits-unit: tests/probeadapter_checks.h
build/multidb-unit: build/tests/multidb_unit.o build/tests/mdbstamp_checks.o build/db0/tests/multidb_db0_unit.o $(DB0_TEST_OBJ) $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm $(MDBSTAMP_WRAP)
# The existing multidb row also owns the deterministic reclamation checks.
# Every map/reader/loop implementation object is instrumented, not just the driver.
MDBQSBR_SRC := $(filter-out src/main.cc,$(SRC))
MDBQSBR_ASAN_OBJ := $(MDBQSBR_SRC:%.cc=build/mdbqsbr-asan/%.o)
MDBQSBR_TSAN_OBJ := $(MDBQSBR_SRC:%.cc=build/mdbqsbr-tsan/%.o)
MDBQSBR_ASAN_OBJ += $(LUA_HELPER_SRC:%.c=build/mdbqsbr-asan/%.o)
MDBQSBR_TSAN_OBJ += $(LUA_HELPER_SRC:%.c=build/mdbqsbr-tsan/%.o)
MDBQSBR_FLAGS := -std=c++20 -O1 -g -Wall -Wextra -march=native -pthread \
  -fno-omit-frame-pointer -no-pie -DTOMO_MDBQSBR_TEST -DTOMO_CORE_CONCURRENCY_TEST -I.
ifeq ($(TOMO_SPLIT_BUILD),1)
# splitout: these unit objects bypass CXXFLAGS; in the split tree they are split objects too.
MDBQSBR_FLAGS += -DTOMO_SPLIT_BUILD=1
endif
MDBQSBR_WRAP := -Wl,--wrap=_ZN4tomo11AofProducer19record_database_mapEPKhm
build/mdbqsbr-asan/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined -c $< -o $@
build/mdbqsbr-tsan/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread -c $< -o $@
build/mdbqsbr-asan/third_party/lua/helpers/%.o: third_party/lua/helpers/%.c $(wildcard third_party/lua/*.h) $(wildcard third_party/lua/helpers/*.h) src/base/tomo_assert_c.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -std=c++20,$(MDBQSBR_FLAGS)) -std=c11 -DENABLE_CJSON_GLOBAL -Ithird_party/lua -fsanitize=address,undefined -c $< -o $@
build/mdbqsbr-tsan/third_party/lua/helpers/%.o: third_party/lua/helpers/%.c $(wildcard third_party/lua/*.h) $(wildcard third_party/lua/helpers/*.h) src/base/tomo_assert_c.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -std=c++20,$(MDBQSBR_FLAGS)) -std=c11 -DENABLE_CJSON_GLOBAL -Ithird_party/lua -fsanitize=thread -c $< -o $@
build/mdbqsbr-asan/src/cmd/l4prebuild.o build/mdbqsbr-tsan/src/cmd/l4prebuild.o: src/cmd/t_string.cc
build/mdbqsbr-unit: build/mdbqsbr-asan/tests/mdbqsbr_unit.o $(MDBQSBR_ASAN_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $^ -o $@ $(LDLIBS) -lm $(MDBQSBR_WRAP)
build/mdbqsbr-unit-tsan: build/mdbqsbr-tsan/tests/mdbqsbr_unit.o $(MDBQSBR_TSAN_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $^ -o $@ $(LDLIBS) -lm $(MDBQSBR_WRAP)
# flipfix5: the stale-stage rows are included by the core fixture; rebuild it when they change.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o: tests/lanefull_checks.inc tests/flipfix5_checks.inc tests/flipfix6_checks.inc tests/flipfix7_checks.inc tests/wave13_checks.inc tests/wave14_checks.inc tests/stallfix_checks.inc
build/core-concurrency-mdbqsbr-asan: build/mdbqsbr-asan/tests/core_concurrency_unit.o $(MDBQSBR_ASAN_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $^ -o $@ $(LDLIBS) -lm
build/rltopo-unit: build/mdbqsbr-asan/tests/rltopo_unit.o $(MDBQSBR_ASAN_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $^ -o $@ $(LDLIBS) -lm
build/core-concurrency-mdbqsbr-tsan: build/mdbqsbr-tsan/tests/core_concurrency_unit.o $(MDBQSBR_TSAN_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $^ -o $@ $(LDLIBS) -lm
build/multidb-unit: | build/mdbqsbr-unit
# Real-boot wake proof twins, never measurement arms. Both extend only the idle
# wait beyond the client's derived deadline; the negative removes database wakes.
# Keep flags consistent in every implementation TU (including inline Ring code).
.PHONY: mdbqsbr-live-arms
mdbqsbr-live-arms:
	$(MAKE) BUILD_ROOT=build/mdbqsbr2-park CXXFLAGS='$(CXXFLAGS) -DTOMO_MDBQSBR_LIVE_PARK' all
	$(MAKE) BUILD_ROOT=build/mdbqsbr2-no-wake CXXFLAGS='$(CXXFLAGS) -DTOMO_MDBQSBR_LIVE_PARK -DTOMO_MDBQSBR_NO_WAKE' all

# parkwake: TEST-ONLY missed-wake diagnostic, never a measurement or release arm. Every park's
# safety net (src/base/park_net.h) becomes PARK_NET_MS instead of 50 ms, so a missed wake is a
# deterministic multi-second stall a gate row can assert. Production builds never define it.
PARK_NET_MS ?= 2000
.PHONY: park-net-arm
park-net-arm:
	$(MAKE) BUILD_ROOT=build/park-net CXXFLAGS='$(CXXFLAGS) -DTOMO_PARK_NET_MS=$(PARK_NET_MS)' all

# parkwake: serverless park/wake schedules (F3 DatabaseExDrain, F11 epoch, F12 notice retry,
# F10 rendezvous announce) on the production objects; no listener, ring wait or sleep.
build/parkwake-unit: tests/parkwake_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
# LD_PRELOAD helper of the F3 diagnostic witness (tests/parkwake.py --case swapdb).
build/parkwake-slowsync.so: tests/parkwake_slowsync.c Makefile
	@mkdir -p $(dir $@)
	$(CC) -shared -fPIC -O2 -Wall -o $@ $< -ldl

build/multidb-boundary-unit: tests/multidb_boundary_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/multidb-cost-unit: tests/multidb_cost_unit.cc $(CORE_TEST_OBJ) $(DB0_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/multidb-cost-unit-multi: tests/multidb_cost_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_COST_NAMESPACED=1 -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/tomokv-multidb2-pad: build/tomokv tools/multidb2_artifacts.py tools/lbstall_artifacts.py tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 tools/multidb2_artifacts.py $< $@ > build/multidb2-pad.json
build/tomokv-multidb-pad: build/tomokv tools/multidb_artifacts.py tools/lbstall_artifacts.py tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 tools/multidb_artifacts.py $< $@ > build/multidb-pad.json
build/rehash-waits-unit: tests/rehash_waits_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Whole owner batches and live WATCH blockers; this unit starts no server.
build/owner-prefetch-unit: tests/owner_prefetch_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/core-concurrency-unit: build/core-concurrency-mdbqsbr-asan
	@mkdir -p $(dir $@)
	cp $< $@

# Directed owner-phase tests. The test includes xshard.cc to drive the real private phases
# without starting worker threads or opening a listener; all other code is the release objects.
# Keep ALL COMDAT copies of the hook-bearing inline publisher identical. Never
# link these objects into a production server or mix them with release objects.
PUBLISHFIX_OBJ := $(patsubst %.cc,$(BUILD_ROOT)/publishfix-unit-objects/%.o,$(filter-out src/main.cc,$(SRC)))
# Helpers contain no TOMO_PUBLISHFIX_TEST code; use the same C objects as release.
PUBLISHFIX_OBJ += $(LUA_HELPER_SRC:%.c=$(BUILD_ROOT)/%.o)
# This private object set excludes main.cc, just like CORE_TEST_OBJ.
$(BUILD_ROOT)/publishfix-unit-objects/src/core/pass_requests.o: override CXXFLAGS += -DTOMO_PASS_REQUESTS_FUSED
$(BUILD_ROOT)/publishfix-unit-objects/src/cmd/l4prebuild.o: src/cmd/t_string.cc
$(BUILD_ROOT)/publishfix-unit-objects/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_PUBLISHFIX_TEST -I. -c $< -o $@
$(BUILD_ROOT)/publishfix-unit: tests/publishfix_unit.cc $(PUBLISHFIX_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_PUBLISHFIX_TEST -I. $< $(PUBLISHFIX_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/tornread-unit: tests/tornread_unit.cc $(filter-out build/src/main.o,$(OBJ)) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/tornhold-db0-unit: tests/tornread_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/tornreg-per-read-unit:
	$(MAKE) BUILD_ROOT=build/tornreg-per-read TORNREG_PER_READ=1 build/tornreg-per-read/tornreg-unit
# Full per-read control objects must all use the same pool sidecar layout.
$(BUILD_ROOT)/tornreg-unit: tests/tornread_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
# Deliberately early release must fail the production floor assertion.
build/tornreg-release-first-unit: tests/tornread_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_TORNREG_RELEASE_FIRST -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/atomic-survivors-unit: tests/atomiccollapse_checks.inc tests/atomic_plain_checks.inc tests/txnorder_checks.inc
build/atomic-survivors-unit: tests/atomic_survivors_unit.cc src/cmd/xshard.cc $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) $(wildcard src/*/*.inc) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. tests/atomic_survivors_unit.cc \
	  $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Deterministic A' schedules and WATCH windows use the production owner code.
build/txnorder-wake-unit: tests/txnorder_wake_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS) $(LDLIBS)

TXNORDER_UNIT_DEPS := tests/atomic_survivors_unit.cc tests/atomiccollapse_checks.inc tests/atomic_plain_checks.inc tests/txnorder_checks.inc $(wildcard src/*/*.inc) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
build/txnorder-episodes: tests/txnorder_episodes.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/at412-owner: tests/at412_owner.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_TXNORDER_DEBUG -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/txnorder-episodes-debug: tests/txnorder_episodes.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_TXNORDER_DEBUG -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/txnorder-watch-unit: tests/txnorder_watch_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/txnorder-watch-db0-unit: tests/txnorder_watch_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Wound publication and allocation-failure owner turns, both namespaces.
# Pause seams exist only in the copied fixture source, never in release objects.
build/woundfix-windows/stamp: tools/woundfix_windows.py $(wildcard src/*/*.cc) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	python3 tools/woundfix_windows.py build/woundfix-windows
build/txnorder-wound-unit: tests/txnorder_wound_window.cc $(TXNORDER_UNIT_DEPS) build/woundfix-windows/stamp $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -Ibuild/woundfix-windows -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/txnorder-wound-db0-unit: tests/txnorder_wound_window.cc $(TXNORDER_UNIT_DEPS) build/woundfix-windows/stamp $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -Ibuild/woundfix-windows -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/txnorder-retry-unit: tests/txnorder_retry_unit.cc $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS) $(LDLIBS)

# execindex uses independent frozen linear owner code in both physical namespaces.
# exec1s directed participant, prefix-cleanup and real ring-CQE invariants.
build/exec1s-unit: tests/exec1s_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/exec1s-word-tsan: tests/exec1s_word.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	$(CXX) -std=c++20 -O1 -g -fsanitize=thread -fno-omit-frame-pointer -fno-pie -no-pie -pthread -I. $< -o $@

build/txnorder-index-unit: tests/txnorder_index_unit.cc tests/txnorder_linear_oracle.inc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_TXN_ORACLE -DTOMO_TXNORDER_DEBUG -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/txnorder-index-db0-unit: tests/txnorder_index_unit.cc tests/txnorder_linear_oracle.inc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_TXN_ORACLE -DTOMO_TXNORDER_DEBUG -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# FIFO directed owner turns, in both physical namespaces.
build/txnorder-fifo-unit: tests/txnorder_fifo.cc tests/txnorder_episodes.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/txnorder-fifo-db0-unit: tests/txnorder_fifo.cc tests/txnorder_episodes.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/txnorder-chain-unit: tests/txnorder_chain.cc tests/core_concurrency_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/txnorder-chain-db0-unit: tests/txnorder_chain.cc tests/core_concurrency_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Inspect real record/header allocation arenas on pinned owner threads, including abort cleanup
# and quiesced shard handoff. JE=1 is required; no server or io_uring instance is started.
build/owner-arena-unit build/owner-arena-negative-unit: tests/owner_arena_unit.cc tests/at_recycle_checks.inc src/cmd/xshard.cc $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) $(wildcard src/*/*.inc) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring negative,$@),-DTOMO_ARENAUNIT_NO_EXTERN_RECYCLE) -I. $< \
	  $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ \
	  $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=mallocx -Wl,--wrap=sdallocx

# The fixture needs eight allowed CPUs. Build on the lane's compile CPUs, then invoke this target
# under taskset (for example 112-119) to check both modes with the read-local lane off and armed.
owner-arena-unit: build/owner-arena-unit
	./build/owner-arena-unit 1s read-local-0
	./build/owner-arena-unit 1s read-local-1
	./build/owner-arena-unit 2s read-local-0
.PHONY: owner-arena-unit

# IO-prebuild policy and lifetime regressions, using pinned serverless L4 workers.
# Read the one production boundary at build time. The fixture's separate comparison oracle
# still catches a disabled/inclusive policy; a one-line boundary edit rebuilds both binaries.
L4PREBUILD_TEST_FLAGS = -DTOMO_L4_PREBUILD_TEST_BOUNDARY=$(or $(shell python3 tools/build_source_controls.py prebuild-threshold src/cmd/l4prebuild.cc),$(error missing or invalid L4 prebuild threshold))
build/l4prebuild-unit: tests/l4prebuild_unit.cc tests/owner_arena_unit.cc src/cmd/xshard.cc $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) $(wildcard src/*/*.inc) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile tools/build_source_controls.py tools/source_tokens.py tools/source_anchors.json
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(L4PREBUILD_TEST_FLAGS) -I. $< \
	  $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ \
	  $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=mallocx -Wl,--wrap=sdallocx

# R7 kind A: mainline FIFO behavior in an exact copy of POST text and layout.
# The offline patch disables only the boot capability; L4 prebuild stays enabled.
build/tomokv-pad: $(BIN) tests/r7shadow_pad.py tools/lbstall_artifacts.py tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 tests/r7shadow_pad.py $< $@ --scope fifo --receipt $@.json

l4prebuild-unit: build/l4prebuild-unit
	./build/l4prebuild-unit 1s read-local-0
	./build/l4prebuild-unit 1s read-local-1
	./build/l4prebuild-unit 2s read-local-0
	./build/l4prebuild-unit 2s read-local-1

# All production objects linked by these serverless tests are instrumented, not just the
# fixture. Invoke builds and tests under taskset on the lane's CPUs (112-127).
L4PREBUILD_TSAN_FLAGS := -std=c++20 -O1 -g -Wall -Wextra -march=native -pthread \
                         -fsanitize=thread -fno-omit-frame-pointer -no-pie
L4PREBUILD_TSAN_COMMON := $(patsubst build/%.o,build/l4prebuild-tsan/%.o,$(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)))
build/l4prebuild-tsan/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(L4PREBUILD_TSAN_FLAGS) $(JEFLAGS) -I. -c $< -o $@
build/l4prebuild-tsan/src/cmd/l4prebuild.o: src/cmd/t_string.cc
build/l4prebuild-unit-tsan: tests/l4prebuild_unit.cc tests/owner_arena_unit.cc src/cmd/xshard.cc $(L4PREBUILD_TSAN_COMMON) $(wildcard src/*/*.inc) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(L4PREBUILD_TSAN_FLAGS) $(JEFLAGS) $(L4PREBUILD_TEST_FLAGS) -I. $< \
	  $(L4PREBUILD_TSAN_COMMON) \
	  -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=mallocx -Wl,--wrap=sdallocx

l4prebuild-unit-tsan: build/l4prebuild-unit-tsan
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R ./build/l4prebuild-unit-tsan 1s read-local-0
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R ./build/l4prebuild-unit-tsan 1s read-local-1
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R ./build/l4prebuild-unit-tsan 2s read-local-0
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R ./build/l4prebuild-unit-tsan 2s read-local-1
.PHONY: l4prebuild-unit l4prebuild-unit-tsan
build/l4prebuild-unit build/l4prebuild-unit-tsan: tests/at_recycle_checks.inc src/cmd/l4prebuild.cc tools/build_source_controls.py tools/source_tokens.py tools/source_anchors.json

# Load drivers: not part of `all`, kept compiling here so they cannot rot unnoticed.
build/benchtxn: tools/benchtxn.cc Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. tools/benchtxn.cc -o $@
build/broaden-bench: tests/broaden_bench.cc Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. tests/broaden_bench.cc -o $@
tools: build/benchtxn build/broaden-bench build/tailgen

# Standalone smooth open-loop RESP driver; no server libraries or jemalloc.
TAILGEN_HEADERS := $(wildcard tools/tailgen/*.h)
# Only libc/pthread are dynamic dependencies; bundle the compiler/math runtimes.
TAILGEN_LIBS := -static-libstdc++ -static-libgcc -Wl,-Bstatic,-lstdc++,-lm,-Bdynamic -pthread
build/tailgen: tools/tailgen/main.cc $(TAILGEN_HEADERS) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. $< -o $@ $(TAILGEN_LIBS)
build/tailgen-unit: tests/tailgen_unit.cc $(TAILGEN_HEADERS) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. $< -o $@ $(TAILGEN_LIBS)
build/tailgen-unit-asan: tests/tailgen_unit.cc $(TAILGEN_HEADERS) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -I. $< -o $@ -pthread
build/tailgen-unit-tsan: tests/tailgen_unit.cc $(TAILGEN_HEADERS) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -O1 -fsanitize=thread -fno-omit-frame-pointer -no-pie -I. $< -o $@ -pthread
tailgen: build/tailgen
tailgen-unit: build/tailgen-unit
	./build/tailgen-unit
tailgen-unit-asan: build/tailgen-unit-asan
	./build/tailgen-unit-asan
tailgen-unit-tsan: build/tailgen-unit-tsan
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R ./build/tailgen-unit-tsan
.PHONY: tailgen tailgen-unit tailgen-unit-asan tailgen-unit-tsan

clean:
	rm -rf build
.PHONY: all asan tsan noreserve clean unit tools

# Deterministic networking/command regressions. These TUs include the real private implementations;
# omit their production objects from this serverless binary. No server threads or gate are started.
NETCMD_TEST_SRC := tests/netcmd_unit.cc tests/netcmd_stream_unit.cc tests/netcmd_zset_unit.cc tests/netcmd_config_unit.cc
NETCMD_TEST_OBJ := $(NETCMD_TEST_SRC:tests/%.cc=build/tests/%.o)
build/tests/netcmd_unit.o build/db0/tests/netcmd_unit.o: tests/tlsserve_checks.inc tests/hexpire_oom_checks.inc tests/notify_order_checks.inc
NETCMD_LIB_OBJ := $(filter-out build/src/main.o build/src/cmd/xshard.o build/src/cmd/t_stream_groups.o build/src/cmd/t_zset.o build/src/cmd/server_tail.o build/src/core/fliplisten.o,$(OBJ))
build/tests/%.o: tests/%.cc tests/netcmd_unit.h $(wildcard src/*/*.h) $(wildcard src/core/*.inc) $(filter-out $(SERVER_ONLY_SRC),$(wildcard src/*/*.cc)) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Wno-mismatched-new-delete -I. -c $< -o $@
build/netcmd-unit: $(NETCMD_TEST_OBJ) $(NETCMD_LIB_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=mkstemp -Wl,--wrap=fopen

# The same direct-call regressions against the databases=1 runtime selected at boot.
NETCMD_DB0_TEST_OBJ := $(NETCMD_TEST_SRC:tests/%.cc=build/db0/tests/%.o)
build/db0/tests/%.o: tests/%.cc tests/netcmd_unit.h $(wildcard src/*/*.h) $(wildcard src/core/*.inc) $(filter-out $(SERVER_ONLY_SRC),$(wildcard src/*/*.cc)) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Wno-mismatched-new-delete -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. -c $< -o $@
# Lua's C runtime is emitted only by the namespaced scripting object; the second library
# supplies that shared runtime, as in multidb-unit, without crossing database state.
build/netcmd-unit-db0: $(NETCMD_DB0_TEST_OBJ) $(patsubst build/src/%,build/db0/src/%,$(NETCMD_LIB_OBJ)) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=mkstemp -Wl,--wrap=fopen

# R7 uses real Clients/ROB slots, without a listener or worker loop.
# The 128-task queue cases retain their historical name after the unused
# production pipeline preset was removed. Keep that alias confined to tests.
build/reorder-unit build/reorder-unit-asan build/r7shadow-unit build/r7shadow-unit-asan: override CXXFLAGS += -DkGenthreadPipelineExBatchOps=128
build/reorderscan-unit: tests/reorderscan_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. $< -o $@
build/reorderscan-unit-asan: tests/reorderscan_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -I. $< -o $@

build/reorder-unit: tests/reorder_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
build/reorder-unit-asan: tests/reorder_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -I. $< -o $@

build/reorder-engagement-unit: tests/reorder_engagement_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/reorder-engagement-unit-db0: tests/reorder_engagement_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< \
	  $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Serverless R7 receipts, also independent gate rows. The FIFO twin is kind A:
# candidate text size/layout with the cold capability disabled, never a server.
.PHONY: reorder-checks
reorder-checks: $(BIN) build/reorder-engagement-unit build/reorder-engagement-unit-db0
	@mkdir -p build/reorder-checks/multi build/reorder-checks/db0 build/reorder-checks/identity
	python3 tests/r7shadow_sync.py
	python3 tests/r7shadow_sync_test.py
	python3 tests/reorder_receipt.py build/reorder-engagement-unit build/reorder-checks/multi --engagement
	python3 tests/reorder_receipt.py build/reorder-engagement-unit-db0 build/reorder-checks/db0 --engagement
	python3 tests/reorder_receipt.py $(BIN) build/reorder-checks/identity

# Test-only path counters in every R7 envelope plus a complete C++ allocation trace.
# The release objects/binary have no instrumentation; neither unit starts a server.
build/r7shadow3/reorder-witness.o: src/core/reorder.cc tests/r7shadow_witness.h $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_R7_WITNESS -include tests/r7shadow_witness.h -I. -c $< -o $@
build/r7shadow-split-unit: tests/r7shadow_split_unit.cc tests/reorder_engagement_unit.cc tests/r7shadow_witness.h build/r7shadow3/reorder-witness.o $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ)) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_R7_WITNESS -DTOMO_R7_WITNESS_MAIN -Wno-mismatched-new-delete \
	  -include tests/r7shadow_witness.h -I. $< build/r7shadow3/reorder-witness.o \
	  $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/r7shadow3/reorder-witness-db0.o: src/core/reorder.cc tests/r7shadow_witness.h $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 \
	  -DTOMO_R7_WITNESS -include tests/r7shadow_witness.h -I. -c $< -o $@
build/r7shadow-split-unit-db0: tests/r7shadow_split_unit.cc tests/reorder_engagement_unit.cc tests/r7shadow_witness.h build/r7shadow3/reorder-witness-db0.o $(filter-out build/db0/src/core/reorder.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 \
	  -DTOMO_R7_WITNESS -DTOMO_R7_WITNESS_MAIN -Wno-mismatched-new-delete \
	  -include tests/r7shadow_witness.h -I. $< build/r7shadow3/reorder-witness-db0.o \
	  $(filter-out build/db0/src/core/reorder.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/r7shadow-unit: tests/r7shadow_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
build/r7shadow-unit-asan: tests/r7shadow_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -I. $< -o $@

# Existing route row owns IO accounting/model/physical-placement proofs.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o: tests/rlhash_core_checks.inc tests/signalacct_core_checks.inc tests/flip_close_checks.inc tests/flipsettle_checks.inc tests/flipreport_checks.inc tests/flipfix_checks.inc tests/slowlog_completion_checks.inc tests/wave5_dispatch_checks.inc
# Fast serverless lane entry; the gate uses its existing fully instrumented route row.
build/signalacct-core-unit: tests/core_concurrency_unit.cc tests/rlhash_core_checks.inc tests/signalacct_core_checks.inc tests/flip_close_checks.inc tests/flipsettle_checks.inc tests/flipreport_checks.inc tests/flipfix_checks.inc tests/flipfix5_checks.inc tests/flipfix6_checks.inc tests/flipfix7_checks.inc tests/wave13_checks.inc tests/wave14_checks.inc tests/stallfix_checks.inc tests/slowlog_completion_checks.inc tests/wave5_dispatch_checks.inc $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Measured fused writeback rule, serverless production-path witnesses. Clause
# mutants live only in build/ header overlays; no selector enters production.
WB_RULE_POLICY_CONTROLS := scatter-exit fastpath staged-clause staged-source submitted done-bytes unit-clause large-clause spill direct borrow crlf no-sum floor whole hole marker code relaxed pre-read walk-tail
WB_RULE_PHASE_CONTROLS := budget rotation head pin capture visit dead work deadline-park deadline-reset split-policy split-budget split-ex parse split-aof
WB_RULE_CONTROL_DEPS := tests/wb_rule_checks.py tests/wb_rule_unit.cc tests/wb_rule_phase_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
WB_RULE_CONTROL_DEPS += tests/wblat_checks.inc
WB_RULE_WRAP := -Wl,--wrap=io_uring_submit -Wl,--wrap=io_uring_submit_and_get_events
build/wb-rule-unit: tests/wb_rule_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS)
build/wb-rule-db0-unit: tests/wb_rule_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@ $(JELIBS)
build/wb-rule-phase-unit: build/tests/wb_rule_phase_unit.o $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm $(WB_RULE_WRAP)
build/wb-rule-db0-phase-unit: build/db0/tests/wb_rule_phase_unit.o $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm $(WB_RULE_WRAP)
$(addprefix build/wb-rule-controls/,$(addsuffix /unit,$(WB_RULE_POLICY_CONTROLS))): build/wb-rule-controls/%/unit: $(WB_RULE_CONTROL_DEPS)
	@mkdir -p build/wb-rule-controls/$*/source
	python3 tests/wb_rule_checks.py emit $* build/wb-rule-controls/$*/source
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/wb-rule-controls/$*/source -I. tests/wb_rule_unit.cc -o $@ $(JELIBS)
$(addprefix build/wb-rule-controls/,$(addsuffix /unit,$(WB_RULE_PHASE_CONTROLS))): build/wb-rule-controls/%/unit: $(WB_RULE_CONTROL_DEPS) $(CORE_TEST_OBJ)
	@mkdir -p build/wb-rule-controls/$*/source
	python3 tests/wb_rule_checks.py emit $* build/wb-rule-controls/$*/source
	$(CXX) $(CXXFLAGS) -O0 -g0 $(JEFLAGS) -Ibuild/wb-rule-controls/$*/source -I. tests/wb_rule_phase_unit.cc $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm $(WB_RULE_WRAP)
.PHONY: wb-rule-units
wb-rule-units: build/wb-rule-units
build/wb-rule-units: build/wb-rule-unit build/wb-rule-db0-unit build/wb-rule-phase-unit build/wb-rule-db0-phase-unit $(addprefix build/wb-rule-controls/,$(addsuffix /unit,$(WB_RULE_POLICY_CONTROLS) $(WB_RULE_PHASE_CONTROLS)))
	@mkdir -p $(dir $@)
	@touch $@

# Completion witnesses and clause-deletion controls share the existing wbland rows.
WB_RULE_COMPLETION_CONTROLS := group-fragment group-boundary group-drain group-slow group-first-hole group-busy group-bytes group-cursor group-owner-word small-early small-late visits-early visits-late serve-reset knob-small-ignored knob-unbounded-ignored knob-unbounded-wrap complete-units clock-restart cohort-old-done latency-resample deadline-round-down deadline-latest
WB_RULE_COMPLETION_DEPS := tests/wblat_checks.inc tests/wb_rule_completion_unit.cc tests/wb_rule_checks.py $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
WB_RULE_COMPLETION_UNITS := build/wb-rule-completion-unit build/wb-rule-db0-completion-unit $(foreach name,$(WB_RULE_COMPLETION_CONTROLS),build/wb-rule-completion-controls/$(name)/unit build/wb-rule-completion-controls/$(name)/db0-unit)
build/wb-rule-completion-unit: $(WB_RULE_COMPLETION_DEPS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. tests/wb_rule_completion_unit.cc -o $@ $(JELIBS)
build/wb-rule-db0-completion-unit: $(WB_RULE_COMPLETION_DEPS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. tests/wb_rule_completion_unit.cc -o $@ $(JELIBS)
$(addprefix build/wb-rule-completion-controls/,$(addsuffix /source/.emitted,$(WB_RULE_COMPLETION_CONTROLS))): build/wb-rule-completion-controls/%/source/.emitted: $(WB_RULE_COMPLETION_DEPS)
	@mkdir -p $(dir $@)
	python3 tests/wb_rule_checks.py emit $* build/wb-rule-completion-controls/$*/source
	@touch $@
build/wb-rule-completion-controls/%/unit: build/wb-rule-completion-controls/%/source/.emitted $(WB_RULE_COMPLETION_DEPS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/wb-rule-completion-controls/$*/source -I. tests/wb_rule_completion_unit.cc -o $@ $(JELIBS)
build/wb-rule-completion-controls/%/db0-unit: build/wb-rule-completion-controls/%/source/.emitted $(WB_RULE_COMPLETION_DEPS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -Ibuild/wb-rule-completion-controls/$*/source -I. tests/wb_rule_completion_unit.cc -o $@ $(JELIBS)

# Fixed writeback policies: all fixtures are serverless; gate owns execution.
WBLAND_CONTROLS := flushall half empty byte-limit large-limit
build/wbland-unit: tests/wbland_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS)
build/wbland-db0-unit: tests/wbland_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@ $(JELIBS)
build/wbland-clause-unit: tests/wbland_clause_unit.cc tests/wb_rule_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS)
build/wbland-db0-clause-unit: tests/wbland_clause_unit.cc tests/wb_rule_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@ $(JELIBS)
$(addprefix build/wbland-controls/,$(addsuffix /unit,$(WBLAND_CONTROLS))): build/wbland-controls/%/unit: tests/wbland_checks.py tests/wbland_unit.cc $(WB_RULE_CONTROL_DEPS) tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p build/wbland-controls/$*/source
	python3 tests/wbland_checks.py emit $* build/wbland-controls/$*/source
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/wbland-controls/$*/source -I. tests/wbland_unit.cc -o $@ $(JELIBS)
$(addprefix build/wbland-clause-controls/,$(addsuffix /unit,$(WB_RULE_POLICY_CONTROLS))): build/wbland-clause-controls/%/unit: tests/wbland_clause_unit.cc $(WB_RULE_CONTROL_DEPS)
	@mkdir -p build/wbland-clause-controls/$*/source
	python3 tests/wb_rule_checks.py emit $* build/wbland-clause-controls/$*/source
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/wbland-clause-controls/$*/source -I. tests/wbland_clause_unit.cc -o $@ $(JELIBS)
.PHONY: wbland-units
wbland-units: build/wbland-units
build/wbland-units: $(WB_RULE_COMPLETION_UNITS) build/wbland-unit build/wbland-db0-unit build/wbland-clause-unit build/wbland-db0-clause-unit build/wb-rule-units $(addprefix build/wbland-controls/,$(addsuffix /unit,$(WBLAND_CONTROLS))) $(addprefix build/wbland-clause-controls/,$(addsuffix /unit,$(WB_RULE_POLICY_CONTROLS)))
	@mkdir -p $(dir $@)
	@touch $@

# cleanup-lanefull extends the existing core route row; no new gate emission.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit: tests/lanefull_checks.inc
# block11: the chaos11 B1 resumed-move row is included by the core fixture; rebuild it when it changes.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit build/lanefull-db0-unit: tests/block11_checks.inc tests/block11_snapshot_checks.inc
# snapstall11: the chaos11 N3 snapshot/atomic-group cycle row is included by the core fixture.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit build/lanefull-db0-unit: tests/snapstall11_checks.inc
# snapstall12: the int4v O8 pending-EXEC/snapshot-cut row is included by the core fixture.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit build/lanefull-db0-unit: tests/snapstall12_checks.inc
# collapse11: the MVCC cleanup after a shard move row is included by the core fixture.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit build/lanefull-db0-unit: tests/collapse11_checks.inc
# hot8hang11: the same-connection MSET cycle after a boundary service row is included by the core fixture.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit build/lanefull-db0-unit: tests/hot8hang11_checks.inc
# hang12: the read-local lowering vs plain-cut FIFO cycle row is included by the core fixture.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit build/lanefull-db0-unit: tests/hang12_checks.inc
# rlorder: one connection's read order with local reads on; the row is included by the core fixture.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit build/lanefull-db0-unit: tests/rlorder_checks.inc
# rlrelax: production parser/planner/drain witnesses and isolated negative controls.
build/rl12-route-unit: tests/rl12_route_unit.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/rlrelax-unit: tests/core_concurrency_unit.cc tests/rlorder_checks.inc $(wildcard tests/rl12*_checks.inc) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_RLRELAX_TEST -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/rlrelax-nc-parse: private RLKEY_NC = -DTOMO_RLKEY_NC_PARSE
build/rlrelax-nc-plan: private RLKEY_NC = -DTOMO_RLKEY_NC_PLAN
build/rlrelax-nc-drain: private RLKEY_NC = -DTOMO_RLKEY_NC_DRAIN
build/rlrelax-nc-%: tests/core_concurrency_unit.cc tests/rlorder_checks.inc $(wildcard tests/rl12*_checks.inc) build/rlrelax-nc-%-reorder.o $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(RLKEY_NC) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_RLRELAX_TEST -I. $< build/rlrelax-nc-$*-reorder.o $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/rlrelax-nc-%-reorder.o: src/core/reorder.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_RLKEY_NC_$(shell echo $* | tr a-z A-Z) --param inline-unit-growth=0 --param large-unit-insns=153669 -I. -c $< -o $@

# Strict schedules instrument every production copy consistently, including R7
# and the out-of-line local reader. Release uses the same fixture without sanitizers.
STRICTORDER_RELEASE_OBJ := $(MDBQSBR_SRC:%.cc=build/strictorder-release/%.o)
STRICTORDER_RELEASE_OBJ += $(LUA_HELPER_SRC:%.c=build/strictorder-release/%.o)
build/strictorder-release/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -O2 -c $< -o $@
build/strictorder-release/third_party/lua/helpers/%.o: third_party/lua/helpers/%.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -std=c++20,$(MDBQSBR_FLAGS)) -std=c11 -O2 -DENABLE_CJSON_GLOBAL -Ithird_party/lua -c $< -o $@
build/strictorder-release/src/cmd/l4prebuild.o: src/cmd/t_string.cc
build/strictorder-release/tests/core_concurrency_unit.o build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o: tests/strict_order_checks.inc tests/strict3gate_checks.inc tests/rlorder_checks.inc $(wildcard tests/rl12*_checks.inc)
build/strictorder-unit: build/strictorder-release/tests/core_concurrency_unit.o $(STRICTORDER_RELEASE_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -O2 $^ -o $@ $(LDLIBS) -lm

# rlxshard: the forced cross-shard read-local schedule; the row is included by the core fixture.
build/mdbqsbr-asan/tests/core_concurrency_unit.o build/mdbqsbr-tsan/tests/core_concurrency_unit.o build/signalacct-core-unit build/lanefull-db0-unit: tests/rlxshard_checks.inc
# Fast direct-call db0 variant; both database implementations retain their existing object flags.
build/lanefull-db0-unit: tests/core_concurrency_unit.cc tests/lanefull_checks.inc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# SV2: production control flow; replace only the disk writer in the serverless witness.
SHUTDOWN_WRAP := -Wl,--wrap=_ZN4tomo15SnapshotManager5startERNS_6ServerERNS_9ThreadCtxERNS_4RingEbRNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEPNS_10AofManagerEPKcSH_b -Wl,--wrap=clock_gettime
SHUTDOWN_UNIT_OBJ = $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ))
$(BUILD_ROOT)/tests/shutdown_unit.o: tests/shutdown_client_checks.inc

$(BUILD_ROOT)/shutdown-unit: $(BUILD_ROOT)/tests/shutdown_unit.o $(SHUTDOWN_UNIT_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm $(SHUTDOWN_WRAP)
# Shutdown/SAVE supervisor schedules; no listener or worker loop is started.
$(BUILD_ROOT)/shutsave-unit: $(BUILD_ROOT)/tests/shutsave_unit.o $(SHUTDOWN_UNIT_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=clock_gettime -Wl,--wrap=fdatasync
# NET1 bounds, linear scan, and actual deferred client reclamation; no server is started.
build/netcap-unit: build/tests/netcap_unit.o $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=free

# CT1-CT3 serverless handoff; the planner object is production code, no live loops.
LBPLANNER_WRAP := -Wl,--wrap=pthread_mutex_trylock -Wl,--wrap=pthread_mutex_lock
build/lbplanner-unit: tests/lbplanner_unit.cc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm $(LBPLANNER_WRAP)
build/lbplanner-unit-tsan: tests/lbplanner_unit.cc tests/core_concurrency_unit.cc $(MDBQSBR_TSAN_OBJ) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $< $(MDBQSBR_TSAN_OBJ) -o $@ $(LDLIBS) -lm $(LBPLANNER_WRAP)

LBPLANNER_CONTROLS := no-publish stale-flip stale-lb duplicate copy-on-io record-reuse
LBPLANNER_TIMING_CONTROLS := timing-lock timing-late-pause timing-budget
build/lbplanner-controls/%/source/src/core/io_loop.h: tools/lbplanner_controls.py $(SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 tools/lbplanner_controls.py $* $@
$(foreach arm,$(LBPLANNER_TIMING_CONTROLS),build/lbplanner-controls/$(arm)/unit): build/lbplanner-controls/%/unit: build/lbplanner-controls/%/source/src/core/io_loop.h tests/lbplanner_unit.cc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -Ibuild/lbplanner-controls/$*/source -I. tests/lbplanner_unit.cc $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm $(LBPLANNER_WRAP)
build/lbplanner-controls/%/lbplanner.cc: tools/lbplanner_controls.py src/core/lbplanner.cc tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@)
	python3 tools/lbplanner_controls.py $* $@
build/lbplanner-controls/%/lbplanner.o: build/lbplanner-controls/%/lbplanner.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -iquote src/core -I. -c $< -o $@
build/lbplanner-controls/%/unit: build/lbplanner-controls/%/lbplanner.o tests/lbplanner_unit.cc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. tests/lbplanner_unit.cc $< $(filter-out build/src/core/lbplanner.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm $(LBPLANNER_WRAP)
build/lbplanner-unit-pad: build/lbplanner-unit tools/lbplanner_pad.py tools/rlfence_artifacts.py tools/lbstall_artifacts.py tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@) build/lbplanner-unit-pad-proof
	python3 tools/lbplanner_pad.py $< $@ build/lbplanner-unit-pad-proof > build/lbplanner-unit-pad.log
build/tomokv-lbplanner-pad: build/tomokv tools/lbplanner_pad.py tools/rlfence_artifacts.py tools/lbstall_artifacts.py tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p $(dir $@) build/lbplanner-pad-proof
	python3 tools/lbplanner_pad.py $< $@ build/lbplanner-pad-proof > build/lbplanner-pad.log
build/lbosc3-unit-pad: build/lbplanner-unit tools/lbosc3_pad.py tools/source_tokens.py tools/source_anchors.json tests/source_tokens.py
	@mkdir -p build/lbosc3/unit-pad-proof
	python3 tools/lbosc3_pad.py $< $@ build/lbosc3/unit-pad-proof > build/lbosc3/unit-pad.log
build/lbplanner-units: build/lbplanner-unit build/lbplanner-unit-pad build/lbosc3-unit-pad $(foreach arm,$(LBPLANNER_CONTROLS) $(LBPLANNER_TIMING_CONTROLS),build/lbplanner-controls/$(arm)/unit)
	@mkdir -p $(dir $@)
	@touch $@
.SECONDARY: $(foreach arm,$(LBPLANNER_CONTROLS),build/lbplanner-controls/$(arm)/lbplanner.cc build/lbplanner-controls/$(arm)/lbplanner.o)

build/lbplanner-trace: tools/lbplanner_trace.cc Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $< -o $@

# D2 deterministic owner-turn controls, same fixture against either source arm.
$(BUILD_ROOT)/moverfix-unit: tests/moverfix_unit.cc src/cmd/xshard.cc $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/xshard.o,$(OBJ)) $(wildcard src/*/*.inc) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/moverfix-db0-unit: tests/moverfix_unit.cc src/cmd/xshard.cc $(filter-out $(BUILD_ROOT)/db0/src/main.o $(BUILD_ROOT)/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.inc) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out $(BUILD_ROOT)/db0/src/main.o $(BUILD_ROOT)/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# gaterows5: source-only witnesses; no production object gains a hook or control.
GATEROWS_SCAN_UNITS := build/reorderscan-unit build/reorderscan-db0-unit build/reorderscan-quadratic build/reorderscan-db0-quadratic build/reorderscan-eager build/reorderscan-db0-eager
$(GATEROWS_SCAN_UNITS): tests/reorderscan_unit.cc $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
build/reorderscan-db0-unit build/reorderscan-db0-quadratic build/reorderscan-db0-eager: override CXXFLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
build/reorderscan-quadratic build/reorderscan-db0-quadratic: override CXXFLAGS += -DTOMO_REORDERSCAN_OLD_DEMOTION
build/reorderscan-eager build/reorderscan-db0-eager: override CXXFLAGS += -DTOMO_REORDERSCAN_EAGER
$(filter-out build/reorderscan-unit,$(GATEROWS_SCAN_UNITS)):
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. $< -o $@
build/gaterows5/reorder.o: src/core/reorder.cc tests/reorderscan_witness.h $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -include tests/reorderscan_witness.h -I. -c $< -o $@
build/gaterows5/reorder-db0.o: src/core/reorder.cc tests/reorderscan_witness.h $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -include tests/reorderscan_witness.h -I. -c $< -o $@
build/reorderscan-paths: tests/reorderscan_paths.cc tests/reorder_engagement_unit.cc tests/reorderscan_witness.h build/gaterows5/reorder.o $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ)) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -include tests/reorderscan_witness.h -I. $< build/gaterows5/reorder.o $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/reorderscan-db0-paths: tests/reorderscan_paths.cc tests/reorder_engagement_unit.cc tests/reorderscan_witness.h build/gaterows5/reorder-db0.o $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -include tests/reorderscan_witness.h -I. $< build/gaterows5/reorder-db0.o $(filter-out build/db0/src/core/reorder.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/rlfence-portable-unit: tests/rlfence_unit.cc $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) -mno-bmi -mno-bmi2 -I. $< -o $@
build/slotless-unit build/slotless-drop-unit: tests/slotless_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring drop,$@),-DTOMO_SLOTLESS_DROP,) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/layout-placement: tests/layout_placement.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/gaterows5-units: $(GATEROWS_SCAN_UNITS) build/reorderscan-paths build/reorderscan-db0-paths build/rlfence-portable-unit build/slotless-unit build/slotless-drop-unit
	@touch $@
unit: $(GATEROWS_SCAN_UNITS) build/rlfence-portable-unit

ifneq ($(TOMO_STRICT_BUILD),1)
$(BUILD_ROOT)/db0/src/cmd/hexpread.o: override CXXFLAGS += --param large-unit-insns=10040

$(BUILD_ROOT)/db0/src/cmd/l4prebuild.o: override CXXFLAGS += --param large-unit-insns=10030

$(BUILD_ROOT)/db0/src/cmd/latency_tracking.o: override CXXFLAGS += --param large-unit-insns=10160

$(BUILD_ROOT)/db0/src/cmd/multi_admin.o: override CXXFLAGS += --param large-unit-insns=10032

$(BUILD_ROOT)/db0/src/cmd/multidb.o: override CXXFLAGS += --param large-unit-insns=10131

$(BUILD_ROOT)/db0/src/cmd/objectpread.o: override CXXFLAGS += --param large-unit-insns=10012

$(BUILD_ROOT)/db0/src/cmd/pfdebug.o: override CXXFLAGS += --param large-unit-insns=10012

$(BUILD_ROOT)/db0/src/cmd/scripting.o: override CXXFLAGS += --param large-unit-insns=10020

$(BUILD_ROOT)/db0/src/cmd/serialize.o: override CXXFLAGS += --param large-unit-insns=10032

$(BUILD_ROOT)/db0/src/cmd/t_hash.o: override CXXFLAGS += --param large-unit-insns=10032

$(BUILD_ROOT)/db0/src/cmd/t_hash_ttl.o: override CXXFLAGS += --param large-unit-insns=10040

$(BUILD_ROOT)/db0/src/cmd/t_list.o: override CXXFLAGS += --param large-unit-insns=10032

$(BUILD_ROOT)/db0/src/cmd/t_stream.o: override CXXFLAGS += --param large-unit-insns=10032

$(BUILD_ROOT)/db0/src/cmd/t_stream_groups.o: override CXXFLAGS += --param large-unit-insns=10012

$(BUILD_ROOT)/db0/src/cmd/t_string_notify.o: override CXXFLAGS += --param large-unit-insns=10032

$(BUILD_ROOT)/src/cmd/hexpread.o: override CXXFLAGS += --param large-unit-insns=10035

$(BUILD_ROOT)/src/cmd/l4prebuild.o: override CXXFLAGS += --param large-unit-insns=10025

$(BUILD_ROOT)/src/cmd/latency_tracking.o: override CXXFLAGS += --param large-unit-insns=10153

$(BUILD_ROOT)/src/cmd/multi_admin.o: override CXXFLAGS += --param large-unit-insns=10025

$(BUILD_ROOT)/src/cmd/multidb.o: override CXXFLAGS += --param large-unit-insns=10137

$(BUILD_ROOT)/src/cmd/objectpread.o: override CXXFLAGS += --param large-unit-insns=10012

$(BUILD_ROOT)/src/cmd/pfdebug.o: override CXXFLAGS += --param large-unit-insns=10012

$(BUILD_ROOT)/src/cmd/scripting.o: override CXXFLAGS += --param large-unit-insns=10013

$(BUILD_ROOT)/src/cmd/serialize.o: override CXXFLAGS += --param large-unit-insns=10025

$(BUILD_ROOT)/src/cmd/t_hash.o: override CXXFLAGS += --param large-unit-insns=10025

$(BUILD_ROOT)/src/cmd/t_stream.o: override CXXFLAGS += --param large-unit-insns=10025

$(BUILD_ROOT)/src/cmd/t_stream_groups.o: override CXXFLAGS += --param large-unit-insns=10012

$(BUILD_ROOT)/src/cmd/t_string_notify.o: override CXXFLAGS += --param large-unit-insns=10025
endif # additional default inline budgets

# Script fixed-cost semantics: production registry plus the production source cache.
SCRIPTCOST_LIB_OBJ = $(filter-out build/src/main.o build/src/cmd/commands.o,$(OBJ))
build/scriptcost-unit: tests/scriptcost_unit.cc tests/scriptcost_allow_oracle.inc $(SCRIPTCOST_LIB_OBJ) $(wildcard src/cmd/*.h) src/cmd/commands.cc Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(SCRIPTCOST_LIB_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptcost-db0-unit: tests/scriptcost_unit.cc tests/scriptcost_allow_oracle.inc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/cmd/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 $< $(filter-out build/db0/src/cmd/commands.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptcost-controls/stamp: tests/scriptcost_controls.py src/cmd/commands.cc src/cmd/script_source_cache.h
	python3 tests/scriptcost_controls.py
	@touch $@
build/scriptcost-allow-negative-unit: tests/scriptcost_unit.cc build/scriptcost-controls/stamp $(SCRIPTCOST_LIB_OBJ) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -Isrc/cmd -DSCRIPT_COST_COMMANDS_HEADER='"build/scriptcost-controls/commands.cc"' $< $(SCRIPTCOST_LIB_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptcost-cache-negative-unit: tests/scriptcost_unit.cc build/scriptcost-controls/stamp $(SCRIPTCOST_LIB_OBJ) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -Isrc/cmd -DSCRIPT_COST_CACHE_HEADER='"build/scriptcost-controls/cache.h"' $< $(SCRIPTCOST_LIB_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/scriptcost-store-negative-unit: tests/scriptcost_unit.cc build/scriptcost-controls/stamp $(SCRIPTCOST_LIB_OBJ) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -Isrc/cmd -DSCRIPT_COST_CACHE_HEADER='"build/scriptcost-controls/store.h"' $< $(SCRIPTCOST_LIB_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/execsetup-unit: tests/execsetup_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/execsetup-control-unit: tests/execsetup_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_EXECSETUP_NO_REUSE -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/execsetup-db0-unit: tests/execsetup_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
# valcost: bounded serverless allocation witness, both runtime images and removed-path control.
build/valcost-unit build/valcost-db0-unit build/valcost-pre-unit: tests/valcost_unit.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring pre,$@),-DTOMO_VALCOST_PRE) -I. tests/valcost_unit.cc $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) $(if $(findstring db0,$@),src/cmd/multidb.cc) -Wl,--gc-sections -Wl,--wrap=mallocx,--wrap=sdallocx,--wrap=malloc,--wrap=free,--wrap=memcpy -o $@ $(JELIBS)
# WORD-PUBLISH serverless storage fixtures, in both namespace images and sanitizers.
WORDPUB_STORE_SRC := $(STORE_REGRESSION_SRC)
WORDPUB_ASAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer
build/wordpub-store-unit build/wordpub-store-db0-unit build/wordpub-store-asan-unit build/wordpub-store-tsan-unit: $(WORDPUB_STORE_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(if $(findstring tsan,$@),-O1 -fsanitize=thread -fno-omit-frame-pointer -no-pie) $(if $(findstring asan,$@),$(WORDPUB_ASAN_FLAGS)) \
	  -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. \
	  $(WORDPUB_STORE_SRC) $(if $(findstring db0,$@),src/cmd/multidb.cc) -Wl,--gc-sections -o $@
# Serverless native-ring failure/boot-reservation boundary simulation.
URINGFALLBACK_WRAP := -Wl,--wrap=io_uring_queue_init_params -Wl,--wrap=io_uring_queue_exit -Wl,--wrap=io_uring_enable_rings
build/uringfallback-unit build/uringfallback-db0-unit build/uringfallback-negative-unit build/uringfallback-cleanup-control-unit: tests/uringfallback_unit.cc src/net/uring_boot.cc src/net/uring.h src/net/uring_boot.h Makefile
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring negative,$@),-DTOMO_URING_NEGATIVE_CONTROL) $(if $(findstring cleanup-control,$@),-DTOMO_URING_KEEP_RESERVATIONS_CONTROL) -I. $< src/net/uring_boot.cc $(URINGFALLBACK_WRAP) -o $@ $(LDLIBS)
# Light-load scheduling policy and production lane/wake protocol, without workers.
build/lightload-unit build/lightload-db0-unit build/lightload-pre-unit build/lightload-pre-db0-unit: tests/lightload_unit.cc src/net/uring_boot.cc $(wildcard src/*/*.h) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring pre,$@),-DTOMO_IDLE_SPIN_PRE) $< src/net/uring_boot.cc -o $@ $(JELIBS) $(LDLIBS)
# Split executor key/table prefetch, both runtime images and a removed-fix control.
build/ex-chain-unit build/ex-chain-db0-unit build/ex-chain-drop-unit: tests/ex_chain_prefetch_unit.cc tests/owner_prefetch_unit.cc $(CORE_TEST_OBJ) $(DB0_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring drop,$@),-DTOMO_EX_CHAIN_DROP) -I. $< $(if $(findstring db0,$@),$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
unit: build/ex-chain-unit build/ex-chain-db0-unit
# Local script cut isolation, both images and a history-expansion falsifier.
SCRIPTUNIT_OBJ = $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
SCRIPTUNIT_DB0_OBJ = $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ))
build/scriptunit-unit: tests/scriptunit_unit.cc $(TXNORDER_UNIT_DEPS) $(SCRIPTUNIT_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(SCRIPTUNIT_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptunit-db0-unit: tests/scriptunit_unit.cc $(TXNORDER_UNIT_DEPS) $(SCRIPTUNIT_DB0_OBJ) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(SCRIPTUNIT_DB0_OBJ) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptunit-control/stamp: tests/scriptunit_control.py $(wildcard src/*/*.cc) $(wildcard src/*/*.h) $(wildcard src/*/*.inc)
	python3 $<
build/scriptunit-negative-unit: tests/scriptunit_unit.cc build/scriptunit-control/stamp $(TXNORDER_UNIT_DEPS) $(SCRIPTUNIT_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/scriptunit-control -I. $< $(SCRIPTUNIT_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptunit-negative-db0-unit: tests/scriptunit_unit.cc build/scriptunit-control/stamp $(TXNORDER_UNIT_DEPS) $(SCRIPTUNIT_DB0_OBJ) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -Ibuild/scriptunit-control -I. $< $(SCRIPTUNIT_DB0_OBJ) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
# Serverless claim-first scripts, including a dispatch-selection negative control.
build/claimfirst-unit: tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/claimfirst-negative-unit: tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_CLAIMFIRST_NEGATIVE_CONTROL -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/claimfirst-db0-unit: tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Same production assertions with shared EVAL/EVALSHA hint identity deliberately removed.
build/claimfirst-identity-negative-unit: tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_CLAIMFIRST_IDENTITY_NEGATIVE_CONTROL -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Remove guaranteed-readonly dispatch exclusion; production phase assertion must fail.
build/claimfirst-ro-negative-unit: tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_CLAIMFIRST_RO_NEGATIVE_CONTROL -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
# Serverless front-end Lua placement and dispatch negative control.
build/frontlua-unit: tests/frontlua_unit.cc tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/frontlua-negative-unit: tests/frontlua_unit.cc tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_FRONTLUA_NEGATIVE_CONTROL -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/frontlua-db0-unit: tests/frontlua_unit.cc tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# s1b: serverless terminal TLS admission/owner ordering, both database images.
build/s1b-tls-eof-unit build/s1b-tls-eof-db0-unit build/s1b-tls-eof-old-unit: tests/s1b_tls_eof_unit.cc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) $(DB0_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring old,$@),-DS1B_OLD_CLOSE) $< $(if $(findstring db0,$@),$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
# s1a directed source-reversion controls (no production switches).
build/s1a-controls/%/source.stamp: tests/s1a_controls.py tests/tornread_unit.cc $(wildcard src/*/*.h) $(wildcard src/*/*.cc) $(wildcard src/*/*.inc)
	python3 tests/s1a_controls.py $* build/s1a-controls/$*
	@touch $@
build/s1a-controls/%/unit: build/s1a-controls/%/source.stamp $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/s1a-controls/$* -I. build/s1a-controls/$*/tests/tornread_unit.cc $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: s1a-unit
s1a-unit: build/tornread-unit build/tornhold-db0-unit build/s1a-controls/xread/unit
	./build/tornread-unit
	./build/tornhold-db0-unit
	python3 tests/s1a_negative.py
	python3 tests/r7shadow_sync.py
unit: s1a-unit

# s2c: finite direct-command versus Lua owner/workbench comparisons.
build/s2c-unit: tests/s2c_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/s2c-db0-unit: tests/s2c_unit.cc $(TXNORDER_UNIT_DEPS) $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 $< $(filter-out build/db0/src/cmd/xshard.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/s2c-controls/stamp: tests/s2c_controls.py src/cmd/commands.cc src/cmd/scripting.cc
	python3 tests/s2c_controls.py
build/s2c-allow-negative-unit: tests/s2c_unit.cc $(TXNORDER_UNIT_DEPS) build/s2c-controls/stamp $(filter-out build/src/main.o build/src/cmd/xshard.o build/src/cmd/commands.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -Isrc/cmd $< build/s2c-controls/commands.cc $(filter-out build/src/main.o build/src/cmd/xshard.o build/src/cmd/commands.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/s2c-controls/scripting.o: build/s2c-controls/stamp $(wildcard src/*/*.h)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -Isrc/cmd --param large-unit-insns=10013 -c build/s2c-controls/scripting.cc -o $@
build/s2c-mechanism-negative-unit: tests/s2c_unit.cc $(TXNORDER_UNIT_DEPS) build/s2c-controls/scripting.o $(filter-out build/src/main.o build/src/cmd/xshard.o build/src/cmd/scripting.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< build/s2c-controls/scripting.o $(filter-out build/src/main.o build/src/cmd/xshard.o build/src/cmd/scripting.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/s2a-config-unit: tests/s2a_config_unit.cc tests/redis-7.4.10.conf src/core/redis_config_compat.inc $(wildcard src/*/*.h) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. $< -o $@
unit: build/s2a-config-unit

build/s2a-controls/%/unit: tests/s2a_config_unit.cc tests/s2a_controls.py src/core/redis_config_compat.inc $(wildcard src/*/*.h) Makefile
	python3 tests/s2a_controls.py $*
	$(CXX) $(CXXFLAGS) -Ibuild/s2a-controls/$* -I. $< -o $@

# Interruptible fused BITCOUNT, real owner inboxes with no server runtime.
build/longyield-unit: tests/long_yield_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/longyield-db0-unit: tests/long_yield_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/longyield-negative-unit: tests/long_yield_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_LONG_YIELD_NO_PROGRESS -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
unit: longyield-units
.PHONY: longyield-units
longyield-units: build/longyield-unit build/longyield-db0-unit
	./build/longyield-unit
	./build/longyield-db0-unit
# Demand-zero mesh residency (no server, ring or benchmark).
build/meshlazy-unit build/meshlazy-db0-unit: tests/meshlazy_unit.cc $(wildcard src/*/*.h) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. $< -o $@ $(JELIBS) $(LDLIBS)
unit: build/meshlazy-unit build/meshlazy-db0-unit

build/meshlazy-controls/%/source/stamp: tests/meshlazy_controls.py src/base/lazy_mapping.h src/exec/exqueue.h src/exec/masked_queue.h
	python3 tests/meshlazy_controls.py $(dir $@) $*
build/meshlazy-controls/%/unit: build/meshlazy-controls/%/source/stamp tests/meshlazy_unit.cc Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/meshlazy-controls/$*/source -I. tests/meshlazy_unit.cc -o $@ $(JELIBS) $(LDLIBS)

.PRECIOUS: build/meshlazy-controls/%/source/stamp

build/meshlazy-inventory: tests/meshlazy_inventory.cc $(wildcard src/*/*.h) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS) $(LDLIBS)
build/meshlazy-controls/%/db0-unit: build/meshlazy-controls/%/source/stamp tests/meshlazy_unit.cc Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -Ibuild/meshlazy-controls/$*/source -I. tests/meshlazy_unit.cc -o $@ $(JELIBS) $(LDLIBS)
.PHONY: tornoff tornoff-units
tornoff:
	$(MAKE) BUILD_ROOT=build/tornoff TORNREG_OFF=1 all
tornoff-units: tornoff
	$(MAKE) BUILD_ROOT=build/tornoff TORNREG_OFF=1 build/tornoff/control-unit build/tornoff/control-db0-unit build/tornoff/witness-unit
$(BUILD_ROOT)/control-unit: tests/tornoff_unit.cc tests/tornread_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/control-db0-unit: tests/tornoff_unit.cc tests/tornread_unit.cc $(filter-out $(BUILD_ROOT)/db0/src/main.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out $(BUILD_ROOT)/db0/src/main.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/witness-unit: tests/tornread_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Split continuation negative control: remove resumption, retain admission/counters.
build/longyield-split-negative-unit: tests/long_yield_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_LONG_YIELD_NO_PROGRESS -DTOMO_LONG_YIELD_SPLIT_NEGATIVE -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# SCAN-specific negative control retains admission but removes continuation progress.
build/longyield-scan-negative-unit: tests/long_yield_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SCAN_YIELD_NO_PROGRESS -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/longyield-scan-split-negative-unit: tests/long_yield_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SCAN_YIELD_NO_PROGRESS -DTOMO_LONG_YIELD_SPLIT_NEGATIVE -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Owner continuation share; synthetic clocks, no kernel runtime.
build/longyield-budget-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -I. $< -o $@
build/longyield-budget-db0-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@
build/longyield-budget-negative-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_LONG_YIELD_OLD_POLICY -I. $< -o $@
unit: longyield-budget-units
.PHONY: longyield-budget-units
longyield-budget-units: build/longyield-budget-unit build/longyield-budget-db0-unit
	./build/longyield-budget-unit
	./build/longyield-budget-db0-unit
build/longyield-budget-db0-negative-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_LONG_YIELD_OLD_POLICY -I. $< -o $@

# Revision 6 negative control retains stale idle/freeze service timestamps.
build/longyield-stale-negative-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_LONG_YIELD_STALE_CONTROL -I. $< -o $@
build/longyield-stale-db0-negative-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_LONG_YIELD_STALE_CONTROL -I. $< -o $@

# Revision 7 adaptive floor negative controls: ignore memory-only short readiness.
build/longyield-ready-negative-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_LONG_YIELD_READY_CONTROL -I. $< -o $@
build/longyield-ready-db0-negative-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_LONG_YIELD_READY_CONTROL -I. $< -o $@

# Revision 8 negative control: force ordinary commands through yielding dispatch.
build/longyield-arming-negative-unit: tests/long_yield_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_LONG_YIELD_ARM_ALL_CONTROL -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
# Script claim arena and participant-slot source reversion controls.
build/scriptwave-slots/stamp build/scriptwave-arena/stamp: tests/scriptwave_control.py $(wildcard src/*/*.h) $(wildcard src/*/*.inc) $(wildcard src/*/*.cc)
	python3 $< $(if $(findstring slots,$@),slots,arena)
build/scriptwave-slots-negative-unit build/scriptwave-arena-negative-unit: tests/frontlua_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -Ibuild/scriptwave-$(if $(findstring slots,$@),slots,arena) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptwave-slots-negative-unit: build/scriptwave-slots/stamp
build/scriptwave-arena-negative-unit: build/scriptwave-arena/stamp
build/scriptwave-asan-unit: tests/frontlua_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 -fsanitize=address -fno-omit-frame-pointer $(JEFLAGS) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/scriptwave-arena-negative-asan-unit: tests/frontlua_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) build/scriptwave-arena/stamp
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 -fsanitize=address -fno-omit-frame-pointer $(JEFLAGS) -Ibuild/scriptwave-arena -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
# Owner memory-chain weave, both images and a removed-sweep negative control.
build/ex-weave-unit build/ex-weave-db0-unit build/ex-weave-drop-unit build/ex-weave-wrong-unit build/ex-weave-info-bloat-unit: tests/ex_weave_unit.cc tests/owner_prefetch_unit.cc $(CORE_TEST_OBJ) $(DB0_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring drop,$@),-DTOMO_EX_WEAVE_DROP) $(if $(findstring wrong,$@),-DTOMO_EX_WEAVE_WRONG_SHARD) $(if $(findstring info-bloat,$@),-DTOMO_EX_WEAVE_INFO_BLOAT) -I. $< $(if $(findstring db0,$@),$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
unit: build/ex-weave-unit build/ex-weave-db0-unit
# execwave: bounded serverless participant layout and notification witness.
build/execwave-unit build/execwave-control-unit build/execwave-set-control-unit build/execwave-layout-control-unit: tests/execwave_unit.cc tests/execsetup_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) $(if $(filter build/execwave-control-unit,$@),-DTOMO_EXECWAVE_DROP_BARRIER) $(if $(findstring set-control,$@),-DTOMO_EXECWAVE_BLIND_GET) $(if $(findstring layout-control,$@),-DTOMO_EXECWAVE_UNPADDED) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

build/execwave-db0-unit: tests/execwave_unit.cc tests/execsetup_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
# AT5.3/AT5.4: deterministic owner phases, both database images and failing controls.
ATOMHOT_DEPS := tests/atomhot_unit.cc tests/atomic_survivors_unit.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
build/atomhot-unit build/atomhot-always-unit build/atomhot-missing-unit build/atomhot-early-unit: $(ATOMHOT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring always,$@),-DTOMO_ATOMHOT_ALWAYS_WALK) $(if $(findstring missing,$@),-DTOMO_ATOMHOT_MISSING_INSTALL) $(if $(findstring early,$@),-DTOMO_ATOMHOT_EARLY_DESTROY) -I. tests/atomhot_unit.cc $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/atomhot-db0-unit: $(ATOMHOT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. tests/atomhot_unit.cc $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Synthetic costs exercise owner feedback without a server or hardware clock.
build/ex-weave-gate-unit build/ex-weave-gate-db0-unit build/ex-weave-gate-no-probes-unit: tests/ex_weave_gate_unit.cc src/core/ex_weave_gate.h Makefile
	$(CXX) $(CXXFLAGS) $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring no-probes,$@),-DTOMO_EX_WEAVE_NO_PROBES) -I. $< -o $@
unit: build/ex-weave-gate-unit build/ex-weave-gate-db0-unit

build/ex-weave-cost-unit: tests/ex_weave_cost_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# rlalloc: owner-private post-grace header/value reuse, both images and removed-take controls.
RLALLOC_TARGETS := build/rlalloc-unit build/rlalloc-db0-unit build/rlalloc-negative-unit build/rlalloc-negative-db0-unit build/rlalloc-asan-unit build/rlalloc-db0-asan-unit
$(RLALLOC_TARGETS): tests/rlalloc_unit.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(if $(findstring asan,$@),-O1 $(WORDPUB_ASAN_FLAGS),$(JEFLAGS)) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring negative,$@),-DTOMO_RLALLOC_NO_TAKE) -I. tests/rlalloc_unit.cc $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) $(if $(findstring db0,$@),src/cmd/multidb.cc) -Wl,--gc-sections -o $@ $(if $(findstring asan,$@),,$(JELIBS))
unit: build/rlalloc-unit build/rlalloc-db0-unit

# Optional one-command Callgrind witness; not part of unit and needs Valgrind headers.
build/rlalloc-instruction-unit: tests/rlalloc_instruction_unit.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -I. $< $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) -Wl,--gc-sections -o $@ $(JELIBS)
# Unit transaction/script batch sweeps, with a removed-enumeration control.
UNITWEAVE_DEPS := tests/unitweave_unit.cc tests/owner_prefetch_unit.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
build/unitweave-unit build/unitweave-drop-unit build/unitweave-asan-unit build/unitrule-gate-unit build/unitrule-train-unit: $(UNITWEAVE_DEPS) $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(if $(findstring asan,$@),-fsanitize=address -fno-omit-frame-pointer) $(if $(findstring drop,$@),-DTOMO_UNITWEAVE_DROP) $(if $(findstring unitrule-gate,$@),-DTOMO_UNITRULE_FOLLOW_GATE) $(if $(findstring unitrule-train,$@),-DTOMO_UNITRULE_TRAIN) $(JEFLAGS) -I. tests/unitweave_unit.cc $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/unitweave-db0-unit: $(UNITWEAVE_DEPS) $(filter-out build/db0/src/cmd/xshard.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ)
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. tests/unitweave_unit.cc $(filter-out build/db0/src/cmd/xshard.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
unit: build/unitweave-unit build/unitweave-db0-unit
build/scanspread-unit: tests/scanspread_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scanspread-db0-unit: tests/scanspread_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scanspread-zero-unit build/scanspread-early-unit: tests/scanspread_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring zero,$@),-DSCANSPREAD_ZERO,-DSCANSPREAD_EARLY) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
unit: scanspread-units
.PHONY: scanspread-units
scanspread-units: build/scanspread-unit build/scanspread-db0-unit build/scanspread-split-unit build/scanspread-split-db0-unit
	./build/scanspread-unit
	./build/scanspread-db0-unit
	./build/scanspread-split-unit
	./build/scanspread-split-db0-unit

# Integration negative control: drop the spread metadata after each slice.
build/yieldint-old-unit: tests/scanspread_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DYIELDINT_OLD_CURSOR -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/scanspread-split-unit: tests/scanspread_split_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scanspread-split-db0-unit: tests/scanspread_split_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scanspread-split-negative-unit: tests/scanspread_split_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SCANSPREAD_DRAIN_NEGATIVE -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Idle close-fence progress; no sockets, listeners or kernel rings.
build/closefence-unit build/closefence-negative-unit: tests/closefence_unit.cc tests/closefence_checks.inc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST $(if $(findstring negative,$@),-DTOMO_CLOSEFENCE_NEGATIVE) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/closefence-db0-unit build/closefence-db0-negative-unit: tests/closefence_unit.cc tests/closefence_checks.inc tests/core_concurrency_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 $(if $(findstring negative,$@),-DTOMO_CLOSEFENCE_NEGATIVE) -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: closefence-units
closefence-units: build/closefence-unit build/closefence-db0-unit
	./build/closefence-unit
	./build/closefence-db0-unit
unit: closefence-units
build/splitdrain-unit build/splitdrain-negative-unit: tests/splitdrain_unit.cc tests/scanspread_split_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST $(if $(findstring negative,$@),-DTOMO_SPLITDRAIN_NEGATIVE) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/splitdrain-db0-unit: tests/splitdrain_unit.cc tests/scanspread_split_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
unit: splitdrain-units
.PHONY: splitdrain-units
splitdrain-units: build/splitdrain-unit build/splitdrain-db0-unit
	./build/splitdrain-unit
	./build/splitdrain-db0-unit
# Revision 3 negative control: inject spread starts into a split fixture.
build/scanspread-split-start-negative-unit: tests/scanspread_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DSCANSPREAD_SPLIT_NEGATIVE -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Serverless classification of real EXEC owner turns; production owner body is embedded.
build/execpoll-unit build/execpoll-negative-unit: tests/execpoll_unit.cc tests/core_concurrency_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) $(if $(findstring negative,$@),-DTOMO_EXECPOLL_DROP_OBSERVATION -DTOMO_EXECWAIT_NO_GUARD) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/execpoll-db0-unit build/execpoll-negative-db0-unit build/execwait-noguard-db0-unit build/execwait-nosignal-db0-unit build/execwait-backstop-db0-unit: tests/execpoll_unit.cc tests/core_concurrency_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 $(if $(findstring noguard,$@),-DTOMO_EXECWAIT_NO_GUARD) $(if $(findstring execpoll-negative,$@),-DTOMO_EXECPOLL_DROP_OBSERVATION -DTOMO_EXECWAIT_NO_GUARD) $(if $(findstring nosignal,$@),-DTOMO_EXECWAIT_DROP_RELEASE) $(if $(findstring backstop,$@),-DTOMO_EXECWAIT_BACKSTOP) -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: execpoll-units
execpoll-units: build/execwait-noguard-unit build/execwait-noguard-db0-unit build/execpoll-negative-unit build/execpoll-negative-db0-unit build/execpoll-unit build/execpoll-db0-unit build/execwait-nosignal-unit build/execwait-backstop-unit build/execwait-nosignal-db0-unit build/execwait-backstop-db0-unit
	python3 tests/execpoll_units.py
unit: execpoll-units

# Bounded liveness and release-source negative controls; intentionally fail.
build/execwait-noguard-unit build/execwait-nosignal-unit build/execwait-backstop-unit: tests/execpoll_unit.cc tests/core_concurrency_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) $(if $(findstring noguard,$@),-DTOMO_EXECWAIT_NO_GUARD) $(if $(findstring nosignal,$@),-DTOMO_EXECWAIT_DROP_RELEASE) $(if $(findstring backstop,$@),-DTOMO_EXECWAIT_BACKSTOP) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Rule C negative control removes its guaranteed service under short load.
build/longyield-rule-negative-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_LONG_YIELD_C_NO_GUARANTEE -I. $< -o $@
build/longyield-rule-db0-negative-unit: tests/long_yield_budget_unit.cc src/core/long_yield_budget.h Makefile
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_LONG_YIELD_C_NO_GUARANTEE -I. $< -o $@

# RLMIX: unrelated-write completion and local/owner scheduling pressure.
build/rlmix-unit build/rlmix-negative-unit: tests/rlmix_unit.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring negative,$@),-DTOMO_RLMIX_PREFIX_CONTROL) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/rlmix-db0-unit: tests/rlmix_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
unit: rlmix-units
.PHONY: rlmix-units
rlmix-units: build/rlmix-unit build/rlmix-db0-unit
	./build/rlmix-unit
	./build/rlmix-db0-unit

# Removing the built-in parser watermark must restore the full-lane witness.
build/rlmix-drain-negative-unit build/rlmix-drain-db0-negative-unit: tests/rlmix_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_RLMIX_NO_WATERMARK_CONTROL $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. $< $(if $(findstring db0,$@),$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# The boot refusals are checked in both images.
unit: reordersplit-units
.PHONY: reordersplit-units
reordersplit-units: build/config-parser-test-db0
	./build/config-parser-test-db0

# Learning stays serverless; append a prerequisite without replacing unit's recipe.
.PHONY: reorderlearn-units
unit: reorderlearn-units
REORDERLEARN_UNITS := build/reorderlearn-unit build/reorderlearn-db0-unit build/reorderlearn-no-fold build/reorderlearn-db0-no-fold
$(REORDERLEARN_UNITS): tests/reorderlearn_unit.cc $(wildcard src/*/*.h) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
build/reorderlearn-db0-unit build/reorderlearn-db0-no-fold: override CXXFLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
build/reorderlearn-no-fold build/reorderlearn-db0-no-fold: override CXXFLAGS += -DTOMO_REORDER_LEARN_NO_FOLD
reorderlearn-units: $(REORDERLEARN_UNITS)
	./build/reorderlearn-unit
	./build/reorderlearn-db0-unit
	python3 tests/reorderlearn_control.py build/reorderlearn-no-fold build/reorderlearn-db0-no-fold

.PHONY: reorder-held-units
unit: reorder-held-units
build/reorder-held-unit: tests/reorder_held_unit.cc tests/reorder_wb_checks.inc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/reorder-held-db0-unit: tests/reorder_held_unit.cc tests/reorder_wb_checks.inc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/core/reorder.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
reorder-held-units: build/reorder-held-unit build/reorder-held-db0-unit
	./build/reorder-held-unit
	./build/reorder-held-db0-unit
	python3 tests/reorder_held_control.py build/reorder-held-unit build/reorder-held-db0-unit

# Permanent byte rule: serverless oracle, completion scripts and two deletion controls.
WB_BYTES_DEPS := tests/wb_bytes_unit.cc tests/wb_bytes_baseline.h $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
build/wb-bytes-unit: $(WB_BYTES_DEPS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS)
build/wb-bytes-db0-unit: $(WB_BYTES_DEPS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@ $(JELIBS)
build/wb-bytes-negative-unit: $(WB_BYTES_DEPS) build/wb-bytes-no-cap.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_WB_NO_CAP -I. $< -o $@ $(JELIBS)
build/wb-bytes-db0-negative-unit: $(WB_BYTES_DEPS) build/wb-bytes-no-cap.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_WB_NO_CAP -I. $< -o $@ $(JELIBS)
.PHONY: wb-bytes-units
unit: wb-bytes-units
wb-bytes-units: build/wb-bytes-unit build/wb-bytes-db0-unit build/wb-bytes-negative-unit build/wb-bytes-db0-negative-unit
	./build/wb-bytes-unit
	./build/wb-bytes-db0-unit
	@./build/wb-bytes-large-negative-unit > build/wb-bytes-large-negative.log 2>&1; status=$$?; test $$status -eq 1 && grep -q '^FAIL wbbytes: large first reply releases' build/wb-bytes-large-negative.log && echo 'PASS: large escape deletion rejected'
	@./build/wb-bytes-db0-large-negative-unit > build/wb-bytes-db0-large-negative.log 2>&1; status=$$?; test $$status -eq 1 && grep -q '^FAIL wbbytes: large first reply releases' build/wb-bytes-db0-large-negative.log && echo 'PASS: db0 large escape deletion rejected'
	@./build/wb-bytes-negative-unit > build/wb-bytes-negative.log 2>&1; status=$$?; test $$status -eq 1 && grep -q '^FAIL wbbytes: scripted serve count' build/wb-bytes-negative.log && echo 'PASS: unit-cap deletion rejected'
	@./build/wb-bytes-db0-negative-unit > build/wb-bytes-db0-negative.log 2>&1; status=$$?; test $$status -eq 1 && grep -q '^FAIL wbbytes: scripted serve count' build/wb-bytes-db0-negative.log && echo 'PASS: db0 unit-cap deletion rejected'
build/wb-bytes-io-unit: build/tests/wb_bytes_io_unit.o $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
build/wb-bytes-db0-io-unit: build/db0/tests/wb_bytes_io_unit.o $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: wb-bytes-io-units
unit: wb-bytes-io-units
wb-bytes-io-units: build/wb-bytes-io-unit build/wb-bytes-db0-io-unit
	./build/wb-bytes-io-unit
	./build/wb-bytes-db0-io-unit

# Private mutant headers keep production free of negative-control conditionals.
build/wb-bytes-no-cap.h: src/core/wb_rule.h Makefile
	@mkdir -p build
	sed -e 's@"../net/conn.h"@"src/net/conn.h"@' -e 's@"wblat.h"@"src/core/wblat.h"@' -e 's/std::min(raw, kWbReplyUnit)/raw/' $< > $@
build/wb-bytes-no-large.h: src/core/wb_rule.h Makefile
	@mkdir -p build
	sed -e 's@"../net/conn.h"@"src/net/conn.h"@' -e 's@"wblat.h"@"src/core/wblat.h"@' -e 's/if (bytes >= kWbLargeBytes)/if (false)/' $< > $@
build/wb-bytes-large-negative-unit: $(WB_BYTES_DEPS) build/wb-bytes-no-large.h
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_WB_NO_LARGE -I. $< -o $@ $(JELIBS)
build/wb-bytes-db0-large-negative-unit: $(WB_BYTES_DEPS) build/wb-bytes-no-large.h
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_WB_NO_LARGE -I. $< -o $@ $(JELIBS)
wb-bytes-units: build/wb-bytes-large-negative-unit build/wb-bytes-db0-large-negative-unit

# Held storage and immutable-rank fixtures also cover the single-database image.
.PHONY: held-rank-image-units
unit: held-rank-image-units
held-rank-image-units: build/reorder-db0-unit build/r7shadow-unit build/r7shadow-db0-unit
	./build/reorder-db0-unit
	./build/r7shadow-db0-unit
	python3 tests/held_rank_control.py build/r7shadow-unit build/r7shadow-db0-unit
build/reorder-db0-unit: tests/reorder_unit.cc $(wildcard src/*/*.h) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@
build/r7shadow-db0-unit: tests/r7shadow_unit.cc $(wildcard src/*/*.h) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@

# gatefix: fail-closed owner-loop inventory and sampling-edge controls; no server.
.PHONY: gatefix-units
gatefix-units:
	python3 -B tests/perfex_clock_unit.py
unit: gatefix-units

# Gatefix r2: opaque task carriers, both namespace images.
build/gatefix-payload-unit build/gatefix-payload-db0-unit: tests/gatefix_payload_unit.cc tests/owner_prefetch_unit.cc $(UNITWEAVE_DEPS) $(CORE_TEST_OBJ) $(DB0_TEST_OBJ)
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. tests/gatefix_payload_unit.cc $(if $(findstring db0,$@),$(filter-out build/db0/src/cmd/xshard.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ),$(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ))) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: gatefix-payload-units
gatefix-payload-units: build/gatefix-payload-unit build/gatefix-payload-db0-unit
	./build/gatefix-payload-unit
	./build/gatefix-payload-db0-unit
unit: gatefix-payload-units
.PHONY: sendearly-units
unit: sendearly-units
sendearly-units: build/sendearly-unit build/sendearly-db0-unit build/sendearly-negative-unit build/sendearly-db0-negative-unit build/sendearly-rev1-unit build/sendearly-db0-rev1-unit
	./build/sendearly-unit
	./build/sendearly-db0-unit
	python3 tests/sendearly_negative_check.py
build/sendearly-unit: tests/sendearly_unit.cc src/cmd/long_yield.h src/core/long_yield_budget.h Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -I. $< -o $@
build/sendearly-db0-unit: tests/sendearly_unit.cc src/cmd/long_yield.h src/core/long_yield_budget.h Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@
build/sendearly-negative-unit: tests/sendearly_unit.cc src/cmd/long_yield.h src/core/long_yield_budget.h Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -DTOMO_SEND_EARLY_REMOVED -I. $< -o $@
build/sendearly-db0-negative-unit: tests/sendearly_unit.cc src/cmd/long_yield.h src/core/long_yield_budget.h Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_SEND_EARLY_REMOVED -I. $< -o $@

build/sendearly-rev1-unit: tests/sendearly_unit.cc src/cmd/long_yield.h src/core/long_yield_budget.h Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -DTOMO_SEND_EARLY_REV1 -I. $< -o $@
build/sendearly-db0-rev1-unit: tests/sendearly_unit.cc src/cmd/long_yield.h src/core/long_yield_budget.h Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -DTOMO_SEND_EARLY_REV1 -I. $< -o $@

.PHONY: held-sendearly-check
unit: held-sendearly-check
held-sendearly-check:
	python3 -B tests/held_sendearly_check.py

# Deep policy compile-time deletion controls, in both namespace images.
DEEP_POLICY_VARIANTS := normal ignore-time reset-dip no-decay
DEEP_POLICY_UNITS := $(foreach image,unit db0-unit,$(foreach variant,$(DEEP_POLICY_VARIANTS),build/reorder-deep-$(variant)-$(image)))
build/reorder-deep-ignore-time-%: override CXXFLAGS += -DTOMO_HELD_IGNORE_TIME
build/reorder-deep-reset-dip-%: override CXXFLAGS += -DTOMO_HELD_RESET_DIP
build/reorder-deep-no-decay-%: override CXXFLAGS += -DTOMO_HELD_NO_DECAY
build/reorder-deep-%-db0-unit: tests/reorder_deep_policy_unit.cc $(wildcard src/*/*.h)
	$(CXX) $(CXXFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< -o $@
build/reorder-deep-%-unit: tests/reorder_deep_policy_unit.cc $(wildcard src/*/*.h)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
.PHONY: reorder-deep-units
reorder-held-units: reorder-deep-units
reorder-deep-units: $(DEEP_POLICY_UNITS)
	./build/reorder-deep-normal-unit
	./build/reorder-deep-normal-db0-unit
	python3 tests/reorder_deep_control.py

# Compile-time barrier deletion controls in both database images.
.PHONY: reorder-barrier-controls
reorder-held-units: reorder-barrier-controls
reorder-barrier-controls: build/reorder-held-no-connection build/reorder-held-no-all build/reorder-held-db0-no-connection build/reorder-held-db0-no-all
	python3 tests/reorder_barrier_control.py $^
build/reorder-held-no-connection build/reorder-held-no-all: tests/reorder_held_unit.cc tests/reorder_wb_checks.inc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring no-connection,$@),-DTOMO_HELD_REMOVE_CONNECTION_BARRIER,-DTOMO_HELD_REMOVE_ALL_BARRIER) -I. $< $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/reorder-held-db0-no-connection build/reorder-held-db0-no-all: tests/reorder_held_unit.cc tests/reorder_wb_checks.inc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 $(if $(findstring no-connection,$@),-DTOMO_HELD_REMOVE_CONNECTION_BARRIER,-DTOMO_HELD_REMOVE_ALL_BARRIER) -I. $< $(filter-out build/db0/src/core/reorder.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# EMBED-FIT: actual owner construction and independent class-size oracle, both images.
EMBEDFIT_UNITS := build/embedfit-unit build/embedfit-db0-unit
EMBEDFIT_CONTROLS := build/embedfit-prebuild-unit build/embedfit-prebuild-db0-unit build/embedfit-maxmemory-unit build/embedfit-maxmemory-db0-unit build/embedfit-cap-unit build/embedfit-cap-db0-unit build/embedfit-convert-unit build/embedfit-convert-db0-unit
$(EMBEDFIT_UNITS) $(EMBEDFIT_CONTROLS): tests/embedfit_unit.cc src/cmd/l4prebuild.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -DTOMO_EMBEDFIT_POLICY_ONLY $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring prebuild,$@),-DTOMO_L4_PREBUILD_THRESHOLD=1024) $(if $(findstring maxmemory,$@),-DTOMO_EMBEDFIT_NEG_MAXMEMORY) $(if $(findstring cap,$@),-DTOMO_EMBEDFIT_NEG_CAP) $(if $(findstring convert,$@),-DTOMO_EMBEDFIT_NEG_CONVERT) -I. tests/embedfit_unit.cc src/cmd/l4prebuild.cc $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) $(if $(findstring db0,$@),src/cmd/multidb.cc) -Wl,--gc-sections -o $@ $(JELIBS)
.PHONY: embedfit-units
unit: embedfit-units
embedfit-units: $(EMBEDFIT_UNITS) $(EMBEDFIT_CONTROLS)
	./build/embedfit-unit
	./build/embedfit-db0-unit
	@for control in $(EMBEDFIT_CONTROLS); do "./$$control" >build/embedfit-control.log 2>&1; status=$$?; if test $$status -ne 1; then cat build/embedfit-control.log; echo "FAIL: $$control expected assertion failure, got $$status"; exit 1; fi; echo "$$control: expected failure: $$(head -n1 build/embedfit-control.log)"; done

# handoffread: the production hand-off blocks of src/cmd/*.inc, extracted verbatim, against a
# consumer that destroys (or poisons) the state at the instant of publication. ASan unit plus a
# control built with the pre-lane read order, which must report the read after the hand-off.
HANDOFFREAD_SOURCES := tests/handoffread_unit.py tests/handoffread_unit.cc src/cmd/multi_execute.inc \
    src/cmd/script_escalation.inc src/cmd/scatter_engine.inc src/cmd/txn_group.inc src/cmd/flush.inc \
    src/cmd/multi.inc
build/handoffread_generated.cc: $(HANDOFFREAD_SOURCES)
	@mkdir -p build
	python3 tests/handoffread_unit.py generate
build/handoffread-unit: build/handoffread_generated.cc
	$(CXX) -std=c++20 -O0 -g -fsanitize=address -fno-omit-frame-pointer $< -o $@
build/handoffread-control-unit: build/handoffread_generated.cc
	$(CXX) -std=c++20 -O0 -g -fsanitize=address -fno-omit-frame-pointer -DTOMO_HANDOFFREAD_OLD_ORDER $< -o $@
.PHONY: handoffread-units
# Leak detection is irrelevant to the read order this unit proves (and LSan needs ptrace).
handoffread-units: export ASAN_OPTIONS := detect_leaks=0
handoffread-units: build/handoffread-unit build/handoffread-control-unit
	./build/handoffread-unit all
	python3 tests/handoffread_unit.py controls
unit: handoffread-units
# CMDTAX: bounded serverless witnesses and source-deletion controls.
CMDTAX_DEPS := tests/cmdtax_unit.cc tests/cmdtax_checks.inc tests/core_concurrency_unit.cc $(wildcard tests/*checks.inc) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
CMDTAX_CONTROLS := stale retire scope counter singleton escalate local
build/cmdtax-unit: $(CMDTAX_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/cmdtax-db0-unit: $(CMDTAX_DEPS) $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/cmdtax-controls/%/slowlog.o: tests/cmdtax_controls.py $(CMDTAX_DEPS) src/cmd/slowlog.cc
	python3 tests/cmdtax_controls.py emit $*
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/cmdtax-controls/$*/source -I. -c build/cmdtax-controls/$*/source/src/cmd/slowlog.cc -o $@
build/cmdtax-controls/%/unit: build/cmdtax-controls/%/slowlog.o $(CMDTAX_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -Ibuild/cmdtax-controls/$*/source -I. tests/cmdtax_unit.cc $< $(filter-out build/src/cmd/slowlog.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: cmdtax-units
unit: cmdtax-units
cmdtax-units: build/cmdtax-unit build/cmdtax-db0-unit $(addprefix build/cmdtax-controls/,$(addsuffix /unit,$(CMDTAX_CONTROLS)))
	./build/cmdtax-unit
	./build/cmdtax-db0-unit
	python3 tests/cmdtax_controls.py check

# Cold regression bundle; retain the main unit recipe.
FIXPACK_LIB = $(filter-out build/src/main.o build/src/cmd/server_tail.o,$(OBJ))
build/fixpack-unit: tests/fixpack_unit.cc $(FIXPACK_LIB) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(FIXPACK_LIB) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=madvise
build/fixpack-db0-unit: tests/fixpack_unit.cc $(filter-out build/db0/src/cmd/server_tail.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/cmd/server_tail.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=madvise
.PHONY: fixpack-units
unit: fixpack-units
fixpack-units: build/fixpack-unit build/fixpack-db0-unit
	./build/fixpack-unit
	./build/fixpack-db0-unit

# Each mutant removes exactly one correction and must fail the same oracle.
build/fixpack-aof-control.o: src/persist/aof.cc $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_FIXPACK_AOF_CONTROL -I. -c $< -o $@
build/fixpack-engine-control.o: src/cmd/t_server.cc $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_FIXPACK_ENGINE_CONTROL -I. -c $< -o $@
build/fixpack-aof-control: tests/fixpack_unit.cc build/fixpack-aof-control.o $(FIXPACK_LIB)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< build/fixpack-aof-control.o $(filter-out build/src/persist/aof.o,$(FIXPACK_LIB)) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=madvise
build/fixpack-engine-control: tests/fixpack_unit.cc build/fixpack-engine-control.o $(FIXPACK_LIB)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< build/fixpack-engine-control.o $(filter-out build/src/cmd/t_server.o,$(FIXPACK_LIB)) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=madvise
build/fixpack-rewrite-control: tests/fixpack_unit.cc $(FIXPACK_LIB)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_FIXPACK_REWRITE_CONTROL -I. $< $(FIXPACK_LIB) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=madvise
build/fixpack-advice-control: tests/fixpack_unit.cc $(FIXPACK_LIB) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_FIXPACK_ADVICE_CONTROL -I. $< $(FIXPACK_LIB) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=madvise
FIXPACK_CONTROLS := build/fixpack-aof-control build/fixpack-engine-control build/fixpack-rewrite-control build/fixpack-advice-control
fixpack-units: fixpack-controls
.PHONY: fixpack-controls
fixpack-controls: $(FIXPACK_CONTROLS)
	@for control in $(FIXPACK_CONTROLS); do "./$$control" >build/fixpack-control.log 2>&1; status=$$?; if test $$status -ne 1; then cat build/fixpack-control.log; echo "FAIL: $$control expected exit 1, got $$status"; exit 1; fi; echo "$$control: expected failure: $$(tail -n1 build/fixpack-control.log)"; done

$(FIXPACK_CONTROLS) build/fixpack-unit build/fixpack-db0-unit: src/cmd/server_tail.cc src/cmd/server_tail.h
# Elapsed Lua budget, real owner/IO orchestration with no running server.
SCRIPTLIMIT_OBJ = $(filter-out build/src/main.o build/src/cmd/xshard.o build/src/cmd/scripting.o,$(OBJ))
build/scriptlimit-unit: tests/scriptlimit_unit.cc tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(SCRIPTLIMIT_OBJ) build/src/cmd/scripting.o
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(SCRIPTLIMIT_OBJ) build/src/cmd/scripting.o -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptlimit-db0-unit: tests/scriptlimit_unit.cc tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(SCRIPTUNIT_DB0_OBJ) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(SCRIPTUNIT_DB0_OBJ) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptlimit-controls.stamp: tests/scriptlimit_controls.py src/cmd/scripting.cc src/core/server.h
	python3 $<
build/scriptlimit-old.o build/scriptlimit-noclock.o build/scriptkill-root.o: build/scriptlimit-controls.stamp $(wildcard src/*/*.h)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -c $(@:.o=.cc) -o $@
build/scriptlimit-old-unit build/scriptlimit-noclock-unit build/scriptkill-root-unit: tests/scriptkill_unit.cc tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(SCRIPTLIMIT_OBJ) build/scriptlimit-controls.stamp
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(SCRIPTLIMIT_OBJ) $(patsubst %-unit,%.o,$@) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptlimit-old-unit: build/scriptlimit-old.o
build/scriptlimit-noclock-unit: build/scriptlimit-noclock.o
.PHONY: scriptlimit-units
scriptlimit-units: build/scriptlimit-unit build/scriptlimit-db0-unit
	./build/scriptlimit-unit 1s
	./build/scriptlimit-unit 2s
	./build/scriptlimit-db0-unit 1s
	./build/scriptlimit-db0-unit 2s
unit: scriptlimit-units
# rlwrite: owner-only key hints, pop lookahead and captured string retirement.
RLWRITE_UNITS := build/rlwrite-debug-unit build/rlwrite-unit build/rlwrite-db0-unit build/rlwrite-asan-unit build/rlwrite-db0-asan-unit build/rlwrite-sweep-negative-unit build/rlwrite-block-negative-unit build/rlwrite-reclaim-negative-asan-unit
$(RLWRITE_UNITS): tests/rlwrite_unit.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(if $(findstring asan,$@),-O1 $(WORDPUB_ASAN_FLAGS),$(JEFLAGS)) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring sweep-negative,$@),-DTOMO_RLWRITE_NO_SWEEP) $(if $(findstring block-negative,$@),-DTOMO_RLWRITE_NO_BLOCK_HINT) $(if $(findstring reclaim-negative,$@),-DTOMO_RLWRITE_RECLAIM_READS) $(if $(findstring debug,$@),-DTOMO_RL_CACHE_DEBUG) -I. tests/rlwrite_unit.cc $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) $(if $(findstring db0,$@),src/cmd/multidb.cc) -Wl,--gc-sections -o $@ $(if $(findstring asan,$@),,$(JELIBS))
.PHONY: rlwrite-units
unit: rlwrite-units
rlwrite-units: build/rlwrite-unit build/rlwrite-db0-unit
	./build/rlwrite-unit
	./build/rlwrite-db0-unit
SCRIPTONEWAVE_DEPS := tests/scriptonewave_unit.cc tests/at412_owner.cc $(TXNORDER_UNIT_DEPS)
build/scriptonewave-unit build/scriptonewave-barrier-unit: $(SCRIPTONEWAVE_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) $(if $(findstring barrier,$@),-DTOMO_ONEWAVE_RESTORE_BARRIER) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptonewave-db0-unit build/scriptonewave-barrier-db0-unit: $(SCRIPTONEWAVE_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(CORE_TEST_OBJ)
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) $(if $(findstring barrier,$@),-DTOMO_ONEWAVE_RESTORE_BARRIER) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: scriptonewave-units
scriptonewave-units: build/scriptonewave-unit build/scriptonewave-db0-unit build/scriptonewave-barrier-unit build/scriptonewave-barrier-db0-unit
	python3 tests/scriptonewave_units.py
unit: scriptonewave-units
# execretain: production recycling and completed-send lifetime, both images.
EXECRETAIN_OBJ = $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
build/execretain-unit build/execretain-control-unit: tests/execretain_unit.cc tests/execsetup_unit.cc $(TXNORDER_UNIT_DEPS) $(EXECRETAIN_OBJ)
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) $(if $(findstring control,$@),-DTOMO_EXECRETAIN_REMOVED) -I. $< $(EXECRETAIN_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/execretain-db0-unit build/execretain-control-db0-unit: tests/execretain_unit.cc tests/execsetup_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 $(if $(findstring control,$@),-DTOMO_EXECRETAIN_REMOVED) -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: execretain-units
execretain-units: build/execretain-unit build/execretain-db0-unit build/execretain-control-unit build/execretain-control-db0-unit
	python3 tests/execretain_units.py
unit: execretain-units

# Both images of the serverless claim-routing fixture.
build/atomic-survivors-db0-unit: $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. tests/atomic_survivors_unit.cc $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: claimscan-units
claimscan-units: build/atomic-survivors-unit build/atomic-survivors-db0-unit
	python3 tests/claimscan_units.py
unit: claimscan-units

# Explicit Lua interruption, production handlers and owner phases without a server.
build/scriptkill-unit: tests/scriptkill_unit.cc tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(SCRIPTLIMIT_OBJ) build/src/cmd/scripting.o
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(SCRIPTLIMIT_OBJ) build/src/cmd/scripting.o -o $@ $(JELIBS) $(LDLIBS) -lm
build/scriptkill-db0-unit: tests/scriptkill_unit.cc tests/claimfirst_unit.cc $(TXNORDER_UNIT_DEPS) $(SCRIPTUNIT_DB0_OBJ) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(SCRIPTUNIT_DB0_OBJ) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: scriptkill-units
scriptkill-units: build/scriptkill-unit build/scriptkill-db0-unit
	./build/scriptkill-unit 1s
	./build/scriptkill-unit 2s
	./build/scriptkill-db0-unit 1s
	./build/scriptkill-db0-unit 2s
unit: scriptkill-units

build/scriptkill-root-unit: build/scriptkill-root.o
# embedbudget: allocator-oracle construction and live owner policy, both images.
EMBEDBUDGET_UNITS := build/embedbudget-unit build/embedbudget-db0-unit
EMBEDBUDGET_CONTROLS := build/embedbudget-ignore-unit build/embedbudget-ignore-db0-unit
$(EMBEDBUDGET_UNITS) $(EMBEDBUDGET_CONTROLS): tests/embedbudget_unit.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $(if $(findstring ignore,$@),-DTOMO_EMBEDBUDGET_NEG_IGNORE) -I. tests/embedbudget_unit.cc $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) $(if $(findstring db0,$@),src/cmd/multidb.cc) -Wl,--gc-sections -o $@ $(JELIBS)
.PHONY: embedbudget-units
unit: embedbudget-units
embedbudget-units: $(EMBEDBUDGET_UNITS) $(EMBEDBUDGET_CONTROLS)
	./build/embedbudget-unit
	./build/embedbudget-db0-unit
	@for control in $(EMBEDBUDGET_CONTROLS); do for percent in 0 50; do "./$$control" $$percent >build/embedbudget-control.log 2>&1; status=$$?; if test $$status -ne 1; then cat build/embedbudget-control.log; echo "FAIL: $$control $$percent expected failure, got $$status"; exit 1; fi; echo "$$control $$percent: expected failure: $$(head -n1 build/embedbudget-control.log)"; done; done

build/embedbudget-config-unit: tests/embedbudget_config_unit.cc $(FIXPACK_LIB) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(FIXPACK_LIB) -o $@ $(JELIBS) $(LDLIBS) -lm
build/embedbudget-config-db0-unit: tests/embedbudget_config_unit.cc $(filter-out build/db0/src/cmd/server_tail.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/cmd/server_tail.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: embedbudget-config-units
embedbudget-units: embedbudget-config-units
embedbudget-config-units: build/embedbudget-config-unit build/embedbudget-config-db0-unit
	./build/embedbudget-config-unit
	./build/embedbudget-config-db0-unit

# Busy interpreter connection pass, real hook and production RESP/ROB/WB, no sockets.
# Opt-in busyrecv terminal schedules; no gate rows or automatic test registration.
$(BUILD_ROOT)/busyrecv-unit: tests/busyrecv_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/core/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=io_uring_submit -Wl,--wrap=io_uring_submit_and_get_events -Wl,--wrap=io_uring_register_buf_ring
$(BUILD_ROOT)/busyrecv-db0-unit: tests/busyrecv_unit.cc $(filter-out $(BUILD_ROOT)/db0/src/main.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/core/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out $(BUILD_ROOT)/db0/src/main.o,$(DB0_OBJ)) $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=io_uring_submit -Wl,--wrap=io_uring_submit_and_get_events -Wl,--wrap=io_uring_register_buf_ring

SCRIPTBUSY_WRAP := -Wl,--wrap=send -Wl,--wrap=sendmsg -Wl,--wrap=recv -Wl,--wrap=epoll_wait -Wl,--wrap=epoll_ctl -Wl,--wrap=io_uring_submit -Wl,--wrap=io_uring_submit_and_get_events
build/scriptbusy-unit: tests/scriptbusy_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm $(SCRIPTBUSY_WRAP)
build/scriptbusy-db0-unit: tests/scriptbusy_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/main.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm $(SCRIPTBUSY_WRAP)
.PHONY: scriptbusy-units
scriptbusy-units: build/scriptbusy-unit build/scriptbusy-db0-unit $(SCRIPTBUSY_CONTROLS)
	./build/scriptbusy-unit 1s eval fresh
	python3 tests/scriptbusy_units.py
unit: scriptbusy-units

SCRIPTBUSY_CONTROLS := build/scriptbusy-no-pass-unit build/scriptbusy-own-client-unit build/scriptbusy-no-pass-db0-unit build/scriptbusy-own-client-db0-unit build/scriptbusy-no-reap-unit build/scriptbusy-no-reap-db0-unit
scriptbusy-units: $(SCRIPTBUSY_CONTROLS)
build/scriptbusy-controls/stamp: tests/scriptbusy_units.py src/core/script_busy.inc src/core/io_loop.h
	python3 tests/scriptbusy_units.py --emit-controls
$(SCRIPTBUSY_CONTROLS): tests/scriptbusy_unit.cc build/scriptbusy-controls/stamp $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring -db0-,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -Dscript_busy_connections=script_busy_control_connections -DSCRIPTBUSY_CONTROL_HEADER='"$(abspath build/scriptbusy-controls/$(if $(findstring no-pass,$@),no-pass,$(if $(findstring no-reap,$@),no-reap,own-client))/io_loop.h)"' -I. $< $(if $(findstring -db0-,$@),$(filter-out build/db0/src/main.o,$(DB0_OBJ))) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm $(SCRIPTBUSY_WRAP)
# tlsclose2: memory TLS shutdown ordering and policy close regressions; no kernel ring.
build/tlsclose2-unit build/tlsclose2-db0-unit: tests/tlsclose2_unit.cc tests/core_concurrency_unit.cc $(CORE_TEST_OBJ) $(DB0_TEST_OBJ) $(wildcard src/*/*.h) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) $< $(if $(findstring db0,$@),$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -Wl,--wrap=shutdown -o $@ $(JELIBS) $(LDLIBS) -lm

build/tlsclose2-controls/%/source.stamp: tests/tlsclose2_controls.py tests/tlsclose2_unit.cc tests/core_concurrency_unit.cc $(wildcard src/*/*.h) src/core/eof.cc
	python3 tests/tlsclose2_controls.py $* build/tlsclose2-controls/$*
	@touch $@
build/tlsclose2-controls/%/eof.o: build/tlsclose2-controls/%/source.stamp
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/tlsclose2-controls/$* -I. -c build/tlsclose2-controls/$*/src/core/eof.cc -o $@
build/tlsclose2-controls/%/climon.o: override CXXFLAGS += --param inline-unit-growth=0 --param large-unit-insns=28900
build/tlsclose2-controls/%/climon.o: build/tlsclose2-controls/%/source.stamp
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/tlsclose2-controls/$* -I. -c build/tlsclose2-controls/$*/src/cmd/climon.cc -o $@
build/tlsclose2-controls/%/unit: build/tlsclose2-controls/%/eof.o build/tlsclose2-controls/%/climon.o $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Ibuild/tlsclose2-controls/$* -I. build/tlsclose2-controls/$*/tests/tlsclose2_unit.cc $< build/tlsclose2-controls/$*/climon.o $(filter-out build/src/core/eof.o build/src/cmd/climon.o,$(CORE_TEST_OBJ)) -Wl,--wrap=shutdown -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: tlsclose2-units
tlsclose2-units: build/tlsclose2-unit build/tlsclose2-db0-unit build/s1b-tls-eof-unit build/s1b-tls-eof-db0-unit build/tlsclose2-controls/alert/unit build/tlsclose2-controls/force/unit build/tlsclose2-controls/empty/unit
	python3 tests/tlsclose2_run.py ./build/tlsclose2-unit
	python3 tests/tlsclose2_run.py ./build/tlsclose2-db0-unit
	./build/s1b-tls-eof-unit
	./build/s1b-tls-eof-db0-unit
	python3 tests/tlsclose2_run.py ./build/tlsclose2-controls/alert/unit alert 'close_notify send precedes socket shutdown'
	python3 tests/tlsclose2_run.py ./build/tlsclose2-controls/force/unit limit 'one output-limit disconnect per connection'
	python3 tests/tlsclose2_run.py ./build/tlsclose2-controls/force/unit kill 'administrative close overrides drain'
	python3 tests/tlsclose2_run.py ./build/tlsclose2-controls/force/unit idle 'administrative close overrides drain'
	python3 tests/tlsclose2_run.py ./build/tlsclose2-controls/force/unit query 'query limit overrides drain without retry spin'
	python3 tests/tlsclose2_run.py ./build/tlsclose2-controls/empty/unit empty 'empty frame cannot hide complete suffix'
unit: tlsclose2-units

.PRECIOUS: build/tlsclose2-controls/%/source.stamp build/tlsclose2-controls/%/eof.o build/tlsclose2-controls/%/climon.o

# execonewave: bounded production EXEC owner schedules in both images.
build/execonewave-unit build/execonewave-control-unit: tests/execonewave_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) $(if $(findstring control,$@),-DTOMO_EXECONEWAVE_RESTORE_ARRIVAL) -I. $< $(filter-out build/src/main.o build/src/cmd/xshard.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
build/execonewave-db0-unit build/execonewave-control-db0-unit: tests/execonewave_unit.cc $(TXNORDER_UNIT_DEPS) $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ))
	$(CXX) $(filter-out -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 $(if $(findstring control,$@),-DTOMO_EXECONEWAVE_RESTORE_ARRIVAL) -I. $< $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(filter-out build/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: execonewave-units
execonewave-units: build/execonewave-unit build/execonewave-db0-unit build/execonewave-control-unit build/execonewave-control-db0-unit
	python3 tests/execonewave_units.py
unit: execonewave-units

# Accept placement: the same production objects in release, ASAN and TSAN roots.
$(BUILD_ROOT)/acceptbalance-unit: tests/acceptbalance_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=recv,--wrap=epoll_ctl

$(BUILD_ROOT)/acceptbalance-stress: tests/acceptbalance_stress.cc tests/acceptbalance_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=recv,--wrap=epoll_ctl

# Opt-in adaptive receive/pass checks; no automatic gate rows.
$(BUILD_ROOT)/adapt1-unit: tests/adapt1_unit.cc tests/busyrecv_unit.cc $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) $(wildcard src/*/*.h) $(wildcard src/core/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=io_uring_submit -Wl,--wrap=io_uring_submit_and_get_events -Wl,--wrap=io_uring_register_buf_ring -Wl,--wrap=io_uring_unregister_buf_ring

# rlhash test objects keep every inline publisher/test seam consistent across TUs.
ifneq ($(RLHASH_FAULT),)
  JEFLAGS += -D$(RLHASH_FAULT)
endif
RLHASH_UNIT_OBJ := $(patsubst %.cc,$(BUILD_ROOT)/rlhash-unit-objects/%.o,$(filter-out src/main.cc,$(SRC)))
RLHASH_UNIT_OBJ += $(LUA_HELPER_SRC:%.c=$(BUILD_ROOT)/%.o)
RLHASH_TEST_FLAGS := -DTOMO_RLHASH_TEST -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_STORE_REGRESSION_TEST
$(BUILD_ROOT)/rlhash-unit-objects/src/core/pass_requests.o: override CXXFLAGS += -DTOMO_PASS_REQUESTS_FUSED
$(BUILD_ROOT)/rlhash-unit-objects/src/cmd/l4prebuild.o: src/cmd/t_string.cc
$(BUILD_ROOT)/rlhash-unit-objects/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(RLHASH_TEST_FLAGS) -I. -c $< -o $@
$(BUILD_ROOT)/rlhash-view-unit: tests/rlhash_view_unit.cc $(RLHASH_UNIT_OBJ) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(RLHASH_TEST_FLAGS) -I. $< $(RLHASH_UNIT_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/rlhash-core-unit: tests/rlhash_core_unit.cc tests/core_concurrency_unit.cc tests/rlhash_core_checks.inc $(RLHASH_UNIT_OBJ) $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(RLHASH_TEST_FLAGS) -I. $< $(RLHASH_UNIT_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Held INFO uses the existing serverless scheduler fixture and production command objects.
# Explicit targets only: no gate row or EXPECT inventory changes.
$(BUILD_ROOT)/held-info-unit: tests/reorder_held_unit.cc tests/held_info_checks.inc tests/reorder_wb_checks.inc $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_HELD_INFO_TEST -I. $< $(filter-out $(BUILD_ROOT)/src/core/reorder.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/held-info-db0-unit: tests/reorder_held_unit.cc tests/held_info_checks.inc tests/reorder_wb_checks.inc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) $(wildcard src/*/*.h) $(wildcard src/core/*.inc) Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_HELD_INFO_TEST -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out $(BUILD_ROOT)/db0/src/core/reorder.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: held-info-units
held-info-units: $(BUILD_ROOT)/held-info-unit $(BUILD_ROOT)/held-info-db0-unit
	./$(BUILD_ROOT)/held-info-unit
	./$(BUILD_ROOT)/held-info-db0-unit
