#pragma once
// Cameras on a USB cable (0.19.0, DESIGN decision 27, orOS TETHER-1): orOS
// Photo Lab lists them, reads and sets ISO, aperture and shutter speed, and
// takes a photo that comes straight into Photo Lab. Linux (and orOS USB):
// libgphoto2 loaded at run time (dlopen, camera.cpp), so the bridge holds no
// gphoto2 code and needs no gphoto2 to build or run: without it the list says
// "nogphoto2". Windows: not yet (the list says "windows").
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace ob::camera {

struct Info {
  std::string id;      // "<model>@<port>" (what list() said)
  std::string model, port;
};

// One setting the camera offers: its value and the choices it takes.
struct Setting {
  std::string key;     // "iso", "aperture", "shutter"
  std::string name;    // the camera's own name for it ("f-number", …)
  std::string value;
  std::vector<std::string> choices;
  bool readonly = false;
};

struct Error {
  std::string code;    // nogphoto2, windows, gone, busy, claimed, unsupported, other
  std::string text;
};

// The cameras on this computer; false (err) when cameras cannot be reached.
bool list(std::vector<Info>& out, Error& err);
// The settings of one camera (only the ones it has).
bool settings(const std::string& id, std::vector<Setting>& out, Error& err);
// Sets the given settings (key → value, values from choices), takes one
// photo and gives its bytes and the camera's file name. One camera call at a
// time on this computer (busy otherwise).
bool shoot(const std::string& id, const std::vector<std::pair<std::string, std::string>>& set,
           std::vector<uint8_t>& bytes, std::string& name, Error& err);

// A safe file name from the camera's (letters, digits, - _ . and space; at
// most 120 characters, never "." or ".."), "photo.jpg" when nothing is left.
std::string safeName(const std::string& raw);
// Keeps a copy in <Downloads>/orOS Tether/ under a name that is not taken
// yet; → the path, or "" when it could not be written.
std::string keep(const std::vector<uint8_t>& bytes, const std::string& name);
void setFolder(const std::string& dir);   // --camera-dir DIR (tests)

nlohmann::json toJson(const Info& c);
nlohmann::json toJson(const Setting& s);
}
