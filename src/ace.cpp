#include "ace.h"
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include "ace_worker.h"   // kAceWorker: res/ace_worker.py, made by CMake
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
namespace ace {
namespace {

enum class St { receiving, queued, running, done, failed };

struct Job {
  int owner = 0;
  nlohmann::json job;
  uint32_t frames = 0, channels = 0, received = 0;
  std::vector<float> src;   // planar, while it arrives
  bool hasSrc = false;
  St st = St::receiving;
  bool cancelling = false;
  std::vector<float> result;   // planar
  uint32_t resFrames = 0, resChannels = 0;
};

struct Proc {
#ifdef _WIN32
  HANDLE in = nullptr, out = nullptr, proc = nullptr;
#else
  int in = -1, out = -1;
  pid_t pid = 0;
#endif
};

// Never destroyed: the worker's reader thread may still be running while
// the program ends.
struct State {
  std::mutex mu;
  std::string configDir, dir, python, worker;
  std::map<uint32_t, Job> jobs;
  std::deque<uint32_t> queue;
  uint32_t nextId = 1, running = 0;
  bool alive = false, ready = false, quitting = false, cleaned = false;
  uint64_t gen = 0;
  Proc proc;
  nlohmann::json info = nlohmann::json::object();   // the worker's ready line
  std::mutex cbMu;
  std::map<int, std::function<void(const nlohmann::json&)>> listeners;
  int nextListener = 1;
};
State& S() {
  static State* s = new State;
  return *s;
}

using Events = std::vector<std::pair<int, nlohmann::json>>;

void emit(const Events& ev) {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.cbMu);
  for (auto& e : ev) {
    auto it = s.listeners.find(e.first);
    if (it != s.listeners.end()) it->second(e.second);
  }
}

std::string aceDir() {
  auto& s = S();
  if (!s.dir.empty()) return s.dir;
  return (fs::u8path(s.configDir) / "ace").u8string();
}
std::string pythonPath() {
  auto& s = S();
  if (!s.python.empty()) return s.python;
#ifdef _WIN32
  return (fs::u8path(aceDir()) / "venv" / "Scripts" / "python.exe").u8string();
#else
  auto p = fs::u8path(aceDir()) / "venv" / "bin" / "python3";
  std::error_code ec;
  if (!fs::exists(p, ec)) p = fs::u8path(aceDir()) / "venv" / "bin" / "python";
  return p.u8string();
#endif
}
bool installed() {
  auto& s = S();
  std::error_code ec;
  if (!fs::is_directory(fs::u8path(aceDir()), ec)) return false;
  if (s.python.empty() && !fs::exists(fs::u8path(pythonPath()), ec)) return false;
  // the installer writes installed.json last (0.16.0)
  return !s.worker.empty() || !s.python.empty() ||
         (fs::is_directory(fs::u8path(aceDir()) / "ACE-Step-1.5", ec) && fs::exists(fs::u8path(aceDir()) / "installed.json", ec));
}
fs::path tmpDir() { return fs::u8path(aceDir()) / "tmp"; }
fs::path srcFile(uint32_t id) { return tmpDir() / (std::to_string(id) + ".src.f32"); }
fs::path outFile(uint32_t id) { return tmpDir() / (std::to_string(id) + ".out.f32"); }

void writeLine(const nlohmann::json& m) {   // with mu held
  auto& s = S();
  if (!s.alive) return;
  std::string line = m.dump() + "\n";
#ifdef _WIN32
  DWORD n = 0;
  WriteFile(s.proc.in, line.data(), DWORD(line.size()), &n, nullptr);
#else
  size_t at = 0;
  while (at < line.size()) {
    ssize_t k = ::write(s.proc.in, line.data() + at, line.size() - at);
    if (k <= 0) break;
    at += size_t(k);
  }
#endif
}

void killProc() {   // with mu held
  auto& s = S();
  if (!s.alive) return;
#ifdef _WIN32
  TerminateProcess(s.proc.proc, 1);
#else
  ::kill(s.proc.pid, SIGKILL);
#endif
}

void readLoop(uint64_t gen, Proc p);
bool startProc(std::string& err);

nlohmann::json errorEvent(uint32_t id, const std::string& code, const std::string& msg) {
  return {{"event", "aceError"}, {"job", id}, {"code", code}, {"error", msg}};
}

void failJob(uint32_t id, const std::string& code, const std::string& msg, Events& ev) {   // with mu held
  auto& s = S();
  auto it = s.jobs.find(id);
  if (it == s.jobs.end()) return;
  std::error_code ec;
  fs::remove(srcFile(id), ec);
  fs::remove(outFile(id), ec);
  ev.push_back({it->second.owner, errorEvent(id, code, msg)});
  s.jobs.erase(it);   // a failed or cancelled job leaves nothing
}

void dispatch(Events& ev) {   // with mu held
  auto& s = S();
  if (s.running || s.queue.empty() || s.quitting) return;
  if (!s.alive) {
    std::string err;
    if (!startProc(err)) {
      while (!s.queue.empty()) { failJob(s.queue.front(), "nostart", err, ev); s.queue.pop_front(); }
    }
    return;   // the ready line dispatches
  }
  if (!s.ready) return;
  uint32_t id = s.queue.front();
  s.queue.pop_front();
  auto& j = s.jobs[id];
  j.st = St::running;
  s.running = id;
  nlohmann::json m = {{"op", "run"}, {"id", id}, {"job", j.job}, {"out", outFile(id).u8string()},
                      {"frames", j.frames}, {"channels", j.channels}};
  m["src"] = j.hasSrc ? nlohmann::json(srcFile(id).u8string()) : nlohmann::json(nullptr);
  writeLine(m);
  ev.push_back({j.owner, {{"event", "aceProgress"}, {"job", id}, {"stage", "start"}, {"pct", 0}, {"eta_s", nullptr}}});
}

void onLine(uint64_t gen, const std::string& line) {
  nlohmann::json m;
  try { m = nlohmann::json::parse(line); } catch (...) { return; }
  if (!m.is_object() || !m.contains("event") || !m["event"].is_string()) return;
  auto& s = S();
  Events ev;
  {
    std::lock_guard<std::mutex> g(s.mu);
    if (gen != s.gen) return;
    std::string e = m["event"];
    if (e == "ready") {
      s.ready = true;
      s.info = {{"version", m.value("version", "")}, {"models", m.value("models", nlohmann::json::array())},
                {"lm", m.value("lm", nlohmann::json::array())}};
      dispatch(ev);
    } else {
      uint32_t id = m.value("id", 0u);
      auto it = s.jobs.find(id);
      if (it != s.jobs.end() && it->second.st == St::running) {
        auto& j = it->second;
        if (e == "progress") {
          ev.push_back({j.owner, {{"event", "aceProgress"}, {"job", id}, {"stage", m.value("stage", "dit")},
                                  {"pct", m.value("pct", 0)}, {"eta_s", m.contains("eta_s") ? m["eta_s"] : nlohmann::json(nullptr)}}});
        } else if (e == "done" || e == "error") {
          s.running = 0;
          std::error_code ec;
          fs::remove(srcFile(id), ec);
          if (j.cancelling) {   // asked to stop: a sound that came anyway is not kept
            failJob(id, "cancelled", "cancelled", ev);
          } else if (e == "error") {
            failJob(id, m.value("code", "failed"), m.value("msg", "failed"), ev);
          } else {
            uint32_t fr = m.value("frames", 0u), ch = m.value("channels", 0u);
            auto path = outFile(id);
            uintmax_t size = fs::file_size(path, ec);
            if (ec || !fr || !ch || ch > 2 || fr > kMaxFrames || size != uintmax_t(fr) * ch * 4) {
              failJob(id, "failed", "the worker's sound file is not what it said", ev);
            } else {
              j.result.resize(size_t(fr) * ch);
              std::ifstream f(path, std::ios::binary);
              f.read(reinterpret_cast<char*>(j.result.data()), std::streamsize(size));
              f.close();
              fs::remove(path, ec);
              if (!f) {
                failJob(id, "failed", "the worker's sound file cannot be read", ev);
              } else {
                j.st = St::done;
                j.resFrames = fr;
                j.resChannels = ch;
                ev.push_back({j.owner, {{"event", "aceDone"}, {"job", id}, {"frames", fr}, {"channels", ch},
                                        {"meta", m.value("meta", nlohmann::json::object())}}});
              }
            }
          }
          dispatch(ev);
        }
      }
    }
  }
  emit(ev);
}

void onExit(uint64_t gen) {
  auto& s = S();
  Events ev;
  {
    std::lock_guard<std::mutex> g(s.mu);
    if (gen != s.gen) return;
    bool wasReady = s.ready;
    s.alive = false;
    s.ready = false;
    if (s.running) {
      failJob(s.running, "stopped", "the ACE worker stopped (see ace/worker.log)", ev);
      s.running = 0;
    }
    if (!wasReady) {   // it never started: do not try again and again
      while (!s.queue.empty()) { failJob(s.queue.front(), "nostart", "the ACE worker did not start (see ace/worker.log)", ev); s.queue.pop_front(); }
    }
    dispatch(ev);
  }
  emit(ev);
}

void readLoop(uint64_t gen, Proc p) {
  std::string buf;
  char chunk[4096];
  for (;;) {
#ifdef _WIN32
    DWORD n = 0;
    if (!ReadFile(p.out, chunk, sizeof chunk, &n, nullptr) || !n) break;
#else
    ssize_t n = ::read(p.out, chunk, sizeof chunk);
    if (n <= 0) break;
#endif
    buf.append(chunk, size_t(n));
    size_t nl;
    while ((nl = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, nl);
      buf.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.size() < (1u << 20)) onLine(gen, line);
    }
    if (buf.size() > (1u << 20)) buf.clear();   // no line is that long
  }
#ifdef _WIN32
  WaitForSingleObject(p.proc, INFINITE);
  CloseHandle(p.out);
  CloseHandle(p.in);
  CloseHandle(p.proc);
#else
  int status = 0;
  waitpid(p.pid, &status, 0);
  ::close(p.out);
  ::close(p.in);
#endif
  onExit(gen);
}

