// Cameras on a USB cable (0.19.0, DESIGN decision 27). On Linux libgphoto2
// (LGPL-2.1) is loaded at run time with dlopen, so the bridge holds no
// gphoto2 code and builds and runs without it. The few declarations below
// are written from gphoto2's public C interface (soname libgphoto2.so.6, the
// 2.5 series): only opaque pointers, ints, strings and CameraFilePath cross
// it, never a struct whose size could change. libgphoto2 is not thread safe,
// so every call happens under one lock, and each call opens the camera and
// lets it go again (another program can use it in between).
#include "camera.h"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include "nearby.h"
#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace fs = std::filesystem;

namespace ob::camera {

nlohmann::json toJson(const Info& c) { return {{"id", c.id}, {"model", c.model}, {"port", c.port}}; }
nlohmann::json toJson(const Setting& s) {
  return {{"key", s.key}, {"name", s.name}, {"value", s.value}, {"choices", s.choices}, {"readonly", s.readonly}};
}

std::string safeName(const std::string& raw) {
  std::string base = raw;
  auto slash = base.find_last_of("/\\");
  if (slash != std::string::npos) base = base.substr(slash + 1);
  std::string out;
  for (unsigned char c : base) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == ' ') out += char(c);
    if (out.size() >= 120) break;
  }
  while (!out.empty() && (out.front() == '.' || out.front() == ' ')) out.erase(out.begin());
  while (!out.empty() && out.back() == ' ') out.pop_back();
  if (out.empty() || out == "." || out == "..") out = "photo.jpg";
  return out;
}

namespace { std::string gFolder; }
void setFolder(const std::string& dir) { gFolder = dir; }

std::string keep(const std::vector<uint8_t>& bytes, const std::string& name) {
  std::error_code ec;
  fs::path dir = gFolder.empty() ? fs::u8path(nearby::downloadsDir()) / "orOS Tether" : fs::u8path(gFolder);
  fs::create_directories(dir, ec);
  std::string n = safeName(name), stem = n, ext;
  auto dot = n.find_last_of('.');
  if (dot != std::string::npos && dot > 0) { stem = n.substr(0, dot); ext = n.substr(dot); }
  for (int i = 1; i < 10000; i++) {
    fs::path p = dir / fs::u8path(i == 1 ? n : stem + " (" + std::to_string(i) + ")" + ext);
    if (fs::exists(p, ec)) continue;
    std::ofstream f(p, std::ios::binary);
    if (!f) return "";
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    f.close();
    if (!f) { fs::remove(p, ec); return ""; }
    return p.u8string();
  }
  return "";
}

