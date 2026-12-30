# D9 store cases: a real FlatStore, no event loop, worker or listener.
#   v13-d9-units       both databases, default and strict; every case must pass
#   v13-d9-sanitizers  the same cases under ASAN+UBSAN and TSAN
#   v13-d9-base        the cases on the base store; exits 0 only if every defect reappears
D9_SRC := src/store/flush.cc src/cmd/storesize.cc
D9_IMAGES := $(addprefix $(BUILD_ROOT)/d9/,unit db0 strict strict-db0)
D9_SAN := $(addprefix $(BUILD_ROOT)/d9/,asan tsan)
D9_FLAGS = $(CXXFLAGS) -g1 -no-pie -ffunction-sections -fdata-sections -Wno-invalid-offsetof \
           -DTOMO_STORE_REGRESSION_TEST -Wl,--gc-sections
$(D9_IMAGES) $(D9_SAN): tests/v13_d9_unit.cc tests/v13_calendar_bytes.h $(D9_SRC) src/core/order_watermark.cc \
                         tests/v13_d9.mk $(wildcard src/*/*.h src/*/*.inc) Makefile
	@mkdir -p $(@D)
	$(CXX) $(D9_FLAGS) \
	    $(if $(findstring db0,$(@F)),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) \
	    $(if $(findstring strict,$(@F)),-DTOMO_STRICT_BUILD=1 -DTOMO_ORDER_STANDALONE) \
	    $(if $(filter asan,$(@F)),-O1 $(ATOMFIX6_ASAN_FLAGS)) \
	    $(if $(filter tsan,$(@F)),-O1 -fsanitize=thread -fno-omit-frame-pointer) \
	    -I. $< $(D9_SRC) $(if $(findstring db0,$(@F)),src/cmd/multidb.cc) \
	    $(if $(findstring strict,$(@F)),src/core/order_watermark.cc) -o $@

# The base arm compiles the same file against the store it was written for. Without the
# merging of cold calls, a crash names its own abort site.
D9_BASE ?= 3767180f10
$(BUILD_ROOT)/d9/base: tests/v13_d9_unit.cc tests/v13_calendar_bytes.h tests/v13_d9.mk
	@mkdir -p $(@D)/base-src
	git archive $(D9_BASE) src | tar -x -C $(@D)/base-src
	$(CXX) $(D9_FLAGS) -fno-crossjumping -fno-tree-tail-merge -DTOMO_D9_BASE -I$(@D)/base-src $< \
	    $(addprefix $(@D)/base-src/,$(D9_SRC)) -o $@

.PHONY: v13-d9-units v13-d9-sanitizers v13-d9-base
v13-d9-units: $(D9_IMAGES)
	@failed=0; for image in $^; do echo "== $$image"; "$$image" || failed=1; done; exit $$failed
v13-d9-sanitizers: $(D9_SAN)
	$(BUILD_ROOT)/d9/asan
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R $(BUILD_ROOT)/d9/tsan
v13-d9-base: $(BUILD_ROOT)/d9/base
	@for name in sparse underway overlap others deletes budget capture capture-groups merge \
	    prepared churn refusal; do \
	    if "$<" $$name; then echo "$$name did not reproduce"; exit 1; fi; done
