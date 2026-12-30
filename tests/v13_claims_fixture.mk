# Claims card: serverless claim schedules on the production sources, both engines and all flavors.
#   taskset -c <cpus> make -f tests/v13_claims_fixture.mk -j24 ENGINE=strict v13-claims-check
#   ENGINE  default | strict        FLAVOR  release | asan | tsan
# Standalone, like tests/strictplumb_fixture.mk: it includes the Makefile for its source lists.
ENGINE ?= default
FLAVOR ?= release
ifeq ($(ENGINE),strict)
TOMO_STRICT_BUILD := 1
endif
.DEFAULT_GOAL := v13-claims-unit
include Makefile
CLAIMSAN_asan := -fsanitize=address,undefined
CLAIMSAN_tsan := -fsanitize=thread
ifeq ($(ENGINE),strict)
# The strict tree is the one tests/v13ord2_fixture.mk uses, object for object.
CLAIMROOT := build/strictplumb/fixtures/$(FLAVOR)
CLAIMENGINE := -DTOMO_STRICT_BUILD=1 -Dtomo=tomo_strict
else
CLAIMROOT := build/claims/default/$(FLAVOR)
endif
CLAIMFLAGS := $(MDBQSBR_FLAGS) $(CLAIMENGINE) $(if $(filter release,$(FLAVOR)),-O2) $(CLAIMSAN_$(FLAVOR))
CLAIMSRC := $(filter-out src/cmd/xshard.cc src/core/pass_requests.cc,$(MDBQSBR_SRC))
CLAIMOBJ := $(CLAIMROOT)/atomic-pass_requests.o $(CLAIMSRC:%.cc=$(CLAIMROOT)/%.o) \
            $(LUA_HELPER_SRC:%.c=$(CLAIMROOT)/%.o)
CLAIMHDR := $(wildcard src/*/*.h) $(wildcard src/*/*.inc) $(wildcard src/*/*/*.inc)
CLAIMLINK = $(CXX) $(CLAIMFLAGS) $^ -o $@ -Wl,--wrap=clock_gettime $(LDLIBS) -lm

.PHONY: v13-claims-unit v13-claims-controls
v13-claims-unit: $(CLAIMROOT)/v13-claims-unit
$(CLAIMROOT)/atomic-pass_requests.o: src/core/pass_requests.cc $(CLAIMHDR)
	@mkdir -p $(dir $@)
	$(CXX) $(CLAIMFLAGS) -DTOMO_PASS_REQUESTS_FUSED -c $< -o $@
$(CLAIMROOT)/src/%.o: src/%.cc $(CLAIMHDR)
	@mkdir -p $(dir $@)
	$(CXX) $(CLAIMFLAGS) -c $< -o $@
$(CLAIMROOT)/third_party/lua/helpers/%.o: third_party/lua/helpers/%.c
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -std=c++20 -Dtomo=tomo_strict,$(CLAIMFLAGS)) -std=c11 -DENABLE_CJSON_GLOBAL -Ithird_party/lua -c $< -o $@
$(CLAIMROOT)/v13_claims_unit.o: tests/v13_claims_unit.cc src/cmd/xshard.cc $(CLAIMHDR)
	@mkdir -p $(dir $@)
	$(CXX) $(CLAIMFLAGS) -c $< -o $@
$(CLAIMROOT)/v13-claims-unit: $(CLAIMROOT)/v13_claims_unit.o $(CLAIMOBJ)
	$(CLAIMLINK)

# Controls: the same schedules with one rule removed from a private copy of src/. The fixture's own
# translation unit, which embeds src/cmd/xshard.cc and the plain parser, compiles against the copy.
#   watch-unplaced   prepare_claims leaves WATCHed keys out of the claim set (W12's F1 and F2)
#   nx-overtaken     an atomic MSETNX is not a dispatch barrier, and MULTI and EXEC do not wait for
#                    the connection's older commands (W12's F3). Either rule alone prevents the
#                    deadlock, so removing only one fails no row here. Row msetnx-exec-first is what
#                    fails once both are gone; this control proves that it does
#   refusal-unlisted a unit refused by a blind group does not list its keys (E.X04)
#   idle-reads       under the barrier of a save or a CONFIG SET a read counts until it retires
#   held-marks       a write that its connection's own MSET holds up marks a place in the line of its key
#   oldest-only      only the oldest parked command of a connection gets a look
CLAIMCONTROLS := watch-unplaced nx-overtaken refusal-unlisted idle-reads \
                 $(if $(filter strict,$(ENGINE)),,held-marks oldest-only)
