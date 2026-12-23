// Files to and from devices nearby (0.19.0): LocalSend v2. See nearby.h and
// DESIGN.md decision 26.
#include "nearby.h"
#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <thread>
#include "cast.h"
#include "upnp.h"
#include "nearby_sock.h"
#include "sha256.h"
#ifdef _WIN32
#include <windows.h>
#include <iphlpapi.h>
#include <shlobj.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

namespace fs = std::filesystem;

namespace ob {
namespace nearby {

nlohmann::json toJson(const Device& d) {
  return {{"id", d.id}, {"alias", d.alias}, {"model", d.model}, {"type", d.type}, {"secure", d.https}, {"seen", d.seen}};
}
nlohmann::json toJson(const Received& r) {
  return {{"key", r.key}, {"name", r.name}, {"from", r.from}, {"size", r.size}, {"at", r.at}};
}

namespace {
using namespace sock;

constexpr const char* kGroup = "224.0.0.167";
constexpr int kAskMs = 60000;          // the person in orOS has this long to answer
constexpr int64_t kIdleMs = 120000;    // a transfer with no traffic for this long is over
constexpr size_t kMaxJson = 1 << 20;   // prepare-upload with many files
constexpr size_t kMaxAnnounce = 8192;

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string clean(const std::string& s, size_t n) { return cast::net::clean(s, n); }

std::string urlEncode(const std::string& s) {
  static const char* x = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += char(c);
    else { o += '%'; o += x[c >> 4]; o += x[c & 15]; }
  }
  return o;
}
std::string urlDecode(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2])) {
      o += char(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
      i += 2;
    } else if (s[i] == '+') o += ' ';
    else o += s[i];
  }
  return o;
}
std::map<std::string, std::string> query(const std::string& path) {
  std::map<std::string, std::string> q;
  auto at = path.find('?');
  if (at == std::string::npos) return q;
  std::string rest = path.substr(at + 1);
  size_t p = 0;
  while (p <= rest.size()) {
    auto amp = rest.find('&', p);
    std::string kv = rest.substr(p, amp == std::string::npos ? std::string::npos : amp - p);
    auto eq = kv.find('=');
    if (eq != std::string::npos) q[urlDecode(kv.substr(0, eq))] = urlDecode(kv.substr(eq + 1));
    if (amp == std::string::npos) break;
    p = amp + 1;
  }
  return q;
}

#ifdef _WIN32
std::wstring wide(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
  std::wstring w(size_t(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
  return w;
}
std::string narrow(const wchar_t* w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  std::string s(size_t(n > 0 ? n - 1 : 0), '\0');
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
  return s;
}
#endif

std::string hostName() {
#ifdef _WIN32
  wchar_t buf[256];
  DWORD n = 256;
  if (GetComputerNameW(buf, &n)) return narrow(buf);
  return "PC";
#else
  char buf[256] = {0};
  if (gethostname(buf, sizeof buf - 1) == 0 && buf[0]) return buf;
  return "computer";
#endif
}

std::string downloads() {
#ifdef _WIN32
  PWSTR p = nullptr;
  std::string out;
  if (SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p) == S_OK) out = narrow(p);
  if (p) CoTaskMemFree(p);
  return out;
#else
  if (const char* x = std::getenv("XDG_DOWNLOAD_DIR"); x && *x == '/') return x;
  const char* h = std::getenv("HOME");
  std::string home = h ? h : "/tmp";
  const char* c = std::getenv("XDG_CONFIG_HOME");
  std::ifstream dirs((c && *c == '/' ? std::string(c) : home + "/.config") + "/user-dirs.dirs");
  std::string line;
  while (std::getline(dirs, line)) {
    if (line.rfind("XDG_DOWNLOAD_DIR=", 0) != 0) continue;
    auto v = line.substr(17);
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    if (v.rfind("$HOME", 0) == 0) v = home + v.substr(5);
    if (!v.empty() && v[0] == '/' && v.find("..") == std::string::npos) return v;
  }
  return home + "/Downloads";
#endif
}

// the IPv4 addresses of this computer's networks (multicast goes out on each)
std::vector<in_addr> localAddrs() {
  std::vector<in_addr> out;
#ifdef _WIN32
  ULONG len = 15000;
  std::vector<uint8_t> buf(len);
  auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &len) ==
      ERROR_BUFFER_OVERFLOW) {
    buf.resize(len);
    a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &len) != NO_ERROR)
      return out;
  }
  for (; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next)
      if (u->Address.lpSockaddr->sa_family == AF_INET)
        out.push_back(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr);
  }
#else
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return out;
  for (auto* i = list; i; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
    if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
    out.push_back(reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr);
  }
  freeifaddrs(list);
#endif
  // only home networks
  out.erase(std::remove_if(out.begin(), out.end(), [](in_addr a) {
    char t[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a, t, sizeof t);
    return !cast::privateIPv4(t);
  }), out.end());
  return out;
}

// ---------- state ----------
std::mutex mu;
Config* cfg = nullptr;
uint16_t port = 53317;
std::string folderOverride;
std::vector<std::pair<std::string, int>> testPeers;
std::string fp;                 // this bridge's fingerprint (random, http)
std::string st = "off";
sock_t tcp = kBad, udp = kBad;
std::atomic<int> gen{0};        // bumps on each start/stop: old threads end
std::atomic<int> live{0};
std::map<std::string, Device> devs;
std::map<int, std::function<void(const nlohmann::json&)>> listeners;
int nextListener = 1;
std::deque<Received> recentList;

