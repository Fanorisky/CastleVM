#include "tls.hpp"
#include <cstdlib>
#include <mutex>
#include <filesystem>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <psa/crypto.h>
#if defined(_WIN32)
#include <windows.h>
#include <wincrypt.h>
#endif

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
#if defined(_WIN32)
// Windows installs many of its roots only when a certificate first needs them, so it has to
// check the chain itself.
void verifyWithSystem(const mbedtls_x509_crt* chain, const std::string& host) {
    if (!chain) throw std::runtime_error("TLS certificate: the server sent none");
    struct Handles {
        HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
        PCCERT_CONTEXT leaf = nullptr;
        PCCERT_CHAIN_CONTEXT result = nullptr;
        ~Handles() {
            if (result) CertFreeCertificateChain(result);
            if (leaf) CertFreeCertificateContext(leaf);
            if (store) CertCloseStore(store, 0);
        }
    } handles;
    bool ok = handles.store;
    for (auto* item = chain; ok && item; item = item->next)
        ok = CertAddEncodedCertificateToStore(
            handles.store, X509_ASN_ENCODING, item->raw.p, DWORD(item->raw.len),
            CERT_STORE_ADD_ALWAYS, item == chain ? &handles.leaf : nullptr);
    char usage[] = szOID_PKIX_KP_SERVER_AUTH;
    LPSTR usages[] = {usage};
    CERT_CHAIN_PARA wanted{};
    wanted.cbSize = sizeof wanted;
    wanted.RequestedUsage.Usage = {1, usages};
    ok = ok && CertGetCertificateChain(nullptr, handles.leaf, nullptr, handles.store, &wanted, 0,
                                       nullptr, &handles.result);
    // The policy below may accept a chain whose issuer is missing.
    ok = ok && handles.result->TrustStatus.dwErrorStatus == CERT_TRUST_NO_ERROR;
    std::wstring name(host.begin(), host.end());
    SSL_EXTRA_CERT_CHAIN_POLICY_PARA server{};
    server.cbSize = sizeof server;
    server.dwAuthType = AUTHTYPE_SERVER;
    server.pwszServerName = name.data();
    CERT_CHAIN_POLICY_PARA policy{};
    policy.cbSize = sizeof policy;
    policy.pvExtraPolicyPara = &server;
    CERT_CHAIN_POLICY_STATUS status{};
    status.cbSize = sizeof status;
    ok = ok && CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, handles.result, &policy,
                                                &status);
    if (!ok || status.dwError)
        throw std::runtime_error("TLS certificate: Windows does not trust the server");
}
#else
struct Trust {
    mbedtls_x509_crt chain{};
    Trust() { mbedtls_x509_crt_init(&chain); }
    ~Trust() { mbedtls_x509_crt_free(&chain); }
};
// The certificates of the system. Parsing them takes longer than a frame, so every
// connection shares them.
std::shared_ptr<Trust> systemTrust() {
    static std::mutex mutex;
    static std::shared_ptr<Trust> shared;
    std::lock_guard lock(mutex);
    if (shared) return shared;
    // Android keeps one file for each certificate, and newer versions update the first folder.
    for (auto* path :
         {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem",
          "/etc/pki/tls/certs/ca-bundle.crt", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
          "/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts"}) {
        std::error_code ec;
        auto trust = std::make_shared<Trust>();
        // System CA bundles may include unsupported certificate types.
        if (std::filesystem::is_regular_file(path, ec))
            mbedtls_x509_crt_parse_file(&trust->chain, path);
        else if (std::filesystem::is_directory(path, ec))
            mbedtls_x509_crt_parse_path(&trust->chain, path);
        if (trust->chain.raw.p) return shared = trust;
    }
    throw std::runtime_error("TLS requires a CA bundle. Set SSL_CERT_FILE");
}
#endif
} // namespace

struct Credentials {
    mbedtls_entropy_context entropy{};
    mbedtls_ctr_drbg_context random{};
    mbedtls_ssl_config config{};
    mbedtls_x509_crt chain{};
    mbedtls_pk_context key{};
    bool systemChecks = false;
#if !defined(_WIN32)
    std::shared_ptr<Trust> system;
#endif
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
    void setup(int endpoint) {
        static const auto initialized = psa_crypto_init();
        if (initialized != PSA_SUCCESS) throw std::runtime_error("TLS initialization failed");
        check(mbedtls_ctr_drbg_seed(&random, mbedtls_entropy_func, &entropy, nullptr, 0), "seed");
        check(mbedtls_ssl_config_defaults(&config, endpoint, MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT),
              "config");
        mbedtls_ssl_conf_rng(&config, mbedtls_ctr_drbg_random, &random);
    }
    void load(int endpoint, const std::string& path) {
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
    c->setup(MBEDTLS_SSL_IS_CLIENT);
    const char* named = std::getenv("SSL_CERT_FILE");
    const std::string file = !ca.empty() ? ca : named ? named : "";
    mbedtls_ssl_conf_authmode(&c->config, MBEDTLS_SSL_VERIFY_REQUIRED);
    if (!file.empty()) {
        c->load(MBEDTLS_SSL_IS_CLIENT, file);
        mbedtls_ssl_conf_ca_chain(&c->config, &c->chain, nullptr);
        return c;
    }
#if defined(_WIN32)
    // The handshake keeps the certificate, and Session::handshake checks it before any use.
    c->systemChecks = true;
    mbedtls_ssl_conf_authmode(&c->config, MBEDTLS_SSL_VERIFY_OPTIONAL);
#else
    c->system = systemTrust();
    mbedtls_ssl_conf_ca_chain(&c->config, &c->system->chain, nullptr);
#endif
    return c;
}
std::shared_ptr<Credentials> serverCredentials(const std::string& chain, const std::string& key) {
    if (key.empty() || key.find('\0') != key.npos) throw std::runtime_error("invalid TLS key path");
    auto c = std::make_shared<Credentials>();
    c->setup(MBEDTLS_SSL_IS_SERVER);
    c->load(MBEDTLS_SSL_IS_SERVER, chain);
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
    std::string host;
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
#if defined(_WIN32)
        if (credentials->systemChecks) verifyWithSystem(mbedtls_ssl_get_peer_cert(&ssl), host);
#endif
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
    session->host = hostname;
    check(mbedtls_ssl_setup(&session->ssl, &session->credentials->config), "session");
    if (!hostname.empty())
        check(mbedtls_ssl_set_hostname(&session->ssl, hostname.c_str()), "hostname");
    mbedtls_ssl_set_bio(&session->ssl, &socket, Session::write, Session::read, nullptr);
    return session;
}
} // namespace rook::net
