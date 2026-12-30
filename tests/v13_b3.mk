B3_HEADERS := $(wildcard src/core/*.h src/core/*.inc src/net/*.h src/net/*.inc)
B3_FLAGS := -UNDEBUG -fno-access-control -ffunction-sections -I. -Wl,--gc-sections
$(BUILD_ROOT)/v13-b3: tests/v13_b3_unit.cc $(B3_HEADERS) tests/v13_b3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(B3_FLAGS) $< -o $@ $(LDLIBS)
.PHONY: v13-b3
v13-b3: $(BUILD_ROOT)/v13-b3
	@ulimit -c 0; $<

$(BUILD_ROOT)/v13-b3-room: tests/v13_b3_room.cc src/net/uring_boot.cc $(B3_HEADERS) tests/v13_b3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(B3_FLAGS) $< src/net/uring_boot.cc -o $@ $(LDLIBS)
.PHONY: v13-b3-room
v13-b3-room: $(BUILD_ROOT)/v13-b3-room
	@ulimit -c 0; $<

B3_EVENTS := space long pause seal eof barrier credit push stale controls hint refill expiry transfer refused-long native
$(BUILD_ROOT)/v13-b3-io: tests/v13_b3_io.cc tests/v13_b1_walk.cc $(CORE_TEST_OBJ) $(B3_HEADERS) tests/v13_b3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) $(B3_FLAGS) $< $(CORE_TEST_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-b3-io
v13-b3-io: $(BUILD_ROOT)/v13-b3-io
	@ulimit -c 0; set -e; for event in $(B3_EVENTS); do $< $$event; $< $$event r7; done

# Build the owner sampler and its grouped caller together under TSAN.
B3_WAVE_OBJ := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ))
$(BUILD_ROOT)/v13-b3-wave: tests/v13_b3_wave.cc src/cmd/xshard.cc src/cmd/scatter_engine.inc $(B3_WAVE_OBJ) $(B3_HEADERS) tests/v13_b3.mk
	$(CXX) $(CXXFLAGS) -O1 -g1 $(JEFLAGS) -UNDEBUG -I. -fsanitize=thread -fno-omit-frame-pointer -no-pie $< $(B3_WAVE_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-b3-wave
v13-b3-wave: $(BUILD_ROOT)/v13-b3-wave
	@ulimit -c 0; TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R $<
