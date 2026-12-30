# No sockets. The fixture drives the real scatter, transaction and IO interpreters.
F2_OBJ := $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/xshard.o,$(OBJ))
F2_CASES := second exec exec_age blocked unchanged disjoint surplus gate demotion barrier deadline script geometry wrap move holder self crowd342 crowd512 wide age close rlmix flush cold stale lost paused
$(BUILD_ROOT)/v13-f2-asan: F2_FLAGS := -fsanitize=address -fno-omit-frame-pointer -no-pie
$(BUILD_ROOT)/v13-f2-unit $(BUILD_ROOT)/v13-f2-asan: tests/v13_f2_unit.cc tests/v13_f2_turns.inc tests/v13_f2.mk tests/atomic_survivors_unit.cc $(TXNORDER_UNIT_DEPS) $(F2_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(F2_FLAGS) $(JEFLAGS) -I. $< $(F2_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-f2-unit
v13-f2-unit: $(BUILD_ROOT)/v13-f2-unit
	@set -e; for case in $(F2_CASES); do $< $$case; done

$(BUILD_ROOT)/v13-f2-room-asan: F2_FLAGS := -fsanitize=address -fno-omit-frame-pointer -no-pie
$(BUILD_ROOT)/v13-f2-room-tsan: F2_FLAGS := -fsanitize=thread -fno-omit-frame-pointer -no-pie
$(BUILD_ROOT)/v13-f2-room $(BUILD_ROOT)/v13-f2-room-asan $(BUILD_ROOT)/v13-f2-room-tsan: tests/v13_f2_room.cc tests/v13_f2.mk $(wildcard src/*/*.h src/core/*.inc)
	$(CXX) $(CXXFLAGS) -g1 $(F2_FLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-f2-hang: tests/v13_f2_hang.cc tests/core_concurrency_unit.cc tests/hang12_checks.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 -ffunction-sections -fdata-sections $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_MDBQSBR_TEST -I. $< $(CORE_TEST_OBJ) -Wl,--gc-sections -o $@ $(JELIBS) $(LDLIBS) -lm
