#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "config.h"

namespace ob {

// File rules (0.19.0, DESIGN decision 26): orOS Automations moves or copies
// a file from one watched folder into a watched folder (or a folder below
// one), checks a .sha256 next to a file, and lists files for "older than"
// rules. Nothing is ever deleted or replaced: a taken name becomes
// "name (2).ext", the system's no-replace rename is used, and a move that
// has to copy (another disk) removes the original only once the copy is
// whole and the original is still what was checked. Every move and copy is
// logged (last kLog), and a move can be undone while the file is still
// where it was put. At most kPerMinute moves and copies a minute.
namespace files {
constexpr size_t kLog = 300;
constexpr int kPerMinute = 30;
constexpr uint64_t kMaxCopy = 16ull << 30;    // a copy (or a move to another disk) of at most 16 GB
constexpr uint64_t kMaxCheck = 16ull << 30;   // a checksum of at most 16 GB
constexpr size_t kMaxList = 500;

void start(Config& cfg);   // the log in <config dir>/moves.json

// A folder below a watched folder: "" or "a/b" (at most 4 names, none
// hidden, "." or "..", no characters Windows refuses). false when bad.
bool cleanSub(const std::string& sub, std::string& out);

// op: fileMove, fileMoves, fileUndo, fileList, fileCheck (session.cpp)
nlohmann::json command(const std::string& op, const nlohmann::json& m);
}
}