bool startProc(std::string& err) {   // with mu held
  auto& s = S();
  if (!installed()) { err = "ACE-Step is not installed"; return false; }
  std::error_code ec;
  auto dir = fs::u8path(aceDir());
  fs::create_directories(tmpDir(), ec);
  std::string script = s.worker;
  if (script.empty()) {
    auto p = dir / "ace_worker.py";
    std::string have;
    {
      std::ifstream f(p, std::ios::binary);
      have.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    std::string want(reinterpret_cast<const char*>(kAceWorker), sizeof kAceWorker);
    if (have != want) {
      std::ofstream f(p, std::ios::binary | std::ios::trunc);
      f.write(want.data(), std::streamsize(want.size()));
      if (!f) { err = "cannot write ace_worker.py"; return false; }
    }
    script = p.u8string();
  }
  std::string python = pythonPath(), log = (dir / "worker.log").u8string();
  const char* env[][2] = {{"OROS_ACE_DIR", nullptr}, {"HF_HUB_OFFLINE", "1"}, {"TRANSFORMERS_OFFLINE", "1"},
                          {"HF_HUB_DISABLE_TELEMETRY", "1"}, {"DO_NOT_TRACK", "1"}, {"PYTHONUNBUFFERED", "1"},
                          {"PYTHONIOENCODING", "utf-8"}, {"PYTHONDONTWRITEBYTECODE", "1"}};
  std::string dirU8 = dir.u8string();
  Proc p;
#ifdef _WIN32
  auto wide = [](const std::string& x) { return fs::u8path(x).wstring(); };
  for (auto& e : env) SetEnvironmentVariableW(wide(e[0]).c_str(), wide(e[1] ? e[1] : dirU8).c_str());
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr;
  if (!CreatePipe(&inR, &inW, &sa, 0)) { err = "pipe"; return false; }
  if (!CreatePipe(&outR, &outW, &sa, 0)) { CloseHandle(inR); CloseHandle(inW); err = "pipe"; return false; }
  SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
  HANDLE logH = CreateFileW(wide(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  HANDLE handles[3] = {inR, outW, logH != INVALID_HANDLE_VALUE ? logH : outW};
  SIZE_T attrSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
  std::vector<uint8_t> attrBuf(attrSize);
  auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
  InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
  // only the child's own ends are inherited, never another child's pipe
  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles,
                            sizeof(HANDLE) * (logH != INVALID_HANDLE_VALUE ? 3 : 2), nullptr, nullptr);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = inR;
  si.StartupInfo.hStdOutput = outW;
  si.StartupInfo.hStdError = logH != INVALID_HANDLE_VALUE ? logH : outW;
  si.lpAttributeList = attrs;
  std::wstring cmd = L"\"" + wide(python) + L"\" -u \"" + wide(script) + L"\"";
  PROCESS_INFORMATION pi{};
  BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                           wide(dirU8).c_str(), &si.StartupInfo, &pi);
  DeleteProcThreadAttributeList(attrs);
  CloseHandle(inR);
  CloseHandle(outW);
  if (logH != INVALID_HANDLE_VALUE) CloseHandle(logH);
  if (!ok) { CloseHandle(inW); CloseHandle(outR); err = "the ACE worker cannot be started"; return false; }
  CloseHandle(pi.hThread);
  p.in = inW;
  p.out = outR;
  p.proc = pi.hProcess;
#else
  // everything the child needs is made before fork: after it, only calls
  // that are safe in a copy of a threaded program
  if (python.find('/') == std::string::npos) {
    const char* path = getenv("PATH");
    std::string all = path ? path : "/usr/bin:/bin", found;
    size_t a = 0;
    while (a <= all.size() && found.empty()) {
      size_t b = all.find(':', a);
      if (b == std::string::npos) b = all.size();
      auto cand = fs::path(all.substr(a, b - a)) / python;
      if (b > a && ::access(cand.c_str(), X_OK) == 0) found = cand.string();
      a = b + 1;
    }
    if (found.empty()) { err = "the ACE worker cannot be started"; return false; }
    python = found;
  }
  std::vector<std::string> envs;
  for (char** e = environ; *e; e++) {
    std::string kv = *e;
    bool ours = false;
    for (auto& x : env) ours = ours || kv.rfind(std::string(x[0]) + "=", 0) == 0;
    if (!ours) envs.push_back(kv);
  }
  for (auto& x : env) envs.push_back(std::string(x[0]) + "=" + (x[1] ? x[1] : dirU8));
  std::vector<char*> envp;
  for (auto& e : envs) envp.push_back(&e[0]);
  envp.push_back(nullptr);
  std::string dashU = "-u";
  char* argv[] = {&python[0], &dashU[0], &script[0], nullptr};
  int in[2], out[2];
  if (pipe(in)) { err = "pipe"; return false; }
  if (pipe(out)) { ::close(in[0]); ::close(in[1]); err = "pipe"; return false; }
  fcntl(in[1], F_SETFD, FD_CLOEXEC);
  fcntl(out[0], F_SETFD, FD_CLOEXEC);
  pid_t pid = fork();
  if (pid < 0) { for (int fd : {in[0], in[1], out[0], out[1]}) ::close(fd); err = "fork"; return false; }
  if (pid == 0) {
    dup2(in[0], 0);
    dup2(out[1], 1);
    int lf = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (lf >= 0) dup2(lf, 2);
    for (int fd = 3; fd < 1024; fd++) ::close(fd);   // no socket of the bridge in the worker
    if (chdir(dirU8.c_str()) != 0) _exit(126);
    if (nice(10) == -1) { /* a priority we cannot lower is still fine */ }
    execve(argv[0], argv, envp.data());
    _exit(127);
  }
  ::close(in[0]);
  ::close(out[1]);
  p.in = in[1];
  p.out = out[0];
  p.pid = pid;
#endif
  s.proc = p;
  s.alive = true;
  s.ready = false;
  s.info = nlohmann::json::object();
  uint64_t gen = ++s.gen;
  std::thread(readLoop, gen, p).detach();
  return true;
}

}  // namespace

