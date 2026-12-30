#include "session.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <thread>
#include "base64.h"
#include "camera.h"
#include "cast.h"
#include "cd.h"
#include "media.h"
#include "editor.h"
#include "files.h"
#include "mainloop.h"
#include "scan.h"
#include "scanner.h"
#include "tools.h"
#include "watch.h"

namespace ob {

Session::Session(Connection& conn, Config& cfg, Pairing& pairing) : conn_(conn), cfg_(cfg), pairing_(pairing) {
  nlohmann::json hello = {{"event", "hello"}, {"app", "oros-bridge"}, {"version", OROS_BRIDGE_VERSION},
                          {"editors", EditorWindow::supported()}, {"scanner", true}, {"cast", true}, {"watch", true},
                          {"media", true}, {"cd", true}, {"presets", true}, {"tools", true}, {"files", true}, {"nearby", true}, {"camera", true}};
  conn_.sendText(hello.dump());
  jobs_ = std::make_unique<tools::Jobs>([this](const nlohmann::json& e) { conn_.sendText(e.dump()); });
  sends_ = std::make_unique<nearby::Sends>([this](const nlohmann::json& e) { conn_.sendText(e.dump()); });
}

Session::~Session() {
  if (watchListener_) watch::unlisten(watchListener_);   // before anything goes: no event is sent after this
  if (nearbyListener_) nearby::unlisten(nearbyListener_);
  sends_.reset();   // tells the devices that what was going stops
  jobs_.reset();   // stops running jobs and deletes their folders
  {
    std::lock_guard<std::mutex> g(toolMu_);
    if (toolThread_.joinable()) toolThread_.join();   // an install runs to its end (winget cannot be stopped halfway safely)
  }
  scanCancel_ = true;
  {
    std::lock_guard<std::mutex> g(scanMu_);
    if (scanThread_.joinable()) scanThread_.join();
  }
  {
    std::lock_guard<std::mutex> g(camMu_);
    if (camThread_.joinable()) camThread_.join();   // a photo being taken is finished first
  }
  meterQuit_ = true;
  if (meterThread_.joinable()) meterThread_.join();
  {
    std::lock_guard<std::mutex> g(audioMu_);
    audio_.close();
  }
  auto all = std::move(open_);
  MainLoop::get().call([&all] {
    for (auto& kv : all) {
      kv.second->plugin->closeEditor();
      kv.second->plugin.reset();
    }
    return 0;
  });
}

void Session::reply(const nlohmann::json& m, nlohmann::json out) {
  if (m.contains("id")) out["id"] = m["id"];
  conn_.sendText(out.dump());
}

void Session::onText(const std::string& text) {
  nlohmann::json m;
  try {
    m = nlohmann::json::parse(text);
  } catch (...) {
    conn_.sendText(R"({"ok":false,"error":"bad json"})");
    return;
  }
  if (!m.is_object() || !m.contains("op") || !m["op"].is_string()) {
    reply(m.is_object() ? m : nlohmann::json::object(), {{"ok", false}, {"error", "no op"}});
    return;
  }
  nlohmann::json out;
  try {
    out = command(m);
  } catch (const std::exception& e) {
    out = {{"ok", false}, {"error", std::string("bad request: ") + e.what()}};
  }
  reply(m, out);
}

static nlohmann::json fail(const std::string& e) { return {{"ok", false}, {"error", e}}; }

void Session::paired() {
  authed_ = true;
  if (!watchListener_)
    watchListener_ = watch::listen([this](const WatchedFile& f) {
      conn_.sendText(nlohmann::json{{"event", "fileNew"}, {"file", f}}.dump());
    });
  if (!nearbyListener_)
    nearbyListener_ = nearby::listen([this](const nlohmann::json& e) { conn_.sendText(e.dump()); });
}

nlohmann::json Session::command(const nlohmann::json& m) {
  const std::string op = m["op"];
  // ----- before the page is known -----
  if (op == "pair") {
    if (!m.contains("code")) {
      pairing_.start();
      return {{"ok", true}, {"shown", true}};
    }
    auto token = pairing_.tryCode(m["code"].get<std::string>());
    if (token.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));   // slows down guessing
      return fail(pairing_.active() ? "wrong code" : "wrong code, ask for a new one");
    }
    paired();
    return {{"ok", true}, {"token", token}};
  }
  if (op == "auth") {
    if (cfg_.hasToken(m.value("token", ""))) paired();
    if (!authed_) std::this_thread::sleep_for(std::chrono::milliseconds(500));
    return authed_ ? nlohmann::json{{"ok", true}} : fail("unknown token");
  }
  if (!authed_) return fail("not paired");

  // ----- plugins on this computer -----
  if (op == "list") return {{"ok", true}, {"plugins", cfg_.plugins()}};
  if (op == "scan") {
    auto list = scanPlugins(cfg_, m.value("full", false), [this](const std::string& path) {
      conn_.sendText(nlohmann::json{{"event", "scanning"}, {"path", path}}.dump());
    });
    return {{"ok", true}, {"plugins", list}};
  }
  if (op == "folders") return {{"ok", true}, {"defaults", Config::defaultFolders()}, {"extra", cfg_.extraFolders()}};
  // SH-3 (security hardening, 2026-12-04): scanning a plugin folder runs
  // the plugins in it, so a page never names a folder to add. setFolders
  // may only take folders off the list; a new one comes from the system's
  // folder chooser (folderPick), where the person picks it, like watched
  // folders.
  if (op == "setFolders") {
    std::vector<std::string> f;
    if (!m.contains("extra") || !m["extra"].is_array()) return fail("bad folders");
    auto cur = cfg_.extraFolders();
    for (auto& x : m["extra"]) {
      if (!x.is_string()) return fail("bad folder");
      auto s = x.get<std::string>();
      if (s.empty() || s.size() > 1024) return fail("bad folder");
      if (std::find(cur.begin(), cur.end(), s) == cur.end()) return fail("new folders come from the folder chooser (folderPick)");
      f.push_back(s);
    }
    if (f.size() > 32) return fail("too many folders");
    cfg_.setExtraFolders(f);
    return {{"ok", true}};
  }
  if (op == "folderPick") {
    std::string lang = m.value("lang", "en"), path, err;
    if (lang != "el") lang = "en";
    if (!watch::pick(lang, path, err)) return {{"ok", false}, {"code", err}, {"error", err == "busy" ? "a folder chooser is already open" : "no folder chooser on this computer"}};
    auto cur = cfg_.extraFolders();
    if (path.empty()) return {{"ok", true}, {"cancelled", true}, {"extra", cur}};
    if (path.size() > 1024) return fail("bad folder");
    if (std::find(cur.begin(), cur.end(), path) == cur.end()) {
      if (cur.size() >= 32) return fail("too many folders");
      cur.push_back(path);
      cfg_.setExtraFolders(cur);
    }
    return {{"ok", true}, {"folder", path}, {"extra", cur}};
  }

  // ----- the sound card -----
  if (op.rfind("audio", 0) == 0 || op == "takeRead") return audioCommand(op, m);
  if (op.rfind("live", 0) == 0 || op.rfind("midi", 0) == 0) return liveCommand(op, m);
  if (op == "scanners" || op == "scanStart" || op == "scanCancel") return scanCommand(op, m);
  if (op == "cameras" || op == "cameraSettings" || op == "cameraShoot") return cameraCommand(op, m);
  if (op == "renderers" || op.rfind("cast", 0) == 0 || op == "bluetoothSettings") return castCommand(op, m);
  if (op.rfind("watch", 0) == 0 || op == "fileRead" || op == "print") return watchCommand(op, m);
  // file rules (0.19.0): move or copy between watched folders, never delete or replace
  if (op == "fileMove" || op == "fileMoves" || op == "fileUndo" || op == "fileList" || op == "fileCheck") return files::command(op, m);
  if (op.rfind("media", 0) == 0 || op.rfind("cd", 0) == 0) return mediaCommand(op, m);
  if (op.rfind("tool", 0) == 0 || op.rfind("job", 0) == 0) return toolCommand(op, m);
  if (op.rfind("nearby", 0) == 0) return nearbyCommand(op, m);

  // ----- open plugins -----
  if (op == "open") {
    if (open_.size() >= kMaxOpen) return fail("too many open plugins");
    PluginInfo info;
    if (!cfg_.find(m.value("plugin", ""), info)) return fail("unknown plugin");
    double sr = m.value("sr", 48000.0);
    uint32_t block = m.value("block", 1024u);
    if (sr < 8000 || sr > 384000 || block < 16 || block > 16384) return fail("bad sample rate or block size");
    std::string err;
    auto o = std::make_shared<Open>();
    o->info = info;
    o->maxFrames = block;
    bool ok = MainLoop::get().call([&] {
      o->plugin = openPlugin(info, err);
      if (!o->plugin) return false;
      if (!o->plugin->activate(sr, block, false, err)) { o->plugin.reset(); return false; }
      return true;
    });
    if (!ok) return fail(err.empty() ? "could not open" : err);
    int h = nextHandle_++;
    open_[h] = o;
    return MainLoop::get().call([&] {
      return nlohmann::json{{"ok", true}, {"h", h}, {"inputs", o->plugin->inputs()}, {"outputs", o->plugin->outputs()},
                            {"latency", o->plugin->latency()}, {"tail", o->plugin->tail()},
                            {"editor", o->plugin->hasEditor()}, {"instrument", info.instrument}};
    });
  }
  int h = m.value("h", 0);
  auto it = open_.find(h);
  if (it == open_.end()) return fail("unknown handle");
  auto o = it->second;
  if (op == "close" && o->fx) return liveCommand("liveClose", m);
  if (op == "reset" && o->fx) return fail("live: the plugin runs on the sound card");
  if (op == "close") {
    open_.erase(it);
    MainLoop::get().call([&] { o->plugin->closeEditor(); o->plugin.reset(); return 0; });
    return {{"ok", true}};
  }
  if (op == "info") {
    return MainLoop::get().call([&] {
      return nlohmann::json{{"ok", true}, {"latency", o->plugin->latency()}, {"tail", o->plugin->tail()},
                            {"dirty", o->plugin->dirty()}};
    });
  }
  if (op == "reset") {
    MainLoop::get().call([&] { o->plugin->reset(); return 0; });
    return {{"ok", true}};
  }
  if (op == "getState") {
    std::vector<uint8_t> st;
    bool ok = MainLoop::get().call([&] { return o->plugin->getState(st); });
    if (!ok) return fail("the plugin did not give its state");
    return {{"ok", true}, {"data", base64Encode(st)}};
  }
  if (op == "setState") {
    std::vector<uint8_t> st;
    if (!base64Decode(m.value("data", ""), st)) return fail("bad state");
    bool ok = MainLoop::get().call([&] { return o->plugin->setState(st); });
    return ok ? nlohmann::json{{"ok", true}} : fail("the plugin refused the state");
  }
  if (op == "editor") {
    std::string err;
    auto title = o->info.name + " - orOS Studio";
    bool ok = MainLoop::get().call([&] {
      return o->plugin->openEditor(title, [this, h] {
        conn_.sendText(nlohmann::json{{"event", "editorClosed"}, {"h", h}}.dump());
      }, err);
    });
    return ok ? nlohmann::json{{"ok", true}} : fail(err);
  }
  // the plugin's own presets (0.13.0): Studio samples them one after another
  if (op == "presets" || op == "presetLoad") {
    if (o->fx) return fail("live: the plugin runs on the sound card");
    if (op == "presets") {
      auto list = MainLoop::get().call([&] { return o->plugin->presets(); });
      nlohmann::json a = nlohmann::json::array();
      for (auto& p : list) a.push_back({{"name", p.name}, {"group", p.group}});
      return {{"ok", true}, {"presets", a}};
    }
    if (!m.contains("i") || !m["i"].is_number_unsigned()) return fail("bad preset");
    size_t i = m["i"].get<size_t>();
    std::string err;
    bool ok = MainLoop::get().call([&] { return o->plugin->loadPreset(i, err); });
    return ok ? nlohmann::json{{"ok", true}} : fail(err);
  }
  if (op == "closeEditor") {
    MainLoop::get().call([&] { o->plugin->closeEditor(); return 0; });
    return {{"ok", true}};
  }
  return fail("unknown op");
}

