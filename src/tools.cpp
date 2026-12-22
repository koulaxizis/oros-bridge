#include "tools.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <regex>
#include <set>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace ob {
namespace tools {

namespace {

// ---------------------------------------------------------------- the tools

struct ToolDef {
  const char* id;
  std::vector<const char*> bins;      // names in the PATH (Linux, macOS)
  const char* homeBin;                // inside ~/.local/share/oros-tools/<id> (orOS USB's center)
  const char* flatpak;                // a Flathub app id, or nullptr
  const char* flatpakCommand;
  std::vector<const char*> winBins;   // names on Windows
  std::vector<const char*> winDirs;   // under Program Files / LOCALAPPDATA ('*' matches in a name)
  const char* winget;                 // winget's package id, or nullptr
  std::vector<const char*> versionArgs;
  std::vector<const char*> actions;
};

const std::vector<ToolDef>& defs() {
  static const std::vector<ToolDef> d = {
      {"ghostscript", {"gs"}, nullptr, nullptr, nullptr, {"gswin64c.exe"}, {"gs/gs*/bin"}, nullptr,
       {"--version"}, {"pdf-compress"}},
      {"qpdf", {"qpdf"}, nullptr, nullptr, nullptr, {"qpdf.exe"}, {"qpdf*/bin"}, "QPDF.QPDF", {"--version"}, {"pdf-check", "pdf-web"}},
      {"imagemagick", {"magick", "convert"}, nullptr, nullptr, nullptr, {"magick.exe"}, {"ImageMagick*"}, "ImageMagick.ImageMagick",
       {"-version"}, {"image-convert", "image-cmyk"}},
      {"exiftool", {"exiftool"}, nullptr, nullptr, nullptr, {"exiftool.exe"}, {"ExifTool", "Programs/ExifTool"}, "OliverBetz.ExifTool",
       {"-ver"}, {"meta-read", "meta-write"}},
      {"tesseract", {"tesseract"}, nullptr, nullptr, nullptr, {"tesseract.exe"}, {"Tesseract-OCR", "Programs/Tesseract-OCR"},
       "UB-Mannheim.TesseractOCR", {"--version"}, {"ocr"}},
      {"ffmpeg", {"ffmpeg"}, nullptr, nullptr, nullptr, {"ffmpeg.exe"}, {"Microsoft/WinGet/Packages/Gyan.FFmpeg*/ffmpeg-*/bin"},
       "Gyan.FFmpeg", {"-version"}, {"media-convert"}},
      {"pandoc", {"pandoc"}, "bin/pandoc", nullptr, nullptr, {"pandoc.exe"}, {"Pandoc"}, "JohnMacFarlane.Pandoc", {"--version"},
       {"doc-convert"}},
      {"blender", {"blender"}, nullptr, "org.blender.Blender", "blender", {"blender.exe"}, {"Blender Foundation/Blender*"},
       "BlenderFoundation.Blender", {"--version"}, {"blender-render"}},
      {"realesrgan", {"realesrgan-ncnn-vulkan"}, "realesrgan-ncnn-vulkan", nullptr, nullptr, {"realesrgan-ncnn-vulkan.exe"},
       {"oros-tools/realesrgan"}, nullptr, {}, {"upscale-gpu"}},
  };
  return d;
}

const ToolDef* def(const std::string& id) {
  for (auto& d : defs())
    if (id == d.id) return &d;
  return nullptr;
}

const ToolDef* defForAction(const std::string& action) {
  for (auto& d : defs())
    for (auto a : d.actions)
      if (action == a) return &d;
  return nullptr;
}

std::string env(const char* name) {
#ifdef _WIN32
  wchar_t buf[32768];
  std::wstring w(name, name + std::strlen(name));
  DWORD n = GetEnvironmentVariableW(w.c_str(), buf, 32768);
  if (!n || n >= 32768) return "";
  return fs::path(std::wstring(buf, n)).u8string();
#else
  const char* v = std::getenv(name);
  return v ? v : "";
#endif
}

bool isFile(const fs::path& p) {
  std::error_code ec;
  return fs::is_regular_file(p, ec);
}

#ifdef _WIN32
constexpr char kPathSep = ';';
#else
constexpr char kPathSep = ':';
#endif

// A test can point the bridge at its own folder of tools (--test-tools).
std::string& testDir() {
  static std::string d;
  return d;
}

std::vector<fs::path> pathDirs() {
  std::vector<fs::path> out;
  if (!testDir().empty()) {
    out.push_back(fs::u8path(testDir()));
    return out;
  }
  std::string p = env("PATH");
  size_t at = 0;
  while (at <= p.size()) {
    size_t e = p.find(kPathSep, at);
    if (e == std::string::npos) e = p.size();
    if (e > at) out.push_back(fs::u8path(p.substr(at, e - at)));
    at = e + 1;
  }
  return out;
}

// "gs/gs*/bin" under base: every match, newest name first.
void globDirs(const fs::path& base, const std::string& pattern, std::vector<fs::path>& out) {
  std::vector<fs::path> cur{base};
  size_t at = 0;
  while (at <= pattern.size()) {
    size_t e = pattern.find('/', at);
    if (e == std::string::npos) e = pattern.size();
    std::string seg = pattern.substr(at, e - at);
    std::vector<fs::path> next;
    for (auto& c : cur) {
      if (seg.find('*') == std::string::npos) {
        std::error_code ec;
        if (fs::is_directory(c / fs::u8path(seg), ec)) next.push_back(c / fs::u8path(seg));
        continue;
      }
      std::string pre = seg.substr(0, seg.find('*')), post = seg.substr(seg.find('*') + 1);
      std::vector<fs::path> found;
      std::error_code ec;
      for (fs::directory_iterator it(c, ec), end; !ec && it != end; it.increment(ec)) {
        std::string n = it->path().filename().u8string();
        if (n.size() >= pre.size() + post.size() && n.compare(0, pre.size(), pre) == 0 &&
            n.compare(n.size() - post.size(), post.size(), post) == 0 && it->is_directory(ec))
          found.push_back(it->path());
      }
      std::sort(found.begin(), found.end(), [](const fs::path& a, const fs::path& b) { return a.filename() > b.filename(); });
      next.insert(next.end(), found.begin(), found.end());
    }
    cur.swap(next);
    if (e == pattern.size()) break;
    at = e + 1;
  }
  out.insert(out.end(), cur.begin(), cur.end());
}

std::vector<fs::path> flatpakDirs(const std::string& ref) {
  std::vector<fs::path> out;
  // --test-tools: a fake installation under the test folder, nothing else.
  if (!testDir().empty()) return {fs::u8path(testDir()) / "flatpak/app" / ref / "current/active/files"};
  std::string home = env("HOME");
  if (!home.empty()) out.push_back(fs::u8path(home) / ".local/share/flatpak/app" / ref / "current/active/files");
  out.push_back(fs::path("/var/lib/flatpak/app") / ref / "current/active/files");
  return out;
}

// Where a tool is: its program, or a flatpak to run. Empty when not here.
struct Found {
  fs::path exe;
  const char* flatpak = nullptr;
  bool ok() const { return !exe.empty() || flatpak; }
};

Found locate(const ToolDef& d) {
  Found f;
#ifdef _WIN32
  std::vector<fs::path> dirs = pathDirs();
  if (testDir().empty()) {
    std::string la = env("LOCALAPPDATA");
    if (!la.empty()) dirs.push_back(fs::u8path(la) / "Microsoft/WinGet/Links");
    for (auto base : {env("ProgramFiles"), env("ProgramW6432"), la})
      if (!base.empty())
        for (auto pat : d.winDirs) globDirs(fs::u8path(base), pat, dirs);
  }
  for (auto& dir : dirs)
    for (auto b : d.winBins)
      if (isFile(dir / b)) { f.exe = dir / b; return f; }
#else
  std::string home = env("HOME");
  if (d.homeBin && !home.empty() && testDir().empty()) {
    fs::path p = fs::u8path(home) / ".local/share/oros-tools" / d.id / d.homeBin;
    if (isFile(p)) { f.exe = p; return f; }
  }
  for (auto b : d.bins)
    for (auto& dir : pathDirs())
      if (isFile(dir / b) && access((dir / b).c_str(), X_OK) == 0) { f.exe = dir / b; return f; }
  if (d.flatpak)
    for (auto& p : flatpakDirs(d.flatpak)) {
      std::error_code ec;
      if (fs::is_directory(p, ec)) { f.flatpak = d.flatpak; return f; }
    }
#endif
  return f;
}

// ------------------------------------------------------- running a program

#ifdef _WIN32
std::wstring quoteArg(const std::wstring& a) {
  if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
  std::wstring q = L"\"";
  for (size_t i = 0;; i++) {
    size_t bs = 0;
    while (i < a.size() && a[i] == L'\\') { i++; bs++; }
    if (i == a.size()) { q.append(bs * 2, L'\\'); break; }
    if (a[i] == L'"') { q.append(bs * 2 + 1, L'\\'); q.push_back(L'"'); }
    else { q.append(bs, L'\\'); q.push_back(a[i]); }
  }
  q.push_back(L'"');
  return q;
}
#endif

// Runs argv (argv[0] a full path or "flatpak"/"winget" found in the PATH)
// in cwd, stdout into stdoutFile when given, every line of output to
// onLine; stops it on cancel or after timeoutSec. The exit code, -1 when
// it could not start, -2 when stopped.
int runArgv(const std::vector<std::string>& argv, const fs::path& cwd, const std::string& stdoutFile,
            const std::atomic<bool>* cancel, int timeoutSec, const std::function<void(const std::string&)>& onLine) {
  std::string pending;
  auto feed = [&](const char* p, size_t n) {
    for (size_t i = 0; i < n; i++) {
      if (p[i] == '\n' || p[i] == '\r') {
        if (!pending.empty() && onLine) onLine(pending);
        pending.clear();
      } else if (pending.size() < 4096) {
        pending.push_back(p[i]);
      }
    }
  };
  auto until = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
#ifdef _WIN32
  std::wstring cmd;
  for (size_t i = 0; i < argv.size(); i++) {
    if (i) cmd += L' ';
    cmd += quoteArg(fs::u8path(argv[i]).wstring());
  }
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr, out = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  if (!stdoutFile.empty()) {
    out = CreateFileW(fs::u8path(stdoutFile).wstring().c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) { CloseHandle(rd); CloseHandle(wr); return -1; }
  }
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW si{sizeof(si)};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = out ? out : wr;
  si.hStdError = wr;
  si.hStdInput = nul;
  PROCESS_INFORMATION pi{};
  std::wstring wcwd = cwd.wstring();
  BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                           cwd.empty() ? nullptr : wcwd.c_str(), &si, &pi);
  CloseHandle(wr);
  if (out) CloseHandle(out);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!ok) { CloseHandle(rd); return -1; }
  std::mutex lineMu;
  std::thread reader([&] {
    char buf[4096];
    DWORD n;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) {
      std::lock_guard<std::mutex> g(lineMu);
      feed(buf, n);
    }
  });
  bool stopped = false;
  for (;;) {
    if (WaitForSingleObject(pi.hProcess, 200) == WAIT_OBJECT_0) break;
    if ((cancel && *cancel) || std::chrono::steady_clock::now() > until) {
      TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, INFINITE);
      stopped = true;
      break;
    }
  }
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  reader.join();
  CloseHandle(rd);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  if (!pending.empty() && onLine) onLine(pending);
  return stopped ? -2 : int(code);
