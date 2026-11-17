# Supplemental both-image negative controls. Invoke through lk-build with -j8.
include Makefile

build/atomhot-db0-always-unit build/atomhot-db0-missing-unit build/atomhot-db0-early-unit: $(ATOMHOT_DEPS) tests/atomhot_controls.mk $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 $(if $(findstring always,$@),-DTOMO_ATOMHOT_ALWAYS_WALK) $(if $(findstring missing,$@),-DTOMO_ATOMHOT_MISSING_INSTALL) $(if $(findstring early,$@),-DTOMO_ATOMHOT_EARLY_DESTROY) -I. tests/atomhot_unit.cc $(filter-out build/db0/src/main.o build/db0/src/cmd/xshard.o,$(DB0_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
