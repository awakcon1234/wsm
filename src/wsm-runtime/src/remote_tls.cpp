// HTTPS for `wsm remote`: certificates (CNG + crypt32) and TLS connections (SChannel).
// See include/wsm/remote_tls.hpp and docs/REMOTE.md.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <bcrypt.h>
#include <subauth.h>   // UNICODE_STRING, for SCH_CREDENTIALS
#define SCHANNEL_USE_BLACKLISTS
#include <schannel.h>
#define SECURITY_WIN32
#include <security.h>
#include <sspi.h>

#include "wsm/remote_tls.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

namespace wsm::remote::tls {

// ===================================================================================== helpers

namespace {

constexpr int64_t kDay = 864000000000LL;          // FILETIME ticks
constexpr int64_t kLeafDays = 397;                // under Apple's 398 for public, 825 for private CAs
constexpr int64_t kCaDays = 3650;
constexpr int64_t kRenewDays = 30;

int64_t now_ft() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (static_cast<int64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}
FILETIME to_ft(int64_t t) { FILETIME f; f.dwLowDateTime = static_cast<DWORD>(t); f.dwHighDateTime = static_cast<DWORD>(t >> 32); return f; }
int64_t from_ft(const FILETIME& f) { return (static_cast<int64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
std::string hex(const void* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string o;
    for (size_t i = 0; i < n; ++i) { const auto c = static_cast<const uint8_t*>(p)[i]; o += d[c >> 4]; o += d[c & 15]; }
    return o;
}
std::string hresult(long v) { std::ostringstream o; o << "0x" << std::hex << static_cast<unsigned long>(v); return o.str(); }

std::string digest(LPCWSTR alg, const void* data, size_t n) {
    BCRYPT_ALG_HANDLE a = nullptr;
    if (BCryptOpenAlgorithmProvider(&a, alg, nullptr, 0) != 0) return {};
    DWORD len = 0, got = 0;
    BCryptGetProperty(a, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&len), sizeof(len), &got, 0);
    std::string out(len, '\0');
    BCryptHash(a, nullptr, 0, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(n),
               reinterpret_cast<PUCHAR>(out.data()), len);
    BCryptCloseAlgorithmProvider(a, 0);
    return out;
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
bool write_file(const fs::path& p, const std::string& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!f) return false;
    }
    return MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

// CryptEncodeObjectEx into a string.
std::string encode(LPCSTR type, const void* v) {
    DWORD n = 0;
    if (!CryptEncodeObjectEx(X509_ASN_ENCODING, type, v, 0, nullptr, nullptr, &n)) return {};
    std::string out(n, '\0');
    if (!CryptEncodeObjectEx(X509_ASN_ENCODING, type, v, 0, nullptr, out.data(), &n)) return {};
    out.resize(n);
    return out;
}

// O=WSM, CN=<cn>
std::string encode_name(const std::wstring& cn) {
    CERT_RDN_ATTR o{const_cast<LPSTR>(szOID_ORGANIZATION_NAME), CERT_RDN_UTF8_STRING,
                    {0, reinterpret_cast<BYTE*>(const_cast<wchar_t*>(L"WSM"))}};
    CERT_RDN_ATTR c{const_cast<LPSTR>(szOID_COMMON_NAME), CERT_RDN_UTF8_STRING,
                    {0, reinterpret_cast<BYTE*>(const_cast<wchar_t*>(cn.c_str()))}};
    CERT_RDN rdns[2] = {{1, &o}, {1, &c}};
    CERT_NAME_INFO info{2, rdns};
    return encode(X509_UNICODE_NAME, &info);
}

// Named after the WSM folder (two WSM folders, two CAs), spelt one way: "F:\wsm", "f:/WSM/".
std::wstring key_name(const std::string& root, const wchar_t* what) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::path(root), ec);
    if (ec) p = fs::path(root);
    std::string norm = ascii_lower(p.make_preferred().string());
    while (norm.size() > 3 && (norm.back() == '\\' || norm.back() == '/')) norm.pop_back();
    const std::string h = digest(BCRYPT_SHA256_ALGORITHM, norm.data(), norm.size());
    return std::wstring(L"WSM Remote ") + what + L" " + widen(hex(h.data(), std::min<size_t>(h.size(), 6)));
}

struct Key {
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    ~Key() { if (key) NCryptFreeObject(key); if (prov) NCryptFreeObject(prov); }
};

// Opens the persisted key, or (create) makes a new one in its place.
bool open_key(const std::wstring& name, bool create, Key& k, std::string& err) {
    SECURITY_STATUS st = NCryptOpenStorageProvider(&k.prov, MS_KEY_STORAGE_PROVIDER, 0);
    if (st != ERROR_SUCCESS) { err = "no key storage provider (" + hresult(st) + ")"; return false; }
    if (!create) return NCryptOpenKey(k.prov, &k.key, name.c_str(), 0, 0) == ERROR_SUCCESS;
    // Non-exportable (the default for a persisted key): the private key never leaves the store.
    st = NCryptCreatePersistedKey(k.prov, &k.key, BCRYPT_ECDSA_P256_ALGORITHM, name.c_str(), 0, NCRYPT_OVERWRITE_KEY_FLAG);
    if (st == ERROR_SUCCESS) st = NCryptFinalizeKey(k.key, 0);
    if (st != ERROR_SUCCESS) { err = "can't create a key (" + hresult(st) + ")"; return false; }
    return true;
}

// The key's public half, as SubjectPublicKeyInfo.
bool public_info(NCRYPT_KEY_HANDLE key, std::string& out) {
    DWORD n = 0;
    if (!CryptExportPublicKeyInfo(key, 0, X509_ASN_ENCODING, nullptr, &n)) return false;
    out.assign(n, '\0');
    if (!CryptExportPublicKeyInfo(key, 0, X509_ASN_ENCODING, reinterpret_cast<PCERT_PUBLIC_KEY_INFO>(out.data()), &n)) return false;
    return true;
}
const CERT_PUBLIC_KEY_INFO* as_info(const std::string& s) { return reinterpret_cast<const CERT_PUBLIC_KEY_INFO*>(s.data()); }

std::string key_id(const CERT_PUBLIC_KEY_INFO* pk) {   // SHA-1 of the public key bits (RFC 5280 4.2.1.2)
    return digest(BCRYPT_SHA1_ALGORITHM, pk->PublicKey.pbData, pk->PublicKey.cbData);
}

struct CertPtr {
    PCCERT_CONTEXT p = nullptr;
    CertPtr() = default;
    explicit CertPtr(const std::string& der) {
        if (!der.empty())
            p = CertCreateCertificateContext(X509_ASN_ENCODING, reinterpret_cast<const BYTE*>(der.data()), static_cast<DWORD>(der.size()));
    }
    ~CertPtr() { if (p) CertFreeCertificateContext(p); }
    CertPtr(const CertPtr&) = delete;
    CertPtr& operator=(const CertPtr&) = delete;
};

std::wstring common_name(PCCERT_CONTEXT c) {
    wchar_t buf[512] = {};
    CertGetNameStringW(c, CERT_NAME_ATTR_TYPE, 0, const_cast<char*>(szOID_COMMON_NAME), buf, 512);
    return buf;
}

// Signs a certificate. issuer_key signs; ski/aki are key identifiers.
struct CertSpec {
    std::string subject, issuer;          // encoded names
    const CERT_PUBLIC_KEY_INFO* key = nullptr;
    int64_t not_before = 0, not_after = 0;
    bool ca = false;
    std::string ski, aki;                 // aki empty: none (self-signed)
    Names names;                          // leaf: subjectAltName
    std::string computer;                 // CA: the name it may vouch for (name constraints)
};

std::string make_cert(const CertSpec& s, NCRYPT_KEY_HANDLE issuer_key, std::string& err) {
    std::vector<std::string> blobs;   // keep encoded extension values alive
    std::vector<CERT_EXTENSION> ext;
    auto add = [&](LPCSTR oid, bool critical, std::string value) {
        if (value.empty()) return false;
        blobs.push_back(std::move(value));
        ext.push_back(CERT_EXTENSION{const_cast<LPSTR>(oid), critical ? TRUE : FALSE,
                                     {static_cast<DWORD>(blobs.back().size()), reinterpret_cast<BYTE*>(blobs.back().data())}});
        return true;
    };
    blobs.reserve(16);

    CERT_BASIC_CONSTRAINTS2_INFO bc{s.ca ? TRUE : FALSE, s.ca ? TRUE : FALSE, 0};
    bool ok = add(szOID_BASIC_CONSTRAINTS2, true, encode(X509_BASIC_CONSTRAINTS2, &bc));
    BYTE usage = s.ca ? (CERT_KEY_CERT_SIGN_KEY_USAGE | CERT_CRL_SIGN_KEY_USAGE | CERT_DIGITAL_SIGNATURE_KEY_USAGE)
                      : CERT_DIGITAL_SIGNATURE_KEY_USAGE;
    CRYPT_BIT_BLOB ku{1, &usage, 0};
    ok = ok && add(szOID_KEY_USAGE, true, encode(X509_KEY_USAGE, &ku));
    CRYPT_DATA_BLOB ski{static_cast<DWORD>(s.ski.size()), reinterpret_cast<BYTE*>(const_cast<char*>(s.ski.data()))};
    ok = ok && add(szOID_SUBJECT_KEY_IDENTIFIER, false, encode(X509_OCTET_STRING, &ski));
    if (!s.aki.empty()) {
        CERT_AUTHORITY_KEY_ID2_INFO aki{};
        aki.KeyId = {static_cast<DWORD>(s.aki.size()), reinterpret_cast<BYTE*>(const_cast<char*>(s.aki.data()))};
        ok = ok && add(szOID_AUTHORITY_KEY_IDENTIFIER2, false, encode(X509_AUTHORITY_KEY_ID2, &aki));
    }

    std::vector<std::wstring> wide;
    std::vector<std::string> ipbytes;
    std::vector<CERT_ALT_NAME_ENTRY> alt;
    std::vector<CERT_GENERAL_SUBTREE> permitted;
    wide.reserve(8);
    if (s.ca) {
        // Name constraints: the CA can only vouch for this PC's names and private addresses, so
        // trusting it on a phone doesn't let it vouch for any other website.
        std::vector<std::string> dns = {"localhost", "local"};
        if (!s.computer.empty()) dns.push_back(s.computer);
        for (auto& d : dns) wide.push_back(widen(d));
        ipbytes.reserve(permitted_ranges().size());
        for (const auto& r : permitted_ranges()) ipbytes.push_back(std::string(reinterpret_cast<const char*>(r.addr), 4) +
                                                                    std::string(reinterpret_cast<const char*>(r.mask), 4));
        for (auto& w : wide) {
            CERT_GENERAL_SUBTREE t{};
            t.Base.dwAltNameChoice = CERT_ALT_NAME_DNS_NAME;
            t.Base.pwszDNSName = w.data();
            permitted.push_back(t);
        }
        for (auto& b : ipbytes) {
            CERT_GENERAL_SUBTREE t{};
            t.Base.dwAltNameChoice = CERT_ALT_NAME_IP_ADDRESS;
            t.Base.IPAddress = {8, reinterpret_cast<BYTE*>(b.data())};
            permitted.push_back(t);
        }
        CERT_NAME_CONSTRAINTS_INFO nc{static_cast<DWORD>(permitted.size()), permitted.data(), 0, nullptr};
        ok = ok && add(szOID_NAME_CONSTRAINTS, true, encode(X509_NAME_CONSTRAINTS, &nc));
    } else {
        LPSTR server_auth = const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH);
        CERT_ENHKEY_USAGE eku{1, &server_auth};
        ok = ok && add(szOID_ENHANCED_KEY_USAGE, false, encode(X509_ENHANCED_KEY_USAGE, &eku));
        for (auto& d : s.names.dns) wide.push_back(widen(d));
        for (auto& ip : s.names.ips) { uint8_t a[4]; if (parse_ipv4(ip, a)) ipbytes.push_back(std::string(reinterpret_cast<char*>(a), 4)); }
        for (auto& w : wide) {
            CERT_ALT_NAME_ENTRY e{};
            e.dwAltNameChoice = CERT_ALT_NAME_DNS_NAME;
            e.pwszDNSName = w.data();
            alt.push_back(e);
        }
        for (auto& b : ipbytes) {
            CERT_ALT_NAME_ENTRY e{};
            e.dwAltNameChoice = CERT_ALT_NAME_IP_ADDRESS;
            e.IPAddress = {4, reinterpret_cast<BYTE*>(b.data())};
            alt.push_back(e);
        }
        CERT_ALT_NAME_INFO san{static_cast<DWORD>(alt.size()), alt.data()};
        ok = ok && add(szOID_SUBJECT_ALT_NAME2, false, encode(X509_ALTERNATE_NAME, &san));
    }
    if (!ok) { err = "can't encode the certificate's extensions (" + hresult(static_cast<long>(GetLastError())) + ")"; return {}; }

