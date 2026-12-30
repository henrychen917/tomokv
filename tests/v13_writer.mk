# Serverless tests use the production namespaces. Only the writer unit embeds aof.cc
# to drive the private io_uring callback with deterministic submission and CQ order.
V13_LOG_DEFAULT := $(CORE_TEST_OBJ)
V13_LOG_STRICT := $(filter-out %/src/main.o,$(filter $(STRICT_ENGINE_ROOT)/src/%,$(STRICT_ENGINE_OBJ))) $(CORE_TEST_OBJ)
V13_LOG_STRICT_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict
V13_LOG_DEPS := $(wildcard src/persist/*.inc src/persist/*.h src/core/*.h) src/persist/aof.cc tests/v13_writer.mk tests/v13_writer_fixture.h
V13_WRITER_TEST := tests/v13_writer_unit.cc tests/v13_writer_cases.inc
V13_WRITER_WRAP := -Wl,--wrap=write,--wrap=writev,--wrap=ftruncate,--wrap=fdatasync,--wrap=fsync,--wrap=_Znwm \
    -Wl,--wrap=io_uring_submit_and_wait_timeout,--wrap=io_uring_submit_and_get_events
V13_WRITER_OBJ := $(filter-out $(BUILD_ROOT)/src/persist/aof.o,$(V13_LOG_DEFAULT))
V13_WRITER_STRICT_OBJ := $(filter-out $(STRICT_ENGINE_ROOT)/src/persist/aof.o,$(V13_LOG_STRICT))

V13_WRITER_UNITS := $(BUILD_ROOT)/v13-writer $(BUILD_ROOT)/v13-writer-strict
$(BUILD_ROOT)/v13-writer: $(V13_WRITER_OBJ)
$(BUILD_ROOT)/v13-writer-strict: $(V13_WRITER_STRICT_OBJ)
$(V13_WRITER_UNITS): $(V13_WRITER_TEST) $(V13_LOG_DEPS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) -I. -O1 \
	    tests/v13_writer_unit.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_WRITER_WRAP)
.PHONY: v13-writer-units
v13-writer-units: $(V13_WRITER_UNITS)
	$(BUILD_ROOT)/v13-writer
	$(BUILD_ROOT)/v13-writer-strict

# The failing-before run: the same schedules on an already built T0 tree, which is only read.
# To make one: git archive 3767180f10 Makefile src tests tools third_party, unpack it there, build tomokv.
V13_BASE_TREE ?= $(BUILD_ROOT)/t0
$(BUILD_ROOT)/v13-writer-base: $(V13_WRITER_TEST) tests/v13_writer_fixture.h
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DV13_WRITER_BASE -I$(V13_BASE_TREE) -O1 \
	    tests/v13_writer_unit.cc $(addprefix $(V13_BASE_TREE)/,$(V13_WRITER_OBJ)) \
	    -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_WRITER_WRAP)
$(BUILD_ROOT)/v13-writer-base-strict: $(V13_WRITER_TEST) tests/v13_writer_fixture.h
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DV13_WRITER_BASE $(V13_LOG_STRICT_FLAGS) -I$(V13_BASE_TREE) -O1 \
	    tests/v13_writer_unit.cc $(addprefix $(V13_BASE_TREE)/,$(V13_WRITER_STRICT_OBJ)) \
	    -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_WRITER_WRAP)

# Only the unit TU (including aof.cc) needs instrumentation. Both conflicting
# operations are in it. The linked support library never starts worker threads.
$(BUILD_ROOT)/v13-writer-tsan: private V13_WRITER_SAN := -fsanitize=thread
$(BUILD_ROOT)/v13-writer-asan: private V13_WRITER_SAN := -fsanitize=address,undefined
$(BUILD_ROOT)/v13-writer-tsan $(BUILD_ROOT)/v13-writer-asan: $(V13_WRITER_TEST) $(V13_LOG_DEPS) $(V13_WRITER_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -O1 -g1 $(V13_WRITER_SAN) -fno-omit-frame-pointer -no-pie \
	    $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_WRITER_WRAP)