#else
  int fd[2];
  if (pipe(fd)) return -1;
  int outFd = -1;
  if (!stdoutFile.empty()) {
    outFd = open(stdoutFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (outFd < 0) { close(fd[0]); close(fd[1]); return -1; }
  }
  std::vector<char*> args;
  for (auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);
  pid_t pid = fork();
  if (pid < 0) { close(fd[0]); close(fd[1]); if (outFd >= 0) close(outFd); return -1; }
  if (pid == 0) {
    setpgid(0, 0);
    int nul = open("/dev/null", O_RDONLY);
    if (nul >= 0) dup2(nul, 0);
    dup2(outFd >= 0 ? outFd : fd[1], 1);
    dup2(fd[1], 2);
    close(fd[0]);
    close(fd[1]);
    if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(126);
    // argv[0] is a full path, or flatpak/winget, which only the bridge names
    if (argv[0].find('/') != std::string::npos) execv(args[0], args.data());
    else execvp(args[0], args.data());
    _exit(127);
  }
  close(fd[1]);
  if (outFd >= 0) close(outFd);
  bool stopped = false;
  for (;;) {
    pollfd p{fd[0], POLLIN, 0};
    int r = poll(&p, 1, 200);
    if (r > 0) {
      char buf[4096];
      ssize_t n = read(fd[0], buf, sizeof buf);
      if (n <= 0) break;
      feed(buf, size_t(n));
    }
    if ((cancel && *cancel) || std::chrono::steady_clock::now() > until) {
      kill(-pid, SIGKILL);
      stopped = true;
      break;
    }
  }
  close(fd[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  if (!pending.empty() && onLine) onLine(pending);
  if (stopped) return -2;
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

std::vector<std::string> command(const Found& f, const ToolDef& d, const fs::path& dir) {
  if (f.flatpak) return {"flatpak", "run", std::string("--command=") + d.flatpakCommand, "--filesystem=" + dir.u8string(), f.flatpak};
  return {f.exe.u8string()};
}

// A flatpak's version, from the newest <release> of its metainfo
// (releases are listed newest first). Read from disk: running the
// flatpak only to ask would start its whole sandbox.
std::string flatpakVersion(const std::string& ref) {
  for (auto& dir : flatpakDirs(ref)) {
    for (auto rel : {"share/metainfo/" + ref + ".metainfo.xml", "share/appdata/" + ref + ".appdata.xml"}) {
      std::ifstream in(dir / fs::u8path(rel), std::ios::binary);
      if (!in) continue;
      std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (xml.size() > (4u << 20)) continue;
      std::smatch m;
      if (std::regex_search(xml, m, std::regex("<release\\b[^>]*\\bversion=\"([0-9][0-9A-Za-z.+~-]{0,40})\"")))
        return m[1];
    }
  }
  return "";
}

// The version a tool prints first, kept per program and its time.
std::string versionOf(const Found& f, const ToolDef& d) {
  if (f.flatpak) return flatpakVersion(f.flatpak);
  if (d.versionArgs.empty()) return "";
  static std::mutex mu;
  static std::map<std::string, std::pair<fs::file_time_type, std::string>> cache;
  std::error_code ec;
  auto t = fs::last_write_time(f.exe, ec);
  std::lock_guard<std::mutex> g(mu);
  auto it = cache.find(f.exe.u8string());
  if (it != cache.end() && it->second.first == t) return it->second.second;
  std::vector<std::string> argv{f.exe.u8string()};
  for (auto a : d.versionArgs) argv.push_back(a);
  std::string first;
  runArgv(argv, {}, "", nullptr, 20, [&](const std::string& l) { if (first.empty()) first = l; });
  std::smatch m;
  std::string v;
  if (std::regex_search(first, m, std::regex("([0-9]+(\\.[0-9]+)+[0-9a-z.-]*)"))) v = m[1];
  cache[f.exe.u8string()] = {t, v};
  return v;
}

// --------------------------------------------------------------- the jobs

bool oneOf(const std::string& v, std::initializer_list<const char*> list) {
  for (auto x : list)
    if (v == x) return true;
  return false;
}

std::string opt(const nlohmann::json& o, const char* key, const std::string& def) {
  if (!o.is_object() || !o.contains(key)) return def;
  if (!o[key].is_string()) throw std::runtime_error(std::string("bad option ") + key);
  return o[key].get<std::string>();
}

int optInt(const nlohmann::json& o, const char* key, int def, int lo, int hi) {
  if (!o.is_object() || !o.contains(key)) return def;
  if (!o[key].is_number_integer()) throw std::runtime_error(std::string("bad option ") + key);
  int v = o[key].get<int>();
  if (v < lo || v > hi) throw std::runtime_error(std::string("option out of range: ") + key);
  return v;
}

// The input names each job takes: the extension only, from these lists.
const std::map<std::string, std::vector<std::string>>& inputTypes() {
  static const std::map<std::string, std::vector<std::string>> t = {
      {"pdf-compress", {"pdf"}},
      {"pdf-check", {"pdf"}},
      {"pdf-web", {"pdf"}},
      {"image-convert", {"png", "jpg", "jpeg", "webp", "tif", "tiff", "bmp", "gif", "heic", "avif", "psd", "icc", "icm"}},
      {"image-cmyk", {"png", "jpg", "jpeg", "webp", "tif", "tiff", "bmp", "gif", "heic", "avif", "psd", "icc", "icm"}},
      {"meta-read", {"jpg", "jpeg", "png", "tif", "tiff", "webp", "heic", "avif", "pdf", "mp4", "mov", "mp3", "wav", "flac", "dng", "cr2", "nef", "arw"}},
      {"meta-write", {"jpg", "jpeg", "png", "tif", "tiff", "webp", "heic", "avif", "pdf", "dng"}},
      {"ocr", {"png", "jpg", "jpeg", "tif", "tiff", "bmp", "webp", "gif"}},
      {"media-convert", {"mp4", "mov", "mkv", "webm", "avi", "m4v", "mp3", "wav", "flac", "ogg", "opus", "m4a", "aac", "wma", "wmv", "mts"}},
      {"doc-convert", {"docx", "odt", "md", "html", "epub", "rtf", "txt", "tex"}},
      {"blender-render", {"blend"}},
      {"upscale-gpu", {"png", "jpg", "jpeg", "webp"}},
  };
  return t;
}

std::string extOf(const std::string& name) {
  auto dot = name.rfind('.');
  std::string e = dot == std::string::npos ? "" : name.substr(dot + 1);
  std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return char(std::tolower(c)); });
  return e;
}

bool isIcc(const std::string& p) { return oneOf(extOf(p), {"icc", "icm"}); }

}  // namespace

