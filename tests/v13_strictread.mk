# Share the existing strict owner fixture's layouts, pass_requests and Lua.
V13_STRICTREAD_ROOT := build/strictplumb/fixtures/release
V13_STRICTREAD_OBJ := $(filter-out src/core/pass_requests.cc src/cmd/xshard.cc,$(MDBQSBR_SRC))
V13_STRICTREAD_OBJ := $(V13_STRICTREAD_OBJ:%.cc=$(V13_STRICTREAD_ROOT)/%.o) $(LUA_HELPER_SRC:%.c=$(V13_STRICTREAD_ROOT)/%.o) $(V13_STRICTREAD_ROOT)/atomic-pass_requests.o
V13_STRICTREAD_FLAGS = $(FIXFLAGS) -g0 -O0
ifneq ($(filter tests/strictplumb_fixture.mk,$(MAKEFILE_LIST)),)
build/v13-strictread-unit: tests/v13_strictread_unit.cc $(TXNORDER_UNIT_DEPS) $(V13_STRICTREAD_OBJ)
	$(CXX) $(V13_STRICTREAD_FLAGS) $< $(V13_STRICTREAD_OBJ) -o $@ $(LDLIBS) -lm
else
.PHONY: v13-strictread-owners
build/v13-strictread-unit: v13-strictread-owners
v13-strictread-owners:
	$(MAKE) -f tests/strictplumb_fixture.mk build/v13-strictread-unit
endif