#if defined(_WIN32)
bool list(std::vector<Info>&, Error& err) { err = {"windows", "cameras on Windows are not supported yet"}; return false; }
bool settings(const std::string&, std::vector<Setting>&, Error& err) { err = {"windows", "not on Windows yet"}; return false; }
bool shoot(const std::string&, const std::vector<std::pair<std::string, std::string>>&, std::vector<uint8_t>&, std::string&, Error& err) {
  err = {"windows", "not on Windows yet"};
  return false;
}
#else
namespace {

// ---- gphoto2's public interface, 2.5 series ----
struct GP;   // opaque: Camera, GPContext, CameraList, CameraFile, CameraWidget, GPPortInfoList
using Camera = GP;
using GPContext = GP;
using CameraList = GP;
using CameraFile = GP;
using CameraWidget = GP;
using GPPortInfoList = GP;
using GPPortInfo = void*;
struct CameraFilePath { char name[128]; char folder[1024]; };
enum { GP_OK = 0, GP_ERROR_NOT_SUPPORTED = -6, GP_ERROR_IO_USB_FIND = -52, GP_ERROR_IO_USB_CLAIM = -53,
       GP_ERROR_MODEL_NOT_FOUND = -105, GP_ERROR_CAMERA_BUSY = -110 };
enum { GP_CAPTURE_IMAGE = 0 };
enum { GP_FILE_TYPE_NORMAL = 1 };
enum { GP_WIDGET_TEXT = 2, GP_WIDGET_RADIO = 5, GP_WIDGET_MENU = 6 };

struct Lib {
  GPContext* (*context_new)();
  void (*context_unref)(GPContext*);
  int (*list_new)(CameraList**);
  int (*list_free)(CameraList*);
  int (*list_count)(CameraList*);
  int (*list_get_name)(CameraList*, int, const char**);
  int (*list_get_value)(CameraList*, int, const char**);
  int (*autodetect)(CameraList*, GPContext*);
  int (*camera_new)(Camera**);
  int (*camera_set_port_info)(Camera*, GPPortInfo);
  int (*camera_init)(Camera*, GPContext*);
  int (*camera_exit)(Camera*, GPContext*);
  int (*camera_unref)(Camera*);
  int (*camera_capture)(Camera*, int, CameraFilePath*, GPContext*);
  int (*camera_file_get)(Camera*, const char*, const char*, int, CameraFile*, GPContext*);
  int (*camera_get_config)(Camera*, CameraWidget**, GPContext*);
  int (*camera_set_config)(Camera*, CameraWidget*, GPContext*);
  int (*file_new)(CameraFile**);
  int (*file_unref)(CameraFile*);
  int (*file_get_data_and_size)(CameraFile*, const char**, unsigned long*);
  int (*port_list_new)(GPPortInfoList**);
  int (*port_list_load)(GPPortInfoList*);
  int (*port_list_free)(GPPortInfoList*);
  int (*port_list_lookup_path)(GPPortInfoList*, const char*);
  int (*port_list_get_info)(GPPortInfoList*, int, GPPortInfo*);
  int (*widget_child_by_name)(CameraWidget*, const char*, CameraWidget**);
  int (*widget_get_type)(CameraWidget*, int*);
  int (*widget_get_value)(CameraWidget*, void*);
  int (*widget_set_value)(CameraWidget*, const void*);
  int (*widget_count_choices)(CameraWidget*);
  int (*widget_get_choice)(CameraWidget*, int, const char**);
  int (*widget_get_readonly)(CameraWidget*, int*);
  int (*widget_free)(CameraWidget*);
  const char* (*result_as_string)(int);
  bool ok = false;
  std::string why;
};

std::mutex gMu;

Lib& lib() {
  static Lib s = [] {
    Lib x{};
    void* h = dlopen("libgphoto2.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!h) { x.why = "gphoto2 is not installed (libgphoto2-6)"; return x; }
    bool all = true;
    auto get = [&](auto& fn, const char* name) {
      fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(h, name));
      if (!fn) all = false;
    };
    get(x.context_new, "gp_context_new");
    get(x.context_unref, "gp_context_unref");
    get(x.list_new, "gp_list_new");
    get(x.list_free, "gp_list_free");
    get(x.list_count, "gp_list_count");
    get(x.list_get_name, "gp_list_get_name");
    get(x.list_get_value, "gp_list_get_value");
    get(x.autodetect, "gp_camera_autodetect");
    get(x.camera_new, "gp_camera_new");
    get(x.camera_set_port_info, "gp_camera_set_port_info");
    get(x.camera_init, "gp_camera_init");
    get(x.camera_exit, "gp_camera_exit");
    get(x.camera_unref, "gp_camera_unref");
    get(x.camera_capture, "gp_camera_capture");
    get(x.camera_file_get, "gp_camera_file_get");
    get(x.camera_get_config, "gp_camera_get_config");
    get(x.camera_set_config, "gp_camera_set_config");
    get(x.file_new, "gp_file_new");
    get(x.file_unref, "gp_file_unref");
    get(x.file_get_data_and_size, "gp_file_get_data_and_size");
    get(x.port_list_new, "gp_port_info_list_new");
    get(x.port_list_load, "gp_port_info_list_load");
    get(x.port_list_free, "gp_port_info_list_free");
    get(x.port_list_lookup_path, "gp_port_info_list_lookup_path");
    get(x.port_list_get_info, "gp_port_info_list_get_info");
    get(x.widget_child_by_name, "gp_widget_get_child_by_name");
    get(x.widget_get_type, "gp_widget_get_type");
    get(x.widget_get_value, "gp_widget_get_value");
    get(x.widget_set_value, "gp_widget_set_value");
    get(x.widget_count_choices, "gp_widget_count_choices");
    get(x.widget_get_choice, "gp_widget_get_choice");
    get(x.widget_get_readonly, "gp_widget_get_readonly");
    get(x.widget_free, "gp_widget_free");
    get(x.result_as_string, "gp_result_as_string");
    if (!all) { x.why = "libgphoto2 is missing functions"; return x; }
    x.ok = true;   // never dlclose: kept until the bridge ends
    return x;
  }();
  return s;
}

Error fromGp(int r, const char* what) {
  auto& L = lib();
  std::string t = std::string(what) + ": " + (L.result_as_string ? L.result_as_string(r) : std::to_string(r));
  if (r == GP_ERROR_IO_USB_CLAIM) return {"claimed", t};
  if (r == GP_ERROR_CAMERA_BUSY) return {"busy", t};
  if (r == GP_ERROR_MODEL_NOT_FOUND || r == GP_ERROR_IO_USB_FIND) return {"gone", t};
  if (r == GP_ERROR_NOT_SUPPORTED) return {"unsupported", t};
  return {"other", t};
}

// The names cameras use for the three settings (Canon, Nikon, Sony, Fuji…).
const std::vector<std::pair<std::string, std::vector<std::string>>>& names() {
  static const std::vector<std::pair<std::string, std::vector<std::string>>> n = {
    {"iso", {"iso", "isospeed"}},
    {"aperture", {"aperture", "f-number", "fnumber"}},
    {"shutter", {"shutterspeed", "shutterspeed2", "exposuretime"}},
  };
  return n;
}

// An open camera for one call; closed and let go at the end.
class Open {
public:
  Open(const std::string& id, Error& err) : L_(lib()) {
    ctx_ = L_.context_new();
    if (!ctx_) { err = {"other", "no gphoto2 context"}; return; }
    int r = L_.camera_new(&cam_);
    if (r < GP_OK) { err = fromGp(r, "camera"); cam_ = nullptr; return; }
    auto at = id.rfind('@');
    std::string port = at == std::string::npos ? "" : id.substr(at + 1);
    if (!port.empty()) {
      if (L_.port_list_new(&ports_) < GP_OK) { err = {"other", "no port list"}; ports_ = nullptr; return; }
      L_.port_list_load(ports_);
      int i = L_.port_list_lookup_path(ports_, port.c_str());
      GPPortInfo info = nullptr;
      if (i < GP_OK || L_.port_list_get_info(ports_, i, &info) < GP_OK) { err = {"gone", "the camera's port is gone"}; return; }
      L_.camera_set_port_info(cam_, info);
    }
    r = L_.camera_init(cam_, ctx_);
    if (r < GP_OK) { err = fromGp(r, "open"); return; }
    inited_ = true;
  }
  ~Open() {
    if (cam_) {
      if (inited_) L_.camera_exit(cam_, ctx_);
      L_.camera_unref(cam_);
    }
    if (ports_) L_.port_list_free(ports_);
    if (ctx_) L_.context_unref(ctx_);
  }
  bool ok() const { return inited_; }
  Camera* cam() const { return cam_; }
  GPContext* ctx() const { return ctx_; }

private:
  Lib& L_;
  GPContext* ctx_ = nullptr;
  Camera* cam_ = nullptr;
  GPPortInfoList* ports_ = nullptr;
  bool inited_ = false;
};

// The widget of one setting in a config tree, or null.
CameraWidget* findSetting(CameraWidget* root, const std::string& key, std::string& name) {
  auto& L = lib();
  for (auto& kv : names()) {
    if (kv.first != key) continue;
    for (auto& n : kv.second) {
      CameraWidget* w = nullptr;
      if (L.widget_child_by_name(root, n.c_str(), &w) >= GP_OK && w) { name = n; return w; }
    }
  }
  return nullptr;
}
bool read(CameraWidget* w, Setting& s) {
  auto& L = lib();
  int type = -1;
  if (L.widget_get_type(w, &type) < GP_OK) return false;
  if (type != GP_WIDGET_RADIO && type != GP_WIDGET_MENU && type != GP_WIDGET_TEXT) return false;
  const char* v = nullptr;
  if (L.widget_get_value(w, &v) < GP_OK) return false;
  s.value = v ? std::string(v).substr(0, 64) : "";
  int ro = 0;
  L.widget_get_readonly(w, &ro);
  s.readonly = ro != 0 || type == GP_WIDGET_TEXT;
  if (type != GP_WIDGET_TEXT) {
    int n = std::min(L.widget_count_choices(w), 400);
    for (int i = 0; i < n; i++) {
      const char* c = nullptr;
      if (L.widget_get_choice(w, i, &c) >= GP_OK && c && *c) s.choices.push_back(std::string(c).substr(0, 64));
    }
  }
  return true;
}
}

