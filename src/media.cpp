// Music on the home network (0.12.0): UPnP/DLNA media servers. See media.h
// and DESIGN decision 20.
#include "media.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include "sha256.h"
#include "upnp.h"

namespace ob {
namespace media {

namespace {
using namespace cast::net;

constexpr size_t kMaxServers = 64;
constexpr size_t kMaxKeys = 50000;          // songs and covers given out to pages
constexpr size_t kMaxBrowse = 2 * 1024 * 1024;
constexpr uint32_t kMaxArt = 2 * 1024 * 1024;
constexpr int kReadMs = 20000;

std::mutex mu;
std::vector<Server> kept;
bool searched = false;
struct Target {
  std::string server;    // its id
  std::string host;
  int port = 0;
  std::string path;
  bool art = false;
};
std::map<std::string, Target> keys;

bool describe(const std::string& location, Server& r) {
  Url loc;
  if (!parseUrl(location, loc) || !cast::privateIPv4(loc.host)) return false;
  Answer a;
  cast::Error e;
  if (!http(loc, "GET", "", "", a, e) || a.status != 200) return false;
  const std::string& x = a.body;
  r.host = loc.host;
  r.port = loc.port;
  r.name = clean(unescapeXml(cast::xmlText(x, "friendlyName")), 120);
  r.vendor = clean(unescapeXml(cast::xmlText(x, "manufacturer")), 120);
  r.model = clean(unescapeXml(cast::xmlText(x, "modelName")), 120);
  std::string udn = safeId(unescapeXml(cast::xmlText(x, "UDN")));
  if (udn.size() > 5 && lower(udn.substr(0, 5)) == "uuid:") udn = udn.substr(5);
  r.id = "upnp:" + (udn.empty() ? safeId(loc.host + "_" + std::to_string(loc.port)) : udn);
  std::string base = trim(unescapeXml(cast::xmlText(x, "URLBase")));
  size_t p = 0;
  for (int guard = 0; guard < 64; guard++) {
    size_t s = x.find("<service>", p);
    if (s == std::string::npos) { s = x.find("<service ", p); if (s == std::string::npos) break; }
    size_t e2 = x.find("</service>", s);
    if (e2 == std::string::npos) break;
    std::string type = trim(unescapeXml(cast::xmlText(x, "serviceType", s, e2)));
    std::string ctl = unescapeXml(cast::xmlText(x, "controlURL", s, e2));
    std::string path;
    if (type.find(":service:ContentDirectory:") != std::string::npos && r.cdUrl.empty() && resolve(base, loc, ctl, path)) {
      r.cdUrl = path;
      r.cdType = type;
    }
    p = e2 + 10;
  }
  if (r.name.empty()) r.name = r.model.empty() ? r.host : r.model;
  return !r.cdUrl.empty() && r.cdType.size() <= 200;
}

bool find(const std::string& id, Server& out) {
  std::lock_guard<std::mutex> g(mu);
  for (auto& r : kept)
    if (r.id == id) { out = r; return true; }
  return false;
}

// A song's or cover's address from the server's answer: http on the
// server's own host and port only; the page gets a key for it.
std::string keyFor(const Server& s, const std::string& url, bool art) {
  Url u;
  if (!parseUrl(url, u) || u.host != s.host) return "";
  std::string k = sha256Hex(s.id + "|" + (art ? "a|" : "s|") + url).substr(0, 16);
  std::lock_guard<std::mutex> g(mu);
  if (keys.size() >= kMaxKeys && !keys.count(k)) keys.clear();   // pages ask again
  keys[k] = Target{s.id, u.host, u.port, u.path, art};
  return k;
}

// The XML of every <tag ...>...</tag> (or <tag .../>) in x, in order.
std::vector<std::string> elements(const std::string& x, const std::string& tag) {
  std::vector<std::string> out;
  size_t p = 0;
  while (out.size() < 5000) {
    size_t s = x.find("<" + tag, p);
    if (s == std::string::npos) break;
    char c = s + 1 + tag.size() < x.size() ? x[s + 1 + tag.size()] : '\0';
    if (c != ' ' && c != '>' && c != '/' && c != '\t' && c != '\r' && c != '\n') { p = s + 1; continue; }
    size_t gt = x.find('>', s);
    if (gt == std::string::npos) break;
    if (x[gt - 1] == '/') { out.push_back(x.substr(s, gt - s + 1)); p = gt + 1; continue; }
    size_t e = x.find("</" + tag + ">", gt);
    if (e == std::string::npos) break;
    out.push_back(x.substr(s, e + tag.size() + 3 - s));
    p = e + tag.size() + 3;
  }
  return out;
}

// The text of the first <...:name> or <name> element of an item.
std::string field(const std::string& el, const std::string& name) { return clean(unescapeXml(cast::xmlText(el, name)), 200); }

bool playable(const std::string& mime) {
  static const char* ok[] = {"audio/mpeg", "audio/mp3", "audio/mp4", "audio/x-m4a", "audio/aac", "audio/flac", "audio/x-flac",
                             "audio/ogg", "audio/x-ogg", "audio/opus", "audio/wav", "audio/x-wav", "audio/wave", "audio/webm"};
  for (auto* m : ok)
    if (mime == m) return true;
  return false;
}

}  // namespace

std::string attr(const std::string& tagText, const std::string& name) {
  size_t gt = tagText.find('>');
  std::string open = tagText.substr(0, gt == std::string::npos ? tagText.size() : gt);
  size_t p = 0;
  while (true) {
    p = open.find(name + "=", p);
    if (p == std::string::npos) return "";
    if (p > 0 && open[p - 1] != ' ' && open[p - 1] != '\t' && open[p - 1] != '\n' && open[p - 1] != '\r') { p++; continue; }
    size_t q = p + name.size() + 1;
    if (q >= open.size() || (open[q] != '"' && open[q] != '\'')) return "";
    size_t e = open.find(open[q], q + 1);
    if (e == std::string::npos) return "";
    return unescapeXml(open.substr(q + 1, e - q - 1));
  }
}

int durationSeconds(const std::string& hms) {
  // H+:MM:SS[.F+]
  int h = 0, m = 0;
  double s = 0;
  if (std::sscanf(hms.c_str(), "%d:%d:%lf", &h, &m, &s) != 3 || h < 0 || m < 0 || m > 59 || s < 0 || s >= 60 || h > 99) return 0;
  return h * 3600 + m * 60 + int(s + 0.5);
}

nlohmann::json parseDidl(const std::string& didl) {
  auto folders = nlohmann::json::array(), songs = nlohmann::json::array();
  for (auto& c : elements(didl, "container")) {
    std::string id = attr(c, "id");
    if (id.empty() || id.size() > 500) continue;
    nlohmann::json f = {{"id", clean(id, 500)}, {"name", field(c, "title")}};
    std::string n = attr(c, "childCount");
    if (!n.empty() && n.size() < 9 && n.find_first_not_of("0123456789") == std::string::npos) f["count"] = std::atoi(n.c_str());
    folders.push_back(f);
  }
  for (auto& it : elements(didl, "item")) {
    std::string cls = field(it, "class");
    if (cls.rfind("object.item.audioItem", 0) != 0) continue;
    std::string url, mime, any, anyMime;
    double size = 0;
    int dur = 0;
    for (auto& r : elements(it, "res")) {
      std::string pi = attr(r, "protocolInfo");
      if (pi.rfind("http-get:", 0) != 0) continue;
      size_t a = pi.find(':', 9);
      size_t b = a == std::string::npos ? a : pi.find(':', a + 1);
      std::string m = b == std::string::npos ? "" : lower(trim(pi.substr(a + 1, b - a - 1)));
      std::string u = trim(unescapeXml(cast::xmlText(r, "res")));
      if (u.empty() && r.find("/>") != std::string::npos) continue;
      if (any.empty()) { any = u; anyMime = m; }
      if (url.empty() && playable(m)) {
        url = u;
        mime = m;
        std::string sz = attr(r, "size");
        if (!sz.empty() && sz.size() < 16 && sz.find_first_not_of("0123456789") == std::string::npos) size = std::atof(sz.c_str());
        dur = durationSeconds(attr(r, "duration"));
      }
    }
    if (url.empty()) { url = any; mime = anyMime; }
    if (url.empty() || url.size() > 2048) continue;
    if (mime.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789/.+-") != std::string::npos || mime.size() > 60) mime = "";
    nlohmann::json s = {{"id", clean(attr(it, "id"), 500)}, {"title", field(it, "title")}, {"url", url}, {"mime", mime}};
    std::string artist = field(it, "artist");
    if (artist.empty()) artist = field(it, "creator");
    if (!artist.empty()) s["artist"] = artist;
    std::string album = field(it, "album");
    if (!album.empty()) s["album"] = album;
    std::string tn = field(it, "originalTrackNumber");
    if (!tn.empty() && tn.size() < 5 && tn.find_first_not_of("0123456789") == std::string::npos) s["track"] = std::atoi(tn.c_str());
    if (dur > 0) s["duration"] = dur;
    if (size > 0) s["size"] = size;
    std::string art = trim(unescapeXml(cast::xmlText(it, "albumArtURI")));
    if (!art.empty() && art.size() <= 2048) s["artUrl"] = art;
    songs.push_back(s);
  }
  return {{"folders", folders}, {"songs", songs}};
}

nlohmann::json toJson(const Server& s) {
  return {{"id", s.id}, {"name", s.name}, {"vendor", s.vendor}, {"model", s.model}};
}

std::vector<Server> servers(bool full) {
  {
    std::lock_guard<std::mutex> g(mu);
    if (searched && !full) return kept;
  }
  std::vector<Server> found;
  for (auto& loc : ssdpSearch("urn:schemas-upnp-org:device:MediaServer:1")) {
    Server r;
    if (!describe(loc, r)) continue;
    bool dup = false;
    for (auto& f : found) dup = dup || f.id == r.id;
    if (!dup && found.size() < kMaxServers) found.push_back(r);
  }
  std::sort(found.begin(), found.end(), [](const Server& a, const Server& b) { return lower(a.name) < lower(b.name); });
  std::lock_guard<std::mutex> g(mu);
  kept = found;
  searched = true;
  return kept;
}

bool browse(const std::string& id, const std::string& object, int start, int count, nlohmann::json& out, cast::Error& err) {
  Server s;
  if (!find(id, s)) { err = {"notfound", "that server is not in the list"}; return false; }
  std::string args = "<ObjectID>" + cast::xmlEscape(object) + "</ObjectID><BrowseFlag>BrowseDirectChildren</BrowseFlag>"
                     "<Filter>*</Filter><StartingIndex>" + std::to_string(start) + "</StartingIndex><RequestedCount>" +
                     std::to_string(count) + "</RequestedCount><SortCriteria></SortCriteria>";
  std::string env =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
      "<s:Body><u:Browse xmlns:u=\"" + cast::xmlEscape(s.cdType) + "\">" + args + "</u:Browse></s:Body></s:Envelope>";
  Url u;
  u.host = s.host;
  u.port = s.port;
  u.path = s.cdUrl;
  Answer a;
  std::string h = "Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPACTION: \"" + s.cdType + "#Browse\"\r\n";
  if (!http(u, "POST", h, env, a, err, kMaxBrowse, 15000, false)) return false;
  if (a.status != 200) {
    std::string code = clean(cast::xmlText(a.body, "errorCode"), 16);
    err = {code == "701" ? "notfound" : "other", "the server refused to list that folder" + (code.empty() ? "" : " (" + code + ")")};
    return false;
  }
  // The DIDL-Lite comes escaped inside <Result>.
  std::string didl = unescapeXml(cast::xmlText(a.body, "Result"));
  nlohmann::json d = parseDidl(didl);
  for (auto& song : d["songs"]) {
    std::string k = keyFor(s, song["url"].get<std::string>(), false);
    song.erase("url");
    if (song.contains("artUrl")) {
      std::string ak = keyFor(s, song["artUrl"].get<std::string>(), true);
      song.erase("artUrl");
      if (!ak.empty()) song["art"] = ak;
    }
    song["key"] = k;
  }
  auto songs = nlohmann::json::array();
  for (auto& song : d["songs"])
    if (!song["key"].get<std::string>().empty()) songs.push_back(song);
  std::string total = trim(cast::xmlText(a.body, "TotalMatches"));
  int tot = total.size() < 9 && !total.empty() && total.find_first_not_of("0123456789") == std::string::npos ? std::atoi(total.c_str()) : 0;
  out = {{"total", tot}, {"folders", d["folders"]}, {"songs", songs}};
  return true;
}

bool read(const std::string& key, uint64_t offset, uint32_t length, std::vector<uint8_t>& data, uint64_t& size, cast::Error& err) {
  Target t;
  {
    std::lock_guard<std::mutex> g(mu);
    auto it = keys.find(key);
    if (it == keys.end()) { err = {"notfound", "list the folder again"}; return false; }
    t = it->second;
  }
  uint32_t max = t.art ? kMaxArt : kMaxChunk;
  if (length > max) length = max;
  Url u;
  u.host = t.host;
  u.port = t.port;
  u.path = t.path;
  Answer a;
  std::string range = "Range: bytes=" + std::to_string(offset) + "-" + std::to_string(offset + length - 1) + "\r\n";
  if (!http(u, "GET", range, "", a, err, length, kReadMs, true)) return false;
  if (a.status == 416) { size = offset; data.clear(); return true; }   // past the end
  if (a.status == 206) {
    std::string cr = header("\r\n" + a.headers, "content-range");   // bytes a-b/total
    size_t sl = cr.find('/');
    size = sl != std::string::npos && cr.compare(sl + 1, 1, "*") != 0 ? std::strtoull(cr.c_str() + sl + 1, nullptr, 10) : 0;
    size_t sp = cr.find(' ');
    uint64_t from = sp == std::string::npos ? offset : std::strtoull(cr.c_str() + sp + 1, nullptr, 10);
    if (from != offset) { err = {"other", "the server sent another part"}; return false; }
  } else if (a.status == 200) {
    // no Range: only the start of the file is usable
    if (offset != 0) { err = {"norange", "the server cannot send a file in parts"}; return false; }
    std::string cl = header("\r\n" + a.headers, "content-length");
    size = cl.empty() ? 0 : std::strtoull(cl.c_str(), nullptr, 10);
  } else {
    err = {a.status == 404 ? "notfound" : "other", "the server answered " + std::to_string(a.status)};
    return false;
  }
  if (a.body.size() > length) a.body.resize(length);
  data.assign(a.body.begin(), a.body.end());
  if (!size) size = offset + data.size();
  return true;
}

void addTestTarget(const std::string& hostPort) { cast::addTestTarget(hostPort); }

}  // namespace media
}  // namespace ob
