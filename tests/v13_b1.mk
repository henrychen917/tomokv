# Serverless IO and kernel-boundary schedules. Never run a listener.
B1_DIR := $(BUILD_ROOT)/b1
B1_OBJ := $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ))
B1_HEADERS := $(wildcard src/*/*.h src/*/*.inc) tests/v13_b1.mk
B1_CASES := boot first quiet peers visit completions tls wait turn refusal busy partial slots late holes line underway explicit accounting zero
B1_EXTRA := native nested
B1_RINGS := equal reduced floor lossy fallback duplicate epoll small pinned explicit wrongtrack wrongsize enable
$(B1_DIR)/%-asan: B1_SAN := -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie
$(B1_DIR)/%-tsan: B1_SAN := -fsanitize=thread -fno-omit-frame-pointer -no-pie
$(B1_DIR)/walk $(B1_DIR)/walk-asan $(B1_DIR)/walk-tsan: tests/v13_b1_walk.cc $(B1_HEADERS) $(B1_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(B1_SAN) $(JEFLAGS) -I. $< $(B1_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
$(B1_DIR)/ring $(B1_DIR)/ring-asan $(B1_DIR)/ring-tsan: tests/v13_b1_ring.cc src/net/uring_boot.cc $(B1_HEADERS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g1 $(B1_SAN) -I. $< src/net/uring_boot.cc $(URINGFALLBACK_WRAP) $(LDLIBS) -o $@
.PHONY: v13-b1-units
v13-b1-units: $(B1_DIR)/walk $(B1_DIR)/ring
	@failed=0; for t in $(B1_CASES); do $< $$t || failed=1; $< $$t r7 || failed=1; done; \
	for t in $(B1_EXTRA); do $< $$t || failed=1; done; \
	for t in $(B1_RINGS); do $(B1_DIR)/ring $$t || failed=1; done; exit $$failed

# Use the same four namespaces as the release. Only build after local
# regeneration, with the release objects and their normal per-TU flags.
B1_VARIANTS := $(B1_DIR)/walk-db0
$(B1_DIR)/walk-db0: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
B1_VARIANTS += $(B1_DIR)/walk-strict $(B1_DIR)/walk-strict-db0
$(B1_DIR)/walk-strict $(B1_DIR)/walk-strict-db0: $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(B1_VARIANTS): tests/v13_b1_walk.cc $(B1_HEADERS) $(B1_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. \
	    $(if $(findstring strict,$@),-DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict$(if $(findstring db0,$@),_db0),$(if $(findstring db0,$@),-Dtomo=tomo_db0)) \
	    $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1) tests/v13_b1_walk.cc $(filter %.o,$^) \
	    -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-b1-variants
v13-b1-variants: $(B1_VARIANTS)
	@set -e; for bin in $^; do echo "$$bin"; \
	    for t in $(B1_CASES); do $$bin $$t; $$bin $$t r7; done; \
	    for t in $(B1_EXTRA); do $$bin $$t; done; done

$(B1_DIR)/tls $(B1_DIR)/tls-asan $(B1_DIR)/tls-tsan: tests/v13_b1_tls.cc $(B1_HEADERS) $(B1_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(B1_SAN) $(JEFLAGS) -I. $< $(B1_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-b1-tls v13-b1-source
v13-b1-tls: $(B1_DIR)/tls
	$<
	$< r7
v13-b1-source:
	python3 -B tests/v13_b1_source.py
