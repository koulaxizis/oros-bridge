#pragma once
// Music on the home network for orOS Music (0.12.0, DESIGN decision 20):
// UPnP/DLNA media servers (a NAS, Windows Media Player sharing, Plex's or
// Jellyfin's DLNA, minidlna, Kodi, Serviio). A page cannot search the
// network or reach plain http on it, so the bridge does: SSDP finds the
// servers, ContentDirectory Browse lists folders and songs, and the bytes
// of a song come to the page in blocks over the WebSocket. A page names
// only a server the search found and keys the bridge gave out; it never
// names an address.
#include <cstdint>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "cast.h"

namespace ob {
namespace media {

struct Server {
  std::string id;        // "upnp:<udn>"
  std::string name, vendor, model;
  std::string host;      // IPv4, from the description's address
  int port = 0;
  std::string cdUrl, cdType;   // ContentDirectory control path and service type
};

nlohmann::json toJson(const Server& s);

// The servers found. full (or the first time) searches again (about 2.5 s).
std::vector<Server> servers(bool full);

constexpr uint32_t kMaxChunk = 4 * 1024 * 1024;

// One page of a folder ("0" is the top): {total, folders: [{id, name,
// count}], songs: [{key, title, artist, album, track, duration (s), mime,
// size, art (a key) }]}.
bool browse(const std::string& server, const std::string& object, int start, int count, nlohmann::json& out,
            cast::Error& err);

// Bytes of a song or a cover that browse listed, by its key.
bool read(const std::string& key, uint64_t offset, uint32_t length, std::vector<uint8_t>& data, uint64_t& size,
          cast::Error& err);

// --test-media-server HOST:PORT: also send the search to this address (tests).
void addTestTarget(const std::string& hostPort);

// Pure helpers, exposed for tests. didl → {folders, songs} with each song's
// address in "url" and its cover's in "artUrl" (not sent to pages).
nlohmann::json parseDidl(const std::string& didl);
std::string attr(const std::string& tagText, const std::string& name);
int durationSeconds(const std::string& hms);

}  // namespace media
}  // namespace ob