// The sound card: list, open with the inputs to record, the sound to play
// (sent ahead in "ORP1" blocks), start, stop, read the take back.
nlohmann::json Session::audioCommand(const std::string& op, const nlohmann::json& m) {
  if (op == "audioDevices") {
    auto list = nlohmann::json::array();
    for (auto* b : audioBackends()) {
      nlohmann::json d, e = {{"id", b->id()}, {"label", b->label()}, {"exclusive", b->canExclusive()}};
      std::string err;
      if (b->devices(d, err)) { e["ok"] = true; e["inputs"] = d["inputs"]; e["outputs"] = d["outputs"]; }
      else { e["ok"] = false; e["error"] = err; }
      list.push_back(e);
    }
    return {{"ok", true}, {"backends", list}};
  }
  std::lock_guard<std::mutex> g(audioMu_);
  if (op == "audioOpen") {
    auto* b = findAudioBackend(m.value("backend", ""));
    if (!b) return fail("unknown backend");
    StreamSpec spec;
    spec.input = m.value("input", "");
    spec.output = m.value("output", "");
    spec.sampleRate = m.value("sr", 0u);
    spec.period = m.value("period", 256u);
    spec.exclusive = m.value("exclusive", false);
    if ((spec.sampleRate && (spec.sampleRate < 8000 || spec.sampleRate > 384000)) || spec.period < 16 || spec.period > 8192)
      return fail("bad sample rate or period");
    std::vector<uint32_t> rec;
    if (m.contains("record")) {
      if (!m["record"].is_array() || m["record"].size() > kMaxRecordChannels) return fail("bad inputs");
      for (auto& x : m["record"]) {
        if (!x.is_number_unsigned() || x.get<uint32_t>() >= 1024) return fail("bad inputs");
        rec.push_back(x.get<uint32_t>());
      }
    }
    std::string err;
    closeLive();
    if (!audio_.open(*b, spec, rec, err)) return fail(err);
    if (!meterThread_.joinable()) meterThread_ = std::thread([this] { meters(); });
    auto& s = audio_.stream();
    return {{"ok", true}, {"sr", s.sampleRate}, {"period", s.period}, {"inputs", s.inChannels},
            {"outputs", s.outChannels}, {"latency", s.latency}, {"record", rec}};
  }
  if (op == "audioClose") {
    closeLive();
    audio_.close();
    return {{"ok", true}};
  }
  if (!audio_.isOpen()) return fail("no sound card open");
  std::string err;
  if (op == "audioPlay") {
    if (!audio_.prepare(m.value("frames", 0u), m.value("channels", 0u), m.value("out", 0u), err)) return fail(err);
    return {{"ok", true}};
  }
  if (op == "audioStart") {
    if (!audio_.start(err)) return fail(err);
    return {{"ok", true}};
  }
  if (op == "audioStop") {
    uint64_t frames = 0, lost = 0;
    if (!audio_.stop(frames, lost, err)) return fail(err);
    return {{"ok", true}, {"frames", frames}, {"lost", lost}};
  }
  if (op == "takeRead") {
    uint64_t offset = m.value("offset", uint64_t(0));
    uint32_t frames = std::min<uint32_t>(m.value("frames", 65536u), 1u << 18);
    std::vector<float> planar;
    uint32_t got = 0;
    if (!audio_.readTake(offset, frames, planar, got, err)) return fail(err);
    // "ORT1" | u32 offset | u32 frames | u16 channels | u16 0 | planar float32
    uint32_t nch = uint32_t(audio_.recordChannels().size());
    std::vector<uint8_t> out(16 + planar.size() * 4);
    std::memcpy(out.data(), "ORT1", 4);
    for (int i = 0; i < 4; i++) { out[4 + i] = uint8_t(uint32_t(offset) >> (8 * i)); out[8 + i] = uint8_t(got >> (8 * i)); }
    out[12] = uint8_t(nch);
    out[13] = uint8_t(nch >> 8);
    if (!planar.empty()) std::memcpy(out.data() + 16, planar.data(), planar.size() * 4);
    conn_.sendBinary(out);
    return {{"ok", true}, {"frames", got}};
  }
  return fail("unknown op");
}

