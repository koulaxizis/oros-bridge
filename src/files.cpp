// File rules (0.19.0): see files.h and DESIGN.md decision 26.
#include "files.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include "sha256.h"
#include "watch.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace ob {
namespace files {
namespace fs = std::filesystem;
namespace {

std::mutex mu;   // the log and the cap
Config* cfg = nullptr;
nlohmann::json log = nlohmann::json::array();   // oldest first
std::deque<int64_t> recentOps;                  // when the last moves and copies ran

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
int perMinute() {
  const char* e = std::getenv("OROS_BRIDGE_FILES_PER_MIN");   // the tests use a small cap
  int v = e ? std::atoi(e) : 0;
  return v >= 1 && v <= 1000 ? v : kPerMinute;
}
// a string field, "" when it is missing or not a string
std::string str(const nlohmann::json& j, const char* k) {
  return j.is_object() && j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string();
}
nlohmann::json fail(const std::string& code, const std::string& e) { return {{"ok", false}, {"code", code}, {"error", e}}; }

fs::path logPath() { return fs::u8path(cfg->dir()) / "moves.json"; }
void loadLog() {
  std::ifstream in(logPath(), std::ios::binary);
  if (!in) return;
  try {
    auto j = nlohmann::json::parse(in);
    if (j.is_object() && j.contains("moves") && j["moves"].is_array()) log = j["moves"];
  } catch (...) {}
}
void saveLog() {   // with mu held; written next to it and renamed, so a crash never leaves half a log
  std::error_code ec;
  fs::create_directories(fs::u8path(cfg->dir()), ec);
  fs::path tmp = logPath();
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << nlohmann::json{{"ver", 1}, {"moves", log}}.dump();
  }
  fs::rename(tmp, logPath(), ec);
}

// Is a moved file (or a copy) allowed now? Counts it when it is.
bool takeTurn(int64_t& waitMs) {
  std::lock_guard<std::mutex> g(mu);
  int64_t now = nowMs();
  while (!recentOps.empty() && now - recentOps.front() >= 60000) recentOps.pop_front();
  if (int(recentOps.size()) >= perMinute()) {
    waitMs = 60000 - (now - recentOps.front());
    return false;
  }
  recentOps.push_back(now);
  return true;
}

bool badName(const std::string& n) {
  if (n.empty() || n.size() > 255 || n == "." || n == "..") return true;
  for (unsigned char c : n)
    if (c < 32 || c == 127 || std::strchr("/\\:*?\"<>|", c)) return true;
  return false;
}

// a folder that is there and is a folder, not a link (or reparse point)
bool realDir(const fs::path& p) {
#ifdef _WIN32
  DWORD a = GetFileAttributesW(p.wstring().c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
  struct stat st;
  return lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}
bool here(const fs::path& p) {
#ifdef _WIN32
  return GetFileAttributesW(p.wstring().c_str()) != INVALID_FILE_ATTRIBUTES;
#else
  struct stat st;
  return lstat(p.c_str(), &st) == 0;
#endif
}

// The watched folder and the folder below it, made where missing. Every
// folder on the way must be a real folder (a link out of the watched
// folder is refused). err: "badfolder"
bool resolveDir(const std::string& folder, const std::string& sub, bool make, fs::path& out, std::string& err) {
  if (!watch::isWatched(folder)) { err = "badfolder"; return false; }
  fs::path p = fs::u8path(folder);
  if (!realDir(p)) { err = "badfolder"; return false; }
  size_t i = 0;
  while (i < sub.size()) {
    size_t j = sub.find('/', i);
    if (j == std::string::npos) j = sub.size();
    p /= fs::u8path(sub.substr(i, j - i));
    if (!here(p)) {
      std::error_code ec;
      if (!make || !fs::create_directory(p, ec)) { err = "badfolder"; return false; }
    }
    if (!realDir(p)) { err = "badfolder"; return false; }
    i = j + 1;
  }
  out = p;
  return true;
}

// "name.ext", "name (2).ext" … the first name that is free in dir
std::string freeName(const fs::path& dir, const std::string& name, int from = 1) {
  std::string base = name, ext;
  size_t dot = name.rfind('.');
  if (dot != std::string::npos && dot > 0) { base = name.substr(0, dot); ext = name.substr(dot); }
  for (int i = from; i < 1000; i++) {
    std::string n = i == 1 ? name : base + " (" + std::to_string(i) + ")" + ext;
    if (!here(dir / fs::u8path(n))) return n;
  }
  return "";
}

#ifdef _WIN32
bool moveNoReplace(const fs::path& a, const fs::path& b, bool& taken, bool sameDiskOnly) {
  taken = false;
  DWORD fl = MOVEFILE_WRITE_THROUGH | (sameDiskOnly ? 0 : MOVEFILE_COPY_ALLOWED);   // never MOVEFILE_REPLACE_EXISTING
  if (MoveFileExW(a.wstring().c_str(), b.wstring().c_str(), fl)) return true;
  DWORD e = GetLastError();
  taken = e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS;
  return false;
}
#else
// rename that never replaces: renameat2(RENAME_NOREPLACE) on Linux; where
// the file system does not take it, a hard link (which fails on a taken
// name) and then the old name goes. xdev: the two are on different disks.
bool moveNoReplace(const fs::path& a, const fs::path& b, bool& taken, bool& xdev) {
  taken = xdev = false;
#if defined(__linux__) && defined(RENAME_NOREPLACE)
  if (renameat2(AT_FDCWD, a.c_str(), AT_FDCWD, b.c_str(), RENAME_NOREPLACE) == 0) return true;
  if (errno == EEXIST) { taken = true; return false; }
  if (errno == EXDEV) { xdev = true; return false; }
  if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP) return false;
#endif
  if (link(a.c_str(), b.c_str()) != 0) {
    if (errno == EEXIST) taken = true;
    else if (errno == EXDEV) xdev = true;
    else if (errno == EPERM || errno == ENOTSUP || errno == EOPNOTSUPP) {   // FAT, exFAT: no links; a plain rename after a check
      if (here(b)) { taken = true; return false; }
      return std::rename(a.c_str(), b.c_str()) == 0;
    }
    return false;
  }
  if (unlink(a.c_str()) != 0) { unlink(b.c_str()); return false; }   // b is our own new link to the same file
  return true;
}
#endif

// Copies a into dir as name (or the next free name), whole or not at all:
// written as a hidden ".<name>.oros.part", its time set to a's, then
// renamed without replacing. → the name used, "" on failure.
std::string copyInto(const fs::path& a, const fs::path& dir, const std::string& name, int64_t mtime, std::string& err) {
  fs::path part = dir / fs::u8path("." + name + ".oros.part");
  std::error_code ec;
  if (here(part)) { err = "failed"; return ""; }   // another copy of it is running (or was cut off): left alone
#ifdef _WIN32
  if (!CopyFileExW(a.wstring().c_str(), part.wstring().c_str(), nullptr, nullptr, nullptr, COPY_FILE_FAIL_IF_EXISTS)) { err = "failed"; return ""; }
  (void)mtime;   // CopyFileEx keeps the time
#else
  int in = open(a.c_str(), O_RDONLY | O_NOFOLLOW);
  if (in < 0) { err = "failed"; return ""; }
  int out = open(part.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
  if (out < 0) { close(in); err = "failed"; return ""; }
  std::vector<char> buf(1 << 20);
  bool ok = true;
  for (;;) {
    ssize_t n = read(in, buf.data(), buf.size());
    if (n < 0) { ok = false; break; }
    if (n == 0) break;
    for (ssize_t w = 0; w < n;) {
      ssize_t k = write(out, buf.data() + w, size_t(n - w));
      if (k <= 0) { ok = false; break; }
      w += k;
    }
    if (!ok) break;
  }
  if (ok && fsync(out) != 0) ok = false;
  struct timespec ts[2];
  ts[0].tv_sec = ts[1].tv_sec = mtime / 1000;
  ts[0].tv_nsec = ts[1].tv_nsec = (mtime % 1000) * 1000000;
  if (ok) futimens(out, ts);
  close(in);
  if (close(out) != 0) ok = false;
  if (!ok) { fs::remove(part, ec); err = "failed"; return ""; }   // only our own unfinished copy
#endif
  for (int tries = 0; tries < 5; tries++) {
    std::string n = freeName(dir, name);
    if (n.empty()) break;
    bool taken = false;
#ifdef _WIN32
    bool done = moveNoReplace(part, dir / fs::u8path(n), taken, true);
#else
    bool xdev = false;
    bool done = moveNoReplace(part, dir / fs::u8path(n), taken, xdev);
#endif
    if (done) return n;
    if (!taken) break;
  }
  fs::remove(part, ec);
  err = "failed";
  return "";
}

struct Src {
  std::string folder, sub, name;
  uint64_t size = 0;
  int64_t mtime = 0;
};

// The file a request names: a key the watcher reported, or a folder, sub,
// name, size and time (from fileList). It must be there now, a plain file
// with that size and time. err: "notfound", "changed", "badfolder"
bool source(const nlohmann::json& m, Src& s, fs::path& p, std::string& err) {
  if (m.contains("key")) {
    if (!m["key"].is_string()) { err = "notfound"; return false; }
    WatchedFile w;
    if (!watch::find(m["key"], w)) { err = "notfound"; return false; }
    s.folder = w.folder; s.name = w.name; s.size = w.size; s.mtime = w.mtime;
    if (!cleanSub(w.sub, s.sub)) { err = "notfound"; return false; }   // SUB-1: a file in a folder below
  } else {
    if (!m.contains("folder") || !m["folder"].is_string() || !m.contains("name") || !m["name"].is_string()) { err = "notfound"; return false; }
    s.folder = m["folder"];
    s.name = m["name"];
    if (!cleanSub(str(m, "sub"), s.sub)) { err = "badfolder"; return false; }
    double size = m.contains("size") && m["size"].is_number() ? m["size"].get<double>() : -1.0;
    double mtime = m.contains("mtime") && m["mtime"].is_number() ? m["mtime"].get<double>() : -1.0;
    if (!(size >= 0 && size <= 1e15) || !(mtime >= 0 && mtime <= 1e15)) { err = "notfound"; return false; }
    s.size = uint64_t(size);
    s.mtime = int64_t(mtime);
  }
  if (badName(s.name)) { err = "notfound"; return false; }
  fs::path dir;
  if (!resolveDir(s.folder, s.sub, false, dir, err)) return false;
  p = dir / fs::u8path(s.name);
  uint64_t size;
  int64_t mtime;
  if (!watch::statPlain(p, size, mtime)) { err = "notfound"; return false; }
  if (size != s.size || mtime != s.mtime) { err = "changed"; return false; }
  return true;
}

nlohmann::json place(const std::string& folder, const std::string& sub, const std::string& name) {
  return {{"folder", folder}, {"sub", sub}, {"name", name}};
}

// Moves (or copies) the checked file p into dir. → the name it got there.
std::string put(const fs::path& p, const Src& s, const fs::path& dir, bool copy, std::string& err) {
  if (copy) {
    if (s.size > kMaxCopy) { err = "toolarge"; return ""; }
    return copyInto(p, dir, s.name, s.mtime, err);
  }
  for (int tries = 0; tries < 5; tries++) {
    std::string n = freeName(dir, s.name);
    if (n.empty()) break;
    bool taken = false;
#ifdef _WIN32
    if (moveNoReplace(p, dir / fs::u8path(n), taken, true)) return n;
    if (taken) continue;
    if (GetLastError() != ERROR_NOT_SAME_DEVICE) break;
    bool xdev = true;
#else
    bool xdev = false;
    if (moveNoReplace(p, dir / fs::u8path(n), taken, xdev)) return n;
    if (taken) continue;
    if (!xdev) break;
#endif
    if (xdev) {   // another disk: a whole copy first, then the original goes only if it is still the same file
      if (s.size > kMaxCopy) { err = "toolarge"; return ""; }
      std::string got = copyInto(p, dir, s.name, s.mtime, err);
      if (got.empty()) return "";
      uint64_t size;
      int64_t mtime;
      std::error_code ec;
      if (!watch::statPlain(p, size, mtime) || size != s.size || mtime != s.mtime) { err = "copied"; return got; }   // changed meanwhile: both stay
      if (!fs::remove(p, ec)) { err = "copied"; return got; }
      return got;
    }
  }
  err = "failed";
  return "";
}

std::string newId() { return randomHex(6); }

nlohmann::json doMove(const nlohmann::json& m) {
  bool copy = m.contains("copy") && m["copy"].is_boolean() && m["copy"].get<bool>();
  Src s;
  fs::path p, dir;
  std::string err, sub;
  if (!m.contains("to") || !m["to"].is_object()) return fail("badfolder", "no destination");
  const auto& to = m["to"];
  std::string toFolder = str(to, "folder");
  if (!cleanSub(str(to, "sub"), sub)) return fail("badfolder", "a bad folder below the destination");
  if (!source(m, s, p, err)) return fail(err, "the file is not there as it was: " + err);
  if (!resolveDir(toFolder, sub, false, dir, err) && !watch::isWatched(toFolder)) return fail("badfolder", "the destination is not a watched folder");
  fs::path from = p.parent_path();
  std::error_code ec;
  if (fs::exists(dir, ec) && fs::equivalent(dir, from, ec)) return fail("same", "the file is in that folder already");
  int64_t wait = 0;
  if (!takeTurn(wait)) return {{"ok", false}, {"code", "limit"}, {"error", "too many moves this minute"}, {"wait", wait}};
  if (!resolveDir(toFolder, sub, true, dir, err)) return fail(err, "the destination folder cannot be made");
  std::string got = put(p, s, dir, copy, err);
  if (got.empty()) return fail(err, "the file was not " + std::string(copy ? "copied" : "moved") + ": " + err);
  watch::expect(toFolder, sub.empty() ? got : sub + "/" + got, s.size, s.mtime);   // never news: no rule runs on its own result
  nlohmann::json e = {{"id", newId()}, {"at", nowMs()}, {"op", copy ? "copy" : "move"}, {"from", place(s.folder, s.sub, s.name)},
                      {"to", place(toFolder, sub, got)}, {"size", s.size}, {"mtime", s.mtime}};
  if (m.contains("rule") && m["rule"].is_string() && m["rule"].get<std::string>().size() <= 80) e["rule"] = m["rule"];
  if (err == "copied") e["kept"] = true;   // another disk, and the original changed meanwhile: both stay
  {
    std::lock_guard<std::mutex> g(mu);
    log.push_back(e);
    while (log.size() > kLog) log.erase(log.begin());
    saveLog();
  }
  nlohmann::json out = {{"ok", true}, {"move", e}};
  return out;
}

nlohmann::json doUndo(const nlohmann::json& m) {
  std::string id = str(m, "move");
  nlohmann::json e;
  {
    std::lock_guard<std::mutex> g(mu);
    for (auto& x : log)
      if (x.value("id", "") == id) e = x;
  }
  if (e.is_null()) return fail("notfound", "no such move");
  if (e.contains("undone")) return fail("done", "already undone");
  if (e.value("op", "") != "move" || e.contains("kept")) return fail("copy", "a copy left the original where it was");
  Src s;
  s.folder = e["to"].value("folder", "");
  s.name = e["to"].value("name", "");
  cleanSub(e["to"].value("sub", ""), s.sub);
  s.size = e.value("size", uint64_t(0));
  s.mtime = e.value("mtime", int64_t(0));
  nlohmann::json req = {{"folder", s.folder}, {"sub", s.sub}, {"name", s.name}, {"size", s.size}, {"mtime", s.mtime}};
  fs::path p, dir;
  std::string err, sub;
  if (!source(req, s, p, err)) return fail(err, "the file is not where it was put: " + err);
  std::string back = e["from"].value("folder", "");
  cleanSub(e["from"].value("sub", ""), sub);
  if (!resolveDir(back, sub, true, dir, err)) return fail("badfolder", "its old folder is no longer watched");
  std::string want = e["from"].value("name", s.name);
  std::string got;
  {
    fs::path pathNow = p;
    std::string n = freeName(dir, want);
    bool taken = false;
#ifdef _WIN32
    bool ok = !n.empty() && moveNoReplace(pathNow, dir / fs::u8path(n), taken, false);
#else
    bool xdev = false;
    bool ok = !n.empty() && moveNoReplace(pathNow, dir / fs::u8path(n), taken, xdev);
    if (!ok && xdev) {
      std::string g2 = copyInto(pathNow, dir, want, s.mtime, err);
      uint64_t size;
      int64_t mtime;
      std::error_code ec;
      if (!g2.empty() && watch::statPlain(pathNow, size, mtime) && size == s.size && mtime == s.mtime) fs::remove(pathNow, ec);
      ok = !g2.empty();
      n = g2;
    }
#endif
    if (!ok) return fail("failed", "the file could not go back");
    got = n;
  }
  watch::expect(back, sub.empty() ? got : sub + "/" + got, s.size, s.mtime);   // back home: not news again
  {
    std::lock_guard<std::mutex> g(mu);
    for (auto& x : log)
      if (x.value("id", "") == id) { x["undone"] = nowMs(); x["back"] = got; }
    saveLog();
  }
  return {{"ok", true}, {"name", got}};
}

nlohmann::json doList(const nlohmann::json& m) {
  std::string folder = str(m, "folder"), sub, err;
  if (!cleanSub(str(m, "sub"), sub)) return fail("badfolder", "a bad folder below");
  fs::path dir;
  if (!resolveDir(folder, sub, false, dir, err)) return fail("badfolder", "not a watched folder");
  double older = m.contains("before") && m["before"].is_number() ? m["before"].get<double>() : 0.0;   // only files last changed before this moment (ms)
  int depth = m.contains("depth") && m["depth"].is_number_integer() && m["depth"].get<int>() == 1 ? 1 : 0;
  std::vector<std::string> skip;           // folders below that are left out (an archive's own)
  if (m.contains("skip") && m["skip"].is_array())
    for (auto& x : m["skip"])
      if (x.is_string() && skip.size() < 16) skip.push_back(x);
  auto out = nlohmann::json::array();
  std::vector<std::pair<std::string, fs::path>> dirs = {{"", dir}};
  if (depth == 1) {
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; it != end && dirs.size() < 64; it.increment(ec)) {
      if (ec) break;
      std::string n = it->path().filename().u8string();
      if (watch::ignored(n) || badName(n) || !realDir(it->path())) continue;
      if (std::find(skip.begin(), skip.end(), n) != skip.end()) continue;
      dirs.push_back({n, it->path()});
    }
  }
  for (auto& d : dirs) {
    std::error_code ec;
    for (fs::directory_iterator it(d.second, fs::directory_options::skip_permission_denied, ec), end; it != end && out.size() < kMaxList; it.increment(ec)) {
      if (ec) break;
      std::string n = it->path().filename().u8string();
      if (watch::ignored(n) || badName(n)) continue;
      uint64_t size;
      int64_t mtime;
      if (!watch::statPlain(it->path(), size, mtime)) continue;
      if (older > 0 && double(mtime) >= older) continue;
      std::string s = sub.empty() ? d.first : d.first.empty() ? sub : sub + "/" + d.first;
      out.push_back({{"sub", s}, {"name", n}, {"size", size}, {"mtime", mtime}, {"kind", watch::kindOf(n)}});
    }
  }
  return {{"ok", true}, {"files", out}};
}

std::string lower(std::string s) {
  for (auto& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return s;
}

// A reported "<file>.sha256" (sha256sum's "<hex>  name", or the bare
// hex): the file beside it is hashed. Reads only.
nlohmann::json doCheck(const nlohmann::json& m) {
  Src s;
  fs::path p;
  std::string err;
  if (!source(m, s, p, err)) return fail(err, "the .sha256 file is not there as it was");
  std::string ln = lower(s.name);
  if (ln.size() <= 7 || ln.compare(ln.size() - 7, 7, ".sha256") != 0) return fail("notsum", "not a .sha256 file");
  if (s.size > 4096) return {{"ok", true}, {"result", "nohash"}, {"name", s.name.substr(0, s.name.size() - 7)}};
  std::ifstream in(p, std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::string want;
  for (size_t i = 0; i < text.size() && want.size() < 64; i++) {
    char c = text[i];
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) want += char(c | 0x20);
    else break;
  }
  std::string target = s.name.substr(0, s.name.size() - 7);
  if (want.size() != 64 || (text.size() > 64 && !std::isspace((unsigned char)text[64]))) return {{"ok", true}, {"result", "nohash"}, {"name", target}};
  fs::path tp = p.parent_path() / fs::u8path(target);
  uint64_t size;
  int64_t mtime;
  if (!watch::statPlain(tp, size, mtime)) return {{"ok", true}, {"result", "nofile"}, {"name", target}};
  if (size > kMaxCheck) return fail("toolarge", "the file is too large to check");
  std::ifstream f(tp, std::ios::binary);
  if (!f) return fail("unreadable", "the file cannot be read");
  Sha256 h;
  std::vector<char> buf(1 << 20);
  while (f) {
    f.read(buf.data(), std::streamsize(buf.size()));
    if (f.gcount() > 0) h.update(buf.data(), size_t(f.gcount()));
  }
  if (f.bad()) return fail("unreadable", "the file cannot be read");
  auto d = h.finish();
  static const char* hx = "0123456789abcdef";
  std::string got;
  for (auto b : d) { got += hx[b >> 4]; got += hx[b & 15]; }
  return {{"ok", true}, {"result", got == want ? "ok" : "bad"}, {"name", target}, {"size", size}};
}
}  // namespace

bool cleanSub(const std::string& raw, std::string& out) {
  out.clear();
  if (raw.size() > 400) return false;
  std::string s = raw;
  std::replace(s.begin(), s.end(), '\\', '/');
  int parts = 0;
  size_t i = 0;
  while (i <= s.size() && !s.empty()) {
    size_t j = s.find('/', i);
    if (j == std::string::npos) j = s.size();
    std::string n = s.substr(i, j - i);
    if (!n.empty()) {
      if (badName(n) || n[0] == '.' || n.size() > 120 || n.back() == ' ' || n.back() == '.' || ++parts > 4) return false;
      out += (out.empty() ? "" : "/") + n;
    }
    i = j + 1;
    if (j == s.size()) break;
  }
  return true;
}

void start(Config& c) {
  std::lock_guard<std::mutex> g(mu);
  cfg = &c;
  loadLog();
}

nlohmann::json command(const std::string& op, const nlohmann::json& m) {
  if (!cfg) return fail("off", "not started");
  if (op == "fileMove") return doMove(m);
  if (op == "fileUndo") return doUndo(m);
  if (op == "fileList") return doList(m);
  if (op == "fileCheck") return doCheck(m);
  if (op == "fileMoves") {
    std::lock_guard<std::mutex> g(mu);
    return {{"ok", true}, {"moves", log}, {"perMinute", perMinute()}};
  }
  return fail("unknown", "unknown op");
}
}
}
