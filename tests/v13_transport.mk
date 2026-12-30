# Hand-driven IO, real socket pairs and memory TLS, no worker threads or listeners.
V13_TRANSPORT_WRAP := -Wl,--wrap=send,--wrap=recv,--wrap=sendmsg,--wrap=io_uring_register_buf_ring,--wrap=io_uring_submit
V13_TRANSPORT_HEADERS := $(wildcard src/net/*.h src/net/*.inc src/core/*.h src/core/*.inc)
build/v13-transport: $(V13_LOG_DEFAULT)
build/v13-transport-strict: $(V13_LOG_STRICT)
build/v13-transport-asan build/v13-transport-tsan: $(V13_LOG_DEFAULT)
build/v13-transport-asan: private TR_SAN := -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie
build/v13-transport-tsan: private TR_SAN := -fsanitize=thread -fno-omit-frame-pointer -no-pie
build/v13-transport build/v13-transport-strict build/v13-transport-asan build/v13-transport-tsan: tests/v13_transport_unit.cc tests/v13_transport.mk build/v13_b6_fixture.inc $(V13_TRANSPORT_HEADERS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g1 -I. -Ibuild $(TR_SAN) $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) \
	    tests/v13_transport_unit.cc $(filter %.o,$^) -o $@ $(V13_TRANSPORT_WRAP) $(JELIBS) $(LDLIBS) -lm

V13_TRANSPORT_BACKEND := -Wl,--wrap=io_uring_submit,--wrap=io_uring_submit_and_get_events,--wrap=io_uring_submit_and_wait_timeout \
                         -Wl,--wrap=epoll_wait,--wrap=epoll_pwait2,--wrap=ppoll
# Force the same ppoll symbol as the linker wrapper under ASan (glibc can emit __ppoll_chk).
build/v13-transport-backend-asan: private TR_SAN := -U_FORTIFY_SOURCE -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie
build/v13-transport-backend-tsan: private TR_SAN := -fsanitize=thread -fno-omit-frame-pointer -no-pie
build/v13-transport-backend build/v13-transport-backend-asan build/v13-transport-backend-tsan: tests/v13_transport_backend.cc tests/v13_transport.mk src/net/uring_boot.cc $(V13_TRANSPORT_HEADERS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $(TR_SAN) $< src/net/uring_boot.cc -o $@ $(V13_TRANSPORT_BACKEND) $(LDLIBS)

.PHONY: v13-transport-unit
v13-transport-unit: build/v13-transport build/v13-transport-strict build/v13-transport-backend
	@ulimit -c 0; rc=0; for binary in $^; do python3 -B tests/v13_transport_check.py $$binary || rc=1; done; exit $$rc

build/v13-transport-writer: $(V13_WRITER_OBJ)
build/v13-transport-writer-strict: $(V13_WRITER_STRICT_OBJ)
build/v13-transport-writer build/v13-transport-writer-strict: tests/v13_transport_writer.cc tests/v13_transport.mk $(V13_WRITER_TEST) $(V13_LOG_DEPS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) -I. \
	    tests/v13_transport_writer.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_WRITER_WRAP)

.PHONY: v13-transport-writer-unit
v13-transport-writer-unit: build/v13-transport-writer build/v13-transport-writer-strict
	@ulimit -c 0; set -e; for binary in $^; do $$binary; done

build/v13-transport-sessions: tests/v13_transport_sessions.cc $(V13_LOG_DEFAULT)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -UNDEBUG -I. $< $(V13_LOG_DEFAULT) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-transport-session-unit
v13-transport-session-unit: build/v13-transport-sessions
	python3 -B tests/tls.py --generate build/transport-unit-certs
	$< build/transport-unit-certs/server.crt build/transport-unit-certs/server.key