    BYTE serial[16];
    BCryptGenRandom(nullptr, serial, sizeof(serial), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    serial[15] = static_cast<BYTE>((serial[15] & 0x7F) | 0x40);   // little-endian: positive, 16 bytes

    CRYPT_ALGORITHM_IDENTIFIER alg{const_cast<LPSTR>(szOID_ECDSA_SHA256), {0, nullptr}};
    CERT_INFO ci{};
    ci.dwVersion = CERT_V3;
    ci.SerialNumber = {sizeof(serial), serial};
    ci.SignatureAlgorithm = alg;
    ci.Issuer = {static_cast<DWORD>(s.issuer.size()), reinterpret_cast<BYTE*>(const_cast<char*>(s.issuer.data()))};
    ci.Subject = {static_cast<DWORD>(s.subject.size()), reinterpret_cast<BYTE*>(const_cast<char*>(s.subject.data()))};
    ci.NotBefore = to_ft(s.not_before);
    ci.NotAfter = to_ft(s.not_after);
    ci.SubjectPublicKeyInfo = *s.key;
    ci.cExtension = static_cast<DWORD>(ext.size());
    ci.rgExtension = ext.data();

    DWORD n = 0;
    if (!CryptSignAndEncodeCertificate(issuer_key, 0, X509_ASN_ENCODING, X509_CERT_TO_BE_SIGNED, &ci, &alg, nullptr, nullptr, &n)) {
        err = "can't sign the certificate (" + hresult(static_cast<long>(GetLastError())) + ")";
        return {};
    }
    std::string der(n, '\0');
    if (!CryptSignAndEncodeCertificate(issuer_key, 0, X509_ASN_ENCODING, X509_CERT_TO_BE_SIGNED, &ci, &alg, nullptr,
                                       reinterpret_cast<BYTE*>(der.data()), &n)) {
        err = "can't sign the certificate (" + hresult(static_cast<long>(GetLastError())) + ")";
        return {};
    }
    der.resize(n);
    return der;
}

Names names_in(PCCERT_CONTEXT c) {
    Names n;
    PCERT_EXTENSION e = CertFindExtension(szOID_SUBJECT_ALT_NAME2, c->pCertInfo->cExtension, c->pCertInfo->rgExtension);
    if (!e) return n;
    CERT_ALT_NAME_INFO* info = nullptr;
    DWORD len = 0;
    if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME, e->Value.pbData, e->Value.cbData, CRYPT_DECODE_ALLOC_FLAG,
                             nullptr, &info, &len))
        return n;
    for (DWORD i = 0; i < info->cAltEntry; ++i) {
        const auto& a = info->rgAltEntry[i];
        if (a.dwAltNameChoice == CERT_ALT_NAME_DNS_NAME) n.dns.push_back(narrow(a.pwszDNSName));
        else if (a.dwAltNameChoice == CERT_ALT_NAME_IP_ADDRESS && a.IPAddress.cbData == 4) {
            const BYTE* p = a.IPAddress.pbData;
            n.ips.push_back(std::to_string(p[0]) + "." + std::to_string(p[1]) + "." + std::to_string(p[2]) + "." + std::to_string(p[3]));
        }
    }
    LocalFree(info);
    std::sort(n.dns.begin(), n.dns.end());
    std::sort(n.ips.begin(), n.ips.end());
    return n;
}

