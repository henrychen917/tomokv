# Serverless admission, control publication and exact claim schedules.
F1_OBJ := $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/xshard.o,$(OBJ))
$(BUILD_ROOT)/v13-f1-unit: tests/v13_f1_unit.cc tests/v13_f1_freeze.inc tests/v13_f1_admit.inc tests/v13_f1.mk $(TXNORDER_UNIT_DEPS) $(F1_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(F1_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-f1-unit
v13-f1-unit: $(BUILD_ROOT)/v13-f1-unit
	python3 tests/v13_f1_freeze.py
	@set -e; for case in $(F1_CASES); do $< $$case; done
F1_CASES := points pause controls differ admin acl swap seal_parser seal_selection seal_local_read seal_hooks seal_point_commit seal_scatter_commit seal_registration seal_exec_commit seal_busy_commit parser scatter ack generation route broadcast load_script flush_script functions move_swap move_swap_fused room revoke geo stream freeze exec_open exec_retry retry_txn retry_flush retry_script recover_mset recover_exec MGET MSET credit EXEC DISCARD UNWATCH claims script notify zunion sintercard store cut change setup first barrier paused_move direct spill alias wide atomic aclpark flush

# Instrument the unit translation unit (real parser and xshard implementation).
# The other linked objects are from the local release build.
$(BUILD_ROOT)/v13-f1-asan: F1_SANITIZER := address
$(BUILD_ROOT)/v13-f1-tsan: F1_SANITIZER := thread
$(BUILD_ROOT)/v13-f1-asan $(BUILD_ROOT)/v13-f1-tsan: tests/v13_f1_unit.cc tests/v13_f1_freeze.inc tests/v13_f1_admit.inc tests/v13_f1.mk $(TXNORDER_UNIT_DEPS) $(F1_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 -fsanitize=$(F1_SANITIZER) -fno-omit-frame-pointer -no-pie $(JEFLAGS) -I. $< $(F1_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# O.N12 exercises the loader, registry and event release paths together.
F1_ACL_OBJ := $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/acl.o,$(OBJ))
$(BUILD_ROOT)/v13-f1-retired: tests/v13_f1_retirement.cc tests/v13_f1.mk $(TXNORDER_UNIT_DEPS) $(F1_ACL_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(F1_ACL_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Standalone O.N02 witness. Run via tests/v13_f1_climon.py to arm both stops.
$(BUILD_ROOT)/v13-f1-climon: tests/v13_f1_climon.cc tests/v13_f1.mk $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) -O0 -g $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/main.o,$(OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-f1-retired-asan: F1_SANITIZER := address
$(BUILD_ROOT)/v13-f1-retired-tsan: F1_SANITIZER := thread
$(BUILD_ROOT)/v13-f1-retired-asan $(BUILD_ROOT)/v13-f1-retired-tsan: tests/v13_f1_retirement.cc tests/v13_f1.mk $(TXNORDER_UNIT_DEPS) $(F1_ACL_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 -fsanitize=$(F1_SANITIZER) -fno-omit-frame-pointer -no-pie $(JEFLAGS) -I. $< $(F1_ACL_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