std::string dir() { std::lock_guard<std::mutex> g(S().mu); return aceDir(); }
void broadcast(const nlohmann::json& ev) {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.cbMu);
  for (auto& kv : s.listeners) kv.second(ev);
}
void init(const std::string& configDir) { std::lock_guard<std::mutex> g(S().mu); S().configDir = configDir; }
void setDir(const std::string& dir) { std::lock_guard<std::mutex> g(S().mu); S().dir = dir; }
void setPython(const std::string& python) { std::lock_guard<std::mutex> g(S().mu); S().python = python; }
void setWorker(const std::string& script) { std::lock_guard<std::mutex> g(S().mu); S().worker = script; }

nlohmann::json status() {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.mu);
  nlohmann::json out = {{"installed", installed()}, {"dir", aceDir()}, {"running", s.alive},
                        {"busy", s.running ? nlohmann::json(s.running) : nlohmann::json(nullptr)}, {"queue", s.queue.size()}};
  for (auto& kv : s.info.items()) out[kv.key()] = kv.value();
  return out;
}

int listen(std::function<void(const nlohmann::json&)> cb) {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.cbMu);
  int id = s.nextListener++;
  s.listeners[id] = std::move(cb);
  return id;
}

void unlisten(int owner) {
  auto& s = S();
  {
    std::lock_guard<std::mutex> g(s.cbMu);   // after this no event reaches the page
    s.listeners.erase(owner);
  }
  Events ev;   // nobody hears them now
  std::lock_guard<std::mutex> g(s.mu);
  std::vector<uint32_t> mine;
  for (auto& kv : s.jobs)
    if (kv.second.owner == owner) mine.push_back(kv.first);
  for (uint32_t id : mine) {
    auto& j = s.jobs[id];
    if (j.st == St::running) {
      j.cancelling = true;
      writeLine({{"op", "cancel"}, {"id", id}});
      continue;   // its error line removes it
    }
    for (auto q = s.queue.begin(); q != s.queue.end(); ++q)
      if (*q == id) { s.queue.erase(q); break; }
    failJob(id, "cancelled", "cancelled", ev);
  }
}

