# Include xshard.cc to drive real FLUSH placement, decision and collapse.
.PHONY: v13-image-unit
v13-image-unit: $(BUILD_ROOT)/v13-image-unit
	$<

V13_IMAGE_OBJECTS := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ))
$(BUILD_ROOT)/v13-image-unit: tests/v13_image_unit.cc tests/v13_save_fixture.h tests/flushfix2_fixture.h src/cmd/xshard.cc $(wildcard src/cmd/*.inc) $(V13_IMAGE_OBJECTS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(V13_IMAGE_OBJECTS) -o $@ $(JELIBS) $(LDLIBS) -lm \
	    -Wl,--wrap=fdatasync

# A load decodes into private shards and then replaces the live ones. Check those lifetimes.
build/mdbqsbr-asan/tests/v13_image_unit.o: tests/v13_save_fixture.h tests/flushfix2_fixture.h
build/v13-image-asan: build/mdbqsbr-asan/tests/v13_image_unit.o $(filter-out %/src/cmd/xshard.o,$(MDBQSBR_ASAN_OBJ))
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $^ -o $@ $(LDLIBS) -lm \
	    -Wl,--wrap=fdatasync
