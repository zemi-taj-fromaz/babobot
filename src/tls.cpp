#include "tls.h"

#include <openssl/err.h>
#include <openssl/x509.h>

#include <stdexcept>

namespace babo {

SSL_CTX* TlsClient::make_ctx() {
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) throw std::runtime_error("SSL_CTX_new failed");
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
        SSL_CTX_free(ctx);
        throw std::runtime_error("SSL_CTX_set_default_verify_paths failed");
    }
    return ctx;
}

TlsClient::TlsClient(SSL_CTX* ctx, const std::string& host) {
    ssl_ = SSL_new(ctx);
    if (!ssl_) throw std::runtime_error("SSL_new failed");
    rbio_ = BIO_new(BIO_s_mem());
    wbio_ = BIO_new(BIO_s_mem());
    SSL_set_bio(ssl_, rbio_, wbio_);  // ssl_ now owns both BIOs
    SSL_set_connect_state(ssl_);
    SSL_set_tlsext_host_name(ssl_, host.c_str());  // SNI
    SSL_set1_host(ssl_, host.c_str());             // hostname verification
}

TlsClient::~TlsClient() { SSL_free(ssl_); }

void TlsClient::feed(const char* data, size_t n) { BIO_write(rbio_, data, int(n)); }

TlsClient::Hs TlsClient::handshake() {
    ERR_clear_error();
    int r = SSL_do_handshake(ssl_);
    if (r == 1) return Hs::Done;
    int e = SSL_get_error(ssl_, r);
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return Hs::InProgress;
    return Hs::Failed;
}

bool TlsClient::read(std::string& out) {
    char buf[16384];
    for (;;) {
        ERR_clear_error();
        int r = SSL_read(ssl_, buf, sizeof buf);
        if (r > 0) {
            out.append(buf, size_t(r));
            continue;
        }
        int e = SSL_get_error(ssl_, r);
        if (e == SSL_ERROR_WANT_READ) return true;  // need more ciphertext
        if (e == SSL_ERROR_ZERO_RETURN) {
            last_error_ = "peer sent close_notify";
        }
        return false;
    }
}

bool TlsClient::write(std::string_view plain) {
    while (!plain.empty()) {
        ERR_clear_error();
        int r = SSL_write(ssl_, plain.data(), int(plain.size()));
        if (r <= 0) return false;  // memory BIO never blocks, so this is a real error
        plain.remove_prefix(size_t(r));
    }
    return true;
}

std::string TlsClient::drain_out() {
    std::string s;
    char buf[16384];
    int n;
    while ((n = BIO_read(wbio_, buf, sizeof buf)) > 0) s.append(buf, size_t(n));
    return s;
}

std::string TlsClient::version() const { return SSL_get_version(ssl_); }

std::string TlsClient::cipher() const {
    const char* c = SSL_get_cipher_name(ssl_);
    return c ? c : "";
}

std::string TlsClient::error_string() {
    if (!last_error_.empty()) return last_error_;
    std::string s;
    long v = SSL_get_verify_result(ssl_);
    if (v != X509_V_OK) s = std::string("cert verify: ") + X509_verify_cert_error_string(v);
    char buf[256];
    while (unsigned long e = ERR_get_error()) {
        ERR_error_string_n(e, buf, sizeof buf);
        if (!s.empty()) s += "; ";
        s += buf;
    }
    return s.empty() ? "unknown TLS error" : s;
}

}  // namespace babo
