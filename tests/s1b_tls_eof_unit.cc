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
    static void run(bool abrupt) {
        using T = CoreConcurrencyTest;
        T::Fixture<Fused> f(false);
        Client client(-1);
        f.client(client);
        auto tls = std::make_unique<TlsConn>();
        std::unique_ptr<SSL, decltype(&SSL_free)> peer(connect_tls(*tls), SSL_free);
        auto* engine = tls.get();
        f.io.tls_slots_.push_back(std::move(tls));
        client.set_tls_slot(0);
        const auto key = f.key(f.sid());
        const std::string command = "SET " + key + " accepted\r\n";
        std::string wire;
        for (unsigned i = 0; i < 65; ++i) wire += command;
        wire += "*2\r\n$4\r\nINCR\r\n$20\r\ntruncated";
        T::require(SSL_write(peer.get(), wire.data(), wire.size()) == int(wire.size()),
                   "encrypt complete pipeline and partial tail");
        if (abrupt)
            T::require(BIO_shutdown_wr(SSL_get_wbio(peer.get())) == 1,
                       "enqueue raw EOF after application data");
        else
            T::require(SSL_shutdown(peer.get()) == 0, "enqueue close_notify after application data");
#ifdef S1B_OLD_CLOSE
        // Negative control: restore teardown before the parse at the terminal read site.
        size_t available;
        char* dst = client.read_space(wire.size(), available, true);
        auto result = engine->read_plain(dst, available);
        T::require(result.op == TlsOp::Progress, "old path decrypts input");
        client.commit_read(result.bytes);
        result = engine->read_plain(dst + result.bytes, available - result.bytes);
        T::require(result.op == (abrupt ? TlsOp::Error : TlsOp::GracefulEof),
                   "old path observes terminal read");
        client.mark_closing();  // old terminal read closes admission before parsing
#else
        (void)f.io.template drive_tls<true, Fused>(&client);
#endif
        T::require(!client.closing() && engine->input_ended &&
                       f.io.receive_eof_pending(&client), "EOF preserves accepted input");
        T::require(f.server.thread(f.io_id).sig().tls_input_drains == 1,
                   "terminal TLS drain counter fires");
        f.io.receive_tls_end(&client);
        T::require(f.server.thread(f.io_id).sig().tls_input_drains == 1,
                   "terminal TLS drain counted once");
        T::require(client.in_active() && client.rob().quiesced(), "TLS input queued for active pass");
        f.io.template parse_and_dispatch<true, Fused ? kGenthreadIfidBatchOps : 0>(&client);
        T::require(client.rob().dispatch_id() > 0 && client.rpos() < client.rlen(),
                   "bounded admission leaves suffix");
        client.append_fill("+unread\r\n", 9);
        // Even a failed reply/expired timer must preserve commands beyond the ROB window.
        f.io.close_client(&client);
        T::require(!client.closing(), "transport close waits for accepted commands");
        T::require(!f.io.receive_eof_pass(0, UINT64_MAX / 2),
                   "output timeout cannot cancel accepted commands");
        T::require(!f.io.receive_eof_pass(0, UINT64_MAX / 2 + 2000),
                   "expired stalled-output grace preserves accepted commands");
        uint64_t executed = f.drain_owner();
        T::require(executed > 0, "owner executes accepted writes");
        T::require(!client.closing(), "owner work precedes connection close");
        T::require(client.rob().drain([](Op&) {}) == executed, "retire first batch");
        // Admission can finish before bounded split execution retires its suffix.
        // Continue the simulated pipeline until execution, rather than issue, is done.
        for (unsigned pass = 0; pass < 65 && executed < 65; ++pass) {
            f.io.template parse_and_dispatch<true, Fused ? kGenthreadIfidBatchOps : 0>(&client);
            const auto batch = f.drain_owner();
            T::require(batch > 0, "each pipeline pass executes accepted writes");
            executed += batch;
            T::require(client.rob().drain([](Op&) {}) == batch, "retire next batch");
        }
        T::require(executed == 65 && client.rob().quiesced(), "all accepted SETs execute");
        Op probe;
        probe.reset();
        uint32_t position = client.rpos();
        const char* error = nullptr;
        T::require(resp_parse_limited(client.rbuf(), client.rlen(), position, probe, &error,
                                     1024 * 1024, 512 * 1024 * 1024) == ParseResult::Incomplete,
                   "only truncated tail remains");
        T::require(T::command(f, client, {Slice("GET"), T::slice(key)}) ==
                       "$8\r\naccepted\r\n", "accepted writes are visible");
        // Release the synthetic receive hold; no kernel operation exists in this fixture.
        f.io.receive_eof_forget(&client);
        if (client.in_active()) { client.set_in_active(false); f.io.active_.erase(&client); }
        f.io.tls_slots_.clear();
        client.set_tls_slot(Client::kNoTlsSlot);
        f.server.thread(f.io_id).release_wb_slot(client.wb_slot());
        std::printf("PASS s1b terminal TLS ordering mode=%s db0=%u abrupt=%u executed=%llu\n",
                    Fused ? "1s" : "2s", unsigned(kSingleDatabase), unsigned(abrupt),
                    (unsigned long long)executed);
    }
};
}
int main() {
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(true),
                                       "command registry initialization");
    for (bool abrupt : {false, true}) {
        tomo::NetcmdRegression::run<false>(abrupt);
        tomo::NetcmdRegression::run<true>(abrupt);
    }
}
