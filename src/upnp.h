#pragma once
// Plain HTTP and SSDP to devices on the home network, shared by the TVs and
// speakers (cast.cpp, 0.10.0) and the media servers (media.cpp, 0.12.0).
// Only private IPv4 addresses (cast::privateIPv4); see DESIGN decisions 18, 20.
#include <cstddef>
#include <string>
#include <vector>
#include "cast.h"

namespace ob {
namespace cast {
namespace net {

struct Url {
  std::string host;
  int port = 80;
  std::string path = "/";
};

struct Answer {
  int status = 0;
  std::string headers;   // lower case
  std::string body;
};

std::string lower(std::string s);
std::string trim(const std::string& s);
std::string unescapeXml(const std::string& s);
// One line of text a person may see: no control characters, at most n bytes.
std::string clean(const std::string& s, size_t n);
// http://a.b.c.d[:port][/path] only; the host must be an IPv4 address.
bool parseUrl(const std::string& u, Url& out);
// A URL from a description: absolute (same host only) or a path.
bool resolve(const std::string& base, const Url& loc, const std::string& ref, std::string& path);
// One HTTP/1.1 request, Connection: close, to a private IPv4 address
// (512 KB and 3 s, or the limits given; cut keeps the first maxBody bytes
// of a longer answer instead of failing).
bool http(const Url& u, const std::string& method, const std::string& extraHeaders, const std::string& body,
          Answer& out, Error& err);
bool http(const Url& u, const std::string& method, const std::string& extraHeaders, const std::string& body,
          Answer& out, Error& err, size_t maxBody, int ioMs, bool cut);
// The value of one header, any case.
std::string header(const std::string& msg, const std::string& name);
// SSDP M-SEARCH for one search target: the LOCATIONs that answered (2.5 s).
std::vector<std::string> ssdpSearch(const std::string& st);
std::string safeId(const std::string& s);

}  // namespace net
}  // namespace cast
}  // namespace ob
