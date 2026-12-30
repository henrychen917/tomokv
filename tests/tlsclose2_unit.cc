// Terminal TLS ordering, real EOF admission and owner execution; no server or ring.
#include <array>
#include <memory>
#include <string>
#include <openssl/ssl.h>
#define private public
#include "src/net/tls.h"
#undef private
#define TOMO_CORE_CONCURRENCY_EMBED
#define TOMO_CORE_CONCURRENCY_TEST
#include "core_concurrency_unit.cc"

static bool socket_shutdown = false;
extern "C" int __wrap_shutdown(int, int) { socket_shutdown = true; return 0; }

namespace tomo {
struct NetcmdRegression {
    static SSL* connect_tls(TlsConn& server) {
        using T = CoreConcurrencyTest;
        EVP_PKEY* key = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1");
        X509* cert = X509_new();
        T::require(key && cert, "ephemeral TLS identity");
        X509_set_version(cert, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert), -60);
        X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
        T::require(X509_set_pubkey(cert, key) == 1 && X509_sign(cert, key, EVP_sha256()) > 0,
                   "sign ephemeral certificate");
        SSL_CTX* sc = SSL_CTX_new(TLS_server_method());
        SSL_CTX* cc = SSL_CTX_new(TLS_client_method());
        T::require(sc && cc && SSL_CTX_use_certificate(sc, cert) == 1 &&
                       SSL_CTX_use_PrivateKey(sc, key) == 1, "TLS contexts");
        SSL_CTX_set_max_proto_version(sc, TLS1_2_VERSION);
        SSL_CTX_set_max_proto_version(cc, TLS1_2_VERSION);
        SSL_CTX_set_verify(cc, SSL_VERIFY_NONE, nullptr);
        server.ssl_ = SSL_new(sc);
        SSL* peer = SSL_new(cc);
        SSL_CTX_free(sc); SSL_CTX_free(cc); X509_free(cert); EVP_PKEY_free(key);
        BIO *sb = nullptr, *cb = nullptr;
        T::require(server.ssl_ && peer && BIO_new_bio_pair(&sb, 65536, &cb, 65536) == 1,
                   "memory TLS transport");
        SSL_set_bio(server.ssl_, sb, sb);
        SSL_set_bio(peer, cb, cb);
        SSL_set_accept_state(server.ssl_);
        SSL_set_connect_state(peer);
        for (unsigned i = 0; i < 8 &&
             (!SSL_is_init_finished(peer) || !SSL_is_init_finished(server.ssl_)); ++i) {
            (void)SSL_do_handshake(peer);
            (void)SSL_do_handshake(server.ssl_);
        }
        T::require(SSL_is_init_finished(peer) && SSL_is_init_finished(server.ssl_),
                   "bounded in-memory TLS handshake");
        server.state_ = TlsConn::State::SocketUserspace;
        return peer;
    }