uint32_t create(int owner, const nlohmann::json& job, uint32_t frames, uint32_t channels, std::string& err) {
  auto& s = S();
  Events ev;
  uint32_t id = 0;
  {
    std::lock_guard<std::mutex> g(s.mu);
    if (!installed()) { err = "notinstalled"; return 0; }
    if (!job.is_object() || !job.contains("task_type") || !job["task_type"].is_string() || job.dump().size() > 64 * 1024) {
      err = "badjob";
      return 0;
    }
    if (frames > kMaxFrames || (frames && (channels < 1 || channels > 2))) { err = "badjob"; return 0; }
    if (s.jobs.size() >= kMaxJobs) { err = "full"; return 0; }
    if (!s.cleaned) {   // what an earlier bridge left
      std::error_code ec;
      fs::remove_all(tmpDir(), ec);
      fs::create_directories(tmpDir(), ec);
      s.cleaned = true;
    }
    id = s.nextId++;
    Job j;
    j.owner = owner;
    j.job = job;
    j.frames = frames;
    j.channels = frames ? channels : 0;
    j.hasSrc = frames > 0;
    if (frames) {
      j.src.resize(size_t(frames) * channels);
      j.st = St::receiving;
    } else {
      j.st = St::queued;
    }
    s.jobs[id] = std::move(j);
    if (!frames) {
      s.queue.push_back(id);
      dispatch(ev);
    }
  }
  emit(ev);
  return id;
}

