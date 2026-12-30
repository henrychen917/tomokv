# Deterministic IO fixtures, no listeners. Build after local R7 regeneration.
B2_DIR := $(BUILD_ROOT)/b2
B2_HDR := $(wildcard src/*/*.h src/*/*.inc) tests/v13_b2.mk
B2_OBJ := $(filter-out %/main.o,$(OBJ))
B2_CASES := steady batch initial pinned retry invalidate stream inline header credit eof idle boundaries race direct failed-switch transient outrun keeps-up paced wide turnover share backlog parked ahead
B2_SUPPLY := shortage255 shortage256 reduced cancel
B2_WRAP := -Wl,--wrap=io_uring_register_buf_ring,--wrap=_Znwm,--wrap=_ZdlPvm,--wrap=mmap,--wrap=munmap
$(B2_DIR)/%-asan: B2_SAN := -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie
$(B2_DIR)/%-tsan: B2_SAN := -fsanitize=thread -fno-omit-frame-pointer -no-pie
$(B2_DIR)/input $(B2_DIR)/input-asan $(B2_DIR)/input-tsan: tests/v13_b2_input.cc $(B2_HDR) $(B2_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(B2_SAN) $(JEFLAGS) -I. $< $(B2_OBJ) -Wl,--wrap=recv,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
$(B2_DIR)/supply $(B2_DIR)/supply-asan $(B2_DIR)/supply-tsan: tests/v13_b2_supply.cc $(B2_HDR)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g1 $(B2_SAN) -I. $< $(B2_WRAP) -o $@ $(LDLIBS)
$(B2_DIR)/circulation $(B2_DIR)/circulation-asan $(B2_DIR)/circulation-tsan: tests/v13_b2_circulation.cc $(B2_HDR)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g1 $(B2_SAN) -I. $< -o $@ $(LDLIBS)

define b2_run
	@failed=0; for t in $(B2_CASES); do \
	    $(1) $$t || failed=1; $(1) $$t r7 || failed=1; \
	done; for t in $(B2_SUPPLY); do $(1) $$t || failed=1; done; exit $$failed
endef

# Every order of sending, receiving and parsing, against the real window rule.
$(B2_DIR)/window: tests/v13_b2_window.cc $(B2_HDR)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

# The blocks that a worker keeps at hand: every sequence of steps up to a length.
$(B2_DIR)/spares: tests/v13_b2_spares.cc $(B2_HDR)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -Wl,--wrap=free -o $@

.PHONY: v13-b2-units
v13-b2-units: $(B2_DIR)/input $(B2_DIR)/supply $(B2_DIR)/circulation $(B2_DIR)/window $(B2_DIR)/spares v13-b2-unbound
	$(B2_DIR)/window
	$(B2_DIR)/spares
	@if $(B2_DIR)/window no-extension > $(B2_DIR)/window.txt; then echo "FAIL the control passed: no-extension"; exit 1; fi
	@echo "PASS control no-extension: $$(cat $(B2_DIR)/window.txt)"
	$(B2_DIR)/supply
	$(B2_DIR)/circulation
	$(call b2_run,$<)

# The cases of a parser that is outrun, against a copy of the tree without its bounds: the window
# doubles whenever it is used up and visits are added up, input that nobody has parsed is offered the
# byte past the query limit, and what is parked counts as if it were one command. Each case has to
# fail there. (The loop itself comes from the release objects. It takes over what is never inlined:
# the crossing. The sum of visits is for `window`, which has the header alone.)
B2_UNBOUND := $(B2_DIR)/unbound
$(B2_UNBOUND)/input: tests/v13_b2_input.cc $(B2_HDR) $(B2_OBJ)
	@mkdir -p $(B2_UNBOUND)/tests $(B2_UNBOUND)/src
	cp -r src/. $(B2_UNBOUND)/src/
	cp tests/v13_b2_input.cc $(B2_UNBOUND)/tests/
	sed -i 's/if (!took) return;/return;  \/\/ unbound/; s/uint32_t(0 - mark));/allowance);  \/\/ unbound/' $(B2_UNBOUND)/src/net/recv_blocks.h
	sed -i 's/if (suffix == cap && cap < kRbufHardCap && receive_partial()) ++cap;/++cap;  \/\/ unbound/' $(B2_UNBOUND)/src/net/conn.h
	sed -i 's/return c.receive_partial() ||/return true ||/' $(B2_UNBOUND)/src/core/io_loop.h
	test "$$(grep -c '// unbound' $(B2_UNBOUND)/src/net/recv_blocks.h)" = 2
	grep -q '++cap;  // unbound' $(B2_UNBOUND)/src/net/conn.h
	grep -q 'return true ||' $(B2_UNBOUND)/src/core/io_loop.h
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I$(B2_UNBOUND) -I. $(B2_UNBOUND)/tests/v13_b2_input.cc $(B2_OBJ) -Wl,--wrap=recv,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
$(B2_UNBOUND)/window: tests/v13_b2_window.cc $(B2_UNBOUND)/input
	$(CXX) $(CXXFLAGS) -I$(B2_UNBOUND) $< -o $@
.PHONY: v13-b2-unbound
v13-b2-unbound: $(B2_UNBOUND)/input $(B2_UNBOUND)/window
	@if $(B2_UNBOUND)/window > $(B2_UNBOUND)/window.txt; then echo "FAIL the control passed: window"; exit 1; fi
	@echo "PASS control window: $$(cat $(B2_UNBOUND)/window.txt)"
	@for t in outrun backlog parked; do \
	    if $< $$t > $(B2_UNBOUND)/$$t.txt 2>&1; then echo "FAIL the control passed: $$t"; exit 1; fi; \
	    grep -q '^FAIL' $(B2_UNBOUND)/$$t.txt || { echo "FAIL the control did not report: $$t"; exit 1; }; \
	    echo "PASS control $$t: $$(grep -m1 '^FAIL' $(B2_UNBOUND)/$$t.txt)"; done

# Exercise the release namespaces using the same support objects as B1.
B2_VARIANTS := $(B2_DIR)/input-db0
$(B2_DIR)/input-db0: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
B2_VARIANTS += $(B2_DIR)/input-strict $(B2_DIR)/input-strict-db0
$(B2_DIR)/input-strict $(B2_DIR)/input-strict-db0: $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(B2_VARIANTS): tests/v13_b2_input.cc $(B2_HDR) $(B2_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. \
	    $(if $(findstring strict,$@),-DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict$(if $(findstring db0,$@),_db0),$(if $(findstring db0,$@),-Dtomo=tomo_db0)) \
	    $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1) tests/v13_b2_input.cc -Wl,--wrap=recv $(filter %.o,$^) \
	    -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-b2-variants
v13-b2-variants: $(B2_VARIANTS)
	@set -e; for bin in $^; do echo "$$bin"; \
	    for t in $(B2_CASES); do $$bin $$t; $$bin $$t r7; done; \
	    for t in $(B2_SUPPLY); do $$bin $$t; done; done

# Use the existing held fixture definitions, without either suite's main.
$(B2_DIR)/held_fixture.inc: tests/v13_s3_parse.cc tests/v13_b2.mk
	@mkdir -p $(@D)
	sed '/^int main()/,$$d' $< > $@
$(B2_DIR)/held $(B2_DIR)/held-asan $(B2_DIR)/held-tsan: tests/v13_b2_held.cc $(B2_DIR)/held_fixture.inc tests/v13_d_w2_unit.cc $(B2_HDR) $(B2_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(B2_SAN) $(JEFLAGS) -I. -Itests -I$(@D) $< $(B2_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-b2-held
v13-b2-held: $(B2_DIR)/held
	$<