std::string computer_name() {
    wchar_t buf[256] = {};
    DWORD n = 256;
    if (!GetComputerNameExW(ComputerNamePhysicalDnsHostname, buf, &n)) return {};
    const std::string s = ascii_lower(narrow(buf));
    return valid_dns_name(s) ? s : std::string();
}

std::string base64(const std::string& data) {
    DWORD n = 0;
    CryptBinaryToStringA(reinterpret_cast<const BYTE*>(data.data()), static_cast<DWORD>(data.size()),
                         CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
    std::string out(n, '\0');
    CryptBinaryToStringA(reinterpret_cast<const BYTE*>(data.data()), static_cast<DWORD>(data.size()),
                         CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &n);
    out.resize(n);
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

std::string xml_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else o += c;
    }
    return o;
}

std::string uuid_from(const std::string& seed) {
    std::string h = digest(BCRYPT_SHA256_ALGORITHM, seed.data(), seed.size());
    if (h.size() < 16) h.resize(16, '\0');
    h[6] = static_cast<char>((h[6] & 0x0F) | 0x40);
    h[8] = static_cast<char>((h[8] & 0x3F) | 0x80);
    std::string x = hex(h.data(), 16);
    for (auto& c : x) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return x.substr(0, 8) + "-" + x.substr(8, 4) + "-" + x.substr(12, 4) + "-" + x.substr(16, 4) + "-" + x.substr(20, 12);
}

} // namespace

