# Claims of transactions and scripts. Included by the Makefile; also usable alone with -f.
#   v13-claims-units   claim schedules on the production sources, both engines, with their controls
#   v13-claims-model   the claim-liveness models of ORD2 and of all claim rules, with their controls
#   build/v13-claims-unit   the same schedules on the server's own objects, for the gate; no controls
.PHONY: v13-claims-units v13-claims-model
V13_CLAIMS_OBJ := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ))
$(BUILD_ROOT)/v13-claims-unit: tests/v13_claims_unit.cc tests/fixed_window.h $(V13_CLAIMS_OBJ) $(wildcard src/*/*.h src/*/*.inc) Makefile
	$(CXX) $(filter-out -O2 -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(V13_CLAIMS_OBJ) -o $@ -Wl,--wrap=clock_gettime $(JELIBS) $(LDLIBS) -lm
v13-claims-units:
	$(MAKE) -f tests/v13_claims_fixture.mk ENGINE=default v13-claims-check
	$(MAKE) -f tests/v13_claims_fixture.mk ENGINE=strict v13-claims-check
CLAIMSMODEL_OUT ?= build/v13claims
v13-claims-model:
	python3 -B tests/claimlive_ord2.py --out $(CLAIMSMODEL_OUT)/ord2
	python3 -B tests/claimlive_claims.py --out $(CLAIMSMODEL_OUT)/claims

$(BUILD_ROOT)/v13-key-table-unit: tests/v13_key_table_unit.cc src/cmd/txn_key_table.h src/cmd/txn_key_queue.h src/cmd/txn_key_name.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

.PHONY: v13-absent-model
v13-absent-model:
	python3 -B tests/v13_absent_model.py
