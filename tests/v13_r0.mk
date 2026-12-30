# Add with -f after Makefile in a populated release tree. No product targets change.
R0_TEST_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
R0_COMMON := $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ))
R0_DB0 := $(filter-out $(BUILD_ROOT)/db0/src/main.o,$(DB0_OBJ))
R0_STRICT := $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
R0_ALL := $(BUILD_ROOT)/r0-registry $(BUILD_ROOT)/r0-registry-db0 \
          $(BUILD_ROOT)/r0-registry-strict $(BUILD_ROOT)/r0-registry-strict-db0
$(BUILD_ROOT)/r0-registry: $(filter-out %/cmd/acl.o,$(R0_COMMON))
$(BUILD_ROOT)/r0-registry-db0: $(filter-out %/cmd/acl.o,$(R0_DB0)) $(R0_COMMON)
$(BUILD_ROOT)/r0-registry-strict: $(filter-out %/cmd/acl.o,$(filter $(STRICT_ENGINE_ROOT)/src/%,$(R0_STRICT))) $(R0_COMMON)
$(BUILD_ROOT)/r0-registry-strict-db0: $(filter-out %/cmd/acl.o,$(filter $(STRICT_ENGINE_ROOT)/db0/%,$(R0_STRICT))) $(R0_COMMON)
$(R0_ALL): $(R0_TEST_DIR)v13_r0_registry.cc $(R0_TEST_DIR)v13_r0.mk
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -no-pie -I. \
	    $(if $(findstring -db0,$@),-DTOMO_SINGLE_DATABASE=1) \
	    $(if $(findstring -strict,$@),-DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict$(if $(findstring -db0,$@),_db0),$(if $(findstring -db0,$@),-Dtomo=tomo_db0)) \
	    $(R0_TEST_DIR)v13_r0_registry.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-r0-registry
v13-r0-registry: $(R0_ALL)

$(BUILD_ROOT)/r0-config: $(R0_TEST_DIR)v13_r0_config.cc $(wildcard src/*/*.h)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -I. $< -o $@

.PHONY: v13-r0-config
v13-r0-config: $(BUILD_ROOT)/r0-config

R0_LISTENERS := $(subst r0-registry,r0-listener,$(R0_ALL))
$(BUILD_ROOT)/r0-listener: $(R0_COMMON)
$(BUILD_ROOT)/r0-listener-db0: $(R0_DB0) $(R0_COMMON)
$(BUILD_ROOT)/r0-listener-strict: $(filter $(STRICT_ENGINE_ROOT)/src/%,$(R0_STRICT)) $(R0_COMMON)
$(BUILD_ROOT)/r0-listener-strict-db0: $(filter $(STRICT_ENGINE_ROOT)/db0/%,$(R0_STRICT)) $(R0_COMMON)
$(R0_LISTENERS): $(R0_TEST_DIR)v13_r0_listener.cc $(R0_TEST_DIR)v13_r0.mk
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -I. \
	    $(if $(findstring -db0,$@),-DTOMO_SINGLE_DATABASE=1) \
	    $(if $(findstring -strict,$@),-DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict$(if $(findstring -db0,$@),_db0),$(if $(findstring -db0,$@),-Dtomo=tomo_db0)) \
	    $(R0_TEST_DIR)v13_r0_listener.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm \
	    -Wl,--wrap=getrlimit,--wrap=_Znwm,--wrap=_Znam,--wrap=socket

.PHONY: v13-r0-listener
v13-r0-listener: $(R0_LISTENERS)

# Use the same release objects as the registry and listener fixtures. Never
# compile multi.inc into the test. Its code comes from the shipping xshard.o.
R0_CLOSE := $(subst r0-registry,r0-close,$(R0_ALL))
$(BUILD_ROOT)/r0-close: $(R0_COMMON)
$(BUILD_ROOT)/r0-close-db0: $(R0_DB0) $(R0_COMMON)
$(BUILD_ROOT)/r0-close-strict: $(filter $(STRICT_ENGINE_ROOT)/src/%,$(R0_STRICT)) $(R0_COMMON)
$(BUILD_ROOT)/r0-close-strict-db0: $(filter $(STRICT_ENGINE_ROOT)/db0/%,$(R0_STRICT)) $(R0_COMMON)
$(R0_CLOSE): $(R0_TEST_DIR)v13_r0_close.cc $(R0_TEST_DIR)v13_r0.mk
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -no-pie -I. \
	    $(if $(findstring -db0,$@),-DTOMO_SINGLE_DATABASE=1) \
	    $(if $(findstring -strict,$@),-DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict$(if $(findstring -db0,$@),_db0),$(if $(findstring -db0,$@),-Dtomo=tomo_db0)) \
	    $(R0_TEST_DIR)v13_r0_close.cc $(filter %.o,$^) -o $@ -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-r0-close
v13-r0-close: $(R0_CLOSE)

# Fused transport tests only, with both engines. Never add the DEBUG adapter to a shipping root.
.PHONY: v13-r0-move
v13-r0-move:
	$(MAKE) BUILD_ROOT=build/r0-move TOMO_STRICT_ENGINE_LINK=1 CXXFLAGS='$(CXXFLAGS) -DTOMO_TEST_CLIENT_MOVE' tomokv
