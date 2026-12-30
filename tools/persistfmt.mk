# Build-only scheduling twin, using the selected arm's production objects.
# Pass PERSISTFMT_OBJECTS and PERSISTFMT_AOF for the unmodified PRE arm.
PERSISTFMT_OBJECTS ?= build
PERSISTFMT_AOF ?= src/persist/aof.cc
PERSISTFMT_SCHEDULE ?= build/persistfmt/scheduled
$(PERSISTFMT_SCHEDULE)/aof.cc: tools/persistfmt_schedule.py tools/source_tokens.py tools/source_anchors.json $(PERSISTFMT_AOF)
	python3 tools/persistfmt_schedule.py $(PERSISTFMT_AOF) $@
# The production object is built again when any header changes. So must these be.
$(PERSISTFMT_SCHEDULE)/aof.o: $(PERSISTFMT_SCHEDULE)/aof.cc $(PERSISTFMT_OBJECTS)/src/persist/aof.o
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -Isrc/persist -I. -c $< -o $@
$(PERSISTFMT_SCHEDULE)/db0-aof.o: $(PERSISTFMT_SCHEDULE)/aof.cc $(PERSISTFMT_OBJECTS)/db0/src/persist/aof.o
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -Isrc/persist -I. -c $< -o $@
PERSISTFMT_LINK = $(filter-out $(BUILD_ROOT)/src/persist/aof.o $(BUILD_ROOT)/db0/src/persist/aof.o,$(DB0_OBJ) $(DB0_SERVER_ONLY_OBJ) $(OBJ) $(SERVER_ONLY_OBJ))
$(PERSISTFMT_SCHEDULE)/tomokv: $(PERSISTFMT_SCHEDULE)/aof.o $(PERSISTFMT_SCHEDULE)/db0-aof.o $(patsubst $(BUILD_ROOT)/%,$(PERSISTFMT_OBJECTS)/%,$(PERSISTFMT_LINK)) | $(STRICT_ENGINE_LDSCRIPT)
	$(CXX) $(CXXFLAGS) $^ -o $@ -Wl,--wrap=main $(STRICT_ENGINE_LAYOUT) $(JELIBS) $(LDLIBS) -lm
