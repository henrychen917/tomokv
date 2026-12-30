// K65. Compatibility values remain visible without silently tuning the library.
#include "src/core/config.h"
#include "src/net/tls.h"
#include <openssl/ssl.h>
#include <cassert>
#include <cstdio>
#include <memory>

int main(int argc, char** argv) {
    using namespace tomo;
    assert(argc == 3);
    Config cfg;
    assert(!cfg.tls_port && !cfg.process_config_id);
    cfg.tls_cert_file = argv[1];
    cfg.tls_key_file = argv[2];
    cfg.tls_auth_clients = TlsAuthClients::No;
    std::string error;
    auto defaults = TlsContext::create(cfg, error);
    assert(defaults);
    const auto request = [&](const char* name, const char* value) {
        const int i = cfg_process_find(Slice(name));
        assert(i >= 0 && process_configs[i].compatibility);
        std::string stored;
        assert(cfg_process_normalize_value(i, Slice(value), stored, error));
        cfg_process_store(cfg, i, stored);
        assert(std::string_view(cfg_process_value(cfg, i)) == value);
        return process_configs[i].value;
    };
    request("tls-session-caching", "no");
    const auto size = request("tls-session-cache-size", "0");
    const auto timeout = request("tls-session-cache-timeout", "0");
    assert(!cfg.tls_port && cfg_process_sidecar(cfg).ignored_options == 3);
    auto requested = TlsContext::create(cfg, error);
    assert(requested);
    for (auto* ctx : {defaults->native(), requested->native()}) {
        assert(SSL_CTX_get_session_cache_mode(ctx) == SSL_SESS_CACHE_SERVER);
        assert(SSL_CTX_sess_get_cache_size(ctx) == std::stol(size));
        assert(SSL_CTX_get_timeout(ctx) == std::stol(timeout));
    }
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> library(SSL_CTX_new(TLS_server_method()),
                                                            SSL_CTX_free);
    assert(library);
    std::printf("PASS stored no/0/0, OpenSSL %ld/%ld/%ld, effective %ld/%ld/%ld\n",
                SSL_CTX_get_session_cache_mode(library.get()),
                SSL_CTX_sess_get_cache_size(library.get()), SSL_CTX_get_timeout(library.get()),
                SSL_CTX_get_session_cache_mode(requested->native()),
                SSL_CTX_sess_get_cache_size(requested->native()), SSL_CTX_get_timeout(requested->native()));
}