// The argument list of a job, after its program. inputs: the saved input
// files (their extensions already checked); outputs go into outDir.
bool buildCommand(const std::string& action, const nlohmann::json& o, const std::vector<std::string>& in,
                  const std::string& outDir, std::vector<std::string>& a, std::string& stdoutFile,
                  std::vector<std::string>& expect, std::string& err) {
  a.clear();
  stdoutFile.clear();
  expect.clear();
  auto out = [&](const std::string& name) { expect.push_back(name); return (fs::u8path(outDir) / name).u8string(); };
  std::vector<std::string> files, icc;
  for (auto& p : in) (isIcc(p) ? icc : files).push_back(p);
  try {
    if (files.size() != 1 && action != "meta-read") throw std::runtime_error("one input file");
    if (action == "pdf-compress") {
      std::string preset = opt(o, "preset", "ebook");
      if (!oneOf(preset, {"screen", "ebook", "printer", "prepress"})) throw std::runtime_error("bad preset");
      a = {"-dSAFER", "-dBATCH", "-dNOPAUSE", "-dQUIET", "-sDEVICE=pdfwrite", "-dCompatibilityLevel=1.7",
           "-dPDFSETTINGS=/" + preset, "-dDetectDuplicateImages=true", "-sOutputFile=" + out("out.pdf"), files[0]};
    } else if (action == "pdf-check") {
      a = {"--check", files[0]};
      stdoutFile = out("check.txt");
    } else if (action == "pdf-web") {
      a = {"--linearize", "--object-streams=generate", files[0], out("out.pdf")};
    } else if (action == "image-convert" || action == "image-cmyk") {
      bool cmyk = action == "image-cmyk";
      std::string fmt = opt(o, "format", cmyk ? "tif" : "png");
      if (cmyk ? !oneOf(fmt, {"tif", "jpg"}) : !oneOf(fmt, {"png", "jpg", "webp", "tif", "avif"})) throw std::runtime_error("bad format");
      int q = optInt(o, "quality", 92, 1, 100);
      int w = optInt(o, "width", 0, 0, 30000), h = optInt(o, "height", 0, 0, 30000);
      if (icc.size() > (cmyk ? 1u : 1u)) throw std::runtime_error("one colour profile");
      a = {files[0] + "[0]", "-auto-orient"};
      if (w || h) a.insert(a.end(), {"-resize", (w ? std::to_string(w) : "") + "x" + (h ? std::to_string(h) : "") + ">"});
      if (!icc.empty()) a.insert(a.end(), {"-profile", icc[0]});   // a colour profile is data (ICC), never code
      else if (cmyk) a.insert(a.end(), {"-colorspace", "CMYK"});
      if (cmyk && fmt == "tif") a.insert(a.end(), {"-compress", "LZW"});
      a.insert(a.end(), {"-quality", std::to_string(q), out("out." + fmt)});
    } else if (action == "meta-read") {
      if (files.empty() || files.size() > kMaxInputs) throw std::runtime_error("1 to 16 files");
      a = {"-json", "-G", "-a", "-charset", "filename=utf8"};
      a.insert(a.end(), files.begin(), files.end());
      stdoutFile = out("meta.json");
    } else if (action == "meta-write") {
      // only these tags, plain text values; the file comes back changed
      static const std::set<std::string> allowed = {"XMP-dc:Creator", "XMP-dc:Rights", "XMP-dc:Description", "XMP-dc:Title",
                                                    "XMP-photoshop:Credit", "XMP-photoshop:Source", "IPTC:By-line",
                                                    "IPTC:CopyrightNotice", "IPTC:Credit", "IPTC:Caption-Abstract",
                                                    "EXIF:Artist", "EXIF:Copyright", "EXIF:ImageDescription",
                                                    "XMP-iptcExt:DigitalSourceType", "GPS:all", "all"};
      if (!o.is_object() || !o.contains("tags") || !o["tags"].is_object() || o["tags"].empty() || o["tags"].size() > 32)
        throw std::runtime_error("tags: 1 to 32");
      std::string name = "out." + extOf(files[0]);
      a = {"-charset", "utf8", "-codedcharacterset=utf8", "-o", out(name)};
      for (auto& kv : o["tags"].items()) {
        if (!allowed.count(kv.key())) throw std::runtime_error("tag not allowed: " + kv.key());
        if (!kv.value().is_string()) throw std::runtime_error("bad tag value");
        std::string v = kv.value();
        if (v.size() > 2000 || v.find_first_of("\r\n") != std::string::npos) throw std::runtime_error("bad tag value");
        if ((kv.key() == "GPS:all" || kv.key() == "all") && !v.empty()) throw std::runtime_error("only removes");
        a.push_back("-" + kv.key() + "=" + v);   // one argument: a value never becomes an option
      }
      a.push_back(files[0]);
    } else if (action == "ocr") {
      std::string lang = opt(o, "lang", "ell+eng"), fmt = opt(o, "format", "txt");
      if (!oneOf(lang, {"ell+eng", "eng+ell", "ell", "eng", "deu", "ell+eng+deu"})) throw std::runtime_error("bad language");
      if (!oneOf(fmt, {"txt", "pdf", "hocr"})) throw std::runtime_error("bad format");
      expect.push_back("out." + fmt);
      a = {files[0], (fs::u8path(outDir) / "out").u8string(), "-l", lang};
      if (fmt != "txt") a.push_back(fmt);
    } else if (action == "media-convert") {
      std::string preset = opt(o, "preset", "mp4");
      int h = optInt(o, "height", 0, 0, 4320);
      if (h && h < 144) throw std::runtime_error("height 144 to 4320");
      a = {"-hide_banner", "-nostdin", "-y", "-i", files[0]};
      std::string scale = h ? "scale=-2:" + std::to_string(h) : "";
      if (preset == "mp4") {
        if (!scale.empty()) a.insert(a.end(), {"-vf", scale});
        a.insert(a.end(), {"-c:v", "libx264", "-preset", "medium", "-crf", "20", "-pix_fmt", "yuv420p", "-c:a", "aac", "-b:a", "192k",
                           "-movflags", "+faststart", out("out.mp4")});
      } else if (preset == "webm") {
        if (!scale.empty()) a.insert(a.end(), {"-vf", scale});
        a.insert(a.end(), {"-c:v", "libvpx-vp9", "-crf", "32", "-b:v", "0", "-c:a", "libopus", out("out.webm")});
      } else if (preset == "mp3") {
        a.insert(a.end(), {"-vn", "-c:a", "libmp3lame", "-q:a", "2", out("out.mp3")});
      } else if (preset == "m4a") {
        a.insert(a.end(), {"-vn", "-c:a", "aac", "-b:a", "256k", out("out.m4a")});
      } else if (preset == "wav") {
        a.insert(a.end(), {"-vn", "-c:a", "pcm_s24le", out("out.wav")});
      } else if (preset == "flac") {
        a.insert(a.end(), {"-vn", "-c:a", "flac", out("out.flac")});
      } else if (preset == "ogg") {
        a.insert(a.end(), {"-vn", "-c:a", "libopus", "-b:a", "160k", out("out.ogg")});
      } else {
        throw std::runtime_error("bad preset");
      }
    } else if (action == "doc-convert") {
      std::string to = opt(o, "to", "docx");
      if (!oneOf(to, {"docx", "odt", "md", "html", "epub", "rtf", "txt"})) throw std::runtime_error("bad format");
      static const std::map<std::string, std::string> reader = {{"docx", "docx"}, {"odt", "odt"}, {"md", "markdown"}, {"html", "html"},
                                                                {"epub", "epub"}, {"rtf", "rtf"}, {"txt", "markdown"}, {"tex", "latex"}};
      static const std::map<std::string, std::string> writer = {{"docx", "docx"}, {"odt", "odt"}, {"md", "markdown"}, {"html", "html5"},
                                                                {"epub", "epub3"}, {"rtf", "rtf"}, {"txt", "plain"}};
      // --sandbox: pandoc reads and writes no other file and runs nothing (no filters, no Lua)
      a = {"--sandbox", "-f", reader.at(extOf(files[0])), "-t", writer.at(to), "-s", "-o", out("out." + to), files[0]};
    } else if (action == "blender-render") {
      int frame = optInt(o, "frame", 1, 0, 1000000);
      std::string engine = opt(o, "engine", "CYCLES"), fmt = opt(o, "format", "PNG");
      if (!oneOf(engine, {"CYCLES", "BLENDER_EEVEE_NEXT", "BLENDER_EEVEE", "BLENDER_WORKBENCH"})) throw std::runtime_error("bad engine");
      if (!oneOf(fmt, {"PNG", "JPEG"})) throw std::runtime_error("bad format");
      // --disable-autoexec before the file: scripts and drivers inside a .blend never run
      a = {"-b", "--disable-autoexec", "-noaudio", files[0], "-E", engine,
           "-o", (fs::u8path(outDir) / "frame_####").u8string(), "-F", fmt, "-f", std::to_string(frame)};
      char name[32];
      std::snprintf(name, sizeof name, "frame_%04d.%s", frame, fmt == "PNG" ? "png" : "jpg");
      expect.push_back(name);
    } else if (action == "upscale-gpu") {
      int s = optInt(o, "scale", 4, 2, 4);
      std::string model = opt(o, "model", "realesrgan-x4plus");
      if (!oneOf(model, {"realesrgan-x4plus", "realesrgan-x4plus-anime", "realesr-animevideov3"})) throw std::runtime_error("bad model");
      if (model != "realesr-animevideov3" && s != 4) throw std::runtime_error("this model enlarges 4x");
      a = {"-i", files[0], "-o", out("out.png"), "-s", std::to_string(s), "-n", model, "-f", "png"};
    } else {
      throw std::runtime_error("unknown action");
    }
  } catch (const std::exception& e) {
    err = e.what();
    return false;
  }
  return true;
}

