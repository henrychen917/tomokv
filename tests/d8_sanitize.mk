# The D8 cases on an engine built entirely with ASAN and UBSAN, over the Claims fixture's objects.
#   taskset -c <cpus> make -f tests/d8_sanitize.mk -j12 FLAVOR=asan [ENGINE=strict] v13-d8-sanitized
# Standalone, like the file it includes. Not named v13_*.mk: tests/lottery_build_test.py lists those.
FLAVOR ?= asan
include tests/v13_claims_fixture.mk
$(CLAIMROOT)/v13_d8_unit.o: tests/v13_d8_unit.cc tests/v13_claims_unit.cc src/cmd/xshard.cc $(CLAIMHDR)
	@mkdir -p $(dir $@)
	$(CXX) $(CLAIMFLAGS) -c $< -o $@
$(CLAIMROOT)/v13-d8: $(CLAIMROOT)/v13_d8_unit.o $(CLAIMOBJ)
	$(CLAIMLINK)
.PHONY: v13-d8-sanitized
v13-d8-sanitized: $(CLAIMROOT)/v13-d8
	ulimit -c 0; ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 $<
