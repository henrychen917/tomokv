# The walk-only arm substitutes c1 requests at reservation time. Both workers
# consume the saved sizes. No runtime switch, K, Q or task-run change.
include Makefile
ARM := $(BUILD_ROOT)/b1/old
B1_BOOT := src/net/uring_boot.o db0/src/net/uring_boot.o
B1_REPLACE := $(addprefix $(BUILD_ROOT)/,$(B1_BOOT) $(addprefix strict-engine/,$(B1_BOOT)))
B1_DEFAULT := $(DB0_OBJ) $(DB0_SERVER_ONLY_OBJ) $(OBJ) $(SERVER_ONLY_OBJ)
b1_link = $(foreach obj,$(1),$(if $(filter $(B1_REPLACE),$(obj)),$(patsubst $(BUILD_ROOT)/%,$(ARM)/%,$(obj)),$(obj)))
$(ARM)/uring_boot.cc: src/net/uring_boot.cc tests/v13_b1_controls.mk
	@mkdir -p $(@D)
	sed -e 's/g_boot_rings.owner_entries = requested;/g_boot_rings.owner_entries = 1024u;/' \
	    -e 's/g_boot_rings.io_entries = requested;/g_boot_rings.io_entries = 4096u;/' $< > $@
$(ARM)/db0/src/net/uring_boot.o: B1_FLAGS = -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
$(ARM)/strict-engine/src/net/uring_boot.o: B1_FLAGS = -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict
$(ARM)/strict-engine/db0/src/net/uring_boot.o: B1_FLAGS = -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(ARM)/%/uring_boot.o: $(ARM)/uring_boot.cc $(B1_HEADERS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(B1_FLAGS) -I. -Isrc/net -c $< -o $@
$(ARM)/ring: tests/v13_b1_ring.cc $(ARM)/uring_boot.cc $(B1_HEADERS)
	$(CXX) $(CXXFLAGS) -g1 -I. -Isrc/net -DB1_UNEQUAL $< $(ARM)/uring_boot.cc $(URINGFALLBACK_WRAP) $(LDLIBS) -o $@
.PHONY: b1-unequal
b1-unequal: $(ARM)/ring
	$< equal
	$< reduced
$(BUILD_ROOT)/tomokv-b1-walk: $(BIN) $(patsubst $(BUILD_ROOT)/%,$(ARM)/%,$(B1_REPLACE))
	@test "$(words $(filter $(B1_REPLACE),$(B1_DEFAULT) $(LINK_STRICT_ENGINE_OBJ)))" -eq 4
	$(CXX) $(CXXFLAGS) $(call b1_link,$(B1_DEFAULT)) -o $@.default-layout -Wl,--wrap=main $(STRICT_ENGINE_LAYOUT) -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm
	python3 tools/strict_engine_layout.py got-size $@.default-layout --script $@.default-got.ld
	$(CXX) $(CXXFLAGS) $(call b1_link,$(B1_DEFAULT) $(LINK_STRICT_ENGINE_OBJ)) $@.default-got.ld -o $@ -Wl,--wrap=main $(STRICT_ENGINE_LAYOUT) $(JELIBS) $(LDLIBS) -lm -Wl,--strip-debug
	python3 tools/strict_engine_layout.py check $@.default-layout $@ --json $@.layout.json