nlohmann::json list() {
  auto out = nlohmann::json::array();
  for (auto& d : defs()) {
    nlohmann::json t = {{"id", d.id}, {"actions", d.actions}};
    Found f = locate(d);
    t["found"] = f.ok();
    if (f.ok()) {
      std::string v = versionOf(f, d);
      if (!v.empty()) t["version"] = v;
      if (f.flatpak) t["flatpak"] = true;
    }
    std::string code;
    t["install"] = canInstall(d.id, code) ? "bridge" : code;
    out.push_back(t);
  }
  return out;
}

bool canInstall(const std::string& id, std::string& code) {
  const ToolDef* d = def(id);
  if (!d) { code = "unknown"; return false; }
#ifdef _WIN32
  if (!d->winget) { code = "later"; return false; }
  return true;
#else
  if (!d->flatpak) { code = "system"; return false; }   // the system's packages or orOS USB's Software Center
  return true;
#endif
}

bool install(const std::string& id, bool remove, const std::function<void(const std::string&)>& step, std::string& code,
             std::string& err) {
  const ToolDef* d = def(id);
  if (!canInstall(id, code)) { err = code == "system" ? "this computer gets it from its own packages" : "not offered here yet"; return false; }
  std::vector<std::string> argv;
#ifdef _WIN32
  // winget checks the installer against its manifest's SHA-256
  if (remove) argv = {"winget", "uninstall", "--id", d->winget, "--exact", "--silent", "--disable-interactivity",
                      "--accept-source-agreements"};
  else argv = {"winget", "install", "--id", d->winget, "--exact", "--silent", "--disable-interactivity",
               "--accept-package-agreements", "--accept-source-agreements"};
#else
  if (!remove) {
    runArgv({"flatpak", "--user", "remote-add", "--if-not-exists", "flathub", "https://dl.flathub.org/repo/flathub.flatpakrepo"}, {},
            "", nullptr, 120, nullptr);
    argv = {"flatpak", "--user", "install", "--noninteractive", "-y", "flathub", d->flatpak};
  } else {
    argv = {"flatpak", "--user", "uninstall", "--noninteractive", "-y", d->flatpak};
  }
#endif
  std::string last;
  int rc = runArgv(argv, {}, "", nullptr, 3600, [&](const std::string& l) {
    last = l;
    step(l.substr(0, 200));
  });
  if (rc == -1) { code = "noinstaller"; err = "the installer could not start (winget or flatpak)"; return false; }
  if (rc != 0) { code = "failed"; err = last.empty() ? "exit " + std::to_string(rc) : last.substr(0, 300); return false; }
  return true;
}

