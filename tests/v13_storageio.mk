# Production writers, real files, controlled SQ/CQ delivery. No worker threads or listener.
V13_STORAGEIO_UNITS := $(BUILD_ROOT)/v13-storageio $(BUILD_ROOT)/v13-storageio-strict
V13_STORAGEIO_TEST := tests/v13_storageio_unit.cc tests/v13_storageio_log.inc tests/v13_writer_fixture.h tests/v13_storageio.mk
V13_STORAGEIO_WRAP := -Wl,--wrap=_Znwm,--wrap=writev,--wrap=sysconf,--wrap=clock_gettime
$(BUILD_ROOT)/v13-storageio: $(CORE_TEST_OBJ)
$(BUILD_ROOT)/v13-storageio-strict: $(filter-out %/src/main.o,$(filter $(STRICT_ENGINE_ROOT)/src/%,$(STRICT_ENGINE_OBJ))) $(CORE_TEST_OBJ)
$(V13_STORAGEIO_UNITS): $(V13_STORAGEIO_TEST)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) -I. \
	    tests/v13_storageio_unit.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_STORAGEIO_WRAP)
.PHONY: v13-storageio-units
v13-storageio-units: $(V13_STORAGEIO_UNITS) $(BUILD_ROOT)/v13-storageio-policy $(BUILD_ROOT)/v13-sto2 $(BUILD_ROOT)/v13-sto2-strict
	$(BUILD_ROOT)/v13-storageio-policy
	$(BUILD_ROOT)/v13-storageio
	$(BUILD_ROOT)/v13-storageio-strict
	$(BUILD_ROOT)/v13-sto2
	$(BUILD_ROOT)/v13-sto2-strict

$(BUILD_ROOT)/v13-storageio-policy-asan: private STORAGE_SAN := -fsanitize=address,undefined
$(BUILD_ROOT)/v13-storageio-policy-tsan: private STORAGE_SAN := -fsanitize=thread
$(BUILD_ROOT)/v13-storageio-policy $(BUILD_ROOT)/v13-storageio-policy-asan $(BUILD_ROOT)/v13-storageio-policy-tsan: tests/v13_storageio_policy.cc src/persist/storage_io.h tests/v13_storageio.mk
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O1 -g1 -fno-omit-frame-pointer -no-pie $(STORAGE_SAN) -I. $< -o $@

# Instrument both writer implementations and the harness, with the ordinary
# release support objects. Keep this target independent of the server ASAN build.
V13_STORAGEIO_ASAN := -O1 -g1 -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie
V13_STORAGEIO_SUPPORT := $(filter-out %/src/persist/aof.o %/src/snapshot/snapshot.o,$(CORE_TEST_OBJ))
$(BUILD_ROOT)/v13-storageio-asan: $(V13_STORAGEIO_TEST) src/persist/aof.cc src/snapshot/snapshot.cc \
    $(wildcard src/persist/*.inc src/*/*.h) $(V13_STORAGEIO_SUPPORT)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(V13_STORAGEIO_ASAN) -I. tests/v13_storageio_unit.cc \
	    src/persist/aof.cc src/snapshot/snapshot.cc $(V13_STORAGEIO_SUPPORT) \
	    -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_STORAGEIO_WRAP)

$(BUILD_ROOT)/v13-sto2-strict: $(filter-out %/src/main.o,$(filter $(STRICT_ENGINE_ROOT)/src/%,$(STRICT_ENGINE_OBJ)))
$(BUILD_ROOT)/v13-sto2 $(BUILD_ROOT)/v13-sto2-strict: tests/v13_sto2_unit.cc $(V13_STORAGEIO_TEST) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) -I. \
	    tests/v13_sto2_unit.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm \
	    -Wl,--wrap=_Znwm,--wrap=writev,--wrap=fdatasync,--wrap=clock_gettime
