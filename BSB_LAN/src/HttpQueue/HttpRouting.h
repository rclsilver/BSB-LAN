#ifndef HTTP_ROUTING_H
#define HTTP_ROUTING_H

// Request classification for the non-blocking HTTP reception, and the Basic
// authentication check shared with the main request handler. Header-only,
// without Arduino dependencies, so that the host tests can use it.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum class HttpRoute : uint8_t { Queue, JsonConfig, JsonVersion, DumpStatus };

// Picks out the requests that may be served while the main loop is busy.
// Never rejects anything: whatever is not recognised is Queue, and the main
// loop then applies its own checks (IPWE, favicon, 401, passkey) as before.
// line holds the request line bytes read so far, not NUL-terminated and
// possibly ending with "\r\n"; no byte at or beyond len is read. passkey is
// PASSKEY ("" when unset).
inline HttpRoute classifyRequestLine(const char* line, size_t len, const char* passkey, bool dumpActive) {
  // Same rule as handleDumpStatusClient(): GET only, no passkey.
  if (dumpActive && len >= 15 && !memcmp(line, "GET /dumpstate ", 15)) {
    return HttpRoute::DumpStatus;
  }
  size_t start;
  if (len >= 4 && !memcmp(line, "GET ", 4)) {
    start = 4;
  } else if (len >= 5 && !memcmp(line, "HEAD ", 5)) {
    start = 5;
  } else {
    return HttpRoute::Queue;
  }
  size_t end = start;
  while (end < len && line[end] != ' ' && line[end] != '\r' && line[end] != '\n') {
    end++;
  }
  const char* path = line + start;
  size_t pathLen = end - start;
  size_t keyLen = strlen(passkey);
  if (keyLen) {
    // The path must start with "/<passkey>/"; strip "/<passkey>", keep the '/'.
    if (pathLen < keyLen + 2 || path[0] != '/' || memcmp(path + 1, passkey, keyLen) || path[keyLen + 1] != '/') {
      return HttpRoute::Queue;
    }
    path += keyLen + 1;
    pathLen -= keyLen + 1;
  }
  if (pathLen == 3 && !memcmp(path, "/JL", 3)) {
    return HttpRoute::JsonConfig;
  }
  if (pathLen == 3 && !memcmp(path, "/JV", 3)) {
    return HttpRoute::JsonVersion;
  }
  return HttpRoute::Queue;
}

// Same rule as the main request handler: headerLine is one NUL-terminated
// header line, and "uthorization" also matches clients that send the header
// name in lowercase. expectedBase64 is the base64 encoding of USER_PASS; like
// the existing check, which only runs when USER_PASS is set, an empty
// expectedBase64 never matches.
inline bool headerLineGrantsBasicAuth(const char* headerLine, const char* expectedBase64) {
  return expectedBase64[0] && strstr(headerLine, "uthorization: Basic") != nullptr && strstr(headerLine, expectedBase64) != nullptr;
}

#endif