// ------------------------------------------------------------------ Jobs

struct Jobs::Job {
  int id = 0;
  std::string action;
  nlohmann::json options;
  fs::path dir;
  std::vector<std::string> inputs;   // file paths
  std::vector<uint64_t> sizes, got;
  std::atomic<bool> cancel{false};
  std::atomic<int> state{0};         // 0 upload, 1 running, 2 done, 3 failed
  std::vector<std::pair<std::string, uint64_t>> outputs;
  std::thread thread;
  std::ofstream file;                // the input being written
  int fileIndex = -1;
};

static fs::path jobsRoot() {
  std::error_code ec;
  fs::path r = fs::temp_directory_path(ec) / "oros-bridge-jobs";
  fs::create_directories(r, ec);
  return r;
}

Jobs::~Jobs() {
  std::map<int, std::shared_ptr<Job>> all;
  {
    std::lock_guard<std::mutex> g(mu_);
    all.swap(jobs_);
  }
  for (auto& kv : all) {
    kv.second->cancel = true;
    if (kv.second->thread.joinable()) kv.second->thread.join();
    std::error_code ec;
    kv.second->file.close();
    fs::remove_all(kv.second->dir, ec);
  }
}

nlohmann::json Jobs::start(const nlohmann::json& m) {
  auto fail = [](const std::string& e) { return nlohmann::json{{"ok", false}, {"error", e}}; };
  std::string action = m.value("action", "");
  const ToolDef* d = defForAction(action);
  if (!d) return fail("unknown action");
  if (!locate(*d).ok()) return {{"ok", false}, {"code", "notool"}, {"tool", d->id}, {"error", std::string(d->id) + " is not on this computer"}};
  if (!m.contains("inputs") || !m["inputs"].is_array() || m["inputs"].empty() || m["inputs"].size() > kMaxInputs)
    return fail("inputs: 1 to 16 files");
  auto& types = inputTypes().at(action);
  auto j = std::make_shared<Job>();
  j->action = action;
  j->options = m.contains("options") ? m["options"] : nlohmann::json::object();
  for (auto& in : m["inputs"]) {
    if (!in.is_object() || !in.contains("name") || !in["name"].is_string() || !in.contains("size") || !in["size"].is_number_unsigned())
      return fail("bad input");
    std::string ext = extOf(in["name"].get<std::string>());
    uint64_t size = in["size"].get<uint64_t>();
    if (std::find(types.begin(), types.end(), ext) == types.end()) return fail("this job does not take ." + ext + " files");
    if (size == 0 || size > kMaxInput) return fail("bad size");
    j->sizes.push_back(size);
    j->got.push_back(0);
    j->inputs.push_back("in" + std::to_string(j->inputs.size()) + "." + ext);   // names are ours, never the page's
  }
  // the options are checked now, so a bad one fails before any upload
  std::vector<std::string> argv, expect;
  std::string so, err;
  if (!buildCommand(action, j->options, j->inputs, "out", argv, so, expect, err)) return fail(err);
  std::lock_guard<std::mutex> g(mu_);
  if (jobs_.size() >= kMaxJobs) return fail("too many jobs; close one first");
  j->id = next_++;
  std::random_device rd;
  char rnd[17];
  std::snprintf(rnd, sizeof rnd, "%08x%08x", rd(), rd());
  j->dir = jobsRoot() / (std::string("job-") + rnd);
  std::error_code ec;
  fs::create_directories(j->dir / "out", ec);
  if (ec) return fail("no room for the job: " + ec.message());
  for (auto& p : j->inputs) p = (j->dir / p).u8string();
  jobs_[j->id] = j;
  return {{"ok", true}, {"job", j->id}, {"chunk", kMaxChunk}};
}

