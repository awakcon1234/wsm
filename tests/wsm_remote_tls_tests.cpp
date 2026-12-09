// HTTPS of `wsm remote` (remote_tls.cpp): the helpers, then certificates made in a temporary
// WSM root and a real TLS 1.3 / 1.2 connection over loopback (SChannel on both ends).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <subauth.h>
#define SCHANNEL_USE_BLACKLISTS
#include <schannel.h>
#define SECURITY_WIN32
#include <security.h>
#include <sspi.h>

#include "wsm/remote_control.hpp"
#include "wsm/remote_tls.hpp"

#include <atomic>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace wsm::remote::tls;

#define CHECK(cond) do { if (!(cond)) { std::cerr << "failed: " #cond " (line " << __LINE__ << ")\n"; return 1; } } while (0)

namespace {

bool send_raw(SOCKET s, const void* p, size_t n) {
    const char* c = static_cast<const char*>(p);
    while (n) { const int k = send(s, c, static_cast<int>(n), 0); if (k <= 0) return false; c += k; n -= k; }
    return true;
}

// A minimal SChannel client: handshake, encrypt, decrypt (with TLS 1.3 post-handshake messages).
struct Client {
    SOCKET s = INVALID_SOCKET;
    CredHandle cred{};
    CtxtHandle ctx;
    SecPkgContext_StreamSizes sizes{};
    std::string in, plain;
    static constexpr DWORD kFlags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                                    ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_MANUAL_CRED_VALIDATION;
    Client() { SecInvalidateHandle(&ctx); }
    ~Client() { if (SecIsValidHandle(&ctx)) DeleteSecurityContext(&ctx); FreeCredentialsHandle(&cred); }

    bool step(bool first) {
        for (;;) {
            SecBuffer inb[2] = {{static_cast<ULONG>(in.size()), SECBUFFER_TOKEN, in.data()}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc ind{SECBUFFER_VERSION, 2, inb};
            SecBuffer outb[1] = {{0, SECBUFFER_TOKEN, nullptr}};
            SecBufferDesc outd{SECBUFFER_VERSION, 1, outb};
            ULONG attrs = 0;
            const SECURITY_STATUS st = InitializeSecurityContextW(&cred, first ? nullptr : &ctx, const_cast<wchar_t*>(L"localhost"), kFlags, 0, 0,
                                                                  first ? nullptr : &ind, 0, &ctx, &outd, &attrs, nullptr);
            first = false;
            if (st == SEC_E_INCOMPLETE_MESSAGE) { if (!read_more()) return false; continue; }
            if (outb[0].pvBuffer) { send_raw(s, outb[0].pvBuffer, outb[0].cbBuffer); FreeContextBuffer(outb[0].pvBuffer); }
            if (inb[1].BufferType == SECBUFFER_EXTRA) in.erase(0, in.size() - inb[1].cbBuffer); else in.clear();
            if (st == SEC_E_OK) return true;
            if (st != SEC_I_CONTINUE_NEEDED) { std::cerr << "client handshake: 0x" << std::hex << st << std::dec << "\n"; return false; }
            if (in.empty() && !read_more()) return false;
        }
    }
    bool read_more() {
        char tmp[16384];
        const int k = recv(s, tmp, sizeof(tmp), 0);
        if (k <= 0) return false;
        in.append(tmp, k);
        return true;
    }
    bool connect_to(int port, bool tls13) {
        TLS_PARAMETERS tp{};
        tp.grbitDisabledProtocols = static_cast<DWORD>(~(tls13 ? SP_PROT_TLS1_3_CLIENT : SP_PROT_TLS1_2_CLIENT));
        SCH_CREDENTIALS sc{};
        sc.dwVersion = SCH_CREDENTIALS_VERSION;
        sc.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS;
        sc.cTlsParameters = 1;
        sc.pTlsParameters = &tp;
        if (AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND, nullptr, &sc, nullptr, nullptr, &cred, nullptr) != SEC_E_OK)
            return false;
        s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) return false;
        if (!step(true)) return false;
        return QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes) == SEC_E_OK;
    }
    bool write(const std::string& data) {
        for (size_t off = 0; off < data.size();) {
            const size_t len = std::min<size_t>(sizes.cbMaximumMessage, data.size() - off);
            std::string rec(sizes.cbHeader + len + sizes.cbTrailer, '\0');
            std::memcpy(&rec[sizes.cbHeader], data.data() + off, len);
            SecBuffer b[4] = {{sizes.cbHeader, SECBUFFER_STREAM_HEADER, rec.data()},
                              {static_cast<ULONG>(len), SECBUFFER_DATA, rec.data() + sizes.cbHeader},
                              {sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, rec.data() + sizes.cbHeader + len},
                              {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc d{SECBUFFER_VERSION, 4, b};
            if (EncryptMessage(&ctx, 0, &d, 0) != SEC_E_OK) return false;
            if (!send_raw(s, rec.data(), b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer)) return false;
            off += len;
        }
        return true;
    }
    // Reads until `n` plaintext bytes arrived.
    bool read(size_t n, std::string& out) {
        while (plain.size() < n) {
            if (!in.empty()) {
                SecBuffer b[4] = {{static_cast<ULONG>(in.size()), SECBUFFER_DATA, in.data()}, {}, {}, {}};
                SecBufferDesc d{SECBUFFER_VERSION, 4, b};
                const SECURITY_STATUS st = DecryptMessage(&ctx, &d, 0, nullptr);
                if (st == SEC_E_OK || st == SEC_I_RENEGOTIATE) {
                    std::string extra;
                    for (int i = 1; i < 4; ++i) {
                        if (b[i].BufferType == SECBUFFER_DATA) plain.append(static_cast<char*>(b[i].pvBuffer), b[i].cbBuffer);
                        if (b[i].BufferType == SECBUFFER_EXTRA) extra.assign(static_cast<char*>(b[i].pvBuffer), b[i].cbBuffer);
                    }
                    in = extra;
                    if (st == SEC_I_RENEGOTIATE && !step(false)) return false;   // TLS 1.3 session ticket
                    continue;
                }
                if (st != SEC_E_INCOMPLETE_MESSAGE) { std::cerr << "client decrypt: 0x" << std::hex << st << std::dec << "\n"; return false; }
            }
            if (!read_more()) return false;
        }
        out = plain.substr(0, n);
        plain.erase(0, n);
        return true;
    }
};

std::string pattern(size_t n, unsigned seed) {
    std::string s(n, '\0');
    for (size_t i = 0; i < n; ++i) { seed = seed * 1103515245u + 12345u; s[i] = static_cast<char>(seed >> 16); }
    return s;
}

} // namespace