CLAIMCONTROL_nx-overtaken := -DTOMO_BROAD_ORDER_UNFINISHED_NEGATIVE_CONTROL
CLAIMCOPY := build/claims/controls
v13-claims-controls: $(CLAIMCONTROLS:%=$(CLAIMROOT)/v13-claims-%)
$(CLAIMCOPY)/%/.stamp: tools/v13_claims_control.py $(CLAIMHDR) $(wildcard src/*/*.cc)
	python3 -B tools/v13_claims_control.py $* $(CLAIMCOPY)/$*
	touch $@
$(CLAIMCONTROLS:%=$(CLAIMROOT)/v13_claims_%.o): $(CLAIMROOT)/v13_claims_%.o: tests/v13_claims_unit.cc $(CLAIMCOPY)/%/.stamp
	$(CXX) -I$(CLAIMCOPY)/$* $(CLAIMFLAGS) $(CLAIMCONTROL_$*) -c $< -o $@
$(filter-out %-nx-overtaken,$(CLAIMCONTROLS:%=$(CLAIMROOT)/v13-claims-%)): $(CLAIMROOT)/v13-claims-%: $(CLAIMROOT)/v13_claims_%.o $(CLAIMOBJ)
	$(CLAIMLINK)
# With reorder on, the parser runs from reorder.o, which has its own copy of the MULTI and EXEC rule.
$(CLAIMROOT)/v13_claims_nx-overtaken_reorder.o: src/core/reorder.cc $(CLAIMHDR)
	$(CXX) $(CLAIMFLAGS) $(CLAIMCONTROL_nx-overtaken) -c $< -o $@
$(CLAIMROOT)/v13-claims-nx-overtaken: $(CLAIMROOT)/v13_claims_nx-overtaken.o $(CLAIMROOT)/v13_claims_nx-overtaken_reorder.o $(filter-out %/core/reorder.o,$(CLAIMOBJ))
	$(CLAIMLINK)
.PRECIOUS: $(CLAIMCOPY)/%/.stamp

# Every row passes, then every control fails its row. nx-overtaken is a default-engine control: the
# strict engine also holds a writing EXEC until its connection's older writes are performed.
CLAIMFAILS := watch-unplaced:watch-exec watch-unplaced:watch \
              $(if $(filter strict,$(ENGINE)),,nx-overtaken:msetnx-exec-first) \
              $(foreach unit,msetnx rename copy exec script del,refusal-unlisted:pressure-$(unit)) \
              idle-reads:flush-save idle-reads:flush-save-retries idle-reads:flush-config idle-reads:flush-rewrite \
              $(if $(filter strict,$(ENGINE)),,held-marks:own-group oldest-only:passed-group: oldest-only:passed-write:)
# Every row and control runs twice: with read-local and reorder off, then with both on (rl). A
# control that names a mode (or, with a colon and no name, the first one) fails in that one only: with
# reorder on, an owner's pass comes from reorder.o. In strict order a connection's order covers all keys,
# so neither rule of the line of a key is needed there.
.PHONY: v13-claims-check v13-claims-cost
v13-claims-check: $(CLAIMROOT)/v13-claims-unit $(CLAIMCONTROLS:%=$(CLAIMROOT)/v13-claims-%)
	$< all
	$< rl all
	@for pair in $(CLAIMFAILS); do for mode in '' rl; do \
	    control=$${pair%%:*} row=$${pair#*:}; only=$${row#*:}; row=$${row%%:*}; \
	    [ "$$only" = "$$row" ] || [ "$$mode" = "$$only" ] || continue; \
	    out=$(CLAIMROOT)/$$control-$$row$$mode.txt; \
	    $(CLAIMROOT)/v13-claims-$$control $$mode $$row > $$out 2>&1; status=$$?; \
	    [ $$status = 1 ] && grep -q '^FAIL' $$out || \
	        { echo "FAIL control $$control: $$mode $$row exited $$status"; exit 1; }; \
	    echo "PASS control $$control: $$mode $$(grep -m1 '^FAIL' $$out)"; done; done

# What E.X04 adds to a multi-key write while no unit is refused: user instructions per command over
# CLAIMBASE's src/ and over this tree's. The base has no claimed-write counter for the test to read.
CLAIMBASE ?= 0fc105834f
$(CLAIMCOPY)/base/.stamp:
	@mkdir -p $(dir $@)
	git archive --output=$(dir $@)src.tar $(CLAIMBASE) src
	tar -xf $(dir $@)src.tar -C $(dir $@)
	touch $@
$(CLAIMROOT)/v13_claims_base.o: tests/v13_claims_unit.cc $(CLAIMCOPY)/base/.stamp
	$(CXX) -I$(CLAIMCOPY)/base $(CLAIMFLAGS) -DGroupClaimedWrites=TlsEmptyDrainGuards -c $< -o $@
$(CLAIMROOT)/v13-claims-base: $(CLAIMROOT)/v13_claims_base.o $(CLAIMOBJ)
	$(CLAIMLINK)
v13-claims-cost: $(CLAIMROOT)/v13-claims-base $(CLAIMROOT)/v13-claims-unit
	$(CLAIMROOT)/v13-claims-base cost
	$(CLAIMROOT)/v13-claims-unit cost
