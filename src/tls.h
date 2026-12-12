#pragma once

// Sans-io TLS client on top of OpenSSL memory BIOs.
//
// This class never touches a socket. The caller:
//   1. feeds ciphertext received from the network with feed()
//   2. drives the handshake / reads plaintext / writes plaintext
//   3. takes the ciphertext OpenSSL produced with drain_into() and sends it
// so the event loop stays in full control of when bytes are read and written.

#include <openssl/ssl.h>

#include <string>
#include <string_view>

namespace babo {

class TlsClient {
public:
    // One context per process: verifies the peer certificate against the
    // default CA bundle, TLS 1.2 minimum.
    static SSL_CTX* make_ctx();

    TlsClient(SSL_CTX* ctx, const std::string& host);
    ~TlsClient();
    TlsClient(const TlsClient&) = delete;
    TlsClient& operator=(const TlsClient&) = delete;

    void feed(const char* data, size_t n);

    enum class Hs { InProgress, Done, Failed };
    Hs handshake();

    // Appends all available plaintext to `out`. Returns false when the TLS
    // session ended (close_notify) or failed; see error_string().
    bool read(std::string& out);
    bool write(std::string_view plain);

    // Appends the ciphertext OpenSSL produced to `out` (no temporary string).
    void drain_into(std::string& out);

    std::string version() const;
    std::string cipher() const;
    std::string error_string();

private:
    SSL* ssl_ = nullptr;
    BIO* rbio_ = nullptr;  // network -> OpenSSL
    BIO* wbio_ = nullptr;  // OpenSSL -> network
    std::string last_error_;
};

}  // namespace babo
