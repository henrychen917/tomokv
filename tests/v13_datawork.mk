# The EXEC fixture drives real owners, including xshard.cc in its own TU.
# Only the two private handler objects have row/probe counters.
DW_DIR := $(BUILD_ROOT)/datawork
DW_OBJS := $(filter-out %/cmd/xshard.o %/cmd/t_hash.o %/cmd/t_zset.o,$(CORE_TEST_OBJ))
DW_PROBES := $(DW_DIR)/t_hash.o $(DW_DIR)/t_zset.o
$(DW_DIR)/%.cc: src/cmd/%.cc tests/v13_datawork_probe.py
	python3 -B tests/v13_datawork_probe.py $< $@
$(DW_DIR)/%.o: $(DW_DIR)/%.cc $(wildcard src/*/*.h src/*/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -Isrc/cmd -c $< -o $@
$(DW_DIR)/owners.o: tests/v13_datawork_owners.cc tests/atomic_survivors_unit.cc src/cmd/xshard.cc $(wildcard src/*/*.h src/*/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -I. -c $< -o $@
$(DW_DIR)/owners: $(DW_DIR)/owners.o $(DW_PROBES) $(DW_OBJS)
	$(CXX) $(CXXFLAGS) $^ -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
$(DW_DIR)/streams: tests/v13_datawork_streams.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
$(DW_DIR)/charge: tests/v13_datawork_charge.cc src/cmd/t_hash.cc $(filter-out %/cmd/t_hash.o,$(CORE_TEST_OBJ))
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-datawork-unit
v13-datawork-unit: $(DW_DIR)/owners $(DW_DIR)/streams $(DW_DIR)/charge
	$(DW_DIR)/charge
	$(DW_DIR)/owners
	$(DW_DIR)/streams

# Exercise the same probes against the strict db16 owner. For sanitizers,
# instrument the fixture (including xshard.cc), both probe TUs and the
# changed handlers. Other translation units use the existing release build.
DW_SAN_HANDLERS := t_sort geo t_stream_groups t_stream t_hash_ttl multidb
DW_HEADERS := $(wildcard src/*/*.h src/*/*.inc)
DW_STRICT := $(filter-out $(BUILD_ROOT)/strict-engine/db0/% %/src/main.o,$(STRICT_ENGINE_OBJ))
DW_STRICT_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict
DW_ASAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie
DW_TSAN_FLAGS := -fsanitize=thread -fno-omit-frame-pointer -no-pie

define DW_VARIANT
$(DW_DIR)/$(1)/%.o: src/cmd/%.cc $$(DW_HEADERS)
	@mkdir -p $$(@D)
	$$(CXX) $$(CXXFLAGS) $$(JEFLAGS) -O0 $(2) -I. -c $$< -o $$@
$(DW_DIR)/$(1)/t_hash.o $(DW_DIR)/$(1)/t_zset.o: $(DW_DIR)/$(1)/%.o: $(DW_DIR)/%.cc $$(DW_HEADERS)
	@mkdir -p $$(@D)
	$$(CXX) $$(CXXFLAGS) $$(JEFLAGS) -O0 $(2) -I. -Isrc/cmd -c $$< -o $$@
$(DW_DIR)/$(1)/owners.o: tests/v13_datawork_owners.cc tests/atomic_survivors_unit.cc src/cmd/xshard.cc $$(DW_HEADERS)
	@mkdir -p $$(@D)
	$$(CXX) $$(CXXFLAGS) $$(JEFLAGS) -O0 $(2) -I. -c $$< -o $$@
$(DW_DIR)/$(1)/owners: $(addprefix $(DW_DIR)/$(1)/,owners.o t_hash.o t_zset.o) $(filter-out %/cmd/t_hash.o %/cmd/t_zset.o %/cmd/xshard.o,$(3)) $(4)
	$$(CXX) $$(CXXFLAGS) $(2) $$^ -o $$@ -Wl,-S $$(JELIBS) $$(LDLIBS) -lm
$(DW_DIR)/$(1)/streams: tests/v13_datawork_streams.cc tests/v13_local_fixture.h $(3) $(4)
	@mkdir -p $$(@D)
	$$(CXX) $$(CXXFLAGS) $$(JEFLAGS) -O0 $(2) -I. $$< $$(filter %.o,$$^) -o $$@ -Wl,-S $$(JELIBS) $$(LDLIBS) -lm
.PHONY: v13-datawork-$(1)
v13-datawork-$(1): $(DW_DIR)/$(1)/owners $(DW_DIR)/$(1)/streams
	$(if $(filter tsan,$(1)),setarch $(shell uname -m) -R )$$<
	$(if $(filter tsan,$(1)),setarch $(shell uname -m) -R )$$(word 2,$$^)
endef

ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
# atomic_survivors_unit includes the strict index equivalence controls.
$(DW_DIR)/strict/owners.o: private override CXXFLAGS += -DTOMO_CORE_CONCURRENCY_TEST
$(eval $(call DW_VARIANT,strict,$(DW_STRICT_FLAGS),$(DW_STRICT),$(CORE_TEST_OBJ)))
endif
DW_SAN_BASE := $(filter-out $(addprefix %/cmd/,$(addsuffix .o,$(DW_SAN_HANDLERS))),$(CORE_TEST_OBJ))
DW_SAN_OBJ = $(addprefix $(DW_DIR)/$(1)/,$(addsuffix .o,$(DW_SAN_HANDLERS)))
$(eval $(call DW_VARIANT,asan,$(DW_ASAN_FLAGS),$(DW_SAN_BASE),$(call DW_SAN_OBJ,asan)))
$(eval $(call DW_VARIANT,tsan,$(DW_TSAN_FLAGS),$(DW_SAN_BASE),$(call DW_SAN_OBJ,tsan)))

# RANDOMKEY uses the real stage masks and owner handlers, with no collection probe instrumentation.
.PHONY: randomkey-owners
randomkey-owners: $(DW_DIR)/randomkey-owners
	$< random
$(DW_DIR)/randomkey-owners: $(DW_DIR)/owners.o $(filter-out %/cmd/xshard.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $^ -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
