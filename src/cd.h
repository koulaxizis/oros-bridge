#pragma once
// Audio CDs for orOS Music (0.12.0, DESIGN decision 21): the computer's CD
// drives, each disc's table of contents and its tracks' sound, read as
// 16-bit stereo 44.1 kHz PCM (2352 bytes a sector). The page plays a track
// from memory or saves it into orOS (rip), and finds the disc's names on
// MusicBrainz from the table of contents (its disc id). Read only: the
// bridge never writes or ejects a disc.
#include <cstdint>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace ob {
namespace cd {

struct Track {
  int number = 0;
  uint32_t start = 0;    // first sector (LBA, from 0)
  uint32_t sectors = 0;
  bool audio = true;
};

struct Disc {
  std::string drive;     // its id
  int first = 0, last = 0;
  uint32_t leadout = 0;  // LBA of the lead-out
  std::vector<Track> tracks;
};

struct Drive {
  std::string id;        // "cd:D:" on Windows, "cd:/dev/sr0" on Linux, "cd:test"
  std::string name;
  bool disc = false;     // a readable audio disc is in it
};

constexpr uint32_t kSector = 2352;
constexpr uint32_t kMaxChunk = 4 * 1024 * 1024;

std::vector<Drive> drives();
bool toc(const std::string& drive, Disc& out, std::string& err);
// PCM bytes of one track from offset (bytes into the track).
bool read(const std::string& drive, int track, uint64_t offset, uint32_t length, std::vector<uint8_t>& data,
          uint64_t& size, std::string& err);

// --test-cd FILE: a drive "cd:test" whose disc is FILE (raw PCM), cut
// into three tracks (tests).
void setTestDisc(const std::string& path);

nlohmann::json toJson(const Disc& d);
// Pure helper: MSF (minutes, seconds, frames) as on the disc → LBA from 0.
uint32_t msfToLba(int m, int s, int f);

}  // namespace cd
}  // namespace ob
