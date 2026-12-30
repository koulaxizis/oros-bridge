// orOS Bridge: lets orOS Studio (in the browser) use the VST3 and CLAP
// plugins installed on this computer. See DESIGN.md.
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include "tools.h"
#include "nearby.h"
#include "camera.h"
#include "audio.h"
#include "cast.h"
#include "cd.h"
#include "media.h"
#include "midi.h"
#include "config.h"
#include "gui.h"
#include "mainloop.h"
#include "scan.h"
#include "scanner.h"
#include "server.h"
#include "update.h"
#include "watch.h"
#include "files.h"
#ifdef _WIN32
#include <windows.h>
#endif

using namespace ob;

static const char* kUsage =
    "orOS Bridge " OROS_BRIDGE_VERSION "\n"
    "Lets orOS Studio use the VST3 and CLAP plugins on this computer.\n\n"
    "  oros-bridge                 run in its own window and the tray (Windows; Linux with a desktop)\n"
    "  --tray                      start hidden in the tray\n"
    "  --console                   run in the console instead of a window\n"
    "  --port N                    listen on 127.0.0.1:N (default 47621)\n"
    "  --allow-origin URL          also accept pages from URL (repeatable)\n"
    "  --config-dir DIR            keep settings in DIR\n"
    "  --scan                      look for plugins, print them, exit\n"
    "  --forget-pairings           forget every paired browser, exit\n"
    "  --scanners                  look for scanners (WIA, SANE), print them, exit\n"
    "  --watch DIR                 tell orOS about new files in DIR (kept; repeatable)\n"
    "  --test-audio                also offer a loopback sound card (tests)\n"
    "  --test-scanner              also offer a test scanner (tests)\n"
    "  --test-renderer HOST:PORT   also search for TVs at this address (tests)\n"
    "  --test-tools DIR            look for the local tools only in DIR (tests)\n"
    "  --test-media-server HOST:PORT  also search for media servers there (tests)\n"
    "  --test-cd FILE              a test CD drive whose disc is FILE, raw PCM (tests)\n"
    "  --test-print DIR            printing copies the file into DIR (tests)\n"
    "  --test-pick FILE            the folder chooser answers the folder FILE names (tests)\n"
    "  --nearby                    turn on files nearby (LocalSend on the home network; kept)\n"
    "  --nearby-port N             LocalSend port, UDP and TCP (default 53317; tests)\n"
    "  --nearby-dir DIR            keep received files in DIR (default <Downloads>/orOS Nearby)\n"
    "  --camera-dir DIR            keep camera photos in DIR (default <Downloads>/orOS Tether)\n"
    "  --nearby-peer HOST:PORT     also announce to this address by unicast (tests, networks without multicast)\n"
    "  --audio-module PATH         also offer the sound system in this library\n"
    "  --code-file PATH            keep the open pairing code in PATH (removed when none is open)\n"
    "  --bundled                   started by orOS (Portable, the installers): no window, no console,\n"
    "                              no updates of its own (orOS updates it)\n"
    "  --check-update              say whether a newer orOS Bridge is out, exit\n"
    "  --update                    download, check and install the newest orOS Bridge for this copy, exit\n";

