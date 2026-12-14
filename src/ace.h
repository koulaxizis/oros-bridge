#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace ob {
namespace ace {

// ACE-Step on this computer (0.15.0, orOS Studio «Sound with AI», wave ACE-2,
// DESIGN decision 24). The bridge starts its ACE worker (res/ace_worker.py,
// built in) with the ACE install's own Python, one job at a time, offline
// and at a low priority; a page sends the job and its source audio, hears
// the progress and reads the sound back. Nothing goes to the network here.
constexpr uint32_t kRate = 48000;
constexpr uint32_t kMaxFrames = kRate * 300;   // 5 minutes of source or result
constexpr size_t kMaxJobs = 8;                 // waiting, running or done, per bridge
constexpr uint32_t kMaxRead = 1u << 18;

// Where ACE is installed: <config dir>/ace (the installer's folder).
void init(const std::string& configDir);
// --ace-dir, --ace-python, --ace-worker (tests: a fake worker)
void setDir(const std::string& dir);
void setPython(const std::string& python);
void setWorker(const std::string& script);

// The ACE folder (--ace-dir, else <config dir>/ace).
std::string dir();
// An event for every page that listens (the installer's progress).
void broadcast(const nlohmann::json& ev);

// {installed, dir, running, busy (job id or null), queue, models, lm, version}
nlohmann::json status();

// A page that listens (its id owns the jobs it makes). Called on the
// worker's reader thread: events aceProgress, aceDone, aceError.
int listen(std::function<void(const nlohmann::json&)> cb);
// Forgets the page: its jobs are cancelled and their sound freed.
void unlisten(int owner);

// A new job (one job.json entry). With frames > 0 it waits for its source
// in ORA1 blocks, in order; then it is queued. Returns the job id, 0 on
// failure (err: notinstalled, full, badjob).
uint32_t create(int owner, const nlohmann::json& job, uint32_t frames, uint32_t channels, std::string& err);
// One ORA1 block of a job's source (planar float32).
bool fill(int owner, uint32_t id, uint32_t offset, uint32_t frames, uint32_t channels, const uint8_t* planar, std::string& err);
// A part of a finished job's sound: planar float32 of `channels`.
bool read(int owner, uint32_t id, uint64_t offset, uint32_t frames, std::vector<float>& planar, uint32_t& got,
          uint32_t& channels, std::string& err);
bool cancel(int owner, uint32_t id, std::string& err);
bool forget(int owner, uint32_t id, std::string& err);
// Stops the worker now (the models leave memory); a running job ends with an error.
void stop();
void shutdown();   // the bridge quits

// "ORA1" | u32 job | u32 offset | u32 frames | u16 channels | u16 0 | planar float32
std::vector<uint8_t> block(uint32_t id, uint32_t offset, uint32_t frames, uint32_t channels, const float* planar);

}  // namespace ace
}  // namespace ob
