#pragma once
// Local tools (SC-4, 0.18.0): programs orOS's apps call on this computer
// for heavy work (Ghostscript, qpdf, ImageMagick, ExifTool, Tesseract,
// FFmpeg, Pandoc, Blender, Real-ESRGAN). The list of tools and the list
// of jobs are compiled in: a page names a job and picks among fixed
// options, never a program, a path or an argument of its own (Chris
// 2026-12-21, «Ναι, με κλειστή λίστα»). See DESIGN.md "Local tools".
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>

namespace ob {
namespace tools {

// Every compiled-in tool: [{id, found, version?, flatpak?, actions,
// install}] ("install": "bridge" when toolInstall can bring it here,
// else why not: system, later).
nlohmann::json list();

// Installs or removes a tool where the bridge can (winget on Windows,
// Flathub in the home folder on Linux); progress goes to step(). false
// with code "system" when this computer gets it another way.
bool install(const std::string& id, bool remove, const std::function<void(const std::string&)>& step,
             std::string& code, std::string& err);
bool canInstall(const std::string& id, std::string& code);

constexpr uint32_t kMaxChunk = 4u << 20;      // one ORU1 / ORF1 block
constexpr uint64_t kMaxInput = 4ull << 30;    // one input file
constexpr size_t kMaxInputs = 16;
constexpr size_t kMaxJobs = 4;                // per page

// One job: inputs come in ORU1 blocks, then the tool runs in its own
// thread in a folder of its own, and its outputs can be read.
class Jobs {
public:
  using Send = std::function<void(const nlohmann::json&)>;
  explicit Jobs(Send send) : send_(std::move(send)) {}
  ~Jobs();
  nlohmann::json start(const nlohmann::json& m);
  nlohmann::json cancel(int job);
  nlohmann::json close(int job);
  // "ORU1" | u32 job | u32 input | u32 offset | bytes
  void put(const std::vector<uint8_t>& d);
  // an ORF1 block of an output; false with err
  bool read(int job, const std::string& output, uint64_t offset, uint32_t length, std::vector<uint8_t>& data,
            uint64_t& size, std::string& err);

private:
  struct Job;
  void run(std::shared_ptr<Job> j);
  Send send_;
  std::mutex mu_;
  std::map<int, std::shared_ptr<Job>> jobs_;
  int next_ = 1;
};

// Tests: look for the tools only in this folder (--test-tools).
void setTestDir(const std::string& dir);

// The command a job runs, for the tests (--test-tools): exposed so the
// argument lists can be checked without the tools.
bool buildCommand(const std::string& action, const nlohmann::json& options, const std::vector<std::string>& inputs,
                  const std::string& outDir, std::vector<std::string>& argv, std::string& stdoutFile,
                  std::vector<std::string>& expect, std::string& err);

}  // namespace tools
}  // namespace ob