int main() {
    // ---- one port, two protocols
    CHECK(looks_like_tls(0x16));
    CHECK(!looks_like_tls('G') && !looks_like_tls('P') && !looks_like_tls(0x80));

    // ---- wsmd's status: the network addresses are the URLs after this PC's
    namespace control = wsm::remote::control;
    CHECK(control::after_first("[\"https://127.0.0.1:1/\",\"https://10.0.0.2:1/\"]") == "[\"https://10.0.0.2:1/\"]");
    CHECK(control::after_first("[\"https://127.0.0.1:1/\"]") == "[]");
    {
        const std::string state = "{\"pid\":1,\"urls\":[\"http://a/\",\"http://b/\"],\"tls\":true,\"https_urls\":[\"https://a/\",\"https://b/\"]}";
        CHECK(control::raw_array(state, "urls") == "[\"http://a/\",\"http://b/\"]");   // not confused with https_urls
        CHECK(control::raw_array(state, "https_urls") == "[\"https://a/\",\"https://b/\"]");
        CHECK(control::boolean(state, "tls"));
    }

    // ---- addresses and names
    uint8_t a[4];
    CHECK(parse_ipv4("192.168.21.100", a) && a[0] == 192 && a[3] == 100);
    CHECK(!parse_ipv4("192.168.1", a) && !parse_ipv4("1.2.3.256", a) && !parse_ipv4("1..2.3", a) && !parse_ipv4("a.b.c.d", a));
    CHECK(is_permitted_ipv4("10.0.1.2") && is_permitted_ipv4("172.21.96.1") && is_permitted_ipv4("192.168.0.9"));
    CHECK(is_permitted_ipv4("100.101.102.103") && is_permitted_ipv4("127.0.0.1"));
    CHECK(!is_permitted_ipv4("172.32.0.1") && !is_permitted_ipv4("8.8.8.8") && !is_permitted_ipv4("100.128.0.1"));
    CHECK(valid_dns_name("legion") && valid_dns_name("my-pc.lan") && valid_dns_name("pc1"));
    CHECK(!valid_dns_name("") && !valid_dns_name("-pc") && !valid_dns_name("pc-") && !valid_dns_name("my_pc") && !valid_dns_name("a..b"));

    const Names n = server_names("LEGION", {"192.168.21.100", "10.0.1.2", "8.8.8.8", "10.0.1.2", "bogus"});
    CHECK((n.dns == std::vector<std::string>{"legion", "legion.local", "localhost"}));
    CHECK((n.ips == std::vector<std::string>{"10.0.1.2", "127.0.0.1", "192.168.21.100"}));   // no public address
    CHECK(describe(n) == "legion,legion.local,localhost|10.0.1.2,127.0.0.1,192.168.21.100");
    CHECK(server_names("legion", {"10.0.1.2", "192.168.21.100"}) == n);   // order doesn't matter
    CHECK(server_names("legion", {"10.0.1.2"}) != n);
    const Names odd = server_names("PC_WITH_UNDERSCORE", {});
    CHECK((odd.dns == std::vector<std::string>{"localhost"}) && (odd.ips == std::vector<std::string>{"127.0.0.1"}));
    CHECK(server_names("pc.corp.example", {}).dns == (std::vector<std::string>{"localhost", "pc.corp.example"}));   // no .local for an FQDN

    const std::string p = pem(std::string("\x30\x03\x02\x01\x01", 5));
    CHECK(p == "-----BEGIN CERTIFICATE-----\nMAMCAQE=\n-----END CERTIFICATE-----\n");
    const std::string mc = mobileconfig(std::string("\x30\x03\x02\x01\x01", 5), "WSM Remote CA (a&b)");
    CHECK(mc.find("<data>MAMCAQE=</data>") != std::string::npos);
    CHECK(mc.find("com.apple.security.root") != std::string::npos);
    CHECK(mc.find("WSM Remote CA (a&amp;b)") != std::string::npos);
    CHECK(mc == mobileconfig(std::string("\x30\x03\x02\x01\x01", 5), "WSM Remote CA (a&b)"));   // stable UUIDs

    // ---- certificates in a temporary root (keys named after it, deleted at the end)
    wchar_t tmpw[MAX_PATH];
    GetTempPathW(MAX_PATH, tmpw);
    const fs::path root = fs::path(tmpw) / ("wsm-tls-test-" + std::to_string(GetCurrentProcessId()));
    const std::string root_s = root.string();
    int rc = 0;
    {
        Server srv;
        std::string err;
        CHECK(srv.init(root_s, {"192.168.21.100", "8.8.8.8"}, err));
        CHECK(srv.enabled());
        CHECK(fs::exists(root / "runtime" / "config" / "remote-ca.crt") && fs::exists(root / "runtime" / "config" / "remote-tls.crt"));
        CHECK(srv.names().ips == (std::vector<std::string>{"127.0.0.1", "192.168.21.100"}));
        CHECK(srv.ca_name().rfind("WSM Remote CA (", 0) == 0);
        const std::string ca1 = srv.ca_der(), leaf1 = srv.leaf_der();
        {   // the server certificate is signed by the CA, for server authentication
            PCCERT_CONTEXT ca = CertCreateCertificateContext(X509_ASN_ENCODING, reinterpret_cast<const BYTE*>(ca1.data()), static_cast<DWORD>(ca1.size()));
            PCCERT_CONTEXT lf = CertCreateCertificateContext(X509_ASN_ENCODING, reinterpret_cast<const BYTE*>(leaf1.data()), static_cast<DWORD>(leaf1.size()));
            CHECK(ca && lf);
            CHECK(CryptVerifyCertificateSignatureEx(0, X509_ASN_ENCODING, CRYPT_VERIFY_CERT_SIGN_SUBJECT_CERT, const_cast<CERT_CONTEXT*>(lf),
                                                    CRYPT_VERIFY_CERT_SIGN_ISSUER_CERT, const_cast<CERT_CONTEXT*>(ca), 0, nullptr));
            CHECK(CertFindExtension(szOID_NAME_CONSTRAINTS, ca->pCertInfo->cExtension, ca->pCertInfo->rgExtension) != nullptr);
            CHECK(CertFindExtension(szOID_ENHANCED_KEY_USAGE, lf->pCertInfo->cExtension, lf->pCertInfo->rgExtension) != nullptr);
            FILETIME now; GetSystemTimeAsFileTime(&now);
            const auto ticks = [](const FILETIME& f) { return (static_cast<int64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
            const int64_t days = (ticks(lf->pCertInfo->NotAfter) - ticks(now)) / 864000000000LL;
            CHECK(days >= 390 && days <= 397);
            CertFreeCertificateContext(ca);
            CertFreeCertificateContext(lf);
        }

        // Same addresses: nothing to do. Another address: a new server certificate, same CA.
        CHECK(!srv.refresh({"8.8.8.8", "192.168.21.100"}, err) && err.empty());
        CHECK(srv.refresh({"192.168.21.100", "10.0.1.2"}, err));
        CHECK(srv.leaf_der() != leaf1 && srv.ca_der() == ca1);
        CHECK(srv.names().ips == (std::vector<std::string>{"10.0.1.2", "127.0.0.1", "192.168.21.100"}));

        // A second start loads what is there.
        {
            Server again;
            CHECK(again.init(root_s, {"192.168.21.100", "10.0.1.2"}, err));
            CHECK(again.ca_der() == ca1 && again.leaf_der() == srv.leaf_der());
        }

        // ---- a TLS connection: handshake, a large message each way (many records), and a
        // plain HTTP client on the same listening socket.
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        CHECK(bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && listen(ls, 8) == 0);
        int alen = sizeof(addr);
        getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &alen);
        const int port = ntohs(addr.sin_port);
        const std::string up = pattern(1 << 20, 1), down = pattern(700001, 2);
        std::atomic<int> server_ok{0};
        std::thread server([&] {
            for (int i = 0; i < 3; ++i) {
                SOCKET c = accept(ls, nullptr, nullptr);
                if (c == INVALID_SOCKET) return;
                DWORD wait = 10000;   // a failing client must not hang the test
                setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));
                Conn conn(c);
                uint8_t first = 0;
                bool ok = recv(c, reinterpret_cast<char*>(&first), 1, MSG_PEEK) == 1;
                std::string e;
                if (ok && looks_like_tls(first)) ok = conn.accept_tls(srv, e);
                else if (ok) {   // plain: answer the request line
                    char line[16] = {};
                    ok = conn.recv_all(line, 5) && std::string(line, 5) == "PING\n" && conn.send_all("PONG\n", 5);
                    if (ok) server_ok.fetch_add(1);
                    conn.finish(); closesocket(c);
                    continue;
                }
                if (!ok) { std::cerr << "server: " << e << "\n"; closesocket(c); continue; }
                std::string got(up.size(), '\0');
                ok = conn.recv_all(got.data(), got.size()) && got == up;
                const std::string head = "HDR:";
                ok = ok && conn.send_two(head.data(), head.size(), down.data(), down.size());
                if (ok) server_ok.fetch_add(1);
                conn.finish();
                closesocket(c);
            }
        });
        for (bool tls13 : {true, false}) {
            Client cl;
            if (!cl.connect_to(port, tls13)) { std::cerr << "client " << (tls13 ? "TLS 1.3" : "TLS 1.2") << " failed\n"; rc = 1; break; }
            SecPkgContext_ConnectionInfo ci{};
            QueryContextAttributesW(&cl.ctx, SECPKG_ATTR_CONNECTION_INFO, &ci);
            if (!(ci.dwProtocol & (tls13 ? SP_PROT_TLS1_3_CLIENT : SP_PROT_TLS1_2_CLIENT))) {
                std::cerr << "note: protocol 0x" << std::hex << ci.dwProtocol << std::dec << " (TLS 1.3 off on this Windows?)\n";
            }
            PCCERT_CONTEXT remote = nullptr;   // the server presented our certificate
            if (QueryContextAttributesW(&cl.ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &remote) != SEC_E_OK || !remote ||
                std::string(reinterpret_cast<const char*>(remote->pbCertEncoded), remote->cbCertEncoded) != srv.leaf_der()) { rc = 1; }
            if (remote) CertFreeCertificateContext(remote);
            std::string got;
            if (!cl.write(up) || !cl.read(4 + down.size(), got) || got != "HDR:" + down) { std::cerr << "TLS echo failed\n"; rc = 1; }
            closesocket(cl.s);
        }
        {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in a2{}; a2.sin_family = AF_INET; a2.sin_port = htons(static_cast<u_short>(port));
            inet_pton(AF_INET, "127.0.0.1", &a2.sin_addr);
            char buf[8] = {};
            if (connect(s, reinterpret_cast<sockaddr*>(&a2), sizeof(a2)) != 0 || !send_raw(s, "PING\n", 5) ||
                recv(s, buf, 5, MSG_WAITALL) != 5 || std::string(buf, 5) != "PONG\n") { std::cerr << "plain failed\n"; rc = 1; }
            closesocket(s);
        }
        if (rc) closesocket(ls);   // the server may still wait for a connection that won't come
        server.join();
        if (!rc) closesocket(ls);
        if (server_ok.load() != 3) { std::cerr << "server side: " << server_ok.load() << " of 3\n"; rc = 1; }
    }
    Server::forget_keys(root_s);
    std::error_code ec;
    fs::remove_all(root, ec);
    if (rc) return rc;
    std::cout << "remote tls tests passed\n";
    return 0;
}