// A plugin live on the card's inputs: the person hears themselves through it.
// A second instance of the plugin, activated for real time at the card's rate;
// the page gives it the state of the track's plugin. Only while stopped.
nlohmann::json Session::liveCommand(const std::string& op, const nlohmann::json& m) {
  std::lock_guard<std::mutex> g(audioMu_);
  if (op == "liveClose") {
    closeLive();
    return {{"ok", true}};
  }
  if (op == "midiDevices") return {{"ok", true}, {"inputs", midiInputs()}};
  auto it = open_.find(liveH_);
  if (op == "midiTake") {
    std::vector<AudioEngine::MidiTaken> ev;
    uint64_t lost = 0;
    std::string err;
    if (!audio_.readMidiTake(ev, lost, err)) return fail(err);
    auto list = nlohmann::json::array();
    for (auto& e : ev) list.push_back({e.frame, e.status, e.d1, e.d2});
    return {{"ok", true}, {"events", list}, {"lost", lost}};
  }
  if (op == "midiTest") {   // the test keyboard (--test-audio): bytes as if played
    if (it == open_.end() || !it->second->midi) return fail("no live keyboard");
    std::vector<uint8_t> b;
    for (auto& x : m.value("bytes", nlohmann::json::array())) b.push_back(uint8_t(x.get<uint32_t>()));
    return it->second->midi->inject(b) ? nlohmann::json{{"ok", true}} : fail("not the test keyboard");
  }
  if (op == "liveSet") {
    if (it == open_.end()) return fail("no live plugin");
    auto& fx = *it->second->fx;
    if (m.contains("gain")) {
      double gn = m["gain"].get<double>();
      if (!(gn >= 0 && gn <= 4)) return fail("bad gain");
      fx.gain = float(gn);
    }
    if (m.contains("on")) fx.on = m["on"].get<bool>();
    return {{"ok", true}, {"on", fx.on.load()}, {"gain", fx.gain.load()}, {"slow", fx.slow.load()}, {"failed", fx.failed.load()}};
  }
  if (op != "liveOpen") return fail("unknown op");
  if (!audio_.isOpen()) return fail("no sound card open");
  if (audio_.running()) return fail("playing");
  const auto& st = audio_.stream();
  PluginInfo info;
  if (!cfg_.find(m.value("plugin", ""), info)) return fail("unknown plugin");
  std::string midiName = m.value("midi", std::string());
  if (info.instrument && midiName.empty()) return fail("an instrument plays live from a MIDI keyboard: choose one");
  if (open_.size() >= kMaxOpen) return fail("too many open plugins");
  std::vector<uint32_t> inputs;
  auto jin = m.value("inputs", nlohmann::json::array());
  if (!jin.is_array() || jin.size() > 2 || (jin.empty() && !info.instrument)) return fail("bad inputs");
  for (auto& x : jin) {
    if (!x.is_number_unsigned() || x.get<uint32_t>() >= st.inChannels) return fail("bad inputs");
    inputs.push_back(x.get<uint32_t>());
  }
  uint32_t out = m.value("out", 0u);
  if (out >= st.outChannels) return fail("bad output");
  double gain = m.value("gain", 1.0);
  if (!(gain >= 0 && gain <= 4)) return fail("bad gain");
  std::string rec = m.value("record", std::string("dry"));
  if (rec != "dry" && rec != "wet") return fail("bad record");
  std::vector<uint8_t> state;
  if (m.contains("state") && !base64Decode(m.value("state", ""), state)) return fail("bad state");
  closeLive();
  std::unique_ptr<MidiInput> midiIn;
  if (!midiName.empty()) {
    std::string merr;
    midiIn = openMidiInput(midiName, merr);
    if (!midiIn) return fail(merr);
  }
  const uint32_t maxFrames = std::min<uint32_t>(std::max<uint32_t>(st.period, 512), 8192);
  auto o = std::make_shared<Open>();
  o->info = info;
  o->maxFrames = maxFrames;
  std::string err;
  bool ok = MainLoop::get().call([&] {
    o->plugin = openPlugin(info, err);
    if (!o->plugin) return false;
    if (!state.empty() && !o->plugin->setState(state)) { err = "the plugin refused the state"; o->plugin.reset(); return false; }
    if (!o->plugin->activate(double(st.sampleRate), maxFrames, true, err)) { o->plugin.reset(); return false; }
    if (!o->plugin->inputs() && !info.instrument) { err = "the plugin has no audio input"; o->plugin.reset(); return false; }
    return true;
  });
  if (!ok) return fail(err.empty() ? "could not open" : err);
  auto fx = std::make_unique<LiveFx>();
  fx->plugin = o->plugin.get();
  fx->midi = midiIn.get();
  o->midi = std::move(midiIn);
  fx->inputs = info.instrument ? std::vector<uint32_t>() : inputs;
  fx->out = out;
  fx->wet = rec == "wet";
  fx->gain = float(gain);
  fx->on = m.value("on", false);
  nlohmann::json res = MainLoop::get().call([&] {
    fx->prepare(maxFrames, o->plugin->inputs(), o->plugin->outputs());
    return nlohmann::json{{"latency", o->plugin->latency()}, {"inputs", o->plugin->inputs()}, {"outputs", o->plugin->outputs()},
                          {"editor", o->plugin->hasEditor()}};
  });
  o->fx = std::move(fx);
  if (!audio_.setLive(o->fx.get(), err)) {
    MainLoop::get().call([&] { o->plugin.reset(); return 0; });
    return fail(err);
  }
  int h = nextHandle_++;
  open_[h] = o;
  liveH_ = h;
  res["ok"] = true;
  res["h"] = h;
  res["monitor"] = st.latency + res["latency"].get<uint32_t>();   // what the person hears, input to output
  res["on"] = o->fx->on.load();
  res["record"] = rec;
  res["instrument"] = info.instrument;
  res["midi"] = midiName;
  return res;
}

