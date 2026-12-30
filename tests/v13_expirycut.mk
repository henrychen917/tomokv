# The owner driver includes xshard.cc. The deadline clock is wrapped at link time.
V13_EXPIRYCUT_DEPS := tests/v13_expirycut_unit.cc tests/fixed_window.h tests/v13_expirycut_twin.h tests/v13_execcut_twin.h tests/v13_children_owner.h $(TXNORDER_UNIT_DEPS)
V13_EXPIRYCUT_WRAP := -Wl,--wrap=clock_gettime
$(BUILD_ROOT)/v13-expirycut-unit: $(V13_EXPIRYCUT_DEPS) $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ))
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ)) -o $@ $(V13_EXPIRYCUT_WRAP) $(JELIBS) $(LDLIBS) -lm

# Every implementation object is instrumented, with the flags the mdbqsbr rows use.
# The handshake scenario runs real owner and IO threads, so it is TSAN's row.
build/v13-expirycut-asan: $(V13_EXPIRYCUT_DEPS) $(filter-out build/mdbqsbr-asan/src/cmd/xshard.o,$(MDBQSBR_ASAN_OBJ))
	$(CXX) $(MDBQSBR_FLAGS) -g0 -O0 -fsanitize=address,undefined $< $(filter-out build/mdbqsbr-asan/src/cmd/xshard.o,$(MDBQSBR_ASAN_OBJ)) -o $@ $(V13_EXPIRYCUT_WRAP) $(LDLIBS) -lm
build/v13-expirycut-tsan: $(V13_EXPIRYCUT_DEPS) $(filter-out build/mdbqsbr-tsan/src/cmd/xshard.o,$(MDBQSBR_TSAN_OBJ))
	$(CXX) $(MDBQSBR_FLAGS) -g0 -O0 -fsanitize=thread $< $(filter-out build/mdbqsbr-tsan/src/cmd/xshard.o,$(MDBQSBR_TSAN_OBJ)) -o $@ $(V13_EXPIRYCUT_WRAP) $(LDLIBS) -lm