bool fill(int owner, uint32_t id, uint32_t offset, uint32_t frames, uint32_t channels, const uint8_t* planar, std::string& err) {
  auto& s = S();
  Events ev;
  {
    std::lock_guard<std::mutex> g(s.mu);
    auto it = s.jobs.find(id);
    if (it == s.jobs.end() || it->second.owner != owner) { err = "notfound"; return false; }
    auto& j = it->second;
    if (j.st != St::receiving) { err = "not waiting for sound"; return false; }
    if (channels != j.channels || offset != j.received || !frames || frames > j.frames - j.received) { err = "bad block"; return false; }
    for (uint32_t c = 0; c < channels; c++)
      std::memcpy(j.src.data() + size_t(c) * j.frames + offset, planar + size_t(c) * frames * 4, size_t(frames) * 4);
    j.received += frames;
    if (j.received == j.frames) {
      std::ofstream f(srcFile(id), std::ios::binary | std::ios::trunc);
      std::error_code ec;
      if (!f) {
        fs::create_directories(tmpDir(), ec);
        f.open(srcFile(id), std::ios::binary | std::ios::trunc);
      }
      f.write(reinterpret_cast<const char*>(j.src.data()), std::streamsize(j.src.size() * 4));
      f.close();
      std::vector<float>().swap(j.src);
      if (!f) { failJob(id, "failed", "the source cannot be written", ev); }
      else {
        j.st = St::queued;
        s.queue.push_back(id);
        dispatch(ev);
      }
    }
  }
  emit(ev);
  return true;
}