void Session::closeLive() {
  if (!liveH_) return;
  std::string err;
  audio_.setLive(nullptr, err);   // when stopped; while playing the card keeps it until close
  auto it = open_.find(liveH_);
  liveH_ = 0;
  if (it == open_.end()) return;
  auto o = it->second;
  if (audio_.running()) {
    // never pull a plugin from under a running take: stop first
    uint64_t f = 0, l = 0;
    audio_.stop(f, l, err);
    audio_.setLive(nullptr, err);
  }
  open_.erase(it);
  MainLoop::get().call([&] { o->plugin->closeEditor(); o->plugin.reset(); return 0; });
}

// Every 100 ms while a card is open: the loudest sample of each input and
// where the take is, so Studio can show meters before and during a take.
void Session::meters() {
  while (!meterQuit_) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    nlohmann::json ev;
    {
      std::lock_guard<std::mutex> g(audioMu_);
      if (!audio_.isOpen()) continue;
      ev = {{"event", "levels"}, {"peaks", audio_.takePeaks()}, {"running", audio_.running()}, {"pos", audio_.position()}};
      if (auto* fx = audio_.live())
        ev["live"] = {{"h", liveH_}, {"on", fx->on.load()}, {"peak", fx->peak.exchange(0.f)}, {"slow", fx->slow.load()},
                      {"failed", fx->failed.load()}};
    }
    conn_.sendText(ev.dump());
  }
}

// Sound to play: "ORP1" | u32 offset | u32 frames | u16 channels | u16 0 | planar float32
void Session::playBlock(const std::vector<uint8_t>& d) {
  auto u32 = [&](size_t at) { return uint32_t(d[at]) | uint32_t(d[at + 1]) << 8 | uint32_t(d[at + 2]) << 16 | uint32_t(d[at + 3]) << 24; };
  uint32_t offset = u32(4), frames = u32(8), nch = uint32_t(d[12]) | uint32_t(d[13]) << 8;
  std::string err;
  if (d.size() != 16 + size_t(nch) * frames * 4) err = "bad block size";
  else {
    std::lock_guard<std::mutex> g(audioMu_);
    if (!audio_.isOpen()) err = "no sound card open";
    else audio_.fill(offset, frames, nch, d.data() + 16, err);
  }
  if (!err.empty()) conn_.sendText(nlohmann::json{{"event", "audioError"}, {"offset", offset}, {"error", err}}.dump());
}

