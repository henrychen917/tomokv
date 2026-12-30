# Serverless production-object witnesses. Fail each schedule independently.
.PHONY: v13-save-unit
v13-save-unit: $(BUILD_ROOT)/v13-save-unit $(BUILD_ROOT)/v13-save-db0-unit
	$(BUILD_ROOT)/v13-save-unit
	$(BUILD_ROOT)/v13-save-db0-unit

V13_SAVE_WRAP := -Wl,--wrap=clock_gettime,--wrap=pthread_mutex_trylock,--wrap=pthread_mutex_unlock \
    -Wl,--wrap=fdatasync,--wrap=write

$(BUILD_ROOT)/v13-save-unit: tests/v13_save_unit.cc tests/v13_save_fixture.h $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm \
	    $(V13_SAVE_WRAP)

# The single-database image waits for its workers in a body of its own.
$(BUILD_ROOT)/v13-save-db0-unit: tests/v13_save_unit.cc tests/v13_save_fixture.h $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< \
	    $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_SAVE_WRAP)

# Instrument the issuers, ring, writer and observer with the existing serverless TSAN rules.
build/mdbqsbr-tsan/tests/v13_save_unit.o: tests/v13_save_fixture.h
build/v13-save-tsan: build/mdbqsbr-tsan/tests/v13_save_unit.o $(MDBQSBR_TSAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $^ -o $@ $(LDLIBS) -lm $(V13_SAVE_WRAP)