struct InFile {
  std::string id, rel, type, sha, token;
  uint64_t size = 0;
  int state = 0;   // 0 waiting, 1 coming, 2 done, 3 failed
};
struct In {
  std::string ask, session, ip, alias;
  std::vector<InFile> files;
  int64_t last = 0;
  bool cancelled = false;
};
std::shared_ptr<In> in;
struct Ask {
  std::string id, ip;
  int answer = 0;   // 1 yes, -1 no
};
std::shared_ptr<Ask> pendingAsk;
std::condition_variable askCv;

void emit(const nlohmann::json& e) {
  std::vector<std::function<void(const nlohmann::json&)>> cbs;
  {
    std::lock_guard<std::mutex> g(mu);
    for (auto& kv : listeners) cbs.push_back(kv.second);
  }
  for (auto& cb : cbs) cb(e);
}

nlohmann::json info(bool announce) {
  nlohmann::json j = {{"alias", alias()}, {"version", "2.1"}, {"deviceModel", "orOS"}, {"deviceType", "desktop"},
                      {"fingerprint", fp}, {"port", port}, {"protocol", "http"}, {"download", false}};
  if (announce) j["announce"] = true;
  return j;
}

void saveSetting(bool on) {
  if (!cfg) return;
  auto j = cfg->nearby();
  j["on"] = on;
  j["fp"] = fp;
  cfg->setNearby(j);
}