bool list(std::vector<Info>& out, Error& err) {
  auto& L = lib();
  if (!L.ok) { err = {"nogphoto2", L.why}; return false; }
  std::lock_guard<std::mutex> g(gMu);
  GPContext* ctx = L.context_new();
  CameraList* cl = nullptr;
  if (!ctx || L.list_new(&cl) < GP_OK) {
    if (ctx) L.context_unref(ctx);
    err = {"other", "gphoto2 did not start"};
    return false;
  }
  int r = L.autodetect(cl, ctx);
  if (r < GP_OK) { L.list_free(cl); L.context_unref(ctx); err = fromGp(r, "looking for cameras"); return false; }
  int n = std::min(L.list_count(cl), 32);
  for (int i = 0; i < n; i++) {
    const char* model = nullptr;
    const char* port = nullptr;
    L.list_get_name(cl, i, &model);
    L.list_get_value(cl, i, &port);
    if (!model || !port) continue;
    Info c;
    c.model = std::string(model).substr(0, 128);
    c.port = std::string(port).substr(0, 128);
    if (c.port.rfind("usb:", 0) != 0 && c.port.rfind("ptpip:", 0) != 0 && c.port.rfind("serial:", 0) != 0) continue;
    c.id = c.model + "@" + c.port;
    out.push_back(c);
  }
  L.list_free(cl);
  L.context_unref(ctx);
  return true;
}