// --code-file (0.7.1): a system without the bridge's window (orOS USB) shows
// the pairing code itself. The file holds the code and a newline while one is
// open and is gone otherwise; it is replaced whole (rename), never half written.
static void followCode(Pairing& pairing, std::string path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::remove(fs::u8path(path), ec);
  std::string shown;
  for (;;) {
    std::string code = pairing.currentCode();
    if (code != shown) {
      shown = code;
      if (code.empty()) {
        fs::remove(fs::u8path(path), ec);
      } else {
        std::string tmp = path + ".tmp";
        { std::ofstream(fs::u8path(tmp), std::ios::binary | std::ios::trunc) << code << "\n"; }   // binary: "\n" on Windows too
        fs::rename(fs::u8path(tmp), fs::u8path(path), ec);
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
}

#ifdef _WIN32
// The program is built as a window program, so it has no console of its own.
// Command-line use writes to the console it was started from; output that
// is already redirected (a pipe, a file) is left as it is.
static void useConsole() {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  if (h && h != INVALID_HANDLE_VALUE) return;
  if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
    std::freopen("CONOUT$", "w", stdout);
    std::freopen("CONOUT$", "w", stderr);
  }
}
#endif

// --check-update and --update (0.8.0)
static int updateMain(bool installIt) {
  std::string err;
  std::string tag = update::latestTag(err);
  if (tag.empty()) { std::cerr << "Could not ask for the latest release: " << err << "\n"; return 1; }
  if (!update::newer(OROS_BRIDGE_VERSION, tag)) {
    std::cout << "orOS Bridge " OROS_BRIDGE_VERSION " is up to date.\n";
    return 0;
  }
  if (!installIt) {
    std::cout << "orOS Bridge " << tag.substr(1) << " is available: " << update::releasePage(tag) << "\n";
    return 0;
  }
  std::string detail;
  if (!update::install(tag, err, detail)) {
    std::cerr << "The update to " << tag.substr(1) << " did not work (" << err << "): " << detail << "\n";
    if (err == "manual") std::cerr << "Download it from " << update::releasePage(tag) << "\n";
    return 1;
  }
  std::cout << "orOS Bridge was updated to " << tag.substr(1) << ". Start it again to use it.\n";
  return 0;
}

int main(int argc, char** argv) {
  update::init(argc, argv);
#ifdef SIGPIPE
  std::signal(SIGPIPE, SIG_IGN);   // a page that went away is a send error, not the end (macOS has no MSG_NOSIGNAL)
#endif
  ServerOptions opt;
  opt.origins = {"https://useoros.online", "https://www.useoros.online"};
  std::string dir = Config::defaultDir();
  bool scanOnly = false, scannersOnly = false, forget = false, console = false, tray = false, help = false;
  bool bundled = false, checkUpdate = false, doUpdate = false, nearbyOn = false;
  long afterUpdate = 0;
  std::string codeFile;
  std::vector<std::string> watchDirs;
  std::string unknown;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) { std::cerr << a << " needs a value\n"; std::exit(2); }
      return argv[++i];
    };
    if (a == "--describe") {
      auto format = next();
      auto path = next();
      return describeMain(format, path);
    } else if (a == "--port") opt.port = uint16_t(std::stoi(next()));
    else if (a == "--allow-origin") opt.origins.push_back(next());
    else if (a == "--config-dir") dir = next();
    else if (a == "--scan") scanOnly = true;
    else if (a == "--scanners") scannersOnly = true;
    else if (a == "--test-scanner") enableTestScanner();
    else if (a == "--test-renderer") cast::addTestTarget(next());
    else if (a == "--test-tools") tools::setTestDir(next());
    else if (a == "--test-media-server") media::addTestTarget(next());
    else if (a == "--test-cd") cd::setTestDisc(next());
    else if (a == "--nearby") nearbyOn = true;
    else if (a == "--nearby-port") nearby::setPort(uint16_t(std::stoi(next())));
    else if (a == "--nearby-dir") nearby::setFolder(next());
    else if (a == "--camera-dir") camera::setFolder(next());
    else if (a == "--nearby-peer") nearby::addTestPeer(next());
    else if (a == "--watch") watchDirs.push_back(next());
    else if (a == "--test-print") watch::setTestPrintDir(next());
    else if (a == "--test-pick") watch::setPickTest(next());
    else if (a == "--forget-pairings") forget = true;
    else if (a == "--console") console = true;
    else if (a == "--tray") tray = true;
    else if (a == "--test-audio") { enableTestAudio(); enableTestMidi(); }
    else if (a == "--audio-module") addAudioModule(next());
    else if (a == "--code-file") codeFile = next();
    else if (a == "--bundled") { bundled = true; update::setBundled(); }
    else if (a == "--check-update") checkUpdate = true;
    else if (a == "--update") doUpdate = true;
    else if (a == "--after-update") afterUpdate = std::atol(next().c_str());
    else if (a == "--help" || a == "-h") { console = true; help = true; }
    else { unknown = a; break; }
  }
  bool cli = console || bundled || scanOnly || scannersOnly || forget || checkUpdate || doUpdate || !unknown.empty();
