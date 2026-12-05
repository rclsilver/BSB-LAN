// Network client that first replays bytes already read from its connection,
// then reads the connection itself. The non-blocking HTTP reception consumes
// the request line before it knows who handles the request; when the existing,
// synchronous handler gets it, it reads `client` as if nothing had been read.
//
// Base is the platform client (NetworkClient, EthernetClient). No `override`:
// the signatures match Client, whether or not Base declares them virtual.
#ifndef PREFIXED_CLIENT_H
#define PREFIXED_CLIENT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

template <typename Base, uint16_t CAP = 256>
class PrefixedClient : public Base {
 public:
  // Takes over another connection (e.g. server->accept()) and drops whatever
  // was left to replay from the previous one.
  PrefixedClient& operator=(const Base& other) {
    Base::operator=(other);
    prefixLen = 0;
    prefixPos = 0;
    return *this;
  }

  // Copies the bytes to replay. Only the first CAP bytes are kept.
  void setPrefix(const uint8_t* data, uint16_t len) {
    if (len > CAP) len = CAP;
    memcpy(prefix, data, len);
    prefixLen = len;
    prefixPos = 0;
  }

  int available() {
    return (prefixLen - prefixPos) + Base::available();
  }

  int read() {
    if (prefixPos < prefixLen) return prefix[prefixPos++];
    return Base::read();
  }

  int read(uint8_t* buf, size_t size) {
    if (prefixPos == prefixLen) return Base::read(buf, size);
    size_t n = prefixLen - prefixPos;
    if (n > size) n = size;
    memcpy(buf, prefix + prefixPos, n);
    prefixPos += n;
    if (n < size) {
      // Tops up with what the socket has; nothing to read (-1 or 0) adds nothing.
      int more = Base::read(buf + n, size - n);
      if (more > 0) n += more;
    }
    return (int)n;
  }

  int peek() {
    if (prefixPos < prefixLen) return prefix[prefixPos];
    return Base::peek();
  }

  // A peer may send its request and close its side at once: the request stays
  // readable while bytes remain to replay.
  uint8_t connected() {
    return prefixPos < prefixLen || Base::connected();
  }

  // Closing the connection also drops what was left to replay, so that code
  // which stops a client (e.g. an untrusted address) never reads it afterwards.
  void stop() {
    prefixLen = 0;
    prefixPos = 0;
    Base::stop();
  }

 private:
  uint8_t prefix[CAP];
  uint16_t prefixLen = 0;
  uint16_t prefixPos = 0;
};

#endif
