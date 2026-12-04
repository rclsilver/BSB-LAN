// Non-blocking reception of HTTP requests, usable while the main loop is busy
// with the heating bus. Each accepted connection gets a slot; poll() reads
// what has arrived, never waiting, and classifies the request line:
// - /JL, /JV (whitelist): the headers are read too, and the slot becomes ready
//   to be served right away, by the caller, with or without authorization;
// - /dumpstate during /QD: ready at once, as handleDumpStatusClient() was;
// - anything else: queued for the main loop, which gets it back with
//   takeQueued(), in arrival order, together with the bytes already consumed
//   (to be replayed by PrefixedClient).
// At most SLOTS - 1 requests are queued, so that one slot always stays free
// to read new requests. A request beyond that, or queued for longer than
// maxQueueAgeMs, gets RESPONSE_503 and is never handed over.
// One poll() reads at most 2 * LINE_CAP bytes per slot, so that it can run
// inside the bus driver's wait hook.
//
// ClientT: default-constructible and copy-assignable, with available(),
// read(), connected(), stop() and write(const uint8_t*, size_t); copies share
// the connection (NetworkClient, EthernetClient). `now` should be a fresh
// millis(): ages are computed in unsigned arithmetic and survive its
// wraparound, and a `now` slightly older than a stored time counts as age 0.
#ifndef HTTP_QUEUE_H
#define HTTP_QUEUE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "HttpRouting.h"

struct HttpQueueConfig {
  unsigned long readTimeoutMs;  // request line and headers, from admit()
  unsigned long maxQueueAgeMs;  // BSB_HTTP_QUEUE_MAX_AGE
  const char* passkey;          // "" when unset
  const char* authBase64;       // nullptr when no USER_PASS
};

template <typename ClientT, uint8_t SLOTS, uint16_t LINE_CAP = 256>
class HttpQueue {
  static_assert(SLOTS >= 2, "one slot must stay free to read new requests");
  static_assert(SLOTS <= 127, "slot indexes are int8_t");

 public:
  static const char RESPONSE_503[];

  void configure(const HttpQueueConfig& cfg) { config = cfg; }

  bool canAdmit() const { return freeSlot() >= 0; }

  // Takes over a newly accepted connection. Call it only when canAdmit():
  // without a free slot, the connection is closed.
  void admit(const ClientT& client, unsigned long now) {
    int8_t i = freeSlot();
    if (i < 0) {
      ClientT extra;
      extra = client;
      extra.stop();
      return;
    }
    Slot& s = slots[i];
    s.client = client;
    s.state = State::ReadingLine;
    s.acceptedAt = now;
    s.lineLen = 0;
    s.headerLen = 0;
    s.authorized = false;
  }

  void poll(unsigned long now, bool dumpActive) {
    expireQueued(now);
    for (uint8_t i = 0; i < SLOTS; i++) {
      Slot& s = slots[i];
      if (s.state == State::ReadingLine) readLine(s, now, dumpActive);
      if (s.state == State::ReadingHeaders) readHeaders(s);
      if (s.state != State::ReadingLine && s.state != State::ReadingHeaders) continue;
      // Gone before its request was complete, or too slow: nothing to answer.
      if ((!s.client.connected() && s.client.available() == 0) || elapsed(now, s.acceptedAt) >= config.readTimeoutMs) {
        s.client.stop();
        vacate(s);
      }
    }
  }

  // The whitelist slot that became ready first, or -1.
  int8_t nextToServe() const { return oldest(State::Ready, readySeq); }

  HttpRoute routeOf(int8_t slot) const { return slots[slot].route; }
  bool authorized(int8_t slot) const { return slots[slot].authorized; }
  ClientT& clientOf(int8_t slot) { return slots[slot].client; }

  void releaseServed(int8_t slot) {
    slots[slot].client.stop();
    vacate(slots[slot]);
  }

  // Hands the oldest queued request over: its connection, still open, and
  // the bytes consumed from it (prefix holds LINE_CAP bytes).
  bool takeQueued(unsigned long now, ClientT& out, uint8_t* prefix, uint16_t& prefixLen) {
    expireQueued(now);
    int8_t i = oldest(State::Queued, queueSeq);
    if (i < 0) return false;
    Slot& s = slots[i];
    out = s.client;
    memcpy(prefix, s.line, s.lineLen);
    prefixLen = s.lineLen;
    vacate(s);  // no stop(): the connection now belongs to out
    return true;
  }

  uint8_t queuedCount() const {
    uint8_t n = 0;
    for (uint8_t i = 0; i < SLOTS; i++) {
      if (slots[i].state == State::Queued) n++;
    }
    return n;
  }

 private:
  enum class State : uint8_t { Free, ReadingLine, ReadingHeaders, Ready, Queued };

  // Long enough for "Authorization: Basic " and the base64 of a 63-character
  // USER_PASS; longer header lines are consumed but only their start is kept.
  static const uint8_t HEADER_CAP = 128;

