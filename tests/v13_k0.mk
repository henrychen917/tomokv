# The reordered IO path is generated from the ordinary one: tests/r7shadow_sync.py --write.
.PHONY: v13-k0-units v13-k0-facts
v13-k0-units: v13-k0-facts
	python3 tests/r7shadow_sync.py
	python3 tests/r7shadow_sync_test.py
	python3 tests/v13_k0_generator.py -v
	python3 tests/source_excerpts.py

v13-k0-facts: $(BUILD_ROOT)/v13-k0-facts
	@set -eu; tree=$$(mktemp -d $(BUILD_ROOT)/v13-k0-XXXXXX); \
	trap 'python3 -c "import shutil,sys; shutil.rmtree(sys.argv[1])" "$$tree"' EXIT; \
	$< "$$tree"

$(BUILD_ROOT)/v13-k0-facts: tests/v13_k0_facts.cc src/core/hw_facts.h src/base/topology.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -UNDEBUG $(JEFLAGS) -I. $< -o $@ $(JELIBS) -luring

# One boot reader for both database variants and both engines. Link it
# after worker objects so the reader cannot select their weak definitions.
ifneq ($(TOMO_STRICT_ENGINE),1)
K0_FACTS_OBJ := $(BUILD_ROOT)/src/core/hw_facts.o
SERVER_ONLY_OBJ += $(K0_FACTS_OBJ)
$(BIN): $(K0_FACTS_OBJ)
$(K0_FACTS_OBJ): src/core/hw_facts.h src/base/topology.h tests/v13_k0.mk Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -DTOMO_HW_FACTS_IMPLEMENTATION -x c++ -c $< -o $@
endif
