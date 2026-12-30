# ORD2: serverless witness of the lost Placing -> Wounded race (tests/v13ord2_unit.cc), both engines.
#   taskset -c <cpus> make -f tests/v13ord2_fixture.mk -j24 [ENGINE=default|strict] [FLAVOR=...]
ENGINE ?= strict
include tests/v13_claims_fixture.mk
.DEFAULT_GOAL := v13ord2-unit
.PHONY: v13ord2-unit
v13ord2-unit: $(CLAIMROOT)/v13ord2-unit
$(CLAIMROOT)/tests/v13ord2_unit.o: tests/v13ord2_unit.cc tests/atomic_survivors_unit.cc $(wildcard tests/*checks.inc) src/cmd/xshard.cc $(CLAIMHDR)
	@mkdir -p $(dir $@)
	$(CXX) $(CLAIMFLAGS) -c $< -o $@
$(CLAIMROOT)/v13ord2-unit: $(CLAIMROOT)/tests/v13ord2_unit.o $(CLAIMOBJ)
	$(CXX) $(CLAIMFLAGS) $^ -o $@ $(LDLIBS) -lm