// ===================================================================================== pure helpers

Names server_names(const std::string& computer, const std::vector<std::string>& lan_ips) {
    Names n;
    n.dns.push_back("localhost");
    const std::string pc = ascii_lower(computer);
    if (valid_dns_name(pc) && pc != "localhost") {
        n.dns.push_back(pc);
        if (pc.find('.') == std::string::npos) n.dns.push_back(pc + ".local");
    }
    n.ips.push_back("127.0.0.1");
    for (const auto& ip : lan_ips) {
        uint8_t a[4];
        if (!parse_ipv4(ip, a) || !is_permitted_ipv4(ip)) continue;
        // normalised text (no leading zeros)
        n.ips.push_back(std::to_string(a[0]) + "." + std::to_string(a[1]) + "." + std::to_string(a[2]) + "." + std::to_string(a[3]));
    }
    for (auto* v : {&n.dns, &n.ips}) {
        std::sort(v->begin(), v->end());
        v->erase(std::unique(v->begin(), v->end()), v->end());
    }
    return n;
}

std::string describe(const Names& n) {
    std::string o;
    for (size_t i = 0; i < n.dns.size(); ++i) o += (i ? "," : "") + n.dns[i];
    o += "|";
    for (size_t i = 0; i < n.ips.size(); ++i) o += (i ? "," : "") + n.ips[i];
    return o;
}

std::string pem(const std::string& der) {
    std::string b = base64(der), o = "-----BEGIN CERTIFICATE-----\n";
    for (size_t i = 0; i < b.size(); i += 64) o += b.substr(i, 64) + "\n";
    return o + "-----END CERTIFICATE-----\n";
}

std::string mobileconfig(const std::string& ca_der, const std::string& display_name) {
    const std::string name = xml_escape(display_name);
    const std::string inner = uuid_from("wsm-ca-payload:" + ca_der), outer = uuid_from("wsm-ca-profile:" + ca_der);
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
           "<plist version=\"1.0\">\n<dict>\n"
           "  <key>PayloadContent</key>\n  <array>\n    <dict>\n"
           "      <key>PayloadCertificateFileName</key><string>wsm-ca.crt</string>\n"
           "      <key>PayloadContent</key><data>" + base64(ca_der) + "</data>\n"
           "      <key>PayloadDescription</key><string>Lets this device trust the HTTPS address of WSM Remote.</string>\n"
           "      <key>PayloadDisplayName</key><string>" + name + "</string>\n"
           "      <key>PayloadIdentifier</key><string>wsm.remote.ca." + inner + "</string>\n"
           "      <key>PayloadType</key><string>com.apple.security.root</string>\n"
           "      <key>PayloadUUID</key><string>" + inner + "</string>\n"
           "      <key>PayloadVersion</key><integer>1</integer>\n"
           "    </dict>\n  </array>\n"
           "  <key>PayloadDescription</key><string>Installs the certificate of WSM Remote on this PC's network addresses.</string>\n"
           "  <key>PayloadDisplayName</key><string>" + name + "</string>\n"
           "  <key>PayloadIdentifier</key><string>wsm.remote." + outer + "</string>\n"
           "  <key>PayloadRemovalDisallowed</key><false/>\n"
           "  <key>PayloadType</key><string>Configuration</string>\n"
           "  <key>PayloadUUID</key><string>" + outer + "</string>\n"
           "  <key>PayloadVersion</key><integer>1</integer>\n"
           "</dict>\n</plist>\n";
}

// ===================================================================================== credentials