  struct Slot {
    ClientT client;
    State state = State::Free;
    HttpRoute route = HttpRoute::Queue;
    bool authorized = false;
    uint8_t headerLen = 0;
    uint16_t lineLen = 0;
    uint16_t seq = 0;              // arrival order among Queued, or among Ready slots
    unsigned long acceptedAt = 0;  // read timeout
    unsigned long queuedAt = 0;    // queue age, from the complete request line
    uint8_t line[LINE_CAP];        // every byte consumed by readLine(), replayed as is
    char header[HEADER_CAP];       // current header line of a whitelist request
  };

  int8_t freeSlot() const {
    for (uint8_t i = 0; i < SLOTS; i++) {
      if (slots[i].state == State::Free) return i;
    }
    return -1;
  }

  // The slot in state st whose number lies furthest behind next. Ages
  // (next - seq) stay right across the counter's wraparound as long as fewer
  // than 65536 numbers are handed out while a slot waits: slots leave in
  // order, so at most SLOTS are.
  int8_t oldest(State st, uint16_t next) const {
    int8_t best = -1;
    uint16_t bestAge = 0;
    for (uint8_t i = 0; i < SLOTS; i++) {
      if (slots[i].state != st) continue;
      uint16_t age = static_cast<uint16_t>(next - slots[i].seq);
      if (best < 0 || age > bestAge) {
        best = i;
        bestAge = age;
      }
    }
    return best;
  }

  // Reads up to and including the first '\n', or until the buffer is full,
  // then classifies the line; a partial line waits for the next poll().
  void readLine(Slot& s, unsigned long now, bool dumpActive) {
    bool complete = false;
    while (!complete && s.lineLen < LINE_CAP && s.client.available() > 0) {
      int c = s.client.read();
      if (c < 0) break;
      s.line[s.lineLen++] = static_cast<uint8_t>(c);
      complete = c == '\n';
    }
    if (!complete && s.lineLen < LINE_CAP) return;
    s.route = classifyRequestLine(reinterpret_cast<const char*>(s.line), s.lineLen, config.passkey, dumpActive);
    if (s.route == HttpRoute::Queue) {
      if (queuedCount() >= SLOTS - 1) {
        refuse(s);
        return;
      }
      s.state = State::Queued;
      s.queuedAt = now;
      s.seq = queueSeq++;
    } else if (s.route == HttpRoute::DumpStatus) {
      s.authorized = true;
      markReady(s);
    } else {
      s.authorized = config.authBase64 == nullptr;
      s.state = State::ReadingHeaders;
    }
  }

  // Reads header lines until the blank line that ends them, at most LINE_CAP
  // bytes per call: a client that keeps sending must not hold poll() up.
  void readHeaders(Slot& s) {
    for (uint16_t n = 0; n < LINE_CAP && s.client.available() > 0; n++) {
      int c = s.client.read();
      if (c < 0) break;
      if (c != '\n') {
        if (s.headerLen < HEADER_CAP - 1) s.header[s.headerLen++] = static_cast<char>(c);
        continue;
      }
      if (s.headerLen == 0 || (s.headerLen == 1 && s.header[0] == '\r')) {
        markReady(s);
        return;
      }
      s.header[s.headerLen] = '\0';
      if (!s.authorized && config.authBase64 != nullptr && headerLineGrantsBasicAuth(s.header, config.authBase64)) {
        s.authorized = true;
      }
      s.headerLen = 0;
    }
  }

  // Time since stamp. A stamp ahead of now (a now read just before the stamp
  // was taken, in another context) counts as no time, not as ~49 days.
  static unsigned long elapsed(unsigned long now, unsigned long stamp) {
    unsigned long e = now - stamp;
    return e > static_cast<unsigned long>(-1) / 2 ? 0 : e;
  }

  void markReady(Slot& s) {
    s.state = State::Ready;
    s.seq = readySeq++;
  }

  void expireQueued(unsigned long now) {
    for (uint8_t i = 0; i < SLOTS; i++) {
      Slot& s = slots[i];
      if (s.state == State::Queued && elapsed(now, s.queuedAt) > config.maxQueueAgeMs) refuse(s);
    }
  }

  // Answers 503 and closes, without running anything. What the client already
  // sent is read and dropped first, up to LINE_CAP bytes and without waiting:
  // closing a socket with unread data may reset the connection (lwIP sends a
  // RST) and lose the 503.
  void refuse(Slot& s) {
    for (uint16_t n = 0; n < LINE_CAP && s.client.available() > 0; n++) {
      if (s.client.read() < 0) break;
    }
    s.client.write(reinterpret_cast<const uint8_t*>(RESPONSE_503), strlen(RESPONSE_503));
    s.client.stop();
    vacate(s);
  }

  // Frees the slot without touching the connection, and drops the slot's copy
  // of it.
  void vacate(Slot& s) {
    s.client = ClientT();
    s.state = State::Free;
  }

  HttpQueueConfig config = {5000, 30000, "", nullptr};  // until configure()
  Slot slots[SLOTS];
  uint16_t queueSeq = 0;
  uint16_t readySeq = 0;
};

template <typename ClientT, uint8_t SLOTS, uint16_t LINE_CAP>
const char HttpQueue<ClientT, SLOTS, LINE_CAP>::RESPONSE_503[] =
    "HTTP/1.1 503 Service Unavailable\r\nRetry-After: 5\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

#endif