// A block to render: "ORB1", u32 handle, u32 seq, u32 frames, u16 channels,
// u16 events, events (u32 frame, status, data1, data2, 0), float32 planar.
// The answer has the same header with the output channels and no events.
void Session::onBinary(const std::vector<uint8_t>& d) {
  auto u32 = [&](size_t at) { return uint32_t(d[at]) | uint32_t(d[at + 1]) << 8 | uint32_t(d[at + 2]) << 16 | uint32_t(d[at + 3]) << 24; };
  auto u16 = [&](size_t at) { return uint32_t(d[at]) | uint32_t(d[at + 1]) << 8; };
  auto error = [&](uint32_t h, uint32_t seq, const std::string& e) {
    conn_.sendText(nlohmann::json{{"event", "renderError"}, {"h", h}, {"seq", seq}, {"error", e}}.dump());
  };
  if (!authed_) { error(0, 0, "not paired"); return; }
  if (d.size() >= 16 && std::memcmp(d.data(), "ORP1", 4) == 0) { playBlock(d); return; }
  if (d.size() >= 16 && std::memcmp(d.data(), "ORU1", 4) == 0) { jobs_->put(d); return; }
  if (d.size() >= 16 && std::memcmp(d.data(), "ORN1", 4) == 0) { sends_->put(d); return; }
  if (d.size() < 20 || std::memcmp(d.data(), "ORB1", 4) != 0) { error(0, 0, "bad block"); return; }
  uint32_t h = u32(4), seq = u32(8), frames = u32(12), nch = u16(16), nev = u16(18);
  auto it = open_.find(int(h));
  if (it == open_.end()) { error(h, seq, "unknown handle"); return; }
  auto o = it->second;
  if (o->fx) { error(h, seq, "live: the plugin runs on the sound card"); return; }
  size_t need = 20 + size_t(nev) * 8 + size_t(nch) * frames * 4;
  if (!frames || frames > o->maxFrames || nch > kMaxChannels || d.size() != need) { error(h, seq, "bad block size"); return; }
  std::vector<MidiEvent> events;
  for (uint32_t i = 0; i < nev; i++) {
    size_t at = 20 + size_t(i) * 8;
    events.push_back({u32(at), d[at + 4], uint8_t(d[at + 5] & 127), uint8_t(d[at + 6] & 127)});
  }
  const uint8_t* audio = d.data() + 20 + size_t(nev) * 8;
  std::vector<uint8_t> out;
  bool ok = MainLoop::get().call([&] {
    auto& p = *o->plugin;
    uint32_t ins = p.inputs(), outs = p.outputs();
    std::vector<std::vector<float>> inBuf(ins, std::vector<float>(frames, 0.f));
    for (uint32_t c = 0; c < ins && nch; c++) {
      uint32_t from = std::min(c, nch - 1);   // mono in: the same on both sides
      std::memcpy(inBuf[c].data(), audio + size_t(from) * frames * 4, size_t(frames) * 4);
    }
    std::vector<const float*> inPtr;
    for (auto& b : inBuf) inPtr.push_back(b.data());
    out.assign(20 + size_t(outs) * frames * 4, 0);
    std::vector<float*> outPtr;
    for (uint32_t c = 0; c < outs; c++) outPtr.push_back(reinterpret_cast<float*>(out.data() + 20 + size_t(c) * frames * 4));
    // the output buffer may not be float-aligned in a vector<uint8_t>: render into floats, then copy
    std::vector<std::vector<float>> tmp(outs, std::vector<float>(frames, 0.f));
    for (uint32_t c = 0; c < outs; c++) outPtr[c] = tmp[c].data();
    if (!p.process(inPtr.data(), outPtr.data(), frames, events)) return false;
    for (uint32_t c = 0; c < outs; c++) std::memcpy(out.data() + 20 + size_t(c) * frames * 4, tmp[c].data(), size_t(frames) * 4);
    std::memcpy(out.data(), "ORB1", 4);
    for (int i = 0; i < 4; i++) { out[4 + i] = uint8_t(h >> (8 * i)); out[8 + i] = uint8_t(seq >> (8 * i)); out[12 + i] = uint8_t(frames >> (8 * i)); }
    out[16] = uint8_t(outs);
    out[17] = 0;
    return true;
  });
  if (!ok) { error(h, seq, "the plugin failed"); return; }
  conn_.sendBinary(out);
}
}

namespace ob {
namespace {
// Sends a scan to the page: each page in "ORS1" strips, then a scanPage event
//   "ORS1" | u32 page | u32 width | u32 y | u16 rows | u8 channels | u8 0 | rows × width × channels bytes
class PageSink : public ScanSink {
public:
  PageSink(Connection& c, std::atomic<bool>& cancel) : conn_(c), cancel_(cancel) {}
  uint32_t pages = 0;
  void begin(uint32_t width, uint32_t channels) override {
    w_ = width;
    ch_ = channels;
    y_ = 0;
    open_ = true;
    lastPct_ = -1;
  }
  void rows(const uint8_t* data, uint32_t n) override {
    // at most 65535 rows and about 1 MB in one message
    const uint32_t most = std::max<uint32_t>(1, std::min<uint32_t>(65535, uint32_t((1u << 20) / (size_t(w_) * ch_))));
    while (n) {
      uint32_t k = std::min(n, most);
      size_t bytes = size_t(k) * w_ * ch_;
      std::vector<uint8_t> out(20 + bytes);
      std::memcpy(out.data(), "ORS1", 4);
      put32(out.data() + 4, pages);
      put32(out.data() + 8, w_);
      put32(out.data() + 12, y_);
      out[16] = uint8_t(k);
      out[17] = uint8_t(k >> 8);
      out[18] = uint8_t(ch_);
      std::memcpy(out.data() + 20, data, bytes);
      conn_.sendBinary(out);
      data += bytes;
      y_ += k;
      n -= k;
    }
  }
  void end() override {
    if (!open_) return;
    open_ = false;
    conn_.sendText(nlohmann::json{{"event", "scanPage"}, {"page", pages}, {"width", w_}, {"height", y_}, {"channels", ch_}}.dump());
    pages++;
  }
  void progress(int pct) override {
    if (pct == lastPct_) return;
    lastPct_ = pct;
    conn_.sendText(nlohmann::json{{"event", "scanProgress"}, {"page", pages}, {"pct", pct}}.dump());
  }
  bool cancelled() override { return cancel_; }

private:
  static void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (8 * i)); }
  Connection& conn_;
  std::atomic<bool>& cancel_;
  uint32_t w_ = 0, ch_ = 1, y_ = 0;
  bool open_ = false;
  int lastPct_ = -1;
};
}

// Scanners: list them, scan (pages come as ORS1 strips and scanPage events,
// then scanDone or scanError), cancel. One scan at a time on this computer.
nlohmann::json Session::scanCommand(const std::string& op, const nlohmann::json& m) {
  if (op == "scanners") {
    std::vector<ScanError> notes;
    auto list = listScanners(m.value("full", false), &notes);
    auto missing = nlohmann::json::array();
    for (auto& n : notes) missing.push_back({{"code", n.code}, {"error", n.text}});
    return {{"ok", true}, {"scanners", list}, {"missing", missing}};
  }
  if (op == "scanCancel") {
    scanCancel_ = true;
    return {{"ok", true}, {"scanning", scanning_.load()}};
  }
  // scanStart
  ScanRequest req;
  std::string id = m.value("scanner", "");
  req.source = m.value("source", "flatbed");
  req.mode = m.value("mode", "color");
  req.dpi = m.value("dpi", 300u);
  if (id.empty() || id.size() > 1024) return fail("bad scanner");
  if (req.source != "flatbed" && req.source != "adf" && req.source != "adf-duplex") return fail("bad source");
  if (req.mode != "color" && req.mode != "gray" && req.mode != "lineart") return fail("bad mode");
  if (req.dpi < 50 || req.dpi > 1200) return fail("bad dpi");
  std::lock_guard<std::mutex> g(scanMu_);
  if (scanning_) return fail("busy");
  if (scanThread_.joinable()) scanThread_.join();
  scanCancel_ = false;
  scanning_ = true;
  scanThread_ = std::thread([this, id, req] {
    PageSink sink(conn_, scanCancel_);
    ScanError err;
    bool ok = runScan(id, req, sink, err);
    nlohmann::json ev;
    if (ok) ev = {{"event", "scanDone"}, {"pages", sink.pages}, {"cancelled", scanCancel_.load()}};
    else ev = {{"event", "scanError"}, {"pages", sink.pages}, {"code", err.code}, {"error", err.text}};
    scanning_ = false;
    conn_.sendText(ev.dump());
  });
  return {{"ok", true}};
}