struct Credentials {
    CredHandle h{};
    bool valid = false;
    PCCERT_CONTEXT cert = nullptr;
    ~Credentials() {
        if (valid) FreeCredentialsHandle(&h);
        if (cert) CertFreeCertificateContext(cert);
    }
};

namespace {

std::shared_ptr<Credentials> make_credentials(const std::string& leaf_der, const std::wstring& key, std::string& err) {
    auto c = std::make_shared<Credentials>();
    c->cert = CertCreateCertificateContext(X509_ASN_ENCODING, reinterpret_cast<const BYTE*>(leaf_der.data()),
                                           static_cast<DWORD>(leaf_der.size()));
    if (!c->cert) { err = "bad server certificate"; return nullptr; }
    // The certificate lives in memory only; SChannel finds its private key by this name in the
    // user's key storage provider.
    CRYPT_KEY_PROV_INFO kpi{};
    kpi.pwszContainerName = const_cast<LPWSTR>(key.c_str());
    kpi.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
    kpi.dwProvType = 0;   // CNG
    kpi.dwKeySpec = 0;
    if (!CertSetCertificateContextProperty(c->cert, CERT_KEY_PROV_INFO_PROP_ID, 0, &kpi)) {
        err = "can't attach the key (" + hresult(static_cast<long>(GetLastError())) + ")";
        return nullptr;
    }
    TimeStamp expiry{};
    // TLS 1.2 and 1.3 (where Windows has it: 11 / Server 2022), nothing older.
    TLS_PARAMETERS tp{};
    tp.grbitDisabledProtocols = static_cast<DWORD>(~(SP_PROT_TLS1_2_SERVER | SP_PROT_TLS1_3_SERVER));
    SCH_CREDENTIALS sc{};
    sc.dwVersion = SCH_CREDENTIALS_VERSION;
    sc.cCreds = 1;
    sc.paCred = &c->cert;
    sc.dwFlags = SCH_USE_STRONG_CRYPTO;
    sc.cTlsParameters = 1;
    sc.pTlsParameters = &tp;
    SECURITY_STATUS st = AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_INBOUND, nullptr, &sc,
                                                   nullptr, nullptr, &c->h, &expiry);
    if (st != SEC_E_OK) {   // Windows before 10 1809: the older structure, TLS 1.2
        SCHANNEL_CRED old{};
        old.dwVersion = SCHANNEL_CRED_VERSION;
        old.cCreds = 1;
        old.paCred = &c->cert;
        old.grbitEnabledProtocols = SP_PROT_TLS1_2_SERVER;
        old.dwFlags = SCH_USE_STRONG_CRYPTO;
        st = AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_INBOUND, nullptr, &old, nullptr,
                                       nullptr, &c->h, &expiry);
    }
    if (st != SEC_E_OK) { err = "SChannel refused the certificate (" + hresult(st) + ")"; return nullptr; }
    c->valid = true;
    return c;
}

} // namespace

// ===================================================================================== Server

Server::Server() = default;
Server::~Server() = default;

bool Server::enabled() const { std::lock_guard<std::mutex> l(mu_); return creds_ != nullptr; }
std::string Server::ca_der() const { std::lock_guard<std::mutex> l(mu_); return ca_der_; }
std::string Server::ca_name() const { std::lock_guard<std::mutex> l(mu_); return ca_name_; }
std::string Server::leaf_der() const { std::lock_guard<std::mutex> l(mu_); return leaf_der_; }
Names Server::names() const { std::lock_guard<std::mutex> l(mu_); return names_; }
std::shared_ptr<Credentials> Server::credentials() const { std::lock_guard<std::mutex> l(mu_); return creds_; }

void Server::forget_keys(const std::string& root) {
    for (const wchar_t* what : {L"CA", L"TLS"}) {
        Key k;
        std::string err;
        if (open_key(key_name(root, what), false, k, err)) {
            if (NCryptDeleteKey(k.key, 0) == ERROR_SUCCESS) k.key = 0;   // freed by the delete
        }
    }
}

