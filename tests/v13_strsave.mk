# Private copies let the same visit counter run against the original readers.
STRSAVE := $(BUILD_ROOT)/strsave
$(STRSAVE)/%.cc: src/cmd/%.cc tests/v13_strsave_probe.py
	@mkdir -p $(@D)
	python3 -B tests/v13_strsave_probe.py $< $@
$(STRSAVE)/%.o: $(STRSAVE)/%.cc $(wildcard src/*/*.h src/*/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -Isrc/cmd -c $< -o $@
$(STRSAVE)/unit: tests/v13_strsave_unit.cc tests/v13_local_fixture.h $(STRSAVE)/t_stream.o $(STRSAVE)/t_stream_groups.o $(filter-out %/t_stream.o %/t_stream_groups.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-strsave-unit
v13-strsave-unit: $(STRSAVE)/unit
	$<

$(STRSAVE)/pace: tests/v13_strsave_pace.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-strsave-pace
v13-strsave-pace: $(STRSAVE)/pace
	$<