void Jobs::put(const std::vector<uint8_t>& d) {
  auto u32 = [&](size_t at) { return uint32_t(d[at]) | uint32_t(d[at + 1]) << 8 | uint32_t(d[at + 2]) << 16 | uint32_t(d[at + 3]) << 24; };
  if (d.size() < 16) return;
  int id = int(u32(4));
  uint32_t idx = u32(8), off = u32(12);
  size_t n = d.size() - 16;
  std::shared_ptr<Job> j;
  {
    std::lock_guard<std::mutex> g(mu_);
    auto it = jobs_.find(id);
    if (it != jobs_.end()) j = it->second;
  }
  auto error = [&](const std::string& e) { send_({{"event", "jobError"}, {"job", id}, {"code", "upload"}, {"error", e}}); };
  if (!j) return error("unknown job");
  if (j->state != 0 || idx >= j->inputs.size() || n > kMaxChunk) return error("bad block");
  // blocks come in order; offsets are the low 32 bits of the position
  if (off != uint32_t(j->got[idx]) || j->got[idx] + n > j->sizes[idx]) return error("bad block offset");
  if (j->fileIndex != int(idx)) {
    j->file.close();
    j->file.open(fs::u8path(j->inputs[idx]), std::ios::binary | (j->got[idx] ? std::ios::app : std::ios::trunc));
    j->fileIndex = int(idx);
  }
  j->file.write(reinterpret_cast<const char*>(d.data() + 16), std::streamsize(n));
  if (!j->file) return error("the disk is full");
  j->got[idx] += n;
  send_({{"event", "jobPut"}, {"job", id}, {"input", idx}, {"received", j->got[idx]}});
  for (size_t i = 0; i < j->inputs.size(); i++)
    if (j->got[i] != j->sizes[i]) return;
  j->file.close();
  j->state = 1;
  j->thread = std::thread([this, j] { run(j); });
}

