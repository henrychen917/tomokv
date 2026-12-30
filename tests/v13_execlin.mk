# make -j12 -f tests/v13_execlin.mk v13-execlin-unit
include Makefile
.PHONY: v13-execlin-unit
v13-execlin-unit: $(BUILD_ROOT)/v13-execlin-unit
	$<
$(BUILD_ROOT)/v13-execlin-unit: tests/v13_execlin_unit.cc tests/v13_children_owner.h tests/v13_execlin.mk $(TXNORDER_UNIT_DEPS) $(F1_OBJ)
	$(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) -I. $< $(F1_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