    template <bool Fused>
    static void run(const std::string& scenario) {
        using T = CoreConcurrencyTest;
        T::Fixture<Fused> f(false);
        Client client(-1);
        f.client(client);
        auto tls = std::make_unique<TlsConn>();
        std::unique_ptr<SSL, decltype(&SSL_free)> peer(connect_tls(*tls), SSL_free);
        auto* engine = tls.get();
        f.io.tls_slots_.push_back(std::move(tls));
        client.set_tls_slot(0);
        if (scenario == "alert") {
            T::require(SSL_shutdown(peer.get()) == 0, "peer sends close_notify");
            char byte;
            T::require(engine->read_plain(&byte, 1).op == TlsOp::GracefulEof,
                       "server receives close_notify");
            std::string error;
            T::require(engine->install_memory_bio(error), "memory BIO egress");
            engine->state_ = TlsConn::State::MemoryUserspace;
            // Model only the userspace SQ: no ring setup, socket or kernel submission.
            unsigned head = 0;
            std::array<io_uring_sqe, 8> entries{};
            auto* ring = f.io.ring_.raw();
            ring->sq.khead = &head;
            ring->sq.ring_entries = entries.size();
            ring->sq.ring_mask = entries.size() - 1;
            ring->sq.sqes = entries.data();
            std::atomic<uint8_t> armed{0};
            f.io.wb_.bind(&f.io.ring_, nullptr, [](void*, int32_t, const char*) {},
                         nullptr, [](void*, Client&, Op&) {}, &armed, nullptr,
                         [](void*, Client&) { return false; }, &f.io.cached_now_s_,
                         &f.server.thread(f.io_id).sig());
            f.io.receive_tls_end(&client);
            T::require(f.io.receive_eof_pass(0, 1), "EOF initiates close");
            T::require(client.closing() && client.send_inflight() && ring->sq.sqe_tail == 1,
                       "close_notify send is prepared");
            T::require(!socket_shutdown, "close_notify send precedes socket shutdown");
            T::require(f.server.txn_counter(TxnCounter::TlsShutdownDrains) == 1,
                       "alert drain counted once");
            const auto& send = entries[0];
            T::require(send.opcode == IORING_OP_SEND && send.len > 0,
                       "prepared ciphertext send");
            BIO* input = BIO_new(BIO_s_mem());
            BIO* output = BIO_new(BIO_s_mem());
            BIO_write(input, reinterpret_cast<const void*>(send.addr), send.len);
            SSL_set_bio(peer.get(), input, output);
            T::require(SSL_shutdown(peer.get()) == 1 &&
                       (SSL_get_shutdown(peer.get()) & SSL_RECEIVED_SHUTDOWN),
                       "last server record decrypts as close_notify");
            client.set_recv_armed(true);  // keep stack fixture behind a synthetic lifetime pin
            f.io.wb_.on_tls_send_complete(client, *engine, send.len);
            f.io.close_client(&client, true);
            ring->sq = {};
        } else if (scenario == "reset") {
            // An orderly close on the memory BIO (QUIT behind replies) whose peer resets while a
            // record is in flight. The failed send was taken for the last flight of a close that
            // had already given up the transport: the record was dropped, its hold stayed, and the
            // next record aborted the server in Client::hold_tls (audit finding NET.2).
            std::string error;
            T::require(engine->install_memory_bio(error), "memory BIO egress");
            engine->state_ = TlsConn::State::MemoryUserspace;
            unsigned head = 0;
            std::array<io_uring_sqe, 8> entries{};
            auto* ring = f.io.ring_.raw();
            ring->sq.khead = &head;
            ring->sq.ring_entries = entries.size();
            ring->sq.ring_mask = entries.size() - 1;
            ring->sq.sqes = entries.data();
            std::atomic<uint8_t> armed{0};
            f.io.wb_.bind(&f.io.ring_, nullptr, [](void*, int32_t, const char*) {},
                         nullptr, [](void*, Client&, Op&) {}, &armed, nullptr,
                         [](void*, Client&) { return false; }, &f.io.cached_now_s_,
                         &f.server.thread(f.io_id).sig());
            auto& wb = f.io.wb_;
            const std::string replies(3 * SSL3_RT_MAX_PLAIN_LENGTH, 'r');  // three records
            client.append_buf_segment(replies.data(), replies.size());
            client.mark_closing();  // after its replies: every byte is still owed
            T::require(wb.template pump_tls<false>(client, *engine) && client.send_inflight() &&
                           ring->sq.sqe_tail == 1 && entries[0].opcode == IORING_OP_SEND,
                       "the first record is in flight");
            T::require(engine->output_pending() && client.staged_output_bytes() == replies.size(),
                       "a record in the BIO still counts as output");
            const auto aborts = wb.stats().peer_aborts;
            T::require(!wb.on_tls_send_complete(client, *engine, -ECONNRESET),
                       "a reset ends an orderly close that still owes replies");
            T::require(wb.stats().peer_aborts == aborts + 1 && !wb.stats().send_errors,
                       "the lost replies are one peer abort, no send error");
            // The caller closes on that answer, and the close makes the transport a lost one. The
            // record is still in the BIO, so the next visit offers it once more.
            client.mark_closing(Client::CloseCause::Lost);
            T::require(wb.template pump_tls<false>(client, *engine) && client.send_inflight() &&
                           ring->sq.sqe_tail == 2, "the record of a lost transport is offered again");
            T::require(wb.on_tls_send_complete(client, *engine, -EPIPE) &&
                           wb.stats().peer_aborts == aborts + 1 && !wb.stats().send_errors,
                       "a lost transport drops the record without a second error");
            T::require(!engine->output_pending() &&
                           client.staged_output_bytes() == client.buffered_output_bytes(),
                       "dropping a record ends its hold");
            T::require(!wb.template pump_tls<false>(client, *engine) && !client.send_inflight() &&
                           !engine->output_pending() && ring->sq.sqe_tail == 2,
                       "a lost transport takes no further plaintext");
            // A hold that some drain left behind is replaced by the next record's, never fatal.
            client.hold_tls(7);
            client.hold_tls(9);
            T::require(client.staged_output_bytes() == client.buffered_output_bytes() + 9,
                       "a new hold replaces a stale one");
            client.finish_tls();
            wb.teardown(client);
            T::require(client.nothing_to_write(), "teardown returns the unsent replies");
            ring->sq = {};
        } else {
            const std::string wire = scenario == "query"
                ? "*2\r\n$4\r\nECHO\r\n$1048577\r\n" + std::string(1048577, 'x') + "\r\nPING\r\n"
                : scenario == "kill" ? "SET tlsclose2:held value\r\nPING\r\n"
                : scenario == "empty" ? "*0\r\n\r\nPING\r\n" : "PING\r\n";
            size_t available;
            char* dst = client.read_space(wire.size(), available, true);
            memcpy(dst, wire.data(), wire.size());
            client.commit_read(wire.size());
            f.io.receive_tls_end(&client);
            client.set_send_inflight(true);  // synthetic transport pin, no kernel operation
            if (scenario == "limit") {
                ClientOutputBufferLimits limits{};
                limits.normal.hard_bytes = 8;
                f.server.set_client_output_buffer_limits(limits);
                const std::string output(output_limit::kUncounted + 9, 'x');  // the first 16 KB are free
                client.append_fill(output.data(), output.size());
                T::require(f.io.client_obuf_check(&client, true), "hard limit fires");
                f.io.client_obuf_check(&client, true);
                T::require(f.server.client_output_buffer_limit_disconnections() == 1,
                           "one output-limit disconnect per connection");
                T::require(client.closing(), "output limit overrides input drain");
            } else if (scenario == "query") {
                f.io.client_query_buffer_limit_ = 1024 * 1024;  // legal CONFIG minimum, lowered after EOF
                f.io.template parse_and_dispatch<true, Fused ? kGenthreadIfidBatchOps : 0>(&client);
                T::require(client.closing(), "query limit overrides drain without retry spin");
            } else if (scenario == "empty") {
                // Buffered parsing can be paused while the ordinary EOF timer runs.
                client.append_fill("unread", 6);
                (void)f.io.receive_eof_pass(0, 1);
                (void)f.io.receive_eof_pass(0, 2000);
                T::require(!client.closing(), "empty frame cannot hide complete suffix");
                T::require(f.server.txn_counter(TxnCounter::TlsEmptyDrainGuards) > 0,
                           "empty frame cannot hide complete suffix: require the drain guard");
            } else {
                f.server.thread(f.io_id).add_client(&client);
                if (scenario == "kill") {
                    command_client_connected(&client, "memory:1", "memory:2", false, 0);
                    f.server.climon_set_pause(f.io.cached_now_ms_ + 60000, Server::kPauseWrite);
                    f.io.climon_refresh_armed();
                    f.io.template parse_and_dispatch<true, Fused ? kGenthreadIfidBatchOps : 0>(&client);
                    T::require(client.has_frame() && client.frame_size() == client.rpos() &&
                               client.rob().quiesced(),
                               "WRITE pause holds complete input before issue in both modes");
                    T::require(!f.io.receive_eof_pass(0, 1) && !client.closing(),
                               "paused complete input retains TLS drain");
                    PubSubEvent event;
                    event.kind = PubSubEventKind::ClientKillRequest;
                    event.origin_io = f.io_id;
                    event.caller_id = 2;
                    f.io.climon_handle_client_request(event);
                    T::require(f.io.pubsub_local_events_.size() == 1 &&
                                   f.io.pubsub_local_events_[0]->count == 1,
                               "KILL counts paused TLS victim once");
                    for (auto* result : f.io.pubsub_local_events_) delete result;
                    f.io.pubsub_local_events_.clear();
                } else {
                    f.server.set_timeout(1);
                    f.io.cached_now_s_ = 10;
                    f.io.client_cron_pass(1);
                }
                T::require(client.closing(), "administrative close overrides drain");
                f.server.thread(f.io_id).remove_client(&client);
            }
        }
        if (scenario != "alert" && scenario != "empty" && scenario != "reset")
            T::require(f.server.txn_counter(TxnCounter::TlsForcedCloses) == 1,
                       "forced TLS close counted once");
        if (scenario == "kill") command_client_disconnected(&client);
        f.io.receive_eof_forget(&client);
        if (client.in_active()) { client.set_in_active(false); f.io.active_.erase(&client); }
        f.io.tls_slots_.clear();
        client.set_tls_slot(Client::kNoTlsSlot);
        f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
        std::printf("PASS tlsclose2 %s mode=%s db0=%u\n", scenario.c_str(),
                    Fused ? "1s" : "2s", unsigned(kSingleDatabase));
    }
};
}
int main(int argc, char** argv) {
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(true), "registry");
    const std::string scenario = argc > 1 ? argv[1] : "alert";
    tomo::NetcmdRegression::run<true>(scenario);
}