void Jobs::run(std::shared_ptr<Job> j) {
  const ToolDef* d = defForAction(j->action);
  Found f = locate(*d);
  fs::path outDir = j->dir / "out";
  std::vector<std::string> args, expect;
  std::string so, err;
  if (!f.ok() || !buildCommand(j->action, j->options, j->inputs, outDir.u8string(), args, so, expect, err)) {
    j->state = 3;
    send_({{"event", "jobError"}, {"job", j->id}, {"code", f.ok() ? "options" : "notool"}, {"error", f.ok() ? err : "the tool is gone"}});
    return;
  }
  auto argv = command(f, *d, j->dir);
  argv.insert(argv.end(), args.begin(), args.end());
  // Real-ESRGAN's models sit beside its program
  if (j->action == "upscale-gpu" && !f.exe.empty()) argv.insert(argv.end(), {"-m", (f.exe.parent_path() / "models").u8string()});
  send_({{"event", "jobProgress"}, {"job", j->id}, {"step", "running"}});
  // ffmpeg and Blender say how far they are
  double total = 0;
  std::regex dur("Duration: (\\d+):(\\d+):(\\d+\\.?\\d*)"), at("time=(\\d+):(\\d+):(\\d+\\.?\\d*)");
  std::vector<std::string> tail;
  auto last = std::chrono::steady_clock::now();
  int rc = runArgv(argv, j->dir, so, &j->cancel, 6 * 3600, [&](const std::string& l) {
    if (tail.size() == 6) tail.erase(tail.begin());
    tail.push_back(l.substr(0, 300));
    std::smatch m;
    if (j->action == "media-convert") {
      if (!total && std::regex_search(l, m, dur)) total = std::stod(m[1]) * 3600 + std::stod(m[2]) * 60 + std::stod(m[3]);
      if (total > 0 && std::regex_search(l, m, at) && std::chrono::steady_clock::now() - last > std::chrono::milliseconds(500)) {
        last = std::chrono::steady_clock::now();
        double t = std::stod(m[1]) * 3600 + std::stod(m[2]) * 60 + std::stod(m[3]);
        send_({{"event", "jobProgress"}, {"job", j->id}, {"step", "running"}, {"pct", std::min(99, int(t * 100 / total))}});
      }
    }
  });
  if (rc == -2 && j->cancel) {
    j->state = 3;
    send_({{"event", "jobError"}, {"job", j->id}, {"code", "cancelled"}, {"error", "cancelled"}});
    return;
  }
  // qpdf --check: 0 fine, 2 errors, 3 warnings; the report is the answer
  bool ok = rc == 0 || (j->action == "pdf-check" && (rc == 2 || rc == 3));
  std::error_code ec;
  for (auto& e : expect)
    if (!fs::is_regular_file(outDir / fs::u8path(e), ec)) ok = false;
  if (!ok) {
    std::string msg;
    for (auto& t : tail) msg += (msg.empty() ? "" : "\n") + t;
    j->state = 3;
    send_({{"event", "jobError"}, {"job", j->id}, {"code", rc == -1 ? "nostart" : rc == -2 ? "timeout" : "failed"},
           {"exit", rc}, {"error", msg.empty() ? "the tool made nothing" : msg}});
    return;
  }
  auto outs = nlohmann::json::array();
  std::vector<std::pair<std::string, uint64_t>> list;
  for (fs::directory_iterator it(outDir, ec), end; !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec) || list.size() >= 1000) continue;
    uint64_t sz = it->file_size(ec);
    list.push_back({it->path().filename().u8string(), sz});
  }
  std::sort(list.begin(), list.end());
  for (auto& o : list) outs.push_back({{"name", o.first}, {"size", o.second}});
  {
    std::lock_guard<std::mutex> g(mu_);
    j->outputs = list;
  }
  j->state = 2;
  nlohmann::json done = {{"event", "jobDone"}, {"job", j->id}, {"outputs", outs}};
  if (j->action == "pdf-check") done["clean"] = rc == 0;
  send_(done);
}

