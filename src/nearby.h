#pragma once
// Files to and from devices nearby (0.19.0, DESIGN decision 26, orOS ΑΥΤ-7):
// the open LocalSend v2 protocol, so orOS sends and receives files with any
// phone or computer on the same network that runs LocalSend (or orOS),
// without the internet and without an account.
//
// Off until a paired page or --nearby turns it on. Then the bridge answers on
// the network: UDP multicast 224.0.0.167:53317 (discovery) and HTTP on TCP
// 53317 (only the LocalSend routes). Every incoming transfer is asked in
// orOS (an open, paired page); nobody there, or no answer in 60 s, is a no.
// Received files go to <Downloads>/orOS Nearby and orOS can read them by the
// key the bridge gives. Sending goes to http and https devices (the
// certificate must be the one the device announced).
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "config.h"

namespace ob {
namespace nearby {

constexpr uint32_t kMaxChunk = 4u * 1024 * 1024;
constexpr size_t kMaxFiles = 1000;      // in one transfer, either way
constexpr size_t kRecent = 100;         // received files a page can still read

struct Device {
  std::string id;            // 16 hex of the SHA-256 of its fingerprint
  std::string alias, model, type;   // type: mobile, desktop, web, headless, server
  std::string ip;            // private IPv4 only
  int port = 53317;
  bool https = true;
  std::string fingerprint;   // https: SHA-256 of its certificate (hex)
  int64_t seen = 0;          // ms since 1970
};
nlohmann::json toJson(const Device& d);   // without ip and fingerprint

struct Received {
  std::string key;           // 16 hex
  std::string name;          // the path below the folder, "/" between parts
  std::string from;          // the sender's alias
  uint64_t size = 0;
  int64_t mtime = 0, at = 0;
  std::string path;          // full path (never sent to a page)
};
nlohmann::json toJson(const Received& r);   // without path

// Called once at start: reads the setting (on/off, this bridge's fingerprint).
void init(Config& cfg);
// --nearby-port N (both UDP and TCP; tests), --nearby-dir DIR, --nearby-peer HOST:PORT
// (also send announcements to this address by unicast; tests, networks without multicast)
void setPort(uint16_t p);
void setFolder(const std::string& dir);
void addTestPeer(const std::string& hostPort);

// "off", "on", or "busy" (the port is held, for example by LocalSend itself)
std::string state();
// Turns it on or off and keeps the choice. err when it could not start.
bool setOn(bool on, std::string& err);
std::string alias();
std::string folder();

// The devices heard. full asks the network again (about 1.5 s).
std::vector<Device> devices(bool full);

// A page that listens: nearbyAsk, nearbyProgress, nearbyFile, nearbyDone,
// nearbyCancelled events (any thread).
int listen(std::function<void(const nlohmann::json&)> cb);
void unlisten(int id);
// The answer to a nearbyAsk; false when that ask is gone.
bool answer(const std::string& ask, bool accept);

std::vector<Received> recent();
// Reads part of a received file, if it is still the same (size and time).
// err: notfound, changed, unreadable
bool read(const std::string& key, uint64_t offset, uint32_t length, std::vector<uint8_t>& out, uint64_t& size, std::string& err);

// Sending, per page. start() asks the device (prepare-upload) on a thread of
// its own; events nearbySendState {send, state, files?, code?}; then the page
// sends "ORN1" | u32 send | u32 file | u32 offset | bytes, in order, file by
// file (only the accepted ones), and gets nearbyPut {send, file, received},
// nearbySent {send, file, ok, code?} and at the end nearbySendDone {send, sent, failed}.
class Sends {
public:
  explicit Sends(std::function<void(const nlohmann::json&)> event);
  ~Sends();   // cancels what is still going
  nlohmann::json start(const nlohmann::json& m);
  void put(const std::vector<uint8_t>& block);
  nlohmann::json cancel(int send);
  struct Impl;

private:
  std::shared_ptr<Impl> impl_;
};

// ---- pure helpers, exposed for tests ----
// One safe relative path from a LocalSend fileName ("a/b.txt"): every part
// cleaned for Windows and Linux, no "..", at most 8 folders; "" when nothing is left.
std::string safeRelPath(const std::string& name);
// The device an announcement or register body describes; false when it is not one.
bool parseDevice(const nlohmann::json& j, const std::string& ip, Device& d);

// ---- the HTTP client (nearby_net.cpp) ----
namespace net {
struct Reply {
  int status = 0;
  std::string body;
  std::string spki;   // https: base64 SHA-256 of the public key seen (for the next requests)
};
// One request with a small body. https: the certificate's SHA-256 must be
// `fingerprint` (hex, any case, ":" ignored); err "fingerprint" when not.
bool request(const Device& d, const std::string& method, const std::string& path, const std::string& body,
             const std::string& type, int timeoutMs, Reply& out, std::string& err);
// A streamed request body of exactly `length` bytes.
class Upload {
public:
  virtual ~Upload() = default;
  virtual bool write(const uint8_t* p, size_t n, std::string& err) = 0;
  virtual bool finish(Reply& out, std::string& err) = 0;   // after the last byte
};
std::unique_ptr<Upload> upload(const Device& d, const std::string& path, uint64_t length, const std::string& spki,
                               std::string& err);
std::string sha256Hex(const uint8_t* p, size_t n);
// The SubjectPublicKeyInfo inside a DER certificate; false when it is not one.
bool spkiOf(const std::vector<uint8_t>& der, std::vector<uint8_t>& spki);
}  // namespace net

// <Downloads> of this user (Windows known folder, XDG on Linux); the
// camera keeps its photos in <Downloads>/orOS Tether (camera.cpp).
std::string downloadsDir();

}  // namespace nearby
}  // namespace ob
