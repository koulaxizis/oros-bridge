#pragma once
// Small socket helpers for nearby.cpp and nearby_net.cpp (IPv4, blocking
// sockets with time limits). Internal to the nearby files.
#include <cstddef>
#include <cstdint>
#include <string>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace ob {
namespace nearby {
namespace sock {
#ifdef _WIN32
using sock_t = SOCKET;
const sock_t kBad = INVALID_SOCKET;
inline void closeSock(sock_t s) { closesocket(s); }
using socklen = int;
#else
using sock_t = int;
const sock_t kBad = -1;
inline void closeSock(sock_t s) { ::close(s); }
using socklen = socklen_t;
#endif

inline void startup() {
#ifdef _WIN32
  static bool done = false;
  if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = true; }
#endif
}

inline void timeouts(sock_t s, int ms) {
#ifdef _WIN32
  DWORD t = DWORD(ms);
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof t);
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&t, sizeof t);
#else
  timeval tv{ms / 1000, (ms % 1000) * 1000};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
}

inline bool sendAll(sock_t s, const void* data, size_t n) {
  auto p = static_cast<const char*>(data);
#ifdef MSG_NOSIGNAL
  constexpr int kFlags = MSG_NOSIGNAL;
#else
  constexpr int kFlags = 0;
#endif
  while (n) {
    int k = ::send(s, p, int(n > (1u << 20) ? (1u << 20) : n), kFlags);
    if (k <= 0) return false;
    p += k;
    n -= size_t(k);
  }
  return true;
}

// Ends an answered request: sends FIN first, then reads what the other side
// still sends (an upload refused before its body was read) for a little
// while, so the answer is not lost to a reset. Windows discards an answer
// still unread by the other side when a socket closes with data unread.
inline void closeGently(sock_t s) {
#ifdef _WIN32
  shutdown(s, SD_SEND);
#else
  shutdown(s, SHUT_WR);
#endif
  timeouts(s, 2000);
  char buf[4096];
  size_t n = 0;
  while (n < (size_t(1) << 20)) {
    int k = ::recv(s, buf, int(sizeof buf), 0);
    if (k <= 0) break;
    n += size_t(k);
  }
  closeSock(s);
}

// Connects within ms; kBad when it could not.
sock_t connectTcp(const std::string& ip, int port, int ms);
}  // namespace sock
}  // namespace nearby
}  // namespace ob
