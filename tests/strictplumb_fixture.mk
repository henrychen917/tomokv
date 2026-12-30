# Existing production forced schedules, compiled with the strict layouts and core.
# strict6single: compiled as the one executable's strict engine is (TOMO_STRICT_BUILD=1 and its
# generic namespace tomo_strict); the fixture keeps its own Lua, as a standalone image must.
TOMO_STRICT_BUILD := 1
.DEFAULT_GOAL := strictplumb-fixture
include Makefile
FLAVOR ?= release
FIXROOT := build/strictplumb/fixtures/$(FLAVOR)
FIXSAN :=
ifeq ($(FLAVOR),asan)
FIXSAN := -fsanitize=address,undefined
endif
ifeq ($(FLAVOR),tsan)
FIXSAN := -fsanitize=thread
endif
FIXFLAGS := $(MDBQSBR_FLAGS) -DTOMO_STRICT_BUILD=1 -Dtomo=tomo_strict $(if $(filter release,$(FLAVOR)),-O2) $(FIXSAN)
# strict14 R2IO and LEANWIN (threshold order::kLeanWindowMinKeys = 16) are unconditional in the strict
# engine since rel21: every fixture runs the strict14 rows (no switch to pass).
FIXOBJ := $(MDBQSBR_SRC:%.cc=$(FIXROOT)/%.o) $(LUA_HELPER_SRC:%.c=$(FIXROOT)/%.o)
.PHONY: strictplumb-fixture
strictplumb-fixture: $(FIXROOT)/unit
strictplumb-atomic: $(FIXROOT)/atomic-unit
# Run the owner schedules independently of the other core concurrency fixtures.
.PHONY: strictplumb-poll
strictplumb-poll: $(FIXROOT)/strict5poll-unit
	$< strict5poll
$(FIXROOT)/strict5poll-unit: tests/core_concurrency_unit.cc tests/strict3gate_checks.inc tests/strict5poll_checks.inc $(FIXOBJ)
	$(CXX) $(FIXFLAGS) -DTOMO_STRICT5POLL_ONLY $< $(FIXOBJ) -o $@ $(LDLIBS) -lm
$(FIXROOT)/tests/core_concurrency_unit.o: $(wildcard tests/*checks.inc)
$(FIXROOT)/tests/atomic_survivors_unit.o: $(wildcard tests/*checks.inc) src/cmd/xshard.cc
$(FIXROOT)/src/cmd/scripting.o: $(wildcard third_party/lua/*)
$(FIXROOT)/unit: $(FIXROOT)/tests/core_concurrency_unit.o $(FIXOBJ)
	$(CXX) $(FIXFLAGS) $^ -o $@ $(LDLIBS) -lm
$(FIXROOT)/atomic-unit: $(FIXROOT)/tests/atomic_survivors_unit.o $(FIXROOT)/atomic-pass_requests.o $(filter-out $(FIXROOT)/src/cmd/xshard.o $(FIXROOT)/src/core/pass_requests.o,$(FIXOBJ))
	$(CXX) $(FIXFLAGS) $^ -o $@ $(LDLIBS) -lm
$(FIXROOT)/atomic-pass_requests.o: src/core/pass_requests.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) tests/strictplumb_fixture.mk
	$(CXX) $(FIXFLAGS) -DTOMO_PASS_REQUESTS_FUSED -c $< -o $@
$(FIXROOT)/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) tests/strictplumb_fixture.mk
	@mkdir -p $(dir $@)
	$(CXX) $(FIXFLAGS) -c $< -o $@
$(FIXROOT)/third_party/lua/helpers/%.o: third_party/lua/helpers/%.c
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -std=c++20,$(FIXFLAGS)) -std=c11 -DENABLE_CJSON_GLOBAL -Ithird_party/lua -c $< -o $@
