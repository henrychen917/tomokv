// Feed real TLS records to the production plaintext driver without a listener.
// The BIO pair replaces the socket during the handshake, as in tlsclose2.
#include <array>
#include <memory>
#include <string>
#include <openssl/ssl.h>
#define private public
#include "src/net/tls.h"
#undef private
#include "src/core/io_loop.h"
#include <cassert>

namespace tomo {
struct CoreConcurrencyTest {
    Server srv;
    IoLoop io;
    Client c{-1};

    static SSL* connect(TlsConn& tls) {
        auto* key = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1");
        auto* cert = X509_new();
        assert(key && cert && X509_set_pubkey(cert, key));
        assert(X509_gmtime_adj(X509_getm_notBefore(cert), 0) &&
               X509_gmtime_adj(X509_getm_notAfter(cert), 3600));
        assert(X509_sign(cert, key, EVP_sha256()) > 0);
        auto* local = SSL_CTX_new(TLS_server_method());
        auto* remote = SSL_CTX_new(TLS_client_method());
        assert(local && remote && SSL_CTX_use_certificate(local, cert) == 1 &&
               SSL_CTX_use_PrivateKey(local, key) == 1);
        tls.ssl_ = SSL_new(local);
        auto* peer = SSL_new(remote);
        SSL_CTX_free(local);
        SSL_CTX_free(remote);
        X509_free(cert);
        EVP_PKEY_free(key);
        BIO *rx = nullptr, *tx = nullptr;
        assert(tls.ssl_ && peer && BIO_new_bio_pair(&rx, TlsConn::kBioBytes, &tx, TlsConn::kBioBytes));
        SSL_set_bio(tls.ssl_, rx, rx);
        SSL_set_bio(peer, tx, tx);
        SSL_set_accept_state(tls.ssl_);
        SSL_set_connect_state(peer);
        for (unsigned flight = 0; !SSL_is_init_finished(peer) || !SSL_is_init_finished(tls.ssl_); ++flight) {
            assert(flight < 8);
            // A memory handshake with no pending records cannot make progress.
            (void)SSL_do_handshake(peer);
            (void)SSL_do_handshake(tls.ssl_);
            assert(BIO_ctrl_pending(rx) || BIO_ctrl_pending(tx) ||
                   (SSL_is_init_finished(peer) && SSL_is_init_finished(tls.ssl_)));
        }
        tls.state_ = TlsConn::State::SocketUserspace;
        return peer;
    }

    void run(bool reordered) {
        Config cfg;
        cfg.shards = 16;
        cfg.key_lb = cfg.client_lb = cfg.read_local = cfg.atomic = 0;
        cfg.save.clear();
        cfg.net_io = NetIoEngine::Epoll;
        g_ring_epoll_mode = true;
        assert(srv.prepare_boot(cfg) && srv.init(cfg));
        command_bind_server(&srv);
        std::string error;
        assert(acl_initialize(srv, cfg, error));
        auto& owner = srv.thread(srv.placement().ifid_threads().front());
        assert(io.init(&srv, &owner, nullptr, 0));
        c.set_ifid_thread(owner.id());
        c.set_id(1);
        c.set_wb_slot(owner.assign_wb_slot(&c));
        auto& tls = *io.tls_slots_.emplace_back(std::make_unique<TlsConn>());
        c.set_tls_slot(0);
        std::unique_ptr<SSL, decltype(&SSL_free)> peer(connect(tls), SSL_free);
        auto visit = [&] {
            if (reordered) io.r7_visit_active_rotating<true, true, true>();
            else io.visit_active_rotating<true, true, true>();
        };
        auto& p = *pass_requests_local;
        const std::string ping = "*1\r\n$4\r\nPING\r\n";
        {
            PassRequestWindow w;
            p.used = p.allowance;
            p.fresh = true;
            for (unsigned i = 0; i < 9; ++i) {
                assert(SSL_write(peer.get(), ping.data(), ping.size()) == int(ping.size()));
                // Deliver the read edge to the same fused path as epoll.
                tls.set_poll_armed(TlsOp::WantRead, false);
                c.set_recv_armed(false);
                io.mark_active(&c);
                visit();
                // Refused, it stands in line, and everything but the turn is done.
                assert(c.recv_armed() && c.rlen() == (i + 1) * ping.size() && c.turn_due() && !c.in_active());
                assert(!c.rob().dispatch_id() && p.used == p.allowance);
            }
            visit();
            assert(!c.rob().dispatch_id());
        }
        {
            PassRequestWindow w;
            visit();
            assert(c.rob().dispatch_id() == 9 && p.used == 9);
            for (unsigned i = 0; i < 9; ++i) assert(wblat::group_end(c.rob().at(i), i) == 9);
        }
        io.active_.v.clear();
        io.turns_.clear();
        io.pending_serve_.clear();
        owner.release_wb_slot(c.wb_slot());
        pass_requests_local = nullptr;
        acl_shutdown();
        std::printf("PASS TLS records %s\n", reordered ? "r7" : "ordinary");
    }
};
}
int main(int argc, char**) {
    assert(tomo::command_registry_init(false));
    std::make_unique<tomo::CoreConcurrencyTest>()->run(argc == 2);
}