// Cameras (0.20.0, TETHER-1): list them, read their settings, take a photo.
// A photo comes as "ORC1" frames, then a cameraShot event (or cameraError):
//   "ORC1" | u32 shot | u32 offset | u32 total | at most 1 MB of the file
// A copy stays in <Downloads>/orOS Tether. One camera call at a time.
nlohmann::json Session::cameraCommand(const std::string& op, const nlohmann::json& m) {
  if (op == "cameras") {
    std::vector<camera::Info> list;
    camera::Error err;
    auto out = nlohmann::json::array();
    std::lock_guard<std::mutex> g(camMu_);
    if (shooting_) return fail("busy");
    if (!camera::list(list, err)) return {{"ok", true}, {"cameras", out}, {"missing", {{{"code", err.code}, {"error", err.text}}}}};
    for (auto& c : list) out.push_back(camera::toJson(c));
    return {{"ok", true}, {"cameras", out}, {"missing", nlohmann::json::array()}};
  }
  if (!m.contains("camera") || !m["camera"].is_string()) return fail("bad camera");
  std::string id = m["camera"];
  if (id.empty() || id.size() > 300) return fail("bad camera");
  if (op == "cameraSettings") {
    std::lock_guard<std::mutex> g(camMu_);
    if (shooting_) return fail("busy");
    std::vector<camera::Setting> list;
    camera::Error err;
    if (!camera::settings(id, list, err)) return {{"ok", false}, {"error", err.text}, {"code", err.code}};
    auto out = nlohmann::json::array();
    for (auto& s : list) out.push_back(camera::toJson(s));
    return {{"ok", true}, {"settings", out}};
  }
  // cameraShoot { camera, set: { iso | aperture | shutter: value } }
  std::vector<std::pair<std::string, std::string>> set;
  if (m.contains("set")) {
    if (!m["set"].is_object()) return fail("bad set");
    for (auto& kv : m["set"].items()) {
      if (kv.key() != "iso" && kv.key() != "aperture" && kv.key() != "shutter") return fail("bad set");
      if (!kv.value().is_string() || kv.value().get<std::string>().size() > 64) return fail("bad set");
      set.emplace_back(kv.key(), kv.value().get<std::string>());
    }
  }
  std::lock_guard<std::mutex> g(camMu_);
  if (shooting_) return fail("busy");
  if (camThread_.joinable()) camThread_.join();
  shooting_ = true;
  uint32_t shot = ++shots_;
  camThread_ = std::thread([this, id, set, shot] {
    std::vector<uint8_t> bytes;
    std::string name;
    camera::Error err;
    nlohmann::json ev;
    if (camera::shoot(id, set, bytes, name, err)) {
      std::string kept = camera::keep(bytes, name);
      const size_t chunk = 1u << 20, total = bytes.size();
      for (size_t off = 0; off < total; off += chunk) {
        size_t k = std::min(chunk, total - off);
        std::vector<uint8_t> out(16 + k);
        std::memcpy(out.data(), "ORC1", 4);
        for (int i = 0; i < 4; i++) {
          out[4 + i] = uint8_t(shot >> (8 * i));
          out[8 + i] = uint8_t(uint32_t(off) >> (8 * i));
          out[12 + i] = uint8_t(uint32_t(total) >> (8 * i));
        }
        std::memcpy(out.data() + 16, bytes.data() + off, k);
        conn_.sendBinary(out);
      }
      ev = {{"event", "cameraShot"}, {"shot", shot}, {"name", name}, {"size", total},
            {"kept", !kept.empty()}, {"folder", kept.empty() ? "" : std::filesystem::u8path(kept).parent_path().filename().u8string()}};
    } else {
      ev = {{"event", "cameraError"}, {"shot", shot}, {"code", err.code}, {"error", err.text}};
    }
    shooting_ = false;
    conn_.sendText(ev.dump());
  });
  return {{"ok", true}, {"shot", shot}};
}

// TVs and speakers on the network (0.10.0): list them, send a stream, play,
// pause, stop, the volume, and the system's Bluetooth settings.
nlohmann::json Session::castCommand(const std::string& op, const nlohmann::json& m) {
  if (op == "bluetoothSettings") return {{"ok", true}, {"opened", cast::openBluetoothSettings()}};
  if (op == "renderers") {
    auto list = nlohmann::json::array();
    for (auto& r : cast::renderers(m.value("full", false))) list.push_back(cast::toJson(r));
    return {{"ok", true}, {"renderers", list}};
  }
  if (!m.contains("renderer") || !m["renderer"].is_string()) return fail("bad renderer");
  std::string id = m["renderer"];
  if (id.empty() || id.size() > 256) return fail("bad renderer");
  cast::Error err;
  auto failed = [&] { return nlohmann::json{{"ok", false}, {"code", err.code}, {"error", err.text}}; };
  if (op == "castStart") {
    if (!m.contains("url") || !m["url"].is_string()) return fail("bad url");
    std::string kind = m.value("kind", "audio"), mime = m.value("mime", ""), title = m.value("title", "");
    if (kind != "audio" && kind != "video") return fail("bad kind");
    if (mime.size() > 100 || mime.find_first_of("<>\"&' \t\r\n") != std::string::npos) return fail("bad mime");
    if (title.size() > 1000) return fail("bad title");
    if (!cast::start(id, m["url"], title, kind, mime, err)) return failed();
    return {{"ok", true}};
  }
  if (op == "castControl") {
    std::string action = m.value("action", "");
    if (action != "play" && action != "pause" && action != "stop" && action != "volume") return fail("bad action");
    int vol = 0;
    if (action == "volume") {
      if (!m.contains("volume") || !m["volume"].is_number()) return fail("bad volume");
      double v = m["volume"];
      if (!(v >= 0 && v <= 100)) return fail("bad volume");
      vol = int(v + 0.5);
    }
    if (!cast::control(id, action, vol, err)) return failed();
    return {{"ok", true}};
  }
  if (op == "castStatus") {
    std::string state;
    int vol = -1;
    if (!cast::status(id, state, vol, err)) return failed();
    nlohmann::json out = {{"ok", true}, {"state", state}};
    if (vol >= 0) out["volume"] = vol;
    return out;
  }
  return fail("unknown op");
}

// "ORF1" | u32 offset | u32 length | bytes (as fileRead)
static std::vector<uint8_t> orf1(uint64_t off, const std::vector<uint8_t>& data) {
  std::vector<uint8_t> b(12 + data.size());
  std::memcpy(b.data(), "ORF1", 4);
  uint32_t o32 = uint32_t(off), n32 = uint32_t(data.size());
  for (int i = 0; i < 4; i++) { b[4 + i] = uint8_t(o32 >> (8 * i)); b[8 + i] = uint8_t(n32 >> (8 * i)); }
  if (!data.empty()) std::memcpy(b.data() + 12, data.data(), data.size());
  return b;
}