bool Server::init(const std::string& root, const std::vector<std::string>& lan_ips, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    root_ = root;
    computer_ = computer_name();
    const fs::path dir = fs::path(root) / "runtime" / "config";
    const std::wstring want_cn = L"WSM Remote CA (" + widen(computer_.empty() ? std::string("this PC") : computer_) + L")";

    // ---- the CA: its certificate file and its key must belong together, and be for this PC
    Key ca;
    std::string ca_der = read_file(dir / "remote-ca.crt"), ca_pub;
    bool ca_ok = false;
    if (!ca_der.empty() && open_key(key_name(root, L"CA"), false, ca, err) && public_info(ca.key, ca_pub)) {
        CertPtr c(ca_der);
        ca_ok = c.p && CertComparePublicKeyInfo(X509_ASN_ENCODING, &c.p->pCertInfo->SubjectPublicKeyInfo,
                                                const_cast<PCERT_PUBLIC_KEY_INFO>(as_info(ca_pub))) &&
                common_name(c.p) == want_cn && from_ft(c.p->pCertInfo->NotAfter) - now_ft() > kRenewDays * kDay;
    }
    bool new_ca = false;
    if (!ca_ok) {
        err.clear();
        Key fresh;
        if (!open_key(key_name(root, L"CA"), true, fresh, err) || !public_info(fresh.key, ca_pub)) {
            if (err.empty()) err = "can't read the CA key";
            return false;
        }
        CertSpec s;
        s.subject = s.issuer = encode_name(want_cn);
        s.key = as_info(ca_pub);
        s.not_before = now_ft() - kDay;
        s.not_after = now_ft() + kCaDays * kDay;
        s.ca = true;
        s.ski = key_id(s.key);
        s.computer = computer_;
        ca_der = make_cert(s, fresh.key, err);
        if (ca_der.empty()) return false;
        if (!write_file(dir / "remote-ca.crt", ca_der)) { err = "can't write remote-ca.crt"; return false; }
        std::swap(ca.prov, fresh.prov);
        std::swap(ca.key, fresh.key);
        new_ca = true;
        std::cerr << "wsm remote: made a new certificate authority, \"" << narrow(want_cn)
                  << "\": devices that should trust HTTPS need to install it (/wsm-ca.crt)\n";
    }
    ca_der_ = ca_der;
    ca_name_ = narrow(want_cn);

    // ---- the server certificate: signed by this CA, for this key and these names, not expiring
    const Names want = server_names(computer_, lan_ips);
    std::string leaf = new_ca ? std::string() : read_file(dir / "remote-tls.crt");
    bool leaf_ok = false;
    if (!leaf.empty()) {
        CertPtr c(leaf), cac(ca_der);
        Key lk;
        std::string pub;
        leaf_ok = c.p && cac.p && open_key(key_name(root, L"TLS"), false, lk, err) && public_info(lk.key, pub) &&
                  CertComparePublicKeyInfo(X509_ASN_ENCODING, &c.p->pCertInfo->SubjectPublicKeyInfo,
                                           const_cast<PCERT_PUBLIC_KEY_INFO>(as_info(pub))) &&
                  CryptVerifyCertificateSignatureEx(0, X509_ASN_ENCODING, CRYPT_VERIFY_CERT_SIGN_SUBJECT_CERT, const_cast<CERT_CONTEXT*>(c.p),
                                                    CRYPT_VERIFY_CERT_SIGN_ISSUER_CERT, const_cast<CERT_CONTEXT*>(cac.p), 0, nullptr) &&
                  names_in(c.p) == want && from_ft(c.p->pCertInfo->NotAfter) - now_ft() > kRenewDays * kDay;
        if (leaf_ok) leaf_not_after_ = from_ft(c.p->pCertInfo->NotAfter);
    }
    err.clear();
    if (leaf_ok) {
        auto creds = make_credentials(leaf, key_name(root, L"TLS"), err);
        if (!creds) return false;
        leaf_der_ = leaf;
        names_ = want;
        creds_ = creds;
        return true;
    }
    return issue_leaf(want, err);
}

// Called with mu_ held.
bool Server::issue_leaf(const Names& want, std::string& err) {
    Key ca, lk;
    std::string ca_pub, pub;
    if (!open_key(key_name(root_, L"CA"), false, ca, err)) { if (err.empty()) err = "the CA key is gone"; return false; }
    if (!open_key(key_name(root_, L"TLS"), false, lk, err)) {
        err.clear();
        if (!open_key(key_name(root_, L"TLS"), true, lk, err)) return false;
    }
    if (!public_info(ca.key, ca_pub) || !public_info(lk.key, pub)) { err = "can't read the keys"; return false; }
    CertPtr cac(ca_der_);
    if (!cac.p) { err = "bad CA certificate"; return false; }
    CertSpec s;
    s.subject = encode_name(widen(computer_.empty() ? std::string("localhost") : computer_));
    s.issuer.assign(reinterpret_cast<const char*>(cac.p->pCertInfo->Subject.pbData), cac.p->pCertInfo->Subject.cbData);
    s.key = as_info(pub);
    s.not_before = now_ft() - kDay;
    s.not_after = std::min(now_ft() + kLeafDays * kDay, from_ft(cac.p->pCertInfo->NotAfter));
    s.ski = key_id(s.key);
    s.aki = key_id(as_info(ca_pub));
    s.names = want;
    const std::string der = make_cert(s, ca.key, err);
    if (der.empty()) return false;
    auto creds = make_credentials(der, key_name(root_, L"TLS"), err);
    if (!creds) return false;
    if (!write_file(fs::path(root_) / "runtime" / "config" / "remote-tls.crt", der)) std::cerr << "wsm remote: can't save remote-tls.crt\n";
    leaf_der_ = der;
    names_ = want;
    leaf_not_after_ = s.not_after;
    creds_ = creds;
    std::cerr << "wsm remote: new HTTPS certificate for " << describe(want) << "\n";
    return true;
}

bool Server::refresh(const std::vector<std::string>& lan_ips, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    if (!creds_) return false;
    const Names want = server_names(computer_, lan_ips);
    if (want == names_ && leaf_not_after_ - now_ft() > kRenewDays * kDay) return false;
    return issue_leaf(want, err);
}

// ===================================================================================== Conn

struct Conn::Ctx {
    std::shared_ptr<Credentials> creds;
    CtxtHandle h;
    SecPkgContext_StreamSizes sizes{};
    std::string in;                  // received, not yet decrypted
    std::string plain;               // decrypted, not yet read
    size_t plain_off = 0;
    std::unique_ptr<char[]> out;     // encrypted records waiting to be sent
    size_t out_cap = 0;
    bool closed = false;             // the peer sent close_notify
    Ctx() { SecInvalidateHandle(&h); }
    ~Ctx() { if (SecIsValidHandle(&h)) DeleteSecurityContext(&h); }
};

