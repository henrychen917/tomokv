.PHONY: v13-b4-unit
v13-b4-unit: $(BUILD_ROOT)/v13-b4-accept
	@status=0; for case in tcp unix concurrent ties tls refuse abandon full controls; do \
		echo "B4 $$case"; $< $$case || status=1; done; exit $$status

$(BUILD_ROOT)/v13-b4-accept: tests/v13_b4_accept.cc tests/acceptbalance_unit.cc $(CORE_TEST_OBJ) $(wildcard src/core/*_b4.inc) tests/v13_b4.mk
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=recv,--wrap=epoll_ctl

.PHONY: v13-b4 v13-b4-landing v13-b4-census
v13-b4: v13-b4-unit v13-b4-landing v13-b4-census
v13-b4-landing: $(BUILD_ROOT)/v13-b4-landing
	$<
v13-b4-census:
	python3 tests/v13_b4_census_test.py

$(BUILD_ROOT)/v13-b4-landing: tests/v13_b4_landing.cc $(K0_FACTS_OBJ) src/core/accept_place.h src/core/hw_facts.h src/net/napi.h src/net/napi.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< src/net/napi.cc $(K0_FACTS_OBJ) -o $@ $(JELIBS) $(LDLIBS)
