# The production INFO handler in all four namespaces. Only realtime is frozen.
E4_DIR := $(BUILD_ROOT)/e4
E4_UNITS := $(addprefix $(E4_DIR)/,unit db0 strict strict-db0)
$(E4_DIR)/unit: $(CORE_TEST_OBJ)
$(E4_DIR)/db0: $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
$(E4_DIR)/strict: $(V13_LOG_STRICT)
$(E4_DIR)/strict-db0: $(filter-out %/src/main.o,$(filter $(STRICT_ENGINE_ROOT)/db0/%,$(STRICT_ENGINE_OBJ))) $(V13_LOG_STRICT)
$(E4_UNITS): tests/v13_e4_unit.cc tests/v13_e4.mk $(wildcard src/*/*.h src/store/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -g0 -UNDEBUG -I. \
	    $(if $(findstring strict,$(@F)),-DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1) \
	    $(if $(findstring db0,$(@F)),-DTOMO_SINGLE_DATABASE=1) \
	    -Dtomo=tomo$(if $(findstring strict,$(@F)),_strict)$(if $(findstring db0,$(@F)),_db0) \
	    tests/v13_e4_unit.cc $(filter %.o,$^) -o $@ -Wl,--wrap=clock_gettime $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e4-units
v13-e4-units: $(E4_UNITS)
	@rc=0; for test in $^; do echo $$test; $$test || rc=1; done; exit $$rc

E4_PUB := $(addprefix $(E4_DIR)/,publication publication-db0)
E4_SAN := $(foreach name,$(E4_PUB),$(name)-asan $(name)-tsan)
$(filter %db0 %db0-asan %db0-tsan,$(E4_PUB) $(E4_SAN)): src/cmd/multidb.cc
$(E4_PUB) $(E4_SAN): tests/v13_e4_publication.cc src/cmd/storesize.cc tests/v13_e4.mk \
                     $(wildcard src/*/*.h src/*/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g0 -O1 -UNDEBUG -I. -ffunction-sections -fdata-sections -no-pie \
	    $(if $(findstring db0,$(@F)),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) \
	    $(if $(filter %-asan,$@),-fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer) \
	    $(if $(filter %-tsan,$@),-fsanitize=thread -fno-omit-frame-pointer) \
	    tests/v13_e4_publication.cc $(if $(findstring db0,$(@F)),src/cmd/multidb.cc) -Wl,--gc-sections -o $@

.PHONY: v13-e4-publication v13-e4-sanitizers
v13-e4-publication: $(E4_PUB)
	@set -e; for test in $^; do echo $$test; $$test; done
v13-e4-sanitizers: $(E4_SAN)
	@set -e; for test in $^; do echo $$test; TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R $$test; done