// Music on the network and audio CDs (0.12.0): media servers found by
// SSDP, their folders, a song's bytes by the key the listing gave; the CD
// drives, a disc's table of contents and a track's sound.
nlohmann::json Session::mediaCommand(const std::string& op, const nlohmann::json& m) {
  auto range = [&](uint32_t max, double& off, double& len) {
    off = m.contains("offset") && m["offset"].is_number() ? m["offset"].get<double>() : 0.0;
    len = m.contains("length") && m["length"].is_number() ? m["length"].get<double>() : double(max);
    return off >= 0 && off <= 4294967295.0 && len >= 1 && len <= max;
  };
  if (op == "mediaServers") {
    auto list = nlohmann::json::array();
    for (auto& s : media::servers(m.value("full", false))) list.push_back(media::toJson(s));
    return {{"ok", true}, {"servers", list}};
  }
  if (op == "mediaBrowse") {
    if (!m.contains("server") || !m["server"].is_string() || m["server"].get<std::string>().size() > 256) return fail("bad server");
    std::string obj = m.contains("object") && m["object"].is_string() ? m["object"].get<std::string>() : "0";
    if (obj.empty() || obj.size() > 1000 || obj.find_first_of("\r\n") != std::string::npos) return fail("bad object");
    double start = m.value("start", 0.0), count = m.value("count", 200.0);
    if (!(start >= 0 && start <= 1e6) || !(count >= 1 && count <= 500)) return fail("bad range");
    cast::Error err;
    nlohmann::json out;
    if (!media::browse(m["server"], obj, int(start), int(count), out, err)) return {{"ok", false}, {"code", err.code}, {"error", err.text}};
    out["ok"] = true;
    return out;
  }
  if (op == "mediaRead") {
    if (!m.contains("key") || !m["key"].is_string()) return fail("bad key");
    std::string key = m["key"];
    if (key.size() != 16 || key.find_first_not_of("0123456789abcdef") != std::string::npos) return fail("bad key");
    double off, len;
    if (!range(media::kMaxChunk, off, len)) return fail("bad range");
    std::vector<uint8_t> data;
    uint64_t size = 0;
    cast::Error err;
    if (!media::read(key, uint64_t(off), uint32_t(len), data, size, err)) return {{"ok", false}, {"code", err.code}, {"error", err.text}};
    conn_.sendBinary(orf1(uint64_t(off), data));
    return {{"ok", true}, {"size", size}, {"offset", uint32_t(off)}, {"length", uint32_t(data.size())}};
  }
  if (op == "cdDrives") {
    auto list = nlohmann::json::array();
    for (auto& d : cd::drives()) list.push_back({{"id", d.id}, {"name", d.name}, {"disc", d.disc}});
    return {{"ok", true}, {"drives", list}};
  }
  if (!m.contains("drive") || !m["drive"].is_string() || m["drive"].get<std::string>().size() > 64) return fail("bad drive");
  std::string drive = m["drive"], err;
  if (op == "cdToc") {
    cd::Disc d;
    if (!cd::toc(drive, d, err)) return {{"ok", false}, {"code", err}, {"error", "no audio disc: " + err}};
    nlohmann::json out = cd::toJson(d);
    out["ok"] = true;
    return out;
  }
  if (op == "cdRead") {
    if (!m.contains("track") || !m["track"].is_number_integer()) return fail("bad track");
    int track = m["track"];
    if (track < 1 || track > 99) return fail("bad track");
    double off, len;
    if (!range(cd::kMaxChunk, off, len)) return fail("bad range");
    std::vector<uint8_t> data;
    uint64_t size = 0;
    if (!cd::read(drive, track, uint64_t(off), uint32_t(len), data, size, err)) return {{"ok", false}, {"code", err}, {"error", "the track cannot be read: " + err}};
    conn_.sendBinary(orf1(uint64_t(off), data));
    return {{"ok", true}, {"size", size}, {"offset", uint32_t(off)}, {"length", uint32_t(data.size())}};
  }
  return fail("unknown op");
}

// Watched folders (0.11.0): the list, the system's chooser (the person
// picks; a page never names a folder to add), taking one off, reading and
// printing a file the bridge reported. Nothing else on the disk is reachable.
static nlohmann::json watchedList() {
  auto folders = nlohmann::json::array();
  for (auto& f : watch::folders()) {
    std::error_code ec;
    folders.push_back({{"path", f}, {"ok", std::filesystem::is_directory(std::filesystem::u8path(f), ec)}});
  }
  return folders;
}

nlohmann::json Session::watchCommand(const std::string& op, const nlohmann::json& m) {
  if (op == "watched") return {{"ok", true}, {"folders", watchedList()}, {"files", watch::recent()}};
  if (op == "watchPick") {
    std::string lang = m.value("lang", "en"), path, err;
    if (lang != "el") lang = "en";
    if (!watch::pick(lang, path, err)) return {{"ok", false}, {"code", err}, {"error", err == "busy" ? "a folder chooser is already open" : "no folder chooser on this computer"}};
    if (path.empty()) return {{"ok", true}, {"cancelled", true}, {"folders", watchedList()}};
    if (!watch::add(path, err)) return {{"ok", false}, {"code", "bad"}, {"error", err}};
    return {{"ok", true}, {"folder", path}, {"folders", watchedList()}};
  }
  if (op == "watchRemove") {
    if (!m.contains("folder") || !m["folder"].is_string()) return fail("bad folder");
    bool removed = watch::remove(m["folder"]);
    return {{"ok", true}, {"removed", removed}, {"folders", watchedList()}};
  }
  if (!m.contains("key") || !m["key"].is_string()) return fail("bad key");
  std::string key = m["key"];
  if (key.size() != 16 || key.find_first_not_of("0123456789abcdef") != std::string::npos) return fail("bad key");
  std::string err;
  if (op == "fileRead") {
    double off = m.value("offset", 0.0), len = m.value("length", double(watch::kMaxChunk));
    if (!(off >= 0 && off <= 1e15) || !(len >= 1 && len <= watch::kMaxChunk)) return fail("bad range");
    std::vector<uint8_t> data;
    uint64_t size = 0;
    if (!watch::read(key, uint64_t(off), uint32_t(len), data, size, err)) return {{"ok", false}, {"code", err}, {"error", "the file cannot be read: " + err}, {"size", size}};
    // "ORF1" | u32 offset | u32 length | bytes, then the answer
    std::vector<uint8_t> b(12 + data.size());
    std::memcpy(b.data(), "ORF1", 4);
    uint32_t o32 = uint32_t(off), n32 = uint32_t(data.size());
    for (int i = 0; i < 4; i++) { b[4 + i] = uint8_t(o32 >> (8 * i)); b[8 + i] = uint8_t(n32 >> (8 * i)); }
    if (!data.empty()) std::memcpy(b.data() + 12, data.data(), data.size());
    conn_.sendBinary(b);
    return {{"ok", true}, {"size", size}, {"offset", o32}, {"length", n32}};
  }
  if (op == "print") {
    if (!watch::print(key, err)) return {{"ok", false}, {"code", err}, {"error", "the file was not printed: " + err}};
    return {{"ok", true}, {"printed", true}};
  }
  return fail("unknown op");
}

