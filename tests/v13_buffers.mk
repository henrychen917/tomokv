# buffers unit targets.
.PHONY: v13-buffers-units
v13-buffers-units: build/v13-buffers-unit build/v13-buffers-paths
	ulimit -c 0; build/v13-buffers-unit && build/v13-buffers-paths

build/v13_buffers_narrow.inc: tests/v13_buffers_narrow.py src/net/conn.h
	@mkdir -p build
	python3 $< > $@.tmp && mv $@.tmp $@

build/v13-buffers-unit: tests/v13_buffers_unit.cc build/v13_buffers_narrow.inc $(CORE_TEST_OBJ) tests/v13_buffers.mk
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -Ibuild -Isrc/net $< $(CORE_TEST_OBJ) -o $@ \
	    -Wl,--wrap=malloc,--wrap=realloc,--wrap=sdallocx,--wrap=_ZnamSt11align_val_t \
	    -Wl,--wrap=_ZnamSt11align_val_tRKSt9nothrow_t $(JELIBS) $(LDLIBS) -lm

build/v13-buffers-paths: tests/v13_buffers_paths.cc $(CORE_TEST_OBJ) tests/v13_buffers.mk
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ \
	    -Wl,--wrap=malloc,--wrap=realloc,--wrap=_Znwm,--wrap=sdallocx,--wrap=_ZnamSt11align_val_t \
	    -Wl,--wrap=_ZnamSt11align_val_tRKSt9nothrow_t,--wrap=io_uring_register_buf_ring \
	    $(JELIBS) $(LDLIBS) -lm