nlohmann::json Jobs::cancel(int id) {
  std::lock_guard<std::mutex> g(mu_);
  auto it = jobs_.find(id);
  if (it == jobs_.end()) return {{"ok", false}, {"error", "unknown job"}};
  it->second->cancel = true;
  return {{"ok", true}};
}

nlohmann::json Jobs::close(int id) {
  std::shared_ptr<Job> j;
  {
    std::lock_guard<std::mutex> g(mu_);
    auto it = jobs_.find(id);
    if (it == jobs_.end()) return {{"ok", false}, {"error", "unknown job"}};
    j = it->second;
    jobs_.erase(it);
  }
  j->cancel = true;
  if (j->thread.joinable()) j->thread.join();
  j->file.close();
  std::error_code ec;
  fs::remove_all(j->dir, ec);
  return {{"ok", true}};
}

bool Jobs::read(int id, const std::string& output, uint64_t offset, uint32_t length, std::vector<uint8_t>& data, uint64_t& size,
                std::string& err) {
  std::shared_ptr<Job> j;
  {
    std::lock_guard<std::mutex> g(mu_);
    auto it = jobs_.find(id);
    if (it == jobs_.end()) { err = "unknown job"; return false; }
    j = it->second;
    if (j->state != 2) { err = "not done"; return false; }
    bool known = false;
    for (auto& o : j->outputs)
      if (o.first == output) known = true;
    if (!known) { err = "unknown output"; return false; }   // only a name the job listed
  }
  std::ifstream in(j->dir / "out" / fs::u8path(output), std::ios::binary);
  if (!in) { err = "unreadable"; return false; }
  in.seekg(0, std::ios::end);
  size = uint64_t(in.tellg());
  if (offset > size) { err = "bad range"; return false; }
  uint64_t n = std::min<uint64_t>(length, size - offset);
  data.resize(size_t(n));
  in.seekg(std::streamoff(offset));
  in.read(reinterpret_cast<char*>(data.data()), std::streamsize(n));
  return bool(in) || n == 0;
}

void setTestDir(const std::string& d) { testDir() = d; }

}  // namespace tools
}  // namespace ob
