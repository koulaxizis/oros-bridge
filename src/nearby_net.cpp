// The HTTP client of files nearby (0.19.0, DESIGN decision 26): plain HTTP
// over a socket, and HTTPS to LocalSend devices, whose certificates are their
// own (self-signed): the check is that the certificate's SHA-256 is the
// fingerprint the device announced. Windows: WinHTTP. Linux and macOS:
// libcurl, loaded at run time like the updater's; the certificate comes from
// CURLINFO_CERTINFO on the first request and its public key is pinned
// (CURLOPT_PINNEDPUBLICKEY) for the uploads that follow.
#include "nearby.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include "base64.h"
#include "nearby_sock.h"
#include "sha256.h"
#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#include <winhttp.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <cerrno>
#endif

namespace ob {
namespace nearby {

namespace sock {
sock_t connectTcp(const std::string& ip, int port, int ms) {
  startup();
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(uint16_t(port));
  if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1) return kBad;
  sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kBad) return kBad;
#ifdef _WIN32
  u_long nb = 1;
  ioctlsocket(s, FIONBIO, &nb);
  int c = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
  if (c != 0) {
    fd_set w, e;
    FD_ZERO(&w); FD_ZERO(&e);
    FD_SET(s, &w); FD_SET(s, &e);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    if (select(0, nullptr, &w, &e, &tv) != 1 || FD_ISSET(s, &e)) { closeSock(s); return kBad; }
  }
  nb = 0;
  ioctlsocket(s, FIONBIO, &nb);
#else
  int fl = fcntl(s, F_GETFL, 0);
  fcntl(s, F_SETFL, fl | O_NONBLOCK);
  int c = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
  if (c != 0) {
    if (errno != EINPROGRESS) { closeSock(s); return kBad; }
    pollfd p{s, POLLOUT, 0};
    if (poll(&p, 1, ms) != 1) { closeSock(s); return kBad; }
    int e = 0;
    socklen_t el = sizeof e;
    getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &el);
    if (e != 0) { closeSock(s); return kBad; }
  }
  fcntl(s, F_SETFL, fl);
#endif
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
  return s;
}
}  // namespace sock