namespace {
constexpr ULONG kAscFlags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY |
                            ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;
}

Conn::Conn(SOCKET s) : s_(s) {}
Conn::~Conn() = default;

bool Conn::send_raw(const char* p, size_t n) {
    while (n > 0) {
        const int k = ::send(s_, p, static_cast<int>(std::min<size_t>(n, 1 << 20)), 0);
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

bool Conn::accept_tls(const Server& server, std::string& err) {
    auto creds = server.credentials();
    if (!creds) { err = "HTTPS is off"; return false; }
    ctx_ = std::make_unique<Ctx>();
    ctx_->creds = std::move(creds);
    if (!handshake(true, err)) { ctx_.reset(); return false; }
    const SECURITY_STATUS st = QueryContextAttributesW(&ctx_->h, SECPKG_ATTR_STREAM_SIZES, &ctx_->sizes);
    if (st != SEC_E_OK || ctx_->sizes.cbMaximumMessage == 0) { err = "no stream sizes (" + hresult(st) + ")"; ctx_.reset(); return false; }
    return true;
}

// The handshake, or (first = false) a post-handshake message (TLS 1.3) after DecryptMessage
// returned SEC_I_RENEGOTIATE; then ctx_->in holds what it handed back.
bool Conn::handshake(bool first, std::string& err) {
    Ctx& c = *ctx_;
    bool need_read = c.in.empty();
    for (int round = 0; round < 100; ++round) {
        if (need_read) {
            char tmp[16384];
            const int k = ::recv(s_, tmp, sizeof(tmp), 0);
            if (k <= 0) { err = k == 0 ? "the client left during the handshake" : "receive failed during the handshake"; return false; }
            c.in.append(tmp, static_cast<size_t>(k));
        }
        SecBuffer inb[2] = {{static_cast<ULONG>(c.in.size()), SECBUFFER_TOKEN, c.in.data()}, {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc ind{SECBUFFER_VERSION, 2, inb};
        SecBuffer outb[2] = {{0, SECBUFFER_TOKEN, nullptr}, {0, SECBUFFER_ALERT, nullptr}};
        SecBufferDesc outd{SECBUFFER_VERSION, 2, outb};
        ULONG attrs = 0;
        TimeStamp ts{};
        const bool have = SecIsValidHandle(&c.h);
        const SECURITY_STATUS st = AcceptSecurityContext(&c.creds->h, have ? &c.h : nullptr, &ind, kAscFlags, 0,
                                                         &c.h, &outd, &attrs, &ts);
        if (st == SEC_E_INCOMPLETE_MESSAGE) {
            need_read = true;
            continue;
        }
        bool sent = true;
        if (outb[0].pvBuffer && outb[0].cbBuffer) sent = send_raw(static_cast<const char*>(outb[0].pvBuffer), outb[0].cbBuffer);
        if (outb[0].pvBuffer) FreeContextBuffer(outb[0].pvBuffer);
        if (outb[1].pvBuffer) FreeContextBuffer(outb[1].pvBuffer);
        if (inb[1].BufferType == SECBUFFER_EXTRA && inb[1].cbBuffer > 0 && inb[1].cbBuffer <= c.in.size())
            c.in.erase(0, c.in.size() - inb[1].cbBuffer);
        else
            c.in.clear();
        if (!sent) { err = "send failed during the handshake"; return false; }
        if (st == SEC_E_OK) return true;
        if (st == SEC_I_CONTINUE_NEEDED) { need_read = c.in.empty(); continue; }
        err = std::string(first ? "handshake" : "renegotiation") + " failed (" + hresult(st) + ")";
        return false;
    }
    err = "handshake did not finish";
    return false;
}

bool Conn::send_all(const void* data, size_t n) { return send_two(data, n, nullptr, 0); }

bool Conn::send_two(const void* a, size_t na, const void* b, size_t nb) {
    if (!ctx_) {
        std::lock_guard<std::mutex> l(send_mu_);
        return (na == 0 || send_raw(static_cast<const char*>(a), na)) && (nb == 0 || send_raw(static_cast<const char*>(b), nb));
    }
    std::lock_guard<std::mutex> l(send_mu_);
    Ctx& c = *ctx_;
    const size_t hdr = c.sizes.cbHeader, trl = c.sizes.cbTrailer, maxm = c.sizes.cbMaximumMessage;
    // Records are collected and sent together, up to 16 (256 KB) per send(): a frame of video
    // is one or a few send() calls, as without TLS, and the time they block still tells the
    // encoder (adaptive bitrate) how fast the connection drains.
    constexpr size_t kBatch = 16;
    const size_t total = na + nb;
    if (total == 0) return true;
    const size_t records = (total + maxm - 1) / maxm;
    const size_t need = std::min(records, kBatch) * (hdr + maxm + trl);
    if (c.out_cap < need) { c.out.reset(new char[need]); c.out_cap = need; }
    const char* pa = static_cast<const char*>(a);
    const char* pb = static_cast<const char*>(b);
    size_t left_a = na, left_b = nb, used = 0, batched = 0;
    while (left_a + left_b > 0) {
        const size_t len = std::min(maxm, left_a + left_b);
        char* rec = c.out.get() + used;
        char* body = rec + hdr;
        const size_t from_a = std::min(len, left_a);
        if (from_a) { std::memcpy(body, pa, from_a); pa += from_a; left_a -= from_a; }
        if (len > from_a) { std::memcpy(body + from_a, pb, len - from_a); pb += len - from_a; left_b -= len - from_a; }
        SecBuffer bufs[4] = {{static_cast<ULONG>(hdr), SECBUFFER_STREAM_HEADER, rec},
                             {static_cast<ULONG>(len), SECBUFFER_DATA, body},
                             {static_cast<ULONG>(trl), SECBUFFER_STREAM_TRAILER, body + len},
                             {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc d{SECBUFFER_VERSION, 4, bufs};
        if (EncryptMessage(&c.h, 0, &d, 0) != SEC_E_OK) return false;
        // The header stays in place; data and trailer follow it directly (their sizes may shrink).
        const size_t rec_len = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
        if (bufs[2].cbBuffer && static_cast<char*>(bufs[2].pvBuffer) != rec + bufs[0].cbBuffer + bufs[1].cbBuffer)
            std::memmove(rec + bufs[0].cbBuffer + bufs[1].cbBuffer, bufs[2].pvBuffer, bufs[2].cbBuffer);
        used += rec_len;
        if (++batched == kBatch) {
            if (!send_raw(c.out.get(), used)) return false;
            used = 0;
            batched = 0;
        }
    }
    return used == 0 || send_raw(c.out.get(), used);
}

int Conn::recv_some(void* data, size_t n) {
    if (n == 0) return 0;
    if (!ctx_) return ::recv(s_, static_cast<char*>(data), static_cast<int>(std::min<size_t>(n, 1 << 20)), 0);
    std::lock_guard<std::mutex> l(recv_mu_);
    Ctx& c = *ctx_;
    for (;;) {
        if (c.plain_off < c.plain.size()) {
            const size_t k = std::min(n, c.plain.size() - c.plain_off);
            std::memcpy(data, c.plain.data() + c.plain_off, k);
            c.plain_off += k;
            if (c.plain_off == c.plain.size()) { c.plain.clear(); c.plain_off = 0; }
            return static_cast<int>(k);
        }
        if (c.closed) return 0;
        if (!c.in.empty()) {
            SecBuffer b[4] = {{static_cast<ULONG>(c.in.size()), SECBUFFER_DATA, c.in.data()},
                              {0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc d{SECBUFFER_VERSION, 4, b};
            const SECURITY_STATUS st = DecryptMessage(&c.h, &d, 0, nullptr);
            if (st == SEC_E_OK || st == SEC_I_RENEGOTIATE || st == SEC_I_CONTEXT_EXPIRED) {
                std::string extra;
                for (int i = 1; i < 4; ++i) {
                    if (b[i].BufferType == SECBUFFER_DATA && b[i].cbBuffer) c.plain.assign(static_cast<char*>(b[i].pvBuffer), b[i].cbBuffer);
                    else if (b[i].BufferType == SECBUFFER_EXTRA && b[i].cbBuffer) extra.assign(static_cast<char*>(b[i].pvBuffer), b[i].cbBuffer);
                }
                c.plain_off = 0;
                c.in = std::move(extra);
                if (st == SEC_I_CONTEXT_EXPIRED) c.closed = true;   // close_notify
                if (st == SEC_I_RENEGOTIATE) {
                    // A post-handshake message (TLS 1.3 key update, ticket): the context
                    // changes, so no record may be encrypted meanwhile.
                    std::lock_guard<std::mutex> ls(send_mu_);
                    std::string err;
                    if (!handshake(false, err)) return -1;
                }
                continue;
            }
            if (st != SEC_E_INCOMPLETE_MESSAGE) return -1;
        }
        char tmp[32768];
        const int k = ::recv(s_, tmp, sizeof(tmp), 0);
        if (k <= 0) return k;
        c.in.append(tmp, static_cast<size_t>(k));
    }
}

bool Conn::recv_all(void* data, size_t n) {
    char* p = static_cast<char*>(data);
    while (n > 0) {
        const int k = recv_some(p, std::min<size_t>(n, 1 << 20));
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

void Conn::shutdown_both() { ::shutdown(s_, SD_BOTH); }

void Conn::finish() {
    if (ctx_ && SecIsValidHandle(&ctx_->h)) {
        std::lock_guard<std::mutex> l(send_mu_);
        DWORD type = SCHANNEL_SHUTDOWN;
        SecBuffer b{sizeof(type), SECBUFFER_TOKEN, &type};
        SecBufferDesc d{SECBUFFER_VERSION, 1, &b};
        if (ApplyControlToken(&ctx_->h, &d) == SEC_E_OK) {
            SecBuffer ob{0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc od{SECBUFFER_VERSION, 1, &ob};
            ULONG attrs = 0;
            TimeStamp ts{};
            const SECURITY_STATUS st = AcceptSecurityContext(&ctx_->creds->h, &ctx_->h, nullptr, kAscFlags, 0, nullptr, &od, &attrs, &ts);
            if ((st == SEC_E_OK || st == SEC_I_CONTEXT_EXPIRED) && ob.pvBuffer && ob.cbBuffer)
                send_raw(static_cast<const char*>(ob.pvBuffer), ob.cbBuffer);
            if (ob.pvBuffer) FreeContextBuffer(ob.pvBuffer);
        }
    }
    ::shutdown(s_, SD_BOTH);
}

} // namespace wsm::remote::tls
