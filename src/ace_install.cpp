// The ACE-Step installer (0.16.0). See ace_install.h and DESIGN decision 25.
#include "ace_install.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <cstring>
#include <cwchar>
#include <functional>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>
#include "ace.h"
#include "ace_install_files.h"   // kAceInstall (res/ace_install.py), kAceManifest (res/ace_manifest.json), made by CMake
#include "sha256.h"
#include "update.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;

namespace ob {
namespace aceinstall {
namespace {

constexpr double kGB = 1e9;
constexpr double kNeedRamGB = 24, kNeedVramGB = 6, kNeedAppleGB = 16;

struct Child {
#ifdef _WIN32
  HANDLE proc = nullptr, job = nullptr;
#else
  pid_t pid = 0;
#endif
};

struct State {
  std::mutex mu;
  std::string state = "idle", step, code, error;
  double pct = -1;
  uint64_t done = 0, total = 0;
  bool running = false, cancelling = false;
  Child child;
  bool childAlive = false;
};
State& S() {
  static State* s = new State;
  return *s;
}

// The pinned list: the built-in one; OROS_ACE_MANIFEST names another file
// (the tests, with a local server and a stand-in uv)
const std::string& manifestText() {
  static const std::string t = [] {
    if (const char* o = std::getenv("OROS_ACE_MANIFEST")) {
      std::ifstream f(fs::u8path(o), std::ios::binary);
      std::string x((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
      if (!x.empty()) return x;
    }
    return std::string(reinterpret_cast<const char*>(kAceManifest), sizeof kAceManifest);
  }();
  return t;
}
const nlohmann::json& manifest() {
  static nlohmann::json m = nlohmann::json::parse(manifestText());
  return m;
}

std::string platformKey() {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  return "windows-x64";
#elif defined(__APPLE__) && defined(__aarch64__)
  return "macos-arm64";
#elif defined(__linux__) && defined(__x86_64__)
  return "linux-x64";
#elif defined(__linux__) && defined(__aarch64__)
  return "linux-arm64";
#else
  return "";
#endif
}

double ramGB() {
#ifdef _WIN32
  MEMORYSTATUSEX m{};
  m.dwLength = sizeof m;
  return GlobalMemoryStatusEx(&m) ? double(m.ullTotalPhys) / kGB : 0;
#else
  long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
  return pages > 0 && size > 0 ? double(pages) * double(size) / kGB : 0;
#endif
}

double freeGB(const fs::path& dir) {
  std::error_code ec;
  fs::path p = dir;
  while (!p.empty() && !fs::exists(p, ec)) p = p.parent_path();
  auto sp = fs::space(p.empty() ? fs::current_path(ec) : p, ec);
  return ec ? 0 : double(sp.available) / kGB;
}

#ifdef _WIN32
std::wstring wide(const std::string& s) { return fs::u8path(s).wstring(); }
#endif

// Runs argv (argv[0] a full path, or a name on PATH) with these extra
// variables, stdout one line at a time to onLine, stderr into `log`.
// Blocks until it ends; returns its exit code (-1: it did not start).
int run(const std::vector<std::string>& argv, const std::vector<std::pair<std::string, std::string>>& env,
        const std::string& cwd, const std::string& log, const std::function<void(const std::string&)>& onLine) {
  auto& s = S();
  std::string buf;
  auto feed = [&](const char* p, size_t n) {
    buf.append(p, n);
    size_t nl;
    while ((nl = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, nl);
      buf.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (onLine && line.size() < (1u << 16)) onLine(line);
    }
    if (buf.size() > (1u << 20)) buf.clear();
  };
#ifdef _WIN32
  std::wstring cmd;
  for (auto& a : argv) {
    if (!cmd.empty()) cmd += L" ";
    cmd += L"\"" + wide(a) + L"\"";
  }
  // the child's environment: ours with these on top
  std::vector<std::pair<std::wstring, std::wstring>> extra;
  for (auto& e : env) extra.push_back({wide(e.first), wide(e.second)});
  std::wstring block;
  {
    wchar_t* all = GetEnvironmentStringsW();
    for (wchar_t* e = all; e && *e; e += wcslen(e) + 1) {
      std::wstring kv = e;
      bool ours = false;
      for (auto& x : extra) ours = ours || (_wcsnicmp(kv.c_str(), (x.first + L"=").c_str(), x.first.size() + 1) == 0);
      if (!ours) { block += kv; block.push_back(0); }
    }
    if (all) FreeEnvironmentStringsW(all);
    for (auto& x : extra) { block += x.first + L"=" + x.second; block.push_back(0); }
    block.push_back(0);
  }
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE outR = nullptr, outW = nullptr;
  if (!CreatePipe(&outR, &outW, &sa, 0)) return -1;
  SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
  HANDLE logH = CreateFileW(wide(log).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
  HANDLE handles[3] = {outW, nul, logH};
  int nh = 2 + (logH != INVALID_HANDLE_VALUE ? 1 : 0);
  SIZE_T attrSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
  std::vector<uint8_t> attrBuf(attrSize);
  auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
  InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(HANDLE) * nh, nullptr, nullptr);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = nul;
  si.StartupInfo.hStdOutput = outW;
  si.StartupInfo.hStdError = logH != INVALID_HANDLE_VALUE ? logH : outW;
  si.lpAttributeList = attrs;
  // a job object: Stop ends uv and everything it started
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
  }
  PROCESS_INFORMATION pi{};
  BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                           block.data(), cwd.empty() ? nullptr : wide(cwd).c_str(), &si.StartupInfo, &pi);
  DeleteProcThreadAttributeList(attrs);
  CloseHandle(outW);
  if (logH != INVALID_HANDLE_VALUE) CloseHandle(logH);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!ok) { CloseHandle(outR); if (job) CloseHandle(job); return -1; }
  if (job) AssignProcessToJobObject(job, pi.hProcess);
  {
    std::lock_guard<std::mutex> g(s.mu);
    s.child.proc = pi.hProcess;
    s.child.job = job;
    s.childAlive = true;
    if (s.cancelling) { if (job) TerminateJobObject(job, 1); else TerminateProcess(pi.hProcess, 1); }
  }
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  char chunk[4096];
  DWORD n = 0;
  while (ReadFile(outR, chunk, sizeof chunk, &n, nullptr) && n) feed(chunk, n);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  {
    std::lock_guard<std::mutex> g(s.mu);
    s.childAlive = false;
    s.child = Child{};
  }
  CloseHandle(outR);
  CloseHandle(pi.hProcess);
  if (job) CloseHandle(job);
  return int(code);
#else
  // made before fork (a threaded program: after fork only safe calls)
  std::string prog = argv[0];
  if (prog.find('/') == std::string::npos) {
    const char* path = getenv("PATH");
    std::string all = path ? path : "/usr/bin:/bin", found;
    size_t a = 0;
    while (a <= all.size() && found.empty()) {
      size_t b = all.find(':', a);
      if (b == std::string::npos) b = all.size();
      auto cand = fs::path(all.substr(a, b - a)) / prog;
      if (b > a && ::access(cand.c_str(), X_OK) == 0) found = cand.string();
      a = b + 1;
    }
    if (found.empty()) return -1;
    prog = found;
  }
  std::vector<std::string> args = argv, envs;
  args[0] = prog;
  for (char** e = environ; *e; e++) {
    std::string kv = *e;
    bool ours = false;
    for (auto& x : env) ours = ours || kv.rfind(x.first + "=", 0) == 0;
    if (!ours) envs.push_back(kv);
  }
  for (auto& x : env) envs.push_back(x.first + "=" + x.second);
  std::vector<char*> av, ep;
  for (auto& a : args) av.push_back(&a[0]);
  av.push_back(nullptr);
  for (auto& e : envs) ep.push_back(&e[0]);
  ep.push_back(nullptr);
  int out[2];
  if (pipe(out)) return -1;
  fcntl(out[0], F_SETFD, FD_CLOEXEC);
  pid_t pid;
  {
    std::lock_guard<std::mutex> g(s.mu);
    if (s.cancelling) { ::close(out[0]); ::close(out[1]); return 1; }
    pid = fork();
    if (pid == 0) {
      setpgid(0, 0);   // its own group: Stop ends uv and its children
      int nulfd = ::open("/dev/null", O_RDONLY);
      if (nulfd >= 0) dup2(nulfd, 0);
      dup2(out[1], 1);
      int lf = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
      if (lf >= 0) dup2(lf, 2);
      for (int fd = 3; fd < 1024; fd++) ::close(fd);
      if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(126);
      execve(av[0], av.data(), ep.data());
      _exit(127);
    }
    if (pid > 0) {
      setpgid(pid, pid);
      s.child.pid = pid;
      s.childAlive = true;
    }
  }
  ::close(out[1]);
  if (pid < 0) { ::close(out[0]); return -1; }
  char chunk[4096];
  for (;;) {
    ssize_t n = ::read(out[0], chunk, sizeof chunk);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    feed(chunk, size_t(n));
  }
  ::close(out[0]);
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  {
    std::lock_guard<std::mutex> g(s.mu);
    s.childAlive = false;
    s.child = Child{};
  }
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
#endif
}

void killChild() {   // with mu held
  auto& s = S();
  if (!s.childAlive) return;
#ifdef _WIN32
  if (s.child.job) TerminateJobObject(s.child.job, 1);
  else if (s.child.proc) TerminateProcess(s.child.proc, 1);
#else
  if (s.child.pid > 0) ::kill(-s.child.pid, SIGKILL);
#endif
}

void setStep(const std::string& step, double pct, uint64_t done, uint64_t total) {
  auto& s = S();
  {
    std::lock_guard<std::mutex> g(s.mu);
    s.step = step;
    s.pct = pct;
    s.done = done;
    s.total = total;
  }
  ace::broadcast({{"event", "aceInstallProgress"}, {"step", step}, {"pct", pct < 0 ? nlohmann::json(nullptr) : nlohmann::json(pct)},
                  {"done", done}, {"total", total}});
}

void finish(const std::string& code, const std::string& error) {
  auto& s = S();
  {
    std::lock_guard<std::mutex> g(s.mu);
    s.running = false;
    if (s.cancelling && !code.empty()) { s.state = "cancelled"; s.code = "cancelled"; s.error = "cancelled"; }
    else { s.state = code.empty() ? "done" : "failed"; s.code = code; s.error = error; }
    s.cancelling = false;
  }
  if (code.empty()) {
    ace::stop();   // a worker of an older install leaves; the next job starts the new one
    ace::broadcast({{"event", "aceInstallDone"}});
  } else {
    std::lock_guard<std::mutex> g(s.mu);
    ace::broadcast({{"event", "aceInstallError"}, {"code", s.code}, {"error", s.error}});
  }
}

bool writeIfDifferent(const fs::path& p, const std::string& want) {
  std::string have;
  {
    std::ifstream f(p, std::ios::binary);
    have.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  }
  if (have == want) return true;
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f.write(want.data(), std::streamsize(want.size()));
  return bool(f);
}

// uv from its PyPI wheel (a zip): unpacked with what the system has
bool unzip(const fs::path& zip, const fs::path& dest, const std::string& log) {
  std::error_code ec;
  fs::create_directories(dest, ec);
  std::vector<std::vector<std::string>> tries = {
#ifdef _WIN32
      {"tar.exe", "-xf", zip.u8string(), "-C", dest.u8string()},   // Windows 10 1803 and newer
#else
      {"unzip", "-q", "-o", zip.u8string(), "-d", dest.u8string()},
      {"python3", "-m", "zipfile", "-e", zip.u8string(), dest.u8string()},
      {"bsdtar", "-xf", zip.u8string(), "-C", dest.u8string()},
      {"tar", "-xf", zip.u8string(), "-C", dest.u8string()},   // bsdtar on macOS
#endif
  };
#ifdef _WIN32
  wchar_t sys[MAX_PATH];
  if (GetSystemDirectoryW(sys, MAX_PATH)) tries[0][0] = (fs::path(sys) / "tar.exe").u8string();
#endif
  for (auto& t : tries)
    if (run(t, {}, "", log, nullptr) == 0) return true;
  return false;
}

void work() {
  auto& s = S();
  const auto& man = manifest();
  std::string key = platformKey();
  fs::path dir = fs::u8path(ace::dir());
  std::error_code ec;
  fs::create_directories(dir, ec);
  std::string log = (dir / "install.log").u8string();
  if (!writeIfDifferent(dir / "ace_install.py", std::string(reinterpret_cast<const char*>(kAceInstall), sizeof kAceInstall)) ||
      !writeIfDifferent(dir / "ace_manifest.json", manifestText())) {
    finish("files", "the ACE folder cannot be written: " + dir.u8string());
    return;
  }
  // 1. uv
  const auto& w = man["uv"]["wheels"][key];
#ifdef _WIN32
  fs::path uv = dir / "uv" / "uv.exe";
#else
  fs::path uv = dir / "uv" / "uv";
#endif
  if (sha256File(uv.u8string()) != w["binSha256"].get<std::string>()) {
    setStep("uv", 0, 0, w["size"].get<uint64_t>());
    fs::path tmp = dir / "tmp-install";
    fs::create_directories(tmp, ec);
    fs::path whl = tmp / "uv.whl";
    std::string detail;
    std::string url = w["url"];
    if (!update::fetch(url, whl.u8string(), 128u << 20, detail)) { finish("download", "uv: " + detail); return; }
    if (sha256File(whl.u8string()) != w["sha256"].get<std::string>()) { finish("checksum", "uv is not the reviewed download"); return; }
    fs::path x = tmp / "uv-whl";
    fs::remove_all(x, ec);
    if (!unzip(whl, x, log)) { finish("tools", "uv could not be unpacked (no tar, unzip or python3 on this computer)"); return; }
    fs::path bin = x / fs::u8path(w["bin"].get<std::string>());
    if (sha256File(bin.u8string()) != w["binSha256"].get<std::string>()) { finish("checksum", "uv is not the reviewed program"); return; }
    fs::create_directories(uv.parent_path(), ec);
    fs::remove(uv, ec);
    fs::rename(bin, uv, ec);
    if (ec) { fs::copy_file(bin, uv, fs::copy_options::overwrite_existing, ec); }
    if (ec) { finish("files", "uv could not be put in place"); return; }
#ifndef _WIN32
    fs::permissions(uv, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec, fs::perm_options::replace, ec);
#endif
    fs::remove_all(x, ec);
    fs::remove(whl, ec);
    setStep("uv", 100, w["size"].get<uint64_t>(), w["size"].get<uint64_t>());
  }
  {
    bool stop;
    {
      std::lock_guard<std::mutex> g(s.mu);
      stop = s.cancelling;
    }
    if (stop) { finish("cancelled", "cancelled"); return; }
  }
  // 2. the rest, by ace_install.py under uv's own Python
  setStep("python", -1, 0, 0);
  std::vector<std::pair<std::string, std::string>> env = {
      {"UV_PYTHON_INSTALL_DIR", (dir / "python").u8string()}, {"UV_CACHE_DIR", (dir / "cache").u8string()},
      {"UV_NO_CONFIG", "1"}, {"UV_PYTHON_PREFERENCE", "only-managed"}, {"UV_PYTHON_DOWNLOADS", "automatic"},
      {"OROS_UV", uv.u8string()}, {"PYTHONUNBUFFERED", "1"}, {"PYTHONIOENCODING", "utf-8"}, {"PYTHONDONTWRITEBYTECODE", "1"},
      {"DO_NOT_TRACK", "1"}, {"HF_HUB_DISABLE_TELEMETRY", "1"}, {"UV_NO_PROGRESS", "1"}};
  std::string code = "failed", error = "the installer stopped (see ace/install.log)";
  bool sawEnd = false;
  int rc = run({uv.u8string(), "run", "--no-project", "--python", man["python"].get<std::string>(), (dir / "ace_install.py").u8string(),
                "--dir", dir.u8string(), "--manifest", (dir / "ace_manifest.json").u8string()},
               env, dir.u8string(), log, [&](const std::string& line) {
                 nlohmann::json m;
                 try { m = nlohmann::json::parse(line); } catch (...) { return; }
                 if (!m.is_object()) return;
                 std::string e = m.value("event", "");
                 if (e == "progress") {
                   double pct = m.contains("pct") && m["pct"].is_number() ? m["pct"].get<double>() : -1;
                   setStep(m.value("step", ""), pct, m.value("done", uint64_t(0)), m.value("total", uint64_t(0)));
                 } else if (e == "done") {
                   sawEnd = true; code.clear(); error.clear();
                 } else if (e == "error") {
                   sawEnd = true; code = m.value("code", "failed"); error = m.value("msg", "failed");
                 }
               });
  if (rc == -1) { finish("tools", "uv could not be started"); return; }
  if (rc != 0 && code.empty()) code = "failed";
  if (!sawEnd && rc != 0) error = "the installer stopped (" + std::to_string(rc) + "; see ace/install.log)";
  finish(code, error);
}

}  // namespace

nlohmann::json state() {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.mu);
  return {{"state", s.state}, {"step", s.step}, {"pct", s.pct < 0 ? nlohmann::json(nullptr) : nlohmann::json(s.pct)},
          {"done", s.done}, {"total", s.total}, {"code", s.code}, {"error", s.error}};
}