// ---------- discovery ----------
void sendAnnounce(bool announce, const sockaddr_in* also) {
  sock_t s;
  {
    std::lock_guard<std::mutex> g(mu);
    s = udp;
  }
  if (s == kBad) return;
  std::string msg = info(false).dump();
  if (announce) msg = info(true).dump();
  else {
    auto j = info(false);
    j["announce"] = false;
    msg = j.dump();
  }
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  inet_pton(AF_INET, kGroup, &to.sin_addr);
  auto addrs = localAddrs();
  if (addrs.empty()) {
    sendto(s, msg.data(), int(msg.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
  } else {
    for (auto& a : addrs) {
      setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&a), sizeof a);
      sendto(s, msg.data(), int(msg.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    }
  }
  for (auto& p : testPeers) {
    sockaddr_in t{};
    t.sin_family = AF_INET;
    t.sin_port = htons(uint16_t(p.second));
    if (inet_pton(AF_INET, p.first.c_str(), &t.sin_addr) == 1)
      sendto(s, msg.data(), int(msg.size()), 0, reinterpret_cast<sockaddr*>(&t), sizeof t);
  }
  if (also) sendto(s, msg.data(), int(msg.size()), 0, reinterpret_cast<const sockaddr*>(also), sizeof *also);
}

void heard(const Device& d) {
  std::lock_guard<std::mutex> g(mu);
  devs[d.id] = d;
  if (devs.size() > 256) {   // the oldest goes
    auto old = devs.begin();
    for (auto it = devs.begin(); it != devs.end(); ++it)
      if (it->second.seen < old->second.seen) old = it;
    devs.erase(old);
  }
}

void udpLoop(int myGen, sock_t s) {
  std::vector<char> buf(kMaxAnnounce + 1);
  while (gen == myGen) {
    sockaddr_in from{};
    socklen fl = sizeof from;
    int k = recvfrom(s, buf.data(), int(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (gen != myGen) break;
    if (k <= 0 || size_t(k) > kMaxAnnounce) continue;
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
    if (!cast::privateIPv4(ip)) continue;
    nlohmann::json j;
    try {
      j = nlohmann::json::parse(std::string(buf.data(), size_t(k)));
    } catch (...) {
      continue;
    }
    Device d;
    if (!parseDevice(j, ip, d) || d.fingerprint == fp) continue;
    heard(d);
    bool wants = (j.contains("announce") && j["announce"].is_boolean() && j["announce"].get<bool>()) ||
                 (j.contains("announcement") && j["announcement"].is_boolean() && j["announcement"].get<bool>());
    if (wants) {
      sockaddr_in back = from;
      back.sin_port = htons(uint16_t(d.port));
      sendAnnounce(false, &back);
    }
  }
}

// ---------- the receiving side (HTTP) ----------
struct Req {
  std::string method, path, route;
  std::map<std::string, std::string> headers;   // lower case names
};

bool readHead(sock_t s, Req& r) {
  std::string buf;
  char c;
  while (buf.size() < 16384) {
    int k = ::recv(s, &c, 1, 0);
    if (k <= 0) return false;
    buf += c;
    if (buf.size() >= 4 && buf.compare(buf.size() - 4, 4, "\r\n\r\n") == 0) break;
  }
  if (buf.size() >= 16384) return false;
  auto eol = buf.find("\r\n");
  auto line = buf.substr(0, eol);
  auto a = line.find(' '), b = line.rfind(' ');
  if (a == std::string::npos || b == a) return false;
  r.method = line.substr(0, a);
  r.path = line.substr(a + 1, b - a - 1);
  r.route = r.path.substr(0, r.path.find('?'));
  size_t p = eol + 2;
  while (p < buf.size()) {
    auto e = buf.find("\r\n", p);
    if (e == std::string::npos || e == p) break;
    auto h = buf.substr(p, e - p);
    auto colon = h.find(':');
    if (colon != std::string::npos) {
      std::string name = h.substr(0, colon), v = h.substr(colon + 1);
      for (auto& ch : name) ch = char(std::tolower((unsigned char)ch));
      v.erase(0, v.find_first_not_of(" \t"));
      while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
      r.headers[name] = v;
    }
    p = e + 2;
  }
  return true;
}

void respond(sock_t s, int code, const std::string& body = "", const std::string& type = "application/json") {
  static const std::map<int, const char*> text = {{200, "OK"}, {204, "No Content"}, {400, "Bad Request"}, {401, "Unauthorized"},
                                                   {403, "Forbidden"}, {404, "Not Found"}, {409, "Conflict"}, {413, "Payload Too Large"},
                                                   {422, "Unprocessable Entity"}, {429, "Too Many Requests"}, {500, "Internal Server Error"}};
  auto it = text.find(code);
  std::string out = "HTTP/1.1 " + std::to_string(code) + " " + (it == text.end() ? "Error" : it->second) +
                    "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n";
  if (!body.empty()) out += "Content-Type: " + type + "\r\n";
  out += "\r\n" + body;
  sendAll(s, out.data(), out.size());
}

bool readBody(sock_t s, const Req& r, size_t max, std::string& body) {
  auto it = r.headers.find("content-length");
  if (it == r.headers.end()) return r.method == "GET";
  char* end = nullptr;
  unsigned long long n = std::strtoull(it->second.c_str(), &end, 10);
  if (end == it->second.c_str() || n > max) return false;
  body.resize(size_t(n));
  size_t got = 0;
  while (got < n) {
    int k = ::recv(s, &body[got], int(std::min<size_t>(size_t(n) - got, 1 << 16)), 0);
    if (k <= 0) return false;
    got += size_t(k);
  }
  return true;
}

std::string newKey(const std::string& path, uint64_t size) {
  return net::sha256Hex(reinterpret_cast<const uint8_t*>((path + "\n" + std::to_string(size) + "\n" + std::to_string(nowMs())).data()),
                        path.size() + 64).substr(0, 16);
}

int64_t fileStamp(const fs::path& p) {
  std::error_code ec;
  auto t = fs::last_write_time(p, ec);
  return ec ? 0 : int64_t(t.time_since_epoch().count());
}

fs::path freeName(const fs::path& want) {
  std::error_code ec;
  if (!fs::exists(want, ec)) return want;
  auto stem = want.stem().u8string(), ext = want.extension().u8string();
  for (int i = 2; i < 10000; i++) {
    auto p = want.parent_path() / fs::u8path(stem + " (" + std::to_string(i) + ")" + ext);
    if (!fs::exists(p, ec)) return p;
  }
  return want.parent_path() / fs::u8path(stem + " (" + randomHex(4) + ")" + ext);
}

bool idle(const std::shared_ptr<In>& x) { return !x || x->cancelled || nowMs() - x->last > kIdleMs; }

void endIn(const std::shared_ptr<In>& x) {
  int got = 0, bad = 0;
  for (auto& f : x->files) {
    if (f.state == 2) got++;
    else if (f.token.size()) bad++;
  }
  emit({{"event", "nearbyDone"}, {"ask", x->ask}, {"received", got}, {"failed", bad}});
}

void prepareUpload(sock_t s, const std::string& ip, const std::string& body, const std::map<std::string, std::string>&) {
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(body);
  } catch (...) {
    respond(s, 400);
    return;
  }
  if (!j.is_object() || !j.contains("info") || !j.contains("files") || !j["files"].is_object()) { respond(s, 400); return; }
  Device from;
  if (!parseDevice(j["info"], ip, from)) { respond(s, 400); return; }
  auto x = std::make_shared<In>();
  x->ip = ip;
  x->alias = from.alias;
  uint64_t total = 0;
  for (auto& kv : j["files"].items()) {
    auto& f = kv.value();
    if (!f.is_object() || x->files.size() >= kMaxFiles) { respond(s, 400); return; }
    InFile one;
    one.id = kv.key();
    if (one.id.empty() || one.id.size() > 200) { respond(s, 400); return; }
    if (!f.contains("fileName") || !f["fileName"].is_string() || !f.contains("size") || !f["size"].is_number_unsigned()) {
      respond(s, 400);
      return;
    }
    one.rel = safeRelPath(f["fileName"].get<std::string>());
    one.size = f["size"].get<uint64_t>();
    if (one.rel.empty() || one.size > (uint64_t(1) << 40)) { respond(s, 400); return; }
    one.type = f.contains("fileType") && f["fileType"].is_string() ? clean(f["fileType"].get<std::string>(), 100) : "";
    if (f.contains("sha256") && f["sha256"].is_string()) {
      std::string h = f["sha256"];
      for (auto& c : h) c = char(std::tolower((unsigned char)c));
      if (h.size() == 64 && h.find_first_not_of("0123456789abcdef") == std::string::npos) one.sha = h;
    }
    total += one.size;
    x->files.push_back(one);
  }
  if (x->files.empty()) { respond(s, 204); return; }
  auto ask = std::make_shared<Ask>();
  {
    std::lock_guard<std::mutex> g(mu);
    if (in && !idle(in)) { respond(s, 409); return; }
    if (pendingAsk) { respond(s, 409); return; }
    if (listeners.empty()) { respond(s, 403); return; }   // orOS is not open: nobody can say yes
    ask->id = randomHex(8);
    ask->ip = ip;
    pendingAsk = ask;
  }
  x->ask = ask->id;
  auto list = nlohmann::json::array();
  for (size_t i = 0; i < x->files.size() && i < 200; i++)
    list.push_back({{"name", x->files[i].rel}, {"size", x->files[i].size}, {"type", x->files[i].type}});
  emit({{"event", "nearbyAsk"}, {"ask", ask->id},
        {"from", {{"alias", from.alias}, {"model", from.model}, {"type", from.type}}},
        {"files", list}, {"count", x->files.size()}, {"total", total}});
  int answer = 0;
  {
    std::unique_lock<std::mutex> g(mu);
    askCv.wait_for(g, std::chrono::milliseconds(kAskMs), [&] { return ask->answer != 0; });
    answer = ask->answer;
    if (pendingAsk == ask) pendingAsk.reset();
    if (answer == 1) {
      x->session = randomHex(16);
      for (auto& f : x->files) f.token = randomHex(16);
      x->last = nowMs();
      in = x;
    }
  }
  if (answer != 1) {
    if (answer == 0) emit({{"event", "nearbyCancelled"}, {"ask", ask->id}, {"reason", "timeout"}});
    respond(s, 403);
    return;
  }
  nlohmann::json out = {{"sessionId", x->session}, {"files", nlohmann::json::object()}};
  for (auto& f : x->files) out["files"][f.id] = f.token;
  respond(s, 200, out.dump());
}

void uploadFile(sock_t s, const std::string& ip, const Req& r) {
  auto q = query(r.path);
  std::shared_ptr<In> x;
  InFile* f = nullptr;
  {
    std::lock_guard<std::mutex> g(mu);
    if (!in || idle(in) || q["sessionId"] != in->session) { respond(s, in && !idle(in) ? 409 : 403); return; }
    if (in->ip != ip) { respond(s, 403); return; }
    x = in;
    for (auto& one : x->files)
      if (one.id == q["fileId"]) f = &one;
    if (!f || f->token.empty() || q["token"] != f->token || f->state != 0) { respond(s, 403); return; }
    f->state = 1;
    x->last = nowMs();
  }
  auto fail = [&](int code) {
    bool last;
    {
      std::lock_guard<std::mutex> g(mu);
      f->state = 3;
      last = std::all_of(x->files.begin(), x->files.end(), [](const InFile& o) { return o.state >= 2; });
      if (last && in == x) in.reset();
    }
    respond(s, code);
    if (last && !x->cancelled) endIn(x);
  };
  auto cl = r.headers.find("content-length");
  if (cl == r.headers.end() || std::strtoull(cl->second.c_str(), nullptr, 10) != f->size) { fail(400); return; }
  fs::path root = fs::u8path(folder());
  fs::path want = root / fs::u8path(f->rel);
  std::error_code ec;
  fs::create_directories(want.parent_path(), ec);
  fs::path part = want.parent_path() / fs::u8path("." + want.filename().u8string() + "." + randomHex(4) + ".part");
  std::ofstream out(part, std::ios::binary | std::ios::trunc);
  if (!out) { fail(500); return; }
  Sha256 h;
  std::vector<char> buf(1 << 16);
  uint64_t got = 0;
  auto lastNote = std::chrono::steady_clock::now();
  bool ok = true;
  while (got < f->size) {
    int k = ::recv(s, buf.data(), int(std::min<uint64_t>(buf.size(), f->size - got)), 0);
    if (k <= 0) { ok = false; break; }
    out.write(buf.data(), k);
    if (!out) { ok = false; break; }
    if (!f->sha.empty()) h.update(buf.data(), size_t(k));
    got += uint64_t(k);
    {
      std::lock_guard<std::mutex> g(mu);
      x->last = nowMs();
      if (x->cancelled) { ok = false; break; }
    }
    if (std::chrono::steady_clock::now() - lastNote > std::chrono::milliseconds(300)) {
      lastNote = std::chrono::steady_clock::now();
      emit({{"event", "nearbyProgress"}, {"ask", x->ask}, {"name", f->rel}, {"received", got}, {"size", f->size}});
    }
  }
  out.close();
  if (!ok || !out) { fs::remove(part, ec); fail(500); return; }
  if (!f->sha.empty()) {
    auto d = h.finish();
    static const char* hx = "0123456789abcdef";
    std::string sum;
    for (auto b : d) { sum += hx[b >> 4]; sum += hx[b & 15]; }
    if (sum != f->sha) { fs::remove(part, ec); fail(422); return; }
  }
  fs::path final;
  {
    std::lock_guard<std::mutex> g(mu);
    final = freeName(want);
    fs::rename(part, final, ec);
  }
  if (ec) { fs::remove(part, ec); fail(500); return; }
  Received rec;
  rec.path = final.u8string();
  rec.name = fs::relative(final, root, ec).generic_u8string();
  if (ec || rec.name.empty()) rec.name = final.filename().u8string();
  rec.from = x->alias;
  rec.size = f->size;
  rec.mtime = fileStamp(final);
  rec.at = nowMs();
  rec.key = newKey(rec.path, rec.size);
  bool last = false;
  {
    std::lock_guard<std::mutex> g(mu);
    f->state = 2;
    recentList.push_front(rec);
    while (recentList.size() > kRecent) recentList.pop_back();
    last = std::all_of(x->files.begin(), x->files.end(), [](const InFile& o) { return o.state >= 2; });
    if (last && in == x) in.reset();
  }
  respond(s, 200);
  emit({{"event", "nearbyFile"}, {"ask", x->ask}, {"file", toJson(rec)}});
  if (last) endIn(x);
}

void cancelIn(sock_t s, const std::string& ip, const Req& r) {
  auto q = query(r.path);
  std::shared_ptr<In> x;
  {
    std::lock_guard<std::mutex> g(mu);
    if (in && in->ip == ip && q["sessionId"] == in->session) {
      x = in;
      x->cancelled = true;
      in.reset();
    }
  }
  respond(s, 200);
  if (x) emit({{"event", "nearbyCancelled"}, {"ask", x->ask}, {"reason", "sender"}});
}

void handle(sock_t s, std::string ip) {
  timeouts(s, 30000);
  Req r;
  if (!readHead(s, r)) return;
  const std::string base = "/api/localsend/v2/";
  if (r.route.compare(0, base.size(), base) != 0) { respond(s, 404); return; }
  std::string what = r.route.substr(base.size());
  if (what == "info" && r.method == "GET") { respond(s, 200, info(false).dump()); return; }
  if (r.method != "POST") { respond(s, 404); return; }
  if (what == "upload") { timeouts(s, 120000); uploadFile(s, ip, r); return; }
  std::string body;
  if (!readBody(s, r, what == "prepare-upload" ? kMaxJson : 65536, body)) { respond(s, 413); return; }
  if (what == "register") {
    try {
      Device d;
      if (parseDevice(nlohmann::json::parse(body), ip, d) && d.fingerprint != fp) heard(d);
    } catch (...) {
      respond(s, 400);
      return;
    }
    respond(s, 200, info(false).dump());
    return;
  }
  if (what == "prepare-upload") { prepareUpload(s, ip, body, query(r.path)); return; }
  if (what == "cancel") { cancelIn(s, ip, r); return; }
  respond(s, 404);
}

void tcpLoop(int myGen, sock_t l) {
  while (gen == myGen) {
    sockaddr_in peer{};
    socklen len = sizeof peer;
    sock_t c = accept(l, reinterpret_cast<sockaddr*>(&peer), &len);
    if (gen != myGen) { if (c != kBad) closeSock(c); break; }
    if (c == kBad) continue;
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
    if (!cast::privateIPv4(ip) || live >= 16) { closeSock(c); continue; }
    live++;
    std::thread([c, ipS = std::string(ip)] {
      handle(c, ipS);
      closeGently(c);
      live--;
    }).detach();
  }
}

void stopLocked() {
  gen++;
  if (tcp != kBad) {
#ifndef _WIN32
    shutdown(tcp, SHUT_RDWR);
#endif
    closeSock(tcp);
  }
  if (udp != kBad) {
#ifndef _WIN32
    shutdown(udp, SHUT_RDWR);
#endif
    closeSock(udp);
  }
  tcp = udp = kBad;
  st = "off";
}

bool startLocked(std::string& err) {
  startup();
  sock_t t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (t == kBad) { err = "no socket"; return false; }
#ifdef _WIN32
  BOOL excl = TRUE;
  setsockopt(t, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&excl, sizeof excl);
#else
  int one = 1;
  setsockopt(t, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_ANY);   // the home network: other devices send here
  if (bind(t, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(t, 16) != 0) {
    closeSock(t);
    st = "busy";
    err = "port " + std::to_string(port) + " is in use (is LocalSend running on this computer?)";
    return false;
  }
  sock_t u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (u == kBad) { closeSock(t); err = "no socket"; return false; }
  int yes = 1;
  setsockopt(u, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
#ifdef SO_REUSEPORT
  setsockopt(u, SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char*>(&yes), sizeof yes);
#endif
  if (bind(u, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    closeSock(t);
    closeSock(u);
    st = "busy";
    err = "UDP port " + std::to_string(port) + " is in use";
    return false;
  }
  unsigned char ttl = 1;
  setsockopt(u, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof ttl);
  ip_mreq m{};
  inet_pton(AF_INET, kGroup, &m.imr_multiaddr);
  auto addrs = localAddrs();
  if (addrs.empty()) {
    m.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(u, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&m), sizeof m);
  }
  for (auto& ad : addrs) {
    m.imr_interface = ad;
    setsockopt(u, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&m), sizeof m);
  }
  tcp = t;
  udp = u;
  st = "on";
  int g = ++gen;
  std::thread(tcpLoop, g, t).detach();
  std::thread(udpLoop, g, u).detach();
  return true;
}
}  // namespace

// ---------- helpers ----------
std::string safeRelPath(const std::string& name) {
  std::vector<std::string> parts;
  std::string cur;
  auto push = [&] {
    std::string p;
    for (unsigned char c : cur) {
      if (c < 32 || c == 127 || std::strchr("<>:\"|?*", c)) continue;
      p += char(c);
    }
    while (!p.empty() && (p.back() == ' ' || p.back() == '.')) p.pop_back();
    while (!p.empty() && p.front() == ' ') p.erase(0, 1);
    cur.clear();
    if (p.empty() || p == "." || p == "..") return;
    // Windows device names, also with an extension
    std::string stem = p.substr(0, p.find('.'));
    for (auto& c : stem) c = char(std::toupper((unsigned char)c));
    static const char* dev[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
                                "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    for (auto* d : dev)
      if (stem == d) { p = "_" + p; break; }
    if (p[0] == '.') p = "_" + p.substr(1);   // no hidden files (and not our .part names)
    if (p.size() > 200) {   // cut on a UTF-8 boundary, keep the extension
      auto dot = p.rfind('.');
      std::string ext = dot != std::string::npos && p.size() - dot <= 16 ? p.substr(dot) : "";
      size_t keep = 200 - ext.size();
      while (keep > 0 && (static_cast<unsigned char>(p[keep]) & 0xC0) == 0x80) keep--;
      p = p.substr(0, keep) + ext;
    }
    parts.push_back(p);
  };
  for (char c : name) {
    if (c == '/' || c == '\\') push();
    else cur += c;
  }
  push();
  if (parts.empty()) return "";
  if (parts.size() > 9) parts.erase(parts.begin(), parts.end() - 9);   // 8 folders and the name
  std::string out;
  for (auto& p : parts) out += (out.empty() ? "" : "/") + p;
  return out;
}

bool parseDevice(const nlohmann::json& j, const std::string& ip, Device& d) {
  if (!j.is_object() || !cast::privateIPv4(ip)) return false;
  if (!j.contains("alias") || !j["alias"].is_string() || !j.contains("fingerprint") || !j["fingerprint"].is_string()) return false;
  d.alias = clean(j["alias"].get<std::string>(), 64);
  d.fingerprint = j["fingerprint"].get<std::string>();
  if (d.alias.empty() || d.fingerprint.empty() || d.fingerprint.size() > 128) return false;
  d.model = j.contains("deviceModel") && j["deviceModel"].is_string() ? clean(j["deviceModel"].get<std::string>(), 64) : "";
  d.type = j.contains("deviceType") && j["deviceType"].is_string() ? j["deviceType"].get<std::string>() : "desktop";
  static const char* types[] = {"mobile", "desktop", "web", "headless", "server"};
  if (std::none_of(std::begin(types), std::end(types), [&](const char* t) { return d.type == t; })) d.type = "desktop";
  d.port = j.contains("port") && j["port"].is_number_integer() ? j["port"].get<int>() : 53317;
  if (d.port < 1 || d.port > 65535) return false;
  std::string proto = j.contains("protocol") && j["protocol"].is_string() ? j["protocol"].get<std::string>() : "https";
  if (proto != "http" && proto != "https") return false;
  d.https = proto == "https";
  d.ip = ip;
  d.seen = nowMs();
  d.id = net::sha256Hex(reinterpret_cast<const uint8_t*>(d.fingerprint.data()), d.fingerprint.size()).substr(0, 16);
  return true;
}

// ---------- public ----------
void init(Config& c) {
  std::string err;
  bool on;
  {
    std::lock_guard<std::mutex> g(mu);
    cfg = &c;
    auto j = c.nearby();
    fp = j.contains("fp") && j["fp"].is_string() && j["fp"].get<std::string>().size() == 32 ? j["fp"].get<std::string>() : randomHex(16);
    on = j.value("on", false);
  }
  if (on) {
    std::lock_guard<std::mutex> g(mu);
    startLocked(err);
  }
  if (on && st == "on") sendAnnounce(true, nullptr);
}

void setPort(uint16_t p) { port = p; }
void setFolder(const std::string& dir) { folderOverride = dir; }
void addTestPeer(const std::string& hostPort) {
  auto c = hostPort.rfind(':');
  if (c == std::string::npos) return;
  testPeers.emplace_back(hostPort.substr(0, c), std::atoi(hostPort.c_str() + c + 1));
}

std::string state() {
  std::lock_guard<std::mutex> g(mu);
  return st;
}

bool setOn(bool on, std::string& err) {
  bool started = false;
  {
    std::lock_guard<std::mutex> g(mu);
    if (on && st == "on") return true;
    if (!on) {
      stopLocked();
      devs.clear();
    } else if (!startLocked(err)) {
      return false;
    } else {
      started = true;
    }
  }
  saveSetting(on);
  if (started) sendAnnounce(true, nullptr);
  return true;
}

std::string alias() { return "orOS · " + clean(hostName(), 40); }

std::string folder() {
  if (!folderOverride.empty()) return folderOverride;
  std::string d = downloads();
  if (d.empty()) d = Config::defaultDir();
  return (fs::u8path(d) / "orOS Nearby").u8string();
}

std::vector<Device> devices(bool full) {
  if (full && state() == "on") {
    {
      std::lock_guard<std::mutex> g(mu);
      for (auto it = devs.begin(); it != devs.end();)
        it = nowMs() - it->second.seen > 30000 ? devs.erase(it) : std::next(it);
    }
    sendAnnounce(true, nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  }
  std::vector<Device> out;
  std::lock_guard<std::mutex> g(mu);
  for (auto& kv : devs) out.push_back(kv.second);
  std::sort(out.begin(), out.end(), [](const Device& a, const Device& b) { return a.alias < b.alias; });
  return out;
}

int listen(std::function<void(const nlohmann::json&)> cb) {
  std::lock_guard<std::mutex> g(mu);
  int id = nextListener++;
  listeners[id] = std::move(cb);
  return id;
}
void unlisten(int id) {
  std::lock_guard<std::mutex> g(mu);
  listeners.erase(id);
}

bool answer(const std::string& ask, bool accept) {
  std::shared_ptr<In> stopped;
  {
    std::lock_guard<std::mutex> g(mu);
    if (pendingAsk && pendingAsk->id == ask && pendingAsk->answer == 0) {
      pendingAsk->answer = accept ? 1 : -1;
      askCv.notify_all();
      return true;
    }
    if (!accept && in && in->ask == ask) {   // stop a transfer that is coming in
      in->cancelled = true;
      stopped = in;
      in.reset();
    }
  }
  if (stopped) emit({{"event", "nearbyCancelled"}, {"ask", ask}, {"reason", "here"}});
  return bool(stopped);
}

std::vector<Received> recent() {
  std::lock_guard<std::mutex> g(mu);
  return {recentList.begin(), recentList.end()};
}

bool read(const std::string& key, uint64_t offset, uint32_t length, std::vector<uint8_t>& out, uint64_t& size, std::string& err) {
  Received r;
  {
    std::lock_guard<std::mutex> g(mu);
    auto it = std::find_if(recentList.begin(), recentList.end(), [&](const Received& x) { return x.key == key; });
    if (it == recentList.end()) { err = "notfound"; return false; }
    r = *it;
  }
  fs::path p = fs::u8path(r.path);
  std::error_code ec;
  if (!fs::is_regular_file(fs::symlink_status(p, ec)) || fs::file_size(p, ec) != r.size || fileStamp(p) != r.mtime) {
    err = fs::exists(p, ec) ? "changed" : "notfound";
    return false;
  }
  size = r.size;
  if (offset > r.size) { err = "range"; return false; }
  std::ifstream f(p, std::ios::binary);
  if (!f) { err = "unreadable"; return false; }
  f.seekg(std::streamoff(offset));
  out.resize(size_t(std::min<uint64_t>(length, r.size - offset)));
  if (!out.empty() && !f.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size()))) { err = "unreadable"; return false; }
  return true;
}

// ---------- sending ----------
struct Sends::Impl {
  struct Alive {
    std::mutex mu;
    bool on = true;
    std::function<void(const nlohmann::json&)> fn;
    void send(const nlohmann::json& e) {
      std::lock_guard<std::mutex> g(mu);
      if (on && fn) fn(e);
    }
  };
  struct File {
    std::string name, type, fid, token;
    uint64_t size = 0, got = 0;
    int state = 0;   // 0 waiting, 1 going, 2 sent, 3 failed, 4 not accepted
    std::string code;
  };
  struct Out {
    int id = 0;
    Device dev;
    std::vector<File> files;
    std::string session, spki, pin;
    std::string state = "asking";   // asking, accepted, done, declined, failed, cancelled
    std::unique_ptr<net::Upload> up;
    int cur = -1;
  };
  std::shared_ptr<Alive> alive = std::make_shared<Alive>();
  std::mutex mu;   // one block at a time; guards the map and each Out
  std::map<int, std::shared_ptr<Out>> outs;
  int next = 1;
};

Sends::Sends(std::function<void(const nlohmann::json&)> event) : impl_(std::make_shared<Impl>()) { impl_->alive->fn = std::move(event); }

Sends::~Sends() {
  std::vector<std::shared_ptr<Impl::Out>> left;
  {
    std::lock_guard<std::mutex> g(impl_->alive->mu);
    impl_->alive->on = false;
  }
  {
    std::lock_guard<std::mutex> g(impl_->mu);
    for (auto& kv : impl_->outs) left.push_back(kv.second);
    impl_->outs.clear();
  }
  for (auto& o : left) {
    o->up.reset();
    if (!o->session.empty() && o->state == "accepted") {
      Device d = o->dev;
      std::string path = "/api/localsend/v2/cancel?sessionId=" + urlEncode(o->session);
      std::thread([d, path] {
        net::Reply r;
        std::string e;
        net::request(d, "POST", path, "", "application/json", 5000, r, e);
      }).detach();
    }
  }
}

static nlohmann::json sfail(const std::string& code, const std::string& e) { return {{"ok", false}, {"code", code}, {"error", e}}; }

nlohmann::json Sends::start(const nlohmann::json& m) {
  if (state() != "on") return sfail("off", "files nearby are off");
  std::string id = m.value("device", "");
  Device dev;
  {
    std::lock_guard<std::mutex> g(mu);
    auto it = devs.find(id);
    if (it == devs.end()) return sfail("notfound", "unknown device");
    dev = it->second;
  }
  if (!m.contains("files") || !m["files"].is_array() || m["files"].empty() || m["files"].size() > kMaxFiles)
    return sfail("bad", "bad files");
  auto o = std::make_shared<Impl::Out>();
  o->dev = dev;
  if (m.contains("pin") && m["pin"].is_string()) {
    o->pin = m["pin"];
    if (o->pin.size() > 32 || o->pin.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string::npos)
      return sfail("bad", "bad pin");
  }
  for (auto& f : m["files"]) {
    if (!f.is_object() || !f.contains("name") || !f["name"].is_string() || !f.contains("size") || !f["size"].is_number_unsigned())
      return sfail("bad", "bad file");
    Impl::File one;
    one.name = safeRelPath(f["name"].get<std::string>());
    one.size = f["size"].get<uint64_t>();
    one.type = f.contains("type") && f["type"].is_string() ? clean(f["type"].get<std::string>(), 100) : "";
    if (one.type.empty()) one.type = "application/octet-stream";
    if (one.name.empty() || one.size > 0xFFFFFFFFull) return sfail("bad", "bad file (at most 4 GB each)");
    o->files.push_back(one);
  }
  {
    std::lock_guard<std::mutex> g(impl_->mu);
    int going = 0;
    for (auto& kv : impl_->outs)
      if (kv.second->state == "asking" || kv.second->state == "accepted") going++;
    if (going >= 4) return sfail("busy", "four transfers are going already");
    o->id = impl_->next++;
    impl_->outs[o->id] = o;
  }
  nlohmann::json body = {{"info", info(false)}, {"files", nlohmann::json::object()}};
  for (size_t i = 0; i < o->files.size(); i++) {
    o->files[i].fid = "f" + std::to_string(i);
    body["files"][o->files[i].fid] = {{"id", o->files[i].fid}, {"fileName", o->files[i].name}, {"size", o->files[i].size},
                                      {"fileType", o->files[i].type}, {"sha256", nullptr}, {"preview", nullptr},
                                      {"metadata", nullptr}};
  }
  auto alive = impl_->alive;
  std::weak_ptr<Impl> weak = impl_;
  std::string path = "/api/localsend/v2/prepare-upload" + (o->pin.empty() ? "" : "?pin=" + urlEncode(o->pin));
  std::thread([o, alive, weak, path, b = body.dump()] {
    net::Reply r;
    std::string err;
    bool ok = net::request(o->dev, "POST", path, b, "application/json", 180000, r, err);
    nlohmann::json ev = {{"event", "nearbySendState"}, {"send", o->id}};
    auto impl = weak.lock();
    if (!impl) return;
    std::lock_guard<std::mutex> g(impl->mu);
    if (o->state != "asking") return;   // cancelled meanwhile
    if (!ok) {
      o->state = "failed";
      ev["state"] = "failed";
      ev["code"] = err == "fingerprint" ? "fingerprint" : err == "tls" ? "tls" : "unreachable";
    } else if (r.status == 204) {
      o->state = "done";
      ev["state"] = "done";
    } else if (r.status == 200) {
      nlohmann::json j;
      try { j = nlohmann::json::parse(r.body); } catch (...) {}
      if (!j.is_object() || !j.contains("sessionId") || !j["sessionId"].is_string() || !j.contains("files") || !j["files"].is_object()) {
        o->state = "failed";
        ev["state"] = "failed";
        ev["code"] = "other";
      } else {
        o->session = j["sessionId"].get<std::string>().substr(0, 200);
        o->spki = r.spki;
        auto list = nlohmann::json::array();
        for (size_t i = 0; i < o->files.size(); i++) {
          auto& f = o->files[i];
          if (j["files"].contains(f.fid) && j["files"][f.fid].is_string()) {
            f.token = j["files"][f.fid].get<std::string>().substr(0, 200);
            list.push_back(i);
          } else {
            f.state = 4;
          }
        }
        o->state = list.empty() ? "declined" : "accepted";
        ev["state"] = o->state;
        ev["files"] = list;
      }
    } else {
      o->state = r.status == 403 ? "declined" : "failed";
      ev["state"] = o->state;
      if (r.status == 401) ev["code"] = "pin";
      else if (r.status == 409 || r.status == 429) ev["code"] = "busy";
      else if (r.status != 403) ev["code"] = "other";
    }
    alive->send(ev);
  }).detach();
  return {{"ok", true}, {"send", o->id}, {"chunk", kMaxChunk}};
}

void Sends::put(const std::vector<uint8_t>& d) {
  auto u32 = [&](size_t at) { return uint32_t(d[at]) | uint32_t(d[at + 1]) << 8 | uint32_t(d[at + 2]) << 16 | uint32_t(d[at + 3]) << 24; };
  if (d.size() < 16) return;
  uint32_t sid = u32(4), fi = u32(8), off = u32(12);
  size_t n = d.size() - 16;
  std::lock_guard<std::mutex> g(impl_->mu);
  auto it = impl_->outs.find(int(sid));
  auto bad = [&](const std::string& e) {
    impl_->alive->send({{"event", "nearbySent"}, {"send", sid}, {"file", fi}, {"ok", false}, {"code", "block"}, {"error", e}});
  };
  if (it == impl_->outs.end()) { bad("unknown transfer"); return; }
  auto o = it->second;
  if (o->state != "accepted" || fi >= o->files.size() || n > kMaxChunk) { bad("not now"); return; }
  auto& f = o->files[fi];
  if (f.state == 4 || f.state >= 2 || (o->cur >= 0 && o->cur != int(fi)) || off != f.got || f.got + n > f.size) { bad("out of order"); return; }
  std::string err;
  if (!o->up) {
    std::string path = "/api/localsend/v2/upload?sessionId=" + urlEncode(o->session) + "&fileId=" + urlEncode(f.fid) +
                       "&token=" + urlEncode(f.token);
    o->up = net::upload(o->dev, path, f.size, o->spki, err);
    if (!o->up) {
      f.state = 3;
      f.code = err == "fingerprint" ? "fingerprint" : "unreachable";
    } else {
      o->cur = int(fi);
      f.state = 1;
    }
  }
  if (o->up && n && !o->up->write(d.data() + 16, n, err)) {
    f.state = 3;
    f.code = err == "fingerprint" ? "fingerprint" : "unreachable";
  }
  if (f.state == 1) {
    f.got += n;
    impl_->alive->send({{"event", "nearbyPut"}, {"send", sid}, {"file", fi}, {"received", f.got}});
    if (f.got == f.size) {
      net::Reply r;
      if (!o->up->finish(r, err)) { f.state = 3; f.code = err == "fingerprint" ? "fingerprint" : "unreachable"; }
      else if (r.status == 200 || r.status == 204) f.state = 2;
      else { f.state = 3; f.code = r.status == 422 ? "checksum" : r.status == 403 ? "refused" : r.status == 409 ? "busy" : "other"; }
    }
  }
  if (f.state >= 2) {
    o->up.reset();
    o->cur = -1;
    nlohmann::json ev = {{"event", "nearbySent"}, {"send", sid}, {"file", fi}, {"ok", f.state == 2}};
    if (f.state == 3) ev["code"] = f.code;
    impl_->alive->send(ev);
  }
  bool all = std::all_of(o->files.begin(), o->files.end(), [](const Impl::File& x) { return x.state >= 2; });
  if (all) {
    o->state = "done";
    auto sent = nlohmann::json::array(), failed = nlohmann::json::array();
    for (size_t i = 0; i < o->files.size(); i++) {
      if (o->files[i].state == 2) sent.push_back(i);
      else if (o->files[i].state == 3) failed.push_back({{"file", i}, {"code", o->files[i].code}});
    }
    impl_->alive->send({{"event", "nearbySendDone"}, {"send", sid}, {"sent", sent}, {"failed", failed}});
    impl_->outs.erase(it);
  }
}

nlohmann::json Sends::cancel(int send) {
  std::shared_ptr<Impl::Out> o;
  {
    std::lock_guard<std::mutex> g(impl_->mu);
    auto it = impl_->outs.find(send);
    if (it == impl_->outs.end()) return sfail("notfound", "unknown transfer");
    o = it->second;
    impl_->outs.erase(it);
    o->up.reset();
    bool told = o->state == "accepted";
    o->state = "cancelled";
    if (told) {
      Device d = o->dev;
      std::string path = "/api/localsend/v2/cancel?sessionId=" + urlEncode(o->session);
      std::thread([d, path] {
        net::Reply r;
        std::string e;
        net::request(d, "POST", path, "", "application/json", 5000, r, e);
      }).detach();
    }
  }
  return {{"ok", true}, {"cancelled", true}};
}

std::string downloadsDir() { return downloads(); }

}  // namespace nearby
}  // namespace ob