namespace net {

constexpr size_t kMaxReply = 1 << 20;

std::string sha256Hex(const uint8_t* p, size_t n) {
  Sha256 h;
  h.update(p, n);
  auto d = h.finish();
  static const char* x = "0123456789abcdef";
  std::string s;
  for (auto b : d) { s += x[b >> 4]; s += x[b & 15]; }
  return s;
}

static std::string normFp(const std::string& f) {
  std::string s;
  for (char c : f) {
    if (c == ':' || c == ' ') continue;
    s += char(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

static std::string spkiPin(const std::vector<uint8_t>& der) {
  std::vector<uint8_t> k;
  if (!spkiOf(der, k)) return "";
  Sha256 h;
  h.update(k.data(), k.size());
  auto d = h.finish();
  return base64Encode(d.data(), d.size());
}

// DER: tag, length (short or long form), value.
static bool tlv(const std::vector<uint8_t>& b, size_t at, size_t end, uint8_t& tag, size_t& start, size_t& len) {
  if (at + 2 > end) return false;
  tag = b[at];
  size_t l = b[at + 1], p = at + 2;
  if (l & 0x80) {
    size_t n = l & 0x7f;
    if (n == 0 || n > 4 || p + n > end) return false;
    l = 0;
    for (size_t i = 0; i < n; i++) l = l << 8 | b[p + i];
    p += n;
  }
  if (p + l > end) return false;
  start = p;
  len = l;
  return true;
}

bool spkiOf(const std::vector<uint8_t>& der, std::vector<uint8_t>& spki) {
  uint8_t tag;
  size_t s, l;
  if (!tlv(der, 0, der.size(), tag, s, l) || tag != 0x30) return false;           // Certificate
  size_t certEnd = s + l;
  if (!tlv(der, s, certEnd, tag, s, l) || tag != 0x30) return false;              // tbsCertificate
  size_t at = s, end = s + l;
  int field = 0;
  while (at < end) {
    size_t vs, vl;
    if (!tlv(der, at, end, tag, vs, vl)) return false;
    size_t next = vs + vl;
    if (field == 0 && tag == 0xA0) { at = next; continue; }   // [0] version
    // serial, signature, issuer, validity, subject, subjectPublicKeyInfo
    if (field == 5) {
      if (tag != 0x30) return false;
      spki.assign(der.begin() + long(at), der.begin() + long(next));
      return true;
    }
    field++;
    at = next;
  }
  return false;
}

// ---------- plain HTTP ----------
static bool readReply(sock::sock_t s, Reply& out, std::string& err) {
  std::string buf;
  char tmp[16384];
  size_t headEnd = std::string::npos;
  long long need = -1;
  bool chunked = false;
  for (;;) {
    if (headEnd == std::string::npos) {
      headEnd = buf.find("\r\n\r\n");
      if (headEnd != std::string::npos) {
        std::string head = buf.substr(0, headEnd);
        if (head.compare(0, 5, "HTTP/") != 0) { err = "bad answer"; return false; }
        auto sp = head.find(' ');
        out.status = sp == std::string::npos ? 0 : std::atoi(head.c_str() + sp + 1);
        std::string low = head;
        for (auto& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
        auto cl = low.find("\r\ncontent-length:");
        if (cl != std::string::npos) need = std::atoll(low.c_str() + cl + 17);
        chunked = low.find("\r\ntransfer-encoding: chunked") != std::string::npos ||
                  low.find("\r\ntransfer-encoding:chunked") != std::string::npos;
      }
    }
    if (headEnd != std::string::npos) {
      std::string body = buf.substr(headEnd + 4);
      if (!chunked && need >= 0 && (long long)body.size() >= need) { out.body = body.substr(0, size_t(need)); return true; }
      if (chunked) {
        // complete when the 0-size chunk arrived
        std::string plain;
        size_t p = 0;
        bool done = false;
        while (true) {
          auto le = body.find("\r\n", p);
          if (le == std::string::npos) break;
          size_t n = std::strtoul(body.c_str() + p, nullptr, 16);
          if (n == 0) { done = true; break; }
          if (le + 2 + n + 2 > body.size()) break;
          plain.append(body, le + 2, n);
          p = le + 2 + n + 2;
        }
        if (done) { out.body = plain; return true; }
      }
    }
    if (buf.size() > kMaxReply) { err = "answer too large"; return false; }
    int k = ::recv(s, tmp, sizeof tmp, 0);
    if (k <= 0) {
      if (headEnd != std::string::npos && !chunked && need < 0) { out.body = buf.substr(headEnd + 4); return true; }
      err = "the device did not answer";
      return false;
    }
    buf.append(tmp, size_t(k));
  }
}

static std::string head(const Device& d, const std::string& method, const std::string& path, uint64_t len, const std::string& type) {
  std::string h = method + " " + path + " HTTP/1.1\r\nHost: " + d.ip + ":" + std::to_string(d.port) +
                  "\r\nUser-Agent: orOS-Bridge/" OROS_BRIDGE_VERSION "\r\nConnection: close\r\n";
  if (method == "POST") h += "Content-Type: " + type + "\r\nContent-Length: " + std::to_string(len) + "\r\n";
  return h + "\r\n";
}

static bool plainRequest(const Device& d, const std::string& method, const std::string& path, const std::string& body,
                         const std::string& type, int ms, Reply& out, std::string& err) {
  auto s = sock::connectTcp(d.ip, d.port, std::min(ms, 5000));
  if (s == sock::kBad) { err = "unreachable"; return false; }
  sock::timeouts(s, ms);
  std::string req = head(d, method, path, body.size(), type) + body;
  bool ok = sock::sendAll(s, req.data(), req.size()) && readReply(s, out, err);
  if (!ok && err.empty()) err = "unreachable";
  sock::closeSock(s);
  return ok;
}

class PlainUpload : public Upload {
public:
  explicit PlainUpload(sock::sock_t s) : s_(s) {}
  ~PlainUpload() override { if (s_ != sock::kBad) sock::closeSock(s_); }
  bool write(const uint8_t* p, size_t n, std::string& err) override {
    if (sock::sendAll(s_, p, n)) return true;
    err = "the connection broke off";
    return false;
  }
  bool finish(Reply& out, std::string& err) override { return readReply(s_, out, err); }

private:
  sock::sock_t s_;
};

#ifdef _WIN32
// ---------- HTTPS on Windows: WinHTTP ----------
static std::wstring wide(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
  std::wstring w(size_t(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
  return w;
}

struct WinReq {
  HINTERNET s = nullptr, c = nullptr, r = nullptr;
  ~WinReq() {
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
  }
  bool open(const Device& d, const std::string& method, const std::string& path, uint64_t len, const std::string& type,
            int ms, std::string& err) {
    const std::wstring agent = wide("orOS-Bridge/" OROS_BRIDGE_VERSION);
    s = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) { err = "unreachable"; return false; }
    WinHttpSetTimeouts(s, 5000, 5000, ms, ms);
    c = WinHttpConnect(s, wide(d.ip).c_str(), INTERNET_PORT(d.port), 0);
    r = c ? WinHttpOpenRequest(c, wide(method).c_str(), wide(path).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                               WINHTTP_FLAG_SECURE)
          : nullptr;
    if (!r) { err = "unreachable"; return false; }
    DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                  SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
    WinHttpSetOption(r, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof flags);
    std::wstring hdr = method == "POST" ? wide("Content-Type: " + type + "\r\n") : std::wstring();
    if (!WinHttpSendRequest(r, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(), hdr.empty() ? 0 : DWORD(-1),
                            WINHTTP_NO_REQUEST_DATA, 0, DWORD(len), 0)) {
      err = "unreachable";
      return false;
    }
    // the handshake is done: the certificate must be the announced one, before any data goes
    PCCERT_CONTEXT cert = nullptr;
    DWORD sz = sizeof cert;
    if (!WinHttpQueryOption(r, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert, &sz) || !cert) { err = "fingerprint"; return false; }
    std::string got = sha256Hex(cert->pbCertEncoded, cert->cbCertEncoded);
    CertFreeCertificateContext(cert);
    if (got != normFp(d.fingerprint)) { err = "fingerprint"; return false; }
    return true;
  }
  bool write(const uint8_t* p, size_t n, std::string& err) {
    while (n) {
      DWORD w = 0, part = DWORD(std::min<size_t>(n, 1 << 20));
      if (!WinHttpWriteData(r, p, part, &w) || w == 0) { err = "the connection broke off"; return false; }
      p += w;
      n -= w;
    }
    return true;
  }
  bool finish(Reply& out, std::string& err) {
    if (!WinHttpReceiveResponse(r, nullptr)) { err = "the device did not answer"; return false; }
    DWORD status = 0, len = sizeof status;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
    out.status = int(status);
    char buf[16384];
    for (;;) {
      DWORD got = 0;
      if (!WinHttpReadData(r, buf, sizeof buf, &got)) { err = "the answer broke off"; return false; }
      if (!got) break;
      out.body.append(buf, got);
      if (out.body.size() > kMaxReply) { err = "answer too large"; return false; }
    }
    return true;
  }
};

class TlsUpload : public Upload {
public:
  WinReq req;
  bool write(const uint8_t* p, size_t n, std::string& err) override { return req.write(p, n, err); }
  bool finish(Reply& out, std::string& err) override { return req.finish(out, err); }
};

static bool tlsRequest(const Device& d, const std::string& method, const std::string& path, const std::string& body,
                       const std::string& type, int ms, Reply& out, std::string& err) {
  WinReq q;
  if (!q.open(d, method, path, body.size(), type, ms, err)) return false;
  if (!body.empty() && !q.write(reinterpret_cast<const uint8_t*>(body.data()), body.size(), err)) return false;
  return q.finish(out, err);
}

static std::unique_ptr<Upload> tlsUpload(const Device& d, const std::string& path, uint64_t length, const std::string&,
                                         std::string& err) {
  auto u = std::make_unique<TlsUpload>();
  if (!u->req.open(d, "POST", path, length, "application/octet-stream", 120000, err)) return nullptr;
  return u;
}
#else
// ---------- HTTPS elsewhere: libcurl, loaded at run time ----------
struct Slist { char* data; Slist* next; };
struct CertInfo { int num; Slist** certinfo; };
struct Curl {
  void* (*init)() = nullptr;
  int (*setopt)(void*, int, ...) = nullptr;
  int (*perform)(void*) = nullptr;
  int (*getinfo)(void*, int, ...) = nullptr;
  void (*cleanup)(void*) = nullptr;
  Slist* (*slistAppend)(Slist*, const char*) = nullptr;
  void (*slistFree)(Slist*) = nullptr;
  bool load() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [this] {
      for (const char* name : {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.4.dylib", "/usr/lib/libcurl.4.dylib"}) {
        void* lib = dlopen(name, RTLD_NOW | RTLD_LOCAL);
        if (!lib) continue;
        init = reinterpret_cast<decltype(init)>(dlsym(lib, "curl_easy_init"));
        setopt = reinterpret_cast<decltype(setopt)>(dlsym(lib, "curl_easy_setopt"));
        perform = reinterpret_cast<decltype(perform)>(dlsym(lib, "curl_easy_perform"));
        getinfo = reinterpret_cast<decltype(getinfo)>(dlsym(lib, "curl_easy_getinfo"));
        cleanup = reinterpret_cast<decltype(cleanup)>(dlsym(lib, "curl_easy_cleanup"));
        slistAppend = reinterpret_cast<decltype(slistAppend)>(dlsym(lib, "curl_slist_append"));
        slistFree = reinterpret_cast<decltype(slistFree)>(dlsym(lib, "curl_slist_free_all"));
        if (init && setopt && perform && getinfo && cleanup && slistAppend && slistFree) { ok = true; return; }
      }
    });
    return ok;
  }
};
Curl curl;
// option and info numbers from curl.h (stable ABI)
constexpr int kUrl = 10002, kWriteFn = 20011, kWriteData = 10001, kReadFn = 20012, kReadData = 10009, kPost = 47,
              kPostFields = 10015, kPostFieldSizeLarge = 30120, kHeaders = 10023, kVerifyPeer = 64, kVerifyHost = 81,
              kCertInfo = 172, kPinned = 10230, kTimeoutMs = 155, kConnectMs = 156, kNoProxy = 10177, kNoSignal = 99,
              kLowSpeedLimit = 19, kLowSpeedTime = 20, kUserAgent = 10018;
constexpr int kInfoCode = 0x200002, kInfoCertInfo = 0x400022;

static size_t sink(char* p, size_t size, size_t n, void* ud) {
  auto* s = static_cast<std::string*>(ud);
  if (s->size() + size * n > kMaxReply) return 0;
  s->append(p, size * n);
  return size * n;
}

struct Easy {
  void* h = nullptr;
  Slist* hdr = nullptr;
  std::string url, pin;
  ~Easy() {
    if (h) curl.cleanup(h);
    if (hdr) curl.slistFree(hdr);
  }
  bool make(const Device& d, const std::string& path, const std::string& type, int ms) {
    if (!curl.load()) return false;
    h = curl.init();
    if (!h) return false;
    url = "https://" + d.ip + ":" + std::to_string(d.port) + path;
    curl.setopt(h, kUrl, url.c_str());
    curl.setopt(h, kVerifyPeer, 0L);
    curl.setopt(h, kVerifyHost, 0L);
    curl.setopt(h, kNoProxy, "*");
    curl.setopt(h, kNoSignal, 1L);
    curl.setopt(h, kConnectMs, 5000L);
    curl.setopt(h, kUserAgent, "orOS-Bridge/" OROS_BRIDGE_VERSION);
    if (ms > 0) curl.setopt(h, kTimeoutMs, long(ms));
    hdr = curl.slistAppend(hdr, ("Content-Type: " + type).c_str());
    hdr = curl.slistAppend(hdr, "Expect:");   // no 100-continue round trip
    curl.setopt(h, kHeaders, hdr);
    return true;
  }
  // the certificate of the connection that just ran: its SHA-256 and public key pin
  bool cert(std::string& fp, std::string& spki) {
    CertInfo* ci = nullptr;
    if (curl.getinfo(h, kInfoCertInfo, &ci) != 0 || !ci || ci->num < 1) return false;
    for (Slist* e = ci->certinfo[0]; e; e = e->next) {
      std::string line = e->data ? e->data : "";
      if (line.compare(0, 5, "Cert:") != 0) continue;
      auto b = line.find("-----BEGIN CERTIFICATE-----"), en = line.find("-----END CERTIFICATE-----");
      if (b == std::string::npos || en == std::string::npos) return false;
      std::string body;
      for (size_t i = b + 27; i < en; i++)
        if (!std::isspace(static_cast<unsigned char>(line[i]))) body += line[i];
      std::vector<uint8_t> der;
      if (!base64Decode(body, der)) return false;
      fp = sha256Hex(der.data(), der.size());
      spki = spkiPin(der);
      return !spki.empty();
    }
    return false;
  }
};

static bool curlOnce(const Device& d, const std::string& method, const std::string& path, const std::string& body,
                     const std::string& type, int ms, const std::string& pin, Reply& out, std::string& err) {
  Easy e;
  if (!e.make(d, path, type, ms)) { err = "tls"; return false; }
  if (pin.empty()) curl.setopt(e.h, kCertInfo, 1L);
  else { e.pin = "sha256//" + pin; curl.setopt(e.h, kPinned, e.pin.c_str()); }
  if (method == "POST") {
    curl.setopt(e.h, kPost, 1L);
    curl.setopt(e.h, kPostFields, body.c_str());
    curl.setopt(e.h, kPostFieldSizeLarge, (long long)body.size());
  }
  curl.setopt(e.h, kWriteFn, &sink);
  curl.setopt(e.h, kWriteData, &out.body);
  int rc = curl.perform(e.h);
  if (rc != 0) { err = rc == 90 ? "fingerprint" : "unreachable"; return false; }
  long code = 0;
  curl.getinfo(e.h, kInfoCode, &code);
  out.status = int(code);
  if (!pin.empty()) { out.spki = pin; return true; }
  std::string fp;
  if (!e.cert(fp, out.spki) || fp != normFp(d.fingerprint)) { err = "fingerprint"; out = Reply(); return false; }
  return true;
}

// The certificate is checked on a request that carries nothing (GET info)
// and its public key is pinned for the request itself, so a device with
// another certificate never sees a file name.
static bool tlsRequest(const Device& d, const std::string& method, const std::string& path, const std::string& body,
                       const std::string& type, int ms, Reply& out, std::string& err) {
  Reply probe;
  if (!curlOnce(d, "GET", "/api/localsend/v2/info", "", type, 10000, "", probe, err)) return false;
  return curlOnce(d, method, path, body, type, ms, probe.spki, out, err);
}

// The body is handed over block by block: curl runs on a thread of its own
// and its read callback waits for the next block.
class TlsUpload : public Upload {
public:
  ~TlsUpload() override {
    {
      std::lock_guard<std::mutex> g(mu_);
      abort_ = true;
    }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
  }
  bool begin(const Device& d, const std::string& path, uint64_t length, const std::string& spki, std::string& err) {
    if (spki.empty()) { err = "fingerprint"; return false; }
    if (!e_.make(d, path, "application/octet-stream", 0)) { err = "tls"; return false; }
    length_ = length;
    e_.pin = "sha256//" + spki;
    curl.setopt(e_.h, kPinned, e_.pin.c_str());
    curl.setopt(e_.h, kPost, 1L);
    curl.setopt(e_.h, kPostFieldSizeLarge, (long long)length);
    curl.setopt(e_.h, kReadFn, &TlsUpload::readCb);
    curl.setopt(e_.h, kReadData, this);
    curl.setopt(e_.h, kWriteFn, &sink);
    curl.setopt(e_.h, kWriteData, &reply_.body);
    curl.setopt(e_.h, kLowSpeedLimit, 1L);
    curl.setopt(e_.h, kLowSpeedTime, 120L);
    th_ = std::thread([this] {
      int rc = curl.perform(e_.h);
      long code = 0;
      curl.getinfo(e_.h, kInfoCode, &code);
      std::lock_guard<std::mutex> g(mu_);
      rc_ = rc;
      reply_.status = int(code);
      ended_ = true;
      cv_.notify_all();
    });
    return true;
  }
  bool write(const uint8_t* p, size_t n, std::string& err) override {
    std::unique_lock<std::mutex> g(mu_);
    if (ended_) { err = rc_ == 60 || rc_ == 90 ? "fingerprint" : "the connection broke off"; return false; }
    buf_.insert(buf_.end(), p, p + n);
    cv_.notify_all();
    cv_.wait(g, [&] { return buf_.empty() || ended_; });   // one block in flight at most
    if (!buf_.empty()) { err = rc_ == 60 || rc_ == 90 ? "fingerprint" : "the connection broke off"; return false; }
    return true;
  }
  bool finish(Reply& out, std::string& err) override {
    if (th_.joinable()) th_.join();
    if (rc_ != 0) { err = rc_ == 60 || rc_ == 90 ? "fingerprint" : "the connection broke off"; return false; }
    out = reply_;
    return true;
  }

private:
  static size_t readCb(char* p, size_t size, size_t n, void* ud) {
    auto* u = static_cast<TlsUpload*>(ud);
    std::unique_lock<std::mutex> g(u->mu_);
    if (u->sent_ >= u->length_) return 0;
    u->cv_.wait(g, [&] { return !u->buf_.empty() || u->abort_; });
    if (u->abort_) return 0x10000000;   // CURL_READFUNC_ABORT
    size_t k = std::min(size * n, u->buf_.size());
    std::copy(u->buf_.begin(), u->buf_.begin() + long(k), p);
    u->buf_.erase(u->buf_.begin(), u->buf_.begin() + long(k));
    u->sent_ += k;
    u->cv_.notify_all();
    return k;
  }
  Easy e_;
  Reply reply_;
  std::thread th_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<uint8_t> buf_;
  uint64_t length_ = 0, sent_ = 0;
  bool abort_ = false, ended_ = false;
  int rc_ = 0;
};

static std::unique_ptr<Upload> tlsUpload(const Device& d, const std::string& path, uint64_t length, const std::string& spki,
                                         std::string& err) {
  auto u = std::make_unique<TlsUpload>();
  if (!u->begin(d, path, length, spki, err)) return nullptr;
  return u;
}
#endif

bool request(const Device& d, const std::string& method, const std::string& path, const std::string& body,
             const std::string& type, int timeoutMs, Reply& out, std::string& err) {
  out = Reply();
  if (!d.https) return plainRequest(d, method, path, body, type, timeoutMs, out, err);
  return tlsRequest(d, method, path, body, type, timeoutMs, out, err);
}

std::unique_ptr<Upload> upload(const Device& d, const std::string& path, uint64_t length, const std::string& spki,
                               std::string& err) {
  if (d.https) return tlsUpload(d, path, length, spki, err);
  auto s = sock::connectTcp(d.ip, d.port, 5000);
  if (s == sock::kBad) { err = "unreachable"; return nullptr; }
  sock::timeouts(s, 120000);
  std::string h = head(d, "POST", path, length, "application/octet-stream");
  if (!sock::sendAll(s, h.data(), h.size())) { sock::closeSock(s); err = "unreachable"; return nullptr; }
  return std::make_unique<PlainUpload>(s);
}

}  // namespace net
}  // namespace nearby
}  // namespace ob