nlohmann::json check() {
  const auto& man = manifest();
  std::string key = platformKey();
  nlohmann::json out;
  out["platform"] = key;
  out["supported"] = !key.empty() && man["uv"]["wheels"].contains(key);
  double ram = ramGB(), disk = freeGB(fs::u8path(ace::dir()));
  out["ramGB"] = std::round(ram * 10) / 10;
  out["diskFreeGB"] = std::round(disk * 10) / 10;
  bool apple = key == "macos-arm64";
  out["apple"] = apple;
  // an NVIDIA card: nvidia-smi says its name and memory
  nlohmann::json gpu = nullptr;
  if (!apple) {
    std::string first;
    std::string log = (fs::temp_directory_path() / "oros-bridge-nvsmi.log").u8string();
    std::vector<std::string> cmd = {"nvidia-smi", "--query-gpu=name,memory.total", "--format=csv,noheader,nounits"};
#ifdef _WIN32
    wchar_t sys[MAX_PATH];
    if (GetSystemDirectoryW(sys, MAX_PATH) && fs::exists(fs::path(sys) / "nvidia-smi.exe")) cmd[0] = (fs::path(sys) / "nvidia-smi.exe").u8string();
#endif
    if (run(cmd, {}, "", log, [&](const std::string& l) { if (first.empty()) first = l; }) == 0 && !first.empty()) {
      auto comma = first.rfind(',');
      if (comma != std::string::npos) {
        double mib = std::atof(first.substr(comma + 1).c_str());
        gpu = {{"name", first.substr(0, comma)}, {"vramGB", std::round(mib * 1048576.0 / kGB * 10) / 10}};
      }
    }
  }
  out["gpu"] = gpu;
  bool goodGpu = gpu.is_object() && gpu["vramGB"].get<double>() >= kNeedVramGB;
  out["speed"] = goodGpu ? "gpu" : apple && ram >= kNeedAppleGB ? "apple" : "cpu";
  const auto& sz = man["sizes"];
  double needDisk = sz["diskNeedBytes"].get<double>() / kGB;
  nlohmann::json warn = nlohmann::json::array();
  if (!goodGpu && ram < (apple ? kNeedAppleGB : kNeedRamGB)) warn.push_back("ram");
  if (disk < needDisk) warn.push_back("disk");
  out["warnings"] = warn;
  out["needs"] = {{"diskGB", std::round(needDisk)}, {"ramGB", kNeedRamGB}, {"vramGB", kNeedVramGB}, {"appleGB", kNeedAppleGB}};
  out["downloadGB"] = std::round((sz["modelsBytes"].get<double>() + sz["packagesBytes"].get<double>()) / kGB * 10) / 10;
  out["ace"] = {{"commit", man["ace"]["commit"]}};
  nlohmann::json repos = nlohmann::json::array();
  for (auto& m : man["models"]) repos.push_back(m["repo"]);
  out["models"] = repos;
  out["installed"] = ace::status().value("installed", false);
  out["install"] = state();
  return out;
}

