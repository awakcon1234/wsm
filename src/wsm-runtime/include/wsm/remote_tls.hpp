#pragma once
// HTTPS for `wsm remote` (docs/REMOTE.md): Windows SChannel, no other TLS library.
//
// - One port for both: the first byte a client sends tells a TLS ClientHello (0x16) from an
//   HTTP request (a letter), so http:// and https:// links work on the same port.
// - Certificates: a local root CA ("WSM Remote CA (<PC name>)", 10 years) and a server
//   certificate it signs (397 days) for localhost, 127.0.0.1, the PC's name (+ .local) and its
//   network addresses. Public parts under <root>\runtime\config (remote-ca.crt, remote-tls.crt);
//   the private keys are non-exportable ECDSA P-256 keys in the Windows user's key store
//   (Microsoft Software Key Storage Provider), named after the WSM folder. The server
//   certificate is issued again (same CA, same key) when the addresses change or it is within
//   30 days of expiring. Nothing is installed into a Windows certificate store.

#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace wsm::remote::tls {

// ------------------------------------------------------------------ pure helpers (tested)

// The first byte of a TLS connection is a handshake record (0x16); an HTTP request starts with
// a method name (a letter).
inline bool looks_like_tls(uint8_t first_byte) { return first_byte == 0x16; }

// Dotted IPv4 text to 4 bytes.
inline bool parse_ipv4(const std::string& s, uint8_t out[4]) {
    int part = 0, value = -1;
    for (size_t i = 0; i <= s.size(); ++i) {
        const char c = i < s.size() ? s[i] : '.';
        if (c >= '0' && c <= '9') {
            value = (value < 0 ? 0 : value) * 10 + (c - '0');
            if (value > 255) return false;
        } else if (c == '.') {
            if (value < 0 || part > 3) return false;
            out[part++] = static_cast<uint8_t>(value);
            value = -1;
        } else return false;
    }
    return part == 4;
}

// The address ranges the CA may issue for (its name constraints): private networks (RFC 1918),
// carrier-grade NAT / Tailscale (100.64/10) and loopback.
struct Range { uint8_t addr[4]; uint8_t mask[4]; };
inline const std::vector<Range>& permitted_ranges() {
    static const std::vector<Range> r = {
        {{10, 0, 0, 0}, {255, 0, 0, 0}},
        {{172, 16, 0, 0}, {255, 240, 0, 0}},
        {{192, 168, 0, 0}, {255, 255, 0, 0}},
        {{100, 64, 0, 0}, {255, 192, 0, 0}},
        {{127, 0, 0, 0}, {255, 0, 0, 0}},
    };
    return r;
}
inline bool is_permitted_ipv4(const std::string& ip) {
    uint8_t a[4];
    if (!parse_ipv4(ip, a)) return false;
    for (const auto& r : permitted_ranges()) {
        bool in = true;
        for (int i = 0; i < 4; ++i) in = in && (a[i] & r.mask[i]) == r.addr[i];
        if (in) return true;
    }
    return false;
}

// A host name that can go into a certificate: letters, digits and hyphens, dot-separated labels.
inline bool valid_dns_name(const std::string& n) {
    if (n.empty() || n.size() > 253 || n.front() == '.' || n.back() == '.') return false;
    size_t label = 0;
    for (size_t i = 0; i < n.size(); ++i) {
        const char c = n[i];
        if (c == '.') {
            if (label == 0 || n[i - 1] == '-') return false;
            label = 0;
            continue;
        }
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok || (label == 0 && c == '-') || ++label > 63) return false;
    }
    return n.back() != '-';
}

inline std::string ascii_lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

// The names the server certificate is for: localhost, the PC's name and name.local; 127.0.0.1
// and each network address inside the permitted ranges (a name outside them would make clients
// reject the whole certificate). Sorted, without duplicates: equal lists mean the same certificate.
struct Names {
    std::vector<std::string> dns, ips;
    bool operator==(const Names& o) const { return dns == o.dns && ips == o.ips; }
    bool operator!=(const Names& o) const { return !(*this == o); }
};
Names server_names(const std::string& computer_name, const std::vector<std::string>& lan_ips);

// "localhost,pc,pc.local|127.0.0.1,192.168.1.5": for logs and comparisons.
std::string describe(const Names& n);

// An Apple configuration profile (.mobileconfig) that installs the CA on iOS / macOS.
std::string mobileconfig(const std::string& ca_der, const std::string& display_name);

// DER to PEM ("-----BEGIN CERTIFICATE-----").
std::string pem(const std::string& der);

// ------------------------------------------------------------------ certificates + credentials

struct Credentials;   // an SChannel credentials handle for the current server certificate

class Server {
public:
    Server();
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Loads the CA and server certificate under <root>\runtime\config, making (or renewing)
    // whatever is missing, expiring or for other addresses. False (err) when TLS can't work.
    bool init(const std::string& root, const std::vector<std::string>& lan_ips, std::string& err);
    // The addresses may have changed: a new server certificate if they did, or if it expires
    // within 30 days. Returns true when it issued one (err set on failure; the old one stays).
    bool refresh(const std::vector<std::string>& lan_ips, std::string& err);

    bool enabled() const;
    std::string ca_der() const;          // the CA certificate (public), DER
    std::string ca_name() const;         // "WSM Remote CA (PC)"
    std::string leaf_der() const;
    Names names() const;                 // of the current server certificate
    std::shared_ptr<Credentials> credentials() const;

    // Deletes this root's keys from the user's key store (tests).
    static void forget_keys(const std::string& root);

private:
    bool issue_leaf(const Names& want, std::string& err);
    mutable std::mutex mu_;
    std::string root_, computer_;
    std::string ca_der_, leaf_der_, ca_name_;
    Names names_;
    int64_t leaf_not_after_ = 0;         // FILETIME ticks
    std::shared_ptr<Credentials> creds_;
};

// ------------------------------------------------------------------ connections

// A client connection: plain TCP, or TLS after accept_tls(). One thread may read while another
// writes (the WebSocket's reader and its encoder thread); writes are serialized inside.
class Conn {
public:
    explicit Conn(SOCKET s);
    ~Conn();
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;

    SOCKET socket() const { return s_; }
    bool secure() const { return ctx_ != nullptr; }

    // The server side of the TLS handshake (the ClientHello is waiting in the socket).
    bool accept_tls(const Server& server, std::string& err);

    bool send_all(const void* data, size_t n);
    // a then b, as one write (one TLS record stream: a WebSocket header and its payload).
    bool send_two(const void* a, size_t na, const void* b, size_t nb);
    // Up to n bytes: > 0 read, 0 the peer closed, < 0 an error.
    int recv_some(void* data, size_t n);
    bool recv_all(void* data, size_t n);

    // Ends both directions (wakes a blocked reader); safe from any thread.
    void shutdown_both();
    // TLS close_notify (only when no other thread uses the connection), then shutdown.
    void finish();

private:
    struct Ctx;
    bool send_raw(const char* p, size_t n);
    bool handshake(bool first, std::string& err);
    SOCKET s_;
    std::unique_ptr<Ctx> ctx_;
    std::mutex send_mu_, recv_mu_;
};

} // namespace wsm::remote::tls
