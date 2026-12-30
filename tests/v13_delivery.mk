# Serverless peer lanes and home publication. Run each case separately.
build/v13-delivery-unit: tests/v13_delivery_unit.cc tests/v13_delivery.mk $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm \
	  -Wl,--wrap=_ZN4tomo18command_glob_matchENS_5SliceES0_b,--wrap=memcmp
build/pubsub-room-unit: tests/pubsub_room_unit.cc src/core/pubsub_event.h tests/v13_delivery.mk
	$(CXX) $(CXXFLAGS) -I. $< -o $@

.PHONY: v13-delivery-unit
v13-delivery-unit: build/v13-delivery-unit build/pubsub-room-unit
	build/pubsub-room-unit
	@set -e; for mode in room marker patterns pressure monitor invalidations; do timeout 60s $< $$mode; done