bool start(std::string& err) {
  auto& s = S();
  if (platformKey().empty() || !manifest()["uv"]["wheels"].contains(platformKey())) { err = "unsupported"; return false; }
  {
    std::lock_guard<std::mutex> g(s.mu);
    if (s.running) { err = "busy"; return false; }
    s.running = true;
    s.cancelling = false;
    s.state = "running";
    s.step.clear();
    s.code.clear();
    s.error.clear();
    s.pct = -1;
    s.done = s.total = 0;
  }
  std::thread(work).detach();
  return true;
}

bool cancel(std::string& err) {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.mu);
  if (!s.running) { err = "notrunning"; return false; }
  s.cancelling = true;
  killChild();
  return true;
}

bool uninstall(std::string& err) {
  auto& s = S();
  {
    std::lock_guard<std::mutex> g(s.mu);
    if (s.running) { err = "busy"; return false; }
  }
  ace::stop();
  fs::path dir = fs::u8path(ace::dir());
  std::error_code ec;
  // only what the installer and the worker put there
  for (const char* n : {"installed.json", "approved-hashes.txt", "ACE-Step-1.5", "venv", "python", "cache", "uv", "tmp", "tmp-install",
                        "ace_worker.py", "ace_install.py", "ace_manifest.json", "worker.log", "install.log"}) {
    fs::path p = dir / n;
    for (int i = 0; i < 20 && fs::exists(p, ec); i++) {   // the worker may still be closing its files
      fs::remove_all(p, ec);
      if (ec) std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (fs::exists(p, ec)) { err = "files"; return false; }
  }
  if (fs::is_directory(dir, ec) && fs::is_empty(dir, ec)) fs::remove(dir, ec);
  {
    std::lock_guard<std::mutex> g(s.mu);
    s.state = "idle";
    s.step.clear();
    s.code.clear();
    s.error.clear();
  }
  return true;
}

void shutdown() {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.mu);
  if (s.running) {
    s.cancelling = true;
    killChild();
  }
}

}  // namespace aceinstall
}  // namespace ob
