# Step real parser, capacity, owner and credit turns without a listener.
X0_OBJ := $(filter-out %/src/cmd/xshard.o,$(CORE_TEST_OBJ))
X0_DEPS := tests/v13_x0_unit.cc tests/v13_x0.mk $(wildcard src/*/*.h src/*/*.inc)
X0_UNITS := $(BUILD_ROOT)/v13-x0-unit $(BUILD_ROOT)/v13-x0-db0
$(BUILD_ROOT)/v13-x0-db0: private X0_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(BUILD_ROOT)/v13-x0-db0: $(filter-out %/src/cmd/xshard.o,$(DB0_TEST_OBJ)) $(BUILD_ROOT)/src/cmd/xshard.o
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
X0_STRICT := $(BUILD_ROOT)/v13-x0-strict $(BUILD_ROOT)/v13-x0-strict-db0
X0_UNITS += $(X0_STRICT)
$(X0_STRICT): private X0_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(X0_STRICT): $(BUILD_ROOT)/src/cmd/xshard.o
$(BUILD_ROOT)/v13-x0-strict: private X0_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-x0-strict-db0: private X0_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(BUILD_ROOT)/v13-x0-strict: $(filter-out %/src/main.o %/src/cmd/xshard.o,$(STRICT_ENGINE_SRC:%.cc=$(STRICT_ENGINE_ROOT)/%.o))
$(BUILD_ROOT)/v13-x0-strict-db0: $(filter-out %/src/main.o %/src/cmd/xshard.o,$(STRICT_ENGINE_SRC:%.cc=$(STRICT_ENGINE_ROOT)/db0/%.o))
endif
$(BUILD_ROOT)/v13-x0-asan: private X0_FLAGS := -fsanitize=address -fno-omit-frame-pointer -no-pie
$(BUILD_ROOT)/v13-x0-tsan: private X0_FLAGS := -fsanitize=thread -fno-omit-frame-pointer -no-pie
$(X0_UNITS) $(BUILD_ROOT)/v13-x0-asan $(BUILD_ROOT)/v13-x0-tsan: $(X0_DEPS) $(X0_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(X0_FLAGS) $(JEFLAGS) -I. tests/v13_x0_unit.cc $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-x0-unit
X0_DEFAULT := mixed readers ceiling move crowd2 crowd342 crowd512
v13-x0-unit: $(X0_UNITS)
	@set -e; for unit in $^; do \
	    case $$unit in *strict*) extra= ;; *) extra='$(X0_DEFAULT)' ;; esac; \
	    for parser in plain r7; do for t in m47 barrier $$extra; do $$unit $$t $$parser; done; done; \
	done
