# Instrument only the distinct-shard census, in an include overlay under build/.
F3_OVERLAY := $(BUILD_ROOT)/f3-probes
F3_OBJ := $(filter-out %/src/main.o %/src/cmd/xshard.o,$(OBJ))
F3_CASES := cells grouping tiny layout threshold tls loans room overflow classes reap queue discard memory pinned growth transfer concurrent queued nonatomic writes claims cuts prefetch
F3_DEPS := tests/v13_f3_unit.cc tests/v13_f3_lifetime.inc tests/v13_f3.mk $(TXNORDER_UNIT_DEPS)
$(F3_OVERLAY)/stamp: tests/v13_f3_probes.py src/cmd/xshard.cc src/cmd/scatter_engine.inc
	python3 -B $< $(F3_OVERLAY)
	touch $@

F3_UNITS := $(addprefix $(BUILD_ROOT)/v13-f3-,unit db0)
$(BUILD_ROOT)/v13-f3-db0: private F3_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(BUILD_ROOT)/v13-f3-db0: $(filter-out %/src/main.o %/src/cmd/xshard.o,$(DB0_OBJ))
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
F3_STRICT := $(BUILD_ROOT)/v13-f3-strict $(BUILD_ROOT)/v13-f3-strict-db0
F3_UNITS += $(F3_STRICT)
$(F3_STRICT): private F3_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(BUILD_ROOT)/v13-f3-strict: private F3_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-f3-strict-db0: private F3_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(BUILD_ROOT)/v13-f3-strict: $(filter-out %/src/main.o %/src/cmd/xshard.o,$(STRICT_ENGINE_SRC:%.cc=$(STRICT_ENGINE_ROOT)/%.o))
$(BUILD_ROOT)/v13-f3-strict-db0: $(filter-out %/src/main.o %/src/cmd/xshard.o,$(STRICT_ENGINE_SRC:%.cc=$(STRICT_ENGINE_ROOT)/db0/%.o))
endif
# Non-default images also need the complete default engine for shared support.
$(filter-out $(BUILD_ROOT)/v13-f3-unit,$(F3_UNITS)): $(BUILD_ROOT)/src/cmd/xshard.o
$(BUILD_ROOT)/v13-f3-asan: private F3_FLAGS := -fsanitize=address -fno-omit-frame-pointer -no-pie
$(BUILD_ROOT)/v13-f3-tsan: private F3_FLAGS := -fsanitize=thread -fno-omit-frame-pointer -no-pie
$(F3_UNITS) $(BUILD_ROOT)/v13-f3-asan $(BUILD_ROOT)/v13-f3-tsan: $(F3_DEPS) $(F3_OVERLAY)/stamp $(F3_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(F3_FLAGS) $(JEFLAGS) -I$(F3_OVERLAY) -Isrc/cmd -I. tests/v13_f3_unit.cc $(filter %.o,$^) -Wl,-S,--wrap=_Znwm,--wrap=_Znam -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-f3-unit
v13-f3-unit: $(F3_UNITS)
	@set -e; for unit in $^; do \
	    case $$unit in *strict*) extra=lean ;; *) extra=pressure ;; esac; \
	    for test in $(F3_CASES) $$extra; do $$unit $$test; done; \
	done