#ifdef _WIN32
  bool gui = !cli;
  if (!gui && !bundled) useConsole();   // bundled: the output goes where orOS sent it
#elif defined(__linux__)
  // a window when there is a desktop with GTK 3; a terminal program otherwise (and with --console)
  bool gui = !cli && !help && guiAvailable();
#else
  const bool gui = false;
  (void)cli;
  (void)tray;
#endif
  if (help) { std::cout << kUsage; return 0; }
  if (!unknown.empty()) { std::cerr << "unknown option " << unknown << "\n" << kUsage; return 2; }
  if (checkUpdate || doUpdate) return updateMain(doUpdate);
  if (afterUpdate) update::waitForOld(afterUpdate);   // the bridge that updated us lets go of the port first
  if (gui && guiAlreadyRunning()) return 0;

  Config cfg(dir);
  cfg.load();
  if (forget) {
    cfg.forgetTokens();
    std::cout << "Every paired browser was forgotten.\n";
    return 0;
  }
  if (scannersOnly) {
    std::vector<ScanError> notes;
    for (auto& s : listScanners(true, &notes))
      std::cout << s.id << "\t" << s.name << "\t" << nlohmann::json(s.sources).dump() << "\t" << nlohmann::json(s.modes).dump()
                << "\t" << nlohmann::json(s.dpi).dump() << "\n";
    for (auto& n : notes) std::cerr << n.code << ": " << n.text << "\n";
    return 0;
  }
  if (scanOnly) {
    auto list = scanPlugins(cfg, true, [](const std::string& p) { std::cerr << "scanning " << p << "\n"; });
    for (auto& p : list) std::cout << p.format << "\t" << p.name << "\t" << p.vendor << "\t" << (p.instrument ? "instrument" : "effect") << "\t" << p.path << "\n";
    return 0;
  }

  Pairing pairing(cfg, [gui](const std::string& code) {
    if (gui) guiPairingCode(code);
    std::cout << "\nPairing code: " << code << "\nType it in orOS Studio to let it use your plugins.\n" << std::flush;
  });
  Server server(opt, cfg, pairing);
  std::string err;
  if (!server.listen(err)) {
    // 0.9.1: the bridge inside orOS (Portable, the installers) holds the port; nothing is wrong
    if (!bundled && bridgeAnswers(opt.port)) {
      if (gui) guiRunningElsewhere();
      std::cout << "orOS Bridge is already running on this computer (for example inside orOS); "
                   "orOS Studio uses that one.\n" << std::flush;
      return 0;
    }
    if (gui) guiError(err);
    std::cerr << "orOS Bridge could not start: " << err << "\n";
    return 1;
  }
  std::cout << "orOS Bridge " OROS_BRIDGE_VERSION " is ready on 127.0.0.1:" << server.port() << "\n"
            << "Settings: " << cfg.dir() << "\n"
            << "Keep this window open while you use orOS Studio.\n" << std::flush;
  watch::start(cfg);   // 0.11.0: watched folders
  files::start(cfg);   // 0.19.0: file rules' log
  nearby::init(cfg);   // 0.20.0: files nearby, when it was on
  if (nearbyOn) {
    std::string nerr;
    if (!nearby::setOn(true, nerr)) std::cerr << "--nearby: " << nerr << "\n";
  }
  for (auto& d : watchDirs) {
    std::string werr;
    std::error_code ec;
    auto abs = std::filesystem::absolute(std::filesystem::u8path(d), ec).u8string();
    if (!watch::add(abs, werr)) std::cerr << "--watch " << d << ": " << werr << "\n";
  }
  std::thread net([&] { server.run(); });
  if (!codeFile.empty()) std::thread(followCode, std::ref(pairing), codeFile).detach();
  if (gui) {
    update::cleanOld();
    update::startChecks(cfg);
    return guiRun(cfg, server, pairing, tray);
  }
  // Ctrl+C or closing the window ends the bridge; the system frees the plugins
  std::signal(SIGINT, [](int) { std::_Exit(0); });
  std::signal(SIGTERM, [](int) { std::_Exit(0); });
  MainLoop::get().run();
  server.stop();
  net.join();
  return 0;
}
