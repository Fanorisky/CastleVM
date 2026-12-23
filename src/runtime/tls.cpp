#include "tls.hpp"
#include <cstdlib>
#include <filesystem>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <psa/crypto.h>

namespace rook::net {
namespace {
void check(int code, const char* operation) {
    if (!code) return;
    char reason[256]{};
    mbedtls_strerror(code, reason, sizeof reason);
    throw std::runtime_error(std::string("TLS ") + operation + ": " + reason);
}
bool pending(int code) {
    return code == MBEDTLS_ERR_SSL_WANT_READ || code == MBEDTLS_ERR_SSL_WANT_WRITE;
}
std::string trustFile(const std::string& ca) {
    if (!ca.empty()) return ca;
    if (auto* env = std::getenv("SSL_CERT_FILE"); env && *env) return env;
    for (auto* file :
         {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem",
          "/etc/pki/tls/certs/ca-bundle.crt", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem"})
        if (std::filesystem::is_regular_file(file)) return file;
    throw std::runtime_error("TLS requires a CA bundle. Set SSL_CERT_FILE");
}
} // namespace

struct Credentials {
    mbedtls_entropy_context entropy{};
    mbedtls_ctr_drbg_context random{};
    mbedtls_ssl_config config{};
    mbedtls_x509_crt chain{};
    mbedtls_pk_context key{};
    Credentials() {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&random);
        mbedtls_ssl_config_init(&config);
        mbedtls_x509_crt_init(&chain);
        mbedtls_pk_init(&key);
    }
    ~Credentials() {
        mbedtls_ssl_config_free(&config);
        mbedtls_pk_free(&key);
        mbedtls_x509_crt_free(&chain);
        mbedtls_ctr_drbg_free(&random);
        mbedtls_entropy_free(&entropy);
    }
    void setup(int endpoint, const std::string& path) {
        static const auto initialized = psa_crypto_init();
        if (initialized != PSA_SUCCESS) throw std::runtime_error("TLS initialization failed");
        check(mbedtls_ctr_drbg_seed(&random, mbedtls_entropy_func, &entropy, nullptr, 0), "seed");
        check(mbedtls_ssl_config_defaults(&config, endpoint, MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT),
              "config");
        mbedtls_ssl_conf_rng(&config, mbedtls_ctr_drbg_random, &random);
        if (path.empty() || path.find('\0') != path.npos)
            throw std::runtime_error("invalid TLS certificate path");
        int parsed = mbedtls_x509_crt_parse_file(&chain, path.c_str());
        // System CA bundles may include unsupported certificate types.
        if (parsed < 0 || endpoint == MBEDTLS_SSL_IS_SERVER) check(parsed, "certificate");
        if (!chain.raw.p)
            throw std::runtime_error("TLS certificate file contained no certificates");
    }
};
std::shared_ptr<Credentials> clientCredentials(const std::string& ca) {
    auto c = std::make_shared<Credentials>();
    c->setup(MBEDTLS_SSL_IS_CLIENT, trustFile(ca));
    mbedtls_ssl_conf_authmode(&c->config, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&c->config, &c->chain, nullptr);
    return c;
}
std::shared_ptr<Credentials> serverCredentials(const std::string& chain, const std::string& key) {
    if (key.empty() || key.find('\0') != key.npos) throw std::runtime_error("invalid TLS key path");
    auto c = std::make_shared<Credentials>();
    c->setup(MBEDTLS_SSL_IS_SERVER, chain);
    check(mbedtls_pk_parse_keyfile(&c->key, key.c_str(), nullptr, mbedtls_ctr_drbg_random,
                                   &c->random),
          "private key");
    check(mbedtls_pk_check_pair(&c->chain.pk, &c->key, mbedtls_ctr_drbg_random, &c->random),
          "certificate/key mismatch");
    check(mbedtls_ssl_conf_own_cert(&c->config, &c->chain, &c->key), "server certificate");
    return c;
}

namespace {
struct Session final : Tls {
    std::shared_ptr<Credentials> credentials;
    mbedtls_ssl_context ssl{};
    Session() { mbedtls_ssl_init(&ssl); }
    ~Session() override { mbedtls_ssl_free(&ssl); }
    static int write(void* p, const unsigned char* data, size_t size) noexcept {
        try {
            int n = static_cast<Socket*>(p)->send(data, size);
            return n < 0 ? MBEDTLS_ERR_SSL_WANT_WRITE : n;
        } catch (...) {
            return MBEDTLS_ERR_NET_SEND_FAILED;
        }
    }
    static int read(void* p, unsigned char* data, size_t size) noexcept {
        try {
            int n = static_cast<Socket*>(p)->receive(data, size);
            return n < 0 ? MBEDTLS_ERR_SSL_WANT_READ : n;
        } catch (...) {
            return MBEDTLS_ERR_NET_RECV_FAILED;
        }
    }
    bool handshake() override {
        int rc = mbedtls_ssl_handshake(&ssl);
        if (pending(rc)) return false;
        check(rc, "handshake");
        return true;
    }
    int send(const unsigned char* data, size_t size) override {
        int rc = mbedtls_ssl_write(&ssl, data, size);
        if (pending(rc)) return -1;
        if (rc < 0) check(rc, "send");
        return rc;
    }
    int receive(unsigned char* data, size_t size) override {
        int rc = mbedtls_ssl_read(&ssl, data, size);
        if (pending(rc)) return -1;
        if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
        if (!rc) throw std::runtime_error("TLS peer closed without close_notify");
        if (rc < 0) check(rc, "receive");
        return rc;
    }
    bool shutdown() override {
        int rc = mbedtls_ssl_close_notify(&ssl);
        if (pending(rc)) return false;
        check(rc, "close");
        return true;
    }
};
} // namespace
std::unique_ptr<Tls> Tls::open(Socket& socket, std::shared_ptr<Credentials> config,
                               const std::string& hostname) {
    auto session = std::make_unique<Session>();
    session->credentials = std::move(config);
    check(mbedtls_ssl_setup(&session->ssl, &session->credentials->config), "session");
    if (!hostname.empty())
        check(mbedtls_ssl_set_hostname(&session->ssl, hostname.c_str()), "hostname");
    mbedtls_ssl_set_bio(&session->ssl, &socket, Session::write, Session::read, nullptr);
    return session;
}
} // namespace rook::net
