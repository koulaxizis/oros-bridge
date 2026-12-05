// Audio CDs (0.12.0): drives, table of contents and raw audio sectors.
// Windows: IOCTL_CDROM_READ_TOC + IOCTL_CDROM_RAW_READ on \\.\X:; Linux:
// CDROMREADTOCHDR/CDROMREADTOCENTRY + CDROMREADAUDIO on /dev/sr*. See cd.h.
#include "cd.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#include <ntddcdrm.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <linux/cdrom.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace ob {
namespace cd {

namespace {
std::mutex mu;                 // one read at a time per bridge: a drive is slow
std::string testDisc;
constexpr uint32_t kBatch = 20;   // sectors per system call (47 KB)

bool testToc(Disc& d, std::string& err) {
  std::error_code ec;
  auto sz = std::filesystem::file_size(std::filesystem::u8path(testDisc), ec);
  if (ec || sz < kSector * 3) { err = "nodisc"; return false; }
  uint32_t n = uint32_t(sz / kSector), third = n / 3;
  d.first = 1; d.last = 3; d.leadout = n;
  for (int i = 0; i < 3; i++) d.tracks.push_back({i + 1, uint32_t(i) * third, i == 2 ? n - 2 * third : third, true});
  return true;
}

bool testRead(uint32_t lba, uint32_t count, uint8_t* buf, std::string& err) {
  std::ifstream f(std::filesystem::u8path(testDisc), std::ios::binary);
  if (!f) { err = "unreadable"; return false; }
  f.seekg(std::streamoff(lba) * kSector);
  f.read(reinterpret_cast<char*>(buf), std::streamsize(count) * kSector);
  if (uint64_t(f.gcount()) != uint64_t(count) * kSector) { err = "unreadable"; return false; }
  return true;
}

#ifdef _WIN32
std::wstring devPath(const std::string& id) {   // "cd:D:" → \\.\D:
  return L"\\\\.\\" + std::wstring(1, wchar_t(id[3])) + L":";
}
HANDLE openDrive(const std::string& id) {
  if (id.size() != 5 || id.compare(0, 3, "cd:") != 0 || id[4] != ':' || !std::isalpha((unsigned char)id[3])) return INVALID_HANDLE_VALUE;
  std::wstring root = std::wstring(1, wchar_t(id[3])) + L":\\";
  if (GetDriveTypeW(root.c_str()) != DRIVE_CDROM) return INVALID_HANDLE_VALUE;
  return CreateFileW(devPath(id).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
}
bool sysToc(const std::string& id, Disc& d, std::string& err) {
  HANDLE h = openDrive(id);
  if (h == INVALID_HANDLE_VALUE) { err = "nodrive"; return false; }
  CDROM_TOC t{};
  DWORD got = 0;
  BOOL ok = DeviceIoControl(h, IOCTL_CDROM_READ_TOC, nullptr, 0, &t, sizeof t, &got, nullptr);
  CloseHandle(h);
  if (!ok || t.LastTrack < t.FirstTrack || t.LastTrack > 99) { err = "nodisc"; return false; }
  d.first = t.FirstTrack; d.last = t.LastTrack;
  int n = t.LastTrack - t.FirstTrack + 1;
  for (int i = 0; i <= n; i++) {
    const TRACK_DATA& td = t.TrackData[i];
    uint32_t lba = msfToLba(td.Address[1], td.Address[2], td.Address[3]);
    if (i == n) { d.leadout = lba; break; }
    d.tracks.push_back({int(td.TrackNumber), lba, 0, (td.Control & 4) == 0});
  }
  return true;
}
bool sysRead(const std::string& id, uint32_t lba, uint32_t count, uint8_t* buf, std::string& err) {
  HANDLE h = openDrive(id);
  if (h == INVALID_HANDLE_VALUE) { err = "nodrive"; return false; }
  bool ok = true;
  for (uint32_t done = 0; done < count && ok;) {
    uint32_t n = std::min(kBatch, count - done);
    RAW_READ_INFO ri{};
    ri.DiskOffset.QuadPart = LONGLONG(lba + done) * 2048;
    ri.SectorCount = n;
    ri.TrackMode = CDDA;
    DWORD got = 0;
    ok = DeviceIoControl(h, IOCTL_CDROM_RAW_READ, &ri, sizeof ri, buf + size_t(done) * kSector, n * kSector, &got, nullptr) && got == n * kSector;
    done += n;
  }
  CloseHandle(h);
  if (!ok) err = "unreadable";
  return ok;
}
std::vector<Drive> sysDrives() {
  std::vector<Drive> out;
  DWORD mask = GetLogicalDrives();
  for (int i = 0; i < 26; i++) {
    if (!(mask & (1u << i))) continue;
    std::wstring root = std::wstring(1, wchar_t(L'A' + i)) + L":\\";
    if (GetDriveTypeW(root.c_str()) != DRIVE_CDROM) continue;
    Drive dr;
    dr.id = std::string("cd:") + char('A' + i) + ":";
    dr.name = std::string(1, char('A' + i)) + ":";
    out.push_back(dr);
  }
  return out;
}
#elif defined(__linux__)
int openDrive(const std::string& id) {
  if (id.compare(0, 3, "cd:") != 0) return -1;
  std::string p = id.substr(3);
  bool ok = p == "/dev/cdrom";
  for (int i = 0; i < 16 && !ok; i++) ok = p == "/dev/sr" + std::to_string(i);
  if (!ok) return -1;
  return open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}
bool sysToc(const std::string& id, Disc& d, std::string& err) {
  int fd = openDrive(id);
  if (fd < 0) { err = "nodrive"; return false; }
  cdrom_tochdr hdr{};
  if (ioctl(fd, CDROMREADTOCHDR, &hdr) != 0 || hdr.cdth_trk1 < hdr.cdth_trk0 || hdr.cdth_trk1 > 99) { close(fd); err = "nodisc"; return false; }
  d.first = hdr.cdth_trk0; d.last = hdr.cdth_trk1;
  for (int n = hdr.cdth_trk0; n <= hdr.cdth_trk1 + 1; n++) {
    cdrom_tocentry e{};
    e.cdte_track = n > hdr.cdth_trk1 ? CDROM_LEADOUT : n;
    e.cdte_format = CDROM_LBA;
    if (ioctl(fd, CDROMREADTOCENTRY, &e) != 0) { close(fd); err = "nodisc"; return false; }
    if (n > hdr.cdth_trk1) d.leadout = uint32_t(e.cdte_addr.lba);
    else d.tracks.push_back({n, uint32_t(e.cdte_addr.lba), 0, !(e.cdte_ctrl & CDROM_DATA_TRACK)});
  }
  close(fd);
  return true;
}
bool sysRead(const std::string& id, uint32_t lba, uint32_t count, uint8_t* buf, std::string& err) {
  int fd = openDrive(id);
  if (fd < 0) { err = "nodrive"; return false; }
  bool ok = true;
  for (uint32_t done = 0; done < count && ok;) {
    uint32_t n = std::min(kBatch, count - done);
    cdrom_read_audio ra{};
    ra.addr.lba = int(lba + done);
    ra.addr_format = CDROM_LBA;
    ra.nframes = int(n);
    ra.buf = buf + size_t(done) * kSector;
    ok = ioctl(fd, CDROMREADAUDIO, &ra) == 0;
    done += n;
  }
  close(fd);
  if (!ok) err = "unreadable";
  return ok;
}
std::vector<Drive> sysDrives() {
  std::vector<Drive> out;
  for (int i = 0; i < 16; i++) {
    std::string p = "/dev/sr" + std::to_string(i);
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) continue;
    Drive dr;
    dr.id = "cd:" + p;
    dr.name = p;
    std::ifstream model("/sys/block/sr" + std::to_string(i) + "/device/model");
    std::string m;
    if (model && std::getline(model, m)) {
      while (!m.empty() && (m.back() == ' ' || m.back() == '\n')) m.pop_back();
      std::string c;
      for (unsigned char ch : m) if (ch >= 0x20 && ch < 0x7f) c += char(ch);
      if (!c.empty()) dr.name = c.substr(0, 60) + " (" + p + ")";
    }
    out.push_back(dr);
  }
  return out;
}
#else
bool sysToc(const std::string&, Disc&, std::string& err) { err = "nodrive"; return false; }
bool sysRead(const std::string&, uint32_t, uint32_t, uint8_t*, std::string& err) { err = "nodrive"; return false; }
std::vector<Drive> sysDrives() { return {}; }
#endif

bool anyToc(const std::string& id, Disc& d, std::string& err) {
  d = Disc{};
  d.drive = id;
  bool ok = id == "cd:test" ? (!testDisc.empty() && testToc(d, err)) : sysToc(id, d, err);
  if (!ok) { if (err.empty()) err = "nodrive"; return false; }
  for (size_t i = 0; i < d.tracks.size(); i++) {
    uint32_t end = i + 1 < d.tracks.size() ? d.tracks[i + 1].start : d.leadout;
    // a data session after audio (enhanced CD) starts 11400 sectors later
    if (i + 1 < d.tracks.size() && !d.tracks[i + 1].audio && end >= 11400 + d.tracks[i].start) end -= 11400;
    d.tracks[i].sectors = end > d.tracks[i].start ? end - d.tracks[i].start : 0;
  }
  return true;
}
}  // namespace

uint32_t msfToLba(int m, int s, int f) {
  int v = (m * 60 + s) * 75 + f - 150;
  return v < 0 ? 0 : uint32_t(v);
}

std::vector<Drive> drives() {
  std::lock_guard<std::mutex> g(mu);
  std::vector<Drive> out = sysDrives();
  if (!testDisc.empty()) out.push_back({"cd:test", "Test drive", false});
  for (auto& d : out) {
    Disc disc;
    std::string err;
    d.disc = anyToc(d.id, disc, err) && std::any_of(disc.tracks.begin(), disc.tracks.end(), [](const Track& t) { return t.audio; });
  }
  return out;
}

bool toc(const std::string& drive, Disc& out, std::string& err) {
  std::lock_guard<std::mutex> g(mu);
  return anyToc(drive, out, err);
}

bool read(const std::string& drive, int track, uint64_t offset, uint32_t length, std::vector<uint8_t>& data,
          uint64_t& size, std::string& err) {
  std::lock_guard<std::mutex> g(mu);
  Disc d;
  if (!anyToc(drive, d, err)) return false;
  const Track* t = nullptr;
  for (auto& x : d.tracks)
    if (x.number == track) t = &x;
  if (!t) { err = "notrack"; return false; }
  if (!t->audio) { err = "data"; return false; }
  size = uint64_t(t->sectors) * kSector;
  data.clear();
  if (offset >= size) return true;
  length = uint32_t(std::min<uint64_t>(std::min<uint32_t>(length, kMaxChunk), size - offset));
  uint64_t first = offset / kSector, last = (offset + length + kSector - 1) / kSector;
  std::vector<uint8_t> buf(size_t(last - first) * kSector);
  uint32_t lba = t->start + uint32_t(first), count = uint32_t(last - first);
  bool ok = drive == "cd:test" ? testRead(lba, count, buf.data(), err) : sysRead(drive, lba, count, buf.data(), err);
  if (!ok) return false;
  size_t skip = size_t(offset - first * kSector);
  data.assign(buf.begin() + std::ptrdiff_t(skip), buf.begin() + std::ptrdiff_t(skip + length));
  return true;
}

void setTestDisc(const std::string& path) {
  std::lock_guard<std::mutex> g(mu);
  testDisc = path;
}

nlohmann::json toJson(const Disc& d) {
  auto tracks = nlohmann::json::array();
  for (auto& t : d.tracks)
    tracks.push_back({{"n", t.number}, {"start", t.start}, {"sectors", t.sectors}, {"audio", t.audio},
                      {"seconds", double(t.sectors) / 75.0}});
  return {{"drive", d.drive}, {"first", d.first}, {"last", d.last}, {"leadout", d.leadout}, {"tracks", tracks}};
}

}  // namespace cd
}  // namespace ob