// Local tools (0.18.0, SC-4): which are here, installing one, and jobs
// from the compiled-in list (tools.cpp). A page names a job and picks
// among its options; it never names a program, a path or an argument.
nlohmann::json Session::toolCommand(const std::string& op, const nlohmann::json& m) {
  if (op == "tools") return {{"ok", true}, {"tools", tools::list()}};
  if (op == "toolInstall" || op == "toolRemove") {
    std::string id = m.value("tool", ""), code;
    if (!tools::canInstall(id, code)) return {{"ok", false}, {"code", code}, {"error", code == "system" ? "this computer gets it from its own packages" : "not offered here"}};
    std::lock_guard<std::mutex> g(toolMu_);
    if (toolBusy_) return {{"ok", false}, {"code", "busy"}, {"error", "another install is running"}};
    if (toolThread_.joinable()) toolThread_.join();
    toolBusy_ = true;
    bool remove = op == "toolRemove";
    toolThread_ = std::thread([this, id, remove] {
      std::string code, err;
      auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
      bool ok = tools::install(id, remove, [&](const std::string& line) {
        if (std::chrono::steady_clock::now() - last < std::chrono::milliseconds(300)) return;
        last = std::chrono::steady_clock::now();
        conn_.sendText(nlohmann::json{{"event", "toolProgress"}, {"tool", id}, {"line", line}}.dump());
      }, code, err);
      nlohmann::json done = {{"event", "toolDone"}, {"tool", id}, {"ok", ok}, {"removed", remove}};
      if (!ok) { done["code"] = code; done["error"] = err; }
      toolBusy_ = false;
      conn_.sendText(done.dump());
    });
    return {{"ok", true}, {"started", true}};
  }
  if (op == "jobStart") return jobs_->start(m);
  int job = m.value("job", 0);
  if (op == "jobCancel") return jobs_->cancel(job);
  if (op == "jobClose") return jobs_->close(job);
  if (op == "jobRead") {
    if (!m.contains("output") || !m["output"].is_string()) return fail("bad output");
    double off = m.value("offset", 0.0), len = m.value("length", double(tools::kMaxChunk));
    if (!(off >= 0 && off <= 4294967295.0) || !(len >= 1 && len <= tools::kMaxChunk)) return fail("bad range");
    std::vector<uint8_t> data;
    uint64_t size = 0;
    std::string err;
    if (!jobs_->read(job, m["output"], uint64_t(off), uint32_t(len), data, size, err)) return {{"ok", false}, {"error", err}};
    std::vector<uint8_t> b(12 + data.size());
    std::memcpy(b.data(), "ORF1", 4);
    uint32_t o32 = uint32_t(off), n32 = uint32_t(data.size());
    for (int i = 0; i < 4; i++) { b[4 + i] = uint8_t(o32 >> (8 * i)); b[8 + i] = uint8_t(n32 >> (8 * i)); }
    if (!data.empty()) std::memcpy(b.data() + 12, data.data(), data.size());
    conn_.sendBinary(b);
    return {{"ok", true}, {"size", size}, {"offset", o32}, {"length", n32}};
  }
  return fail("unknown op");
}

// Files nearby (0.20.0, DESIGN decision 27): LocalSend v2 on the home
// network. A page turns it on or off, lists the devices heard, answers
// each transfer that comes in, reads the files that came, and sends files.
nlohmann::json Session::nearbyCommand(const std::string& op, const nlohmann::json& m) {
  auto devs = [](bool full) {
    auto list = nlohmann::json::array();
    for (auto& d : nearby::devices(full)) list.push_back(nearby::toJson(d));
    return list;
  };
  auto got = [] {
    auto list = nlohmann::json::array();
    for (auto& r : nearby::recent()) list.push_back(nearby::toJson(r));
    return list;
  };
  if (op == "nearby")
    return {{"ok", true}, {"state", nearby::state()}, {"alias", nearby::alias()}, {"folder", nearby::folder()},
            {"devices", devs(false)}, {"received", got()}};
  if (op == "nearbySet") {
    if (!m.contains("on") || !m["on"].is_boolean()) return fail("bad on");
    std::string err;
    if (!nearby::setOn(m["on"].get<bool>(), err)) return {{"ok", false}, {"code", nearby::state() == "busy" ? "busy" : "other"}, {"error", err}};
    return {{"ok", true}, {"state", nearby::state()}};
  }
  if (op == "nearbyDevices") return {{"ok", true}, {"state", nearby::state()}, {"devices", devs(m.value("full", false))}};
  if (op == "nearbyAnswer") {
    if (!m.contains("ask") || !m["ask"].is_string() || !m.contains("accept") || !m["accept"].is_boolean()) return fail("bad answer");
    bool ok = nearby::answer(m["ask"], m["accept"]);
    return ok ? nlohmann::json{{"ok", true}} : nlohmann::json{{"ok", false}, {"code", "gone"}, {"error", "that transfer is over"}};
  }
  if (op == "nearbyRead") {
    if (!m.contains("key") || !m["key"].is_string()) return fail("bad key");
    std::string key = m["key"];
    if (key.size() != 16 || key.find_first_not_of("0123456789abcdef") != std::string::npos) return fail("bad key");
    double off = m.value("offset", 0.0), len = m.value("length", double(nearby::kMaxChunk));
    if (!(off >= 0 && off <= 4294967295.0) || !(len >= 1 && len <= nearby::kMaxChunk)) return fail("bad range");
    std::vector<uint8_t> data;
    uint64_t size = 0;
    std::string err;
    if (!nearby::read(key, uint64_t(off), uint32_t(len), data, size, err)) return {{"ok", false}, {"code", err}, {"error", "the file cannot be read: " + err}};
    conn_.sendBinary(orf1(uint64_t(off), data));
    return {{"ok", true}, {"size", size}, {"offset", uint32_t(off)}, {"length", uint32_t(data.size())}};
  }
  if (op == "nearbySend") return sends_->start(m);
  if (op == "nearbyCancel") return sends_->cancel(m.value("send", 0));
  return fail("unknown op");
}
}
