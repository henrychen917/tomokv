# Isolated affinity/sysfs fixtures. The real kernel is used by the release restart suite.
$(BUILD_ROOT)/v13-boot-unit $(BUILD_ROOT)/v13-boot-db0-unit $(BUILD_ROOT)/v13-boot-asan $(BUILD_ROOT)/v13-boot-tsan: tests/v13_boot_unit.cc tests/v13_boot.mk $(wildcard src/*/*.h src/core/*.inc)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I. $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) \
	    $(if $(findstring asan,$@),-O1 -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer -no-pie) \
	    $(if $(findstring tsan,$@),-O1 -fsanitize=thread -no-pie) \
	    $< -o $@ -Wl,--wrap=sched_getaffinity,--wrap=fopen

$(BUILD_ROOT)/v13-boot-config11: tests/config11_unit.cc $(wildcard src/*/*.h src/core/*.inc)
	@mkdir -p $(BUILD_ROOT)/config11
	$(CXX) $(CXXFLAGS) -I. $< -o $@

# Relink the ordinary multi-DB entry with test-only observers. No hooks in the release.
boot_snapshot := _ZN4tomo19snapshot_load_ownedERKNS_16SnapshotLoadPlanERNS_6ServerERNS_9ThreadCtxERNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE
boot_increment := _ZN4tomo14aof_load_ownedERKNS_13AofReplayPlanERNS_6ServerERNS_9ThreadCtxERNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE
$(BUILD_ROOT)/v13-boot-observe: tests/v13_boot_observe.cc tests/v13_boot.mk $(OBJ) $(BUILD_ROOT)/src/core/hw_facts.o $(BUILD_ROOT)/src/core/version.o
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -DSNAPSHOT=$(boot_snapshot) -DINCREMENT=$(boot_increment) \
	    $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm \
	    -Wl,--wrap=$(boot_snapshot),--wrap=$(boot_increment),--wrap=_ZdlPvm,--wrap=_ZN4tomo20cfgfix_process_readyEv \
	    -Wl,--wrap=_ZN9tomokv_hw6detectEv,--wrap=pthread_setaffinity_np,--wrap=bind,--wrap=fsync,--wrap=io_uring_enable_rings

$(BUILD_ROOT)/v13-boot-widths: tests/v13_boot_widths.cc tests/v13_boot.mk src/cmd/serialize.cc $(wildcard src/*/*.h)
	$(CXX) $(CXXFLAGS) -I. -ffunction-sections -fdata-sections $< -o $@ -Wl,--gc-sections