bool read(int owner, uint32_t id, uint64_t offset, uint32_t frames, std::vector<float>& planar, uint32_t& got,
          uint32_t& channels, std::string& err) {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.mu);
  auto it = s.jobs.find(id);
  if (it == s.jobs.end() || it->second.owner != owner) { err = "notfound"; return false; }
  auto& j = it->second;
  if (j.st != St::done) { err = "not done"; return false; }
  frames = std::min(frames, kMaxRead);
  got = offset >= j.resFrames ? 0 : uint32_t(std::min<uint64_t>(frames, j.resFrames - offset));
  channels = j.resChannels;
  planar.resize(size_t(got) * channels);
  for (uint32_t c = 0; c < channels && got; c++)
    std::memcpy(planar.data() + size_t(c) * got, j.result.data() + size_t(c) * j.resFrames + offset, size_t(got) * 4);
  return true;
}

bool cancel(int owner, uint32_t id, std::string& err) {
  auto& s = S();
  Events ev;
  {
    std::lock_guard<std::mutex> g(s.mu);
    auto it = s.jobs.find(id);
    if (it == s.jobs.end() || it->second.owner != owner) { err = "notfound"; return false; }
    auto& j = it->second;
    if (j.st == St::done) { err = "done"; return false; }
    if (j.st == St::running) {
      if (!j.cancelling) {
        j.cancelling = true;
        writeLine({{"op", "cancel"}, {"id", id}});
        uint64_t gen = s.gen;
        // a worker that does not stop within 20 s is stopped (the models load again next time)
        std::thread([gen, id] {
          std::this_thread::sleep_for(std::chrono::seconds(20));
          auto& st = S();
          std::lock_guard<std::mutex> g2(st.mu);
          if (st.gen == gen && st.running == id) killProc();
        }).detach();
      }
    } else {
      for (auto q = s.queue.begin(); q != s.queue.end(); ++q)
        if (*q == id) { s.queue.erase(q); break; }
      failJob(id, "cancelled", "cancelled", ev);
    }
  }
  emit(ev);
  return true;
}

bool forget(int owner, uint32_t id, std::string& err) {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.mu);
  auto it = s.jobs.find(id);
  if (it == s.jobs.end() || it->second.owner != owner) { err = "notfound"; return false; }
  if (it->second.st != St::done) { err = "not done"; return false; }
  s.jobs.erase(it);
  return true;
}

void stop() {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.mu);
  killProc();
}

void shutdown() {
  auto& s = S();
  std::lock_guard<std::mutex> g(s.mu);
  s.quitting = true;
  if (s.alive) writeLine({{"op", "quit"}});
  killProc();
}

std::vector<uint8_t> block(uint32_t id, uint32_t offset, uint32_t frames, uint32_t channels, const float* planar) {
  std::vector<uint8_t> out(20 + size_t(frames) * channels * 4);
  std::memcpy(out.data(), "ORA1", 4);
  for (int i = 0; i < 4; i++) {
    out[4 + i] = uint8_t(id >> (8 * i));
    out[8 + i] = uint8_t(offset >> (8 * i));
    out[12 + i] = uint8_t(frames >> (8 * i));
  }
  out[16] = uint8_t(channels);
  out[17] = uint8_t(channels >> 8);
  if (frames && channels) std::memcpy(out.data() + 20, planar, size_t(frames) * channels * 4);
  return out;
}

}  // namespace ace
}  // namespace ob