bool settings(const std::string& id, std::vector<Setting>& out, Error& err) {
  auto& L = lib();
  if (!L.ok) { err = {"nogphoto2", L.why}; return false; }
  std::lock_guard<std::mutex> g(gMu);
  Open o(id, err);
  if (!o.ok()) return false;
  CameraWidget* root = nullptr;
  int r = L.camera_get_config(o.cam(), &root, o.ctx());
  if (r < GP_OK) { err = fromGp(r, "settings"); return false; }
  for (auto& kv : names()) {
    Setting s;
    s.key = kv.first;
    CameraWidget* w = findSetting(root, kv.first, s.name);
    if (w && read(w, s)) out.push_back(s);
  }
  L.widget_free(root);
  return true;
}

bool shoot(const std::string& id, const std::vector<std::pair<std::string, std::string>>& set,
           std::vector<uint8_t>& bytes, std::string& name, Error& err) {
  auto& L = lib();
  if (!L.ok) { err = {"nogphoto2", L.why}; return false; }
  std::unique_lock<std::mutex> g(gMu, std::try_to_lock);
  if (!g.owns_lock()) { err = {"busy", "the camera is busy"}; return false; }
  Open o(id, err);
  if (!o.ok()) return false;
  if (!set.empty()) {
    CameraWidget* root = nullptr;
    int r = L.camera_get_config(o.cam(), &root, o.ctx());
    if (r < GP_OK) { err = fromGp(r, "settings"); return false; }
    bool changed = false;
    for (auto& kv : set) {
      Setting s;
      CameraWidget* w = findSetting(root, kv.first, s.name);
      if (!w || !read(w, s) || s.readonly) continue;
      // only a value the camera offers
      if (std::find(s.choices.begin(), s.choices.end(), kv.second) == s.choices.end() || s.value == kv.second) continue;
      if (L.widget_set_value(w, kv.second.c_str()) >= GP_OK) changed = true;
    }
    if (changed) r = L.camera_set_config(o.cam(), root, o.ctx());
    L.widget_free(root);
    if (changed && r < GP_OK) { err = fromGp(r, "setting"); return false; }
  }
  CameraFilePath path{};
  int r = L.camera_capture(o.cam(), GP_CAPTURE_IMAGE, &path, o.ctx());
  if (r < GP_OK) { err = fromGp(r, "taking the photo"); return false; }
  path.name[sizeof path.name - 1] = 0;
  path.folder[sizeof path.folder - 1] = 0;
  CameraFile* f = nullptr;
  if (L.file_new(&f) < GP_OK) { err = {"other", "no file"}; return false; }
  r = L.camera_file_get(o.cam(), path.folder, path.name, GP_FILE_TYPE_NORMAL, f, o.ctx());
  if (r < GP_OK) { L.file_unref(f); err = fromGp(r, "reading the photo"); return false; }
  const char* data = nullptr;
  unsigned long size = 0;
  r = L.file_get_data_and_size(f, &data, &size);
  if (r < GP_OK || !data || !size || size > (1ul << 31)) { L.file_unref(f); err = {"other", "the photo is empty or too big"}; return false; }
  bytes.assign(reinterpret_cast<const uint8_t*>(data), reinterpret_cast<const uint8_t*>(data) + size);
  L.file_unref(f);
  name = safeName(path.name);
  return true;
}
#endif
}
