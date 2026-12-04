// The non-blocking HTTP reception keeps a few connections in slots while the
// main loop is busy with the heater. It reads each request line as it comes,
// never waiting; it lets the sketch serve /JL, /JV and /dumpstate itself once
// their headers are in; and it hands every other request over to the main
// loop in arrival order, with the bytes already consumed, so that the existing
// handler sees the request exactly as the client sent it.
//
// Overload rules: one slot always stays free to read new requests, so the
// whitelist stays reachable; a request that does not fit in the queue, or
// waits there longer than the maximum age, gets a 503 and is never executed.
#include <limits.h>
#include <string.h>

#include <string>

#include "HttpQueue/HttpQueue.h"
#include "fake_client.h"
#include "test.h"

namespace {

typedef HttpQueue<FakeClient, 3> Queue;

const unsigned long kReadTimeout = 5000;
const unsigned long kMaxAge = 30000;
const unsigned long T0 = 100000;
const char kUserPass64[] = "dXNlcjpwYXNz";  // base64("user:pass")
const char kResponse503[] =
    "HTTP/1.1 503 Service Unavailable\r\nRetry-After: 5\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
// LINE_CAP: the most a slot reads in one poll() while reading headers, and
// the most it drains before a 503.
const size_t kBound = 256;

HttpQueueConfig config(const char* passkey = "", const char* authBase64 = nullptr) {
  HttpQueueConfig cfg = {kReadTimeout, kMaxAge, passkey, authBase64};
  return cfg;
}

// A connection accepted at `now`, whose peer has already sent `bytes`.
FakeClient connect(Queue& q, unsigned long now, const char* bytes = "") {
  FakeClient c;
  c.feed(bytes);
  q.admit(c, now);
  return c;
}

// Copies of a FakeClient share one connection, and written() is a reference
// into it.
bool sameConnection(const FakeClient& a, const FakeClient& b) { return &a.written() == &b.written(); }

struct Taken {
  bool ok;
  FakeClient client;
  std::string prefix;
};

Taken take(Queue& q, unsigned long now) {
  Taken t;
  uint8_t prefix[256];
  uint16_t len = 0;
  t.ok = q.takeQueued(now, t.client, prefix, len);
  if (t.ok) t.prefix.assign(reinterpret_cast<const char*>(prefix), len);
  return t;
}

std::string drain(FakeClient& c) {
  std::string out;
  while (c.available()) out += static_cast<char>(c.read());
  return out;
}

// Admits idle connections until every slot is taken; returns how many fit.
int fillFreeSlots(Queue& q, unsigned long now) {
  int n = 0;
  while (q.canAdmit() && n < 10) {
    connect(q, now);
    n++;
  }
  return n;
}

}  // namespace

TEST(admits_until_slots_are_full) {
  // One slot per connection. The sketch only accepts while canAdmit(), so that
  // further connections wait in the network stack until a slot frees up.
  Queue q;
  q.configure(config());
  FakeClient c[3];
  for (int i = 0; i < 3; i++) {
    CHECK(q.canAdmit());
    c[i] = connect(q, T0);
  }
  CHECK(!q.canAdmit());
  // A connection admitted anyway must not stay open with nobody reading it:
  // it is closed, and the others are left alone.
  FakeClient extra = connect(q, T0);
  CHECK_EQ(extra.stopCount(), 1);
  CHECK(extra.written().empty());
  for (int i = 0; i < 3; i++) CHECK_EQ(c[i].stopCount(), 0);
  // A ready request still holds its slot until it is served.
  c[1].feed("GET /JV HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  CHECK(!q.canAdmit());
  int8_t s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  q.releaseServed(s);
  CHECK(q.canAdmit());
  connect(q, T0);
  CHECK(!q.canAdmit());
}

TEST(request_line_read_incrementally) {
  // A client may send its request line in pieces, down to one byte per
  // segment, over several polls. It must be classified exactly as if it had
  // arrived at once: classifying "GET /J" would queue a /JL request, and
  // taking the CR for the end of the line would end its headers early.
  Queue q;
  q.configure(config("1234"));
  FakeClient c = connect(q, T0);
  const char* line = "GET /1234/JL HTTP/1.1\r\n";
  for (const char* p = line; *p; p++) {
    q.poll(T0, false);
    CHECK_EQ(q.nextToServe(), -1);
    CHECK_EQ(q.queuedCount(), 0);
    const char one[2] = {*p, 0};
    c.feed(one);
  }
  q.poll(T0, false);
  CHECK_EQ(q.nextToServe(), -1);  // headers still to come
  CHECK_EQ(q.queuedCount(), 0);
  c.feed("\r\n");
  q.poll(T0, false);
  int8_t s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  CHECK_EQ(q.routeOf(s), HttpRoute::JsonConfig);
  q.releaseServed(s);

  // A queued request in three pieces is replayed whole.
  FakeClient d = connect(q, T0, "GET /JQ=87");
  q.poll(T0, false);
  d.feed("00 HTTP/1");
  q.poll(T0, false);
  CHECK_EQ(q.queuedCount(), 0);
  d.feed(".1\r\nHost: x\r\n\r\n");
  q.poll(T0, false);
  CHECK_EQ(q.queuedCount(), 1);
  Taken t = take(q, T0);
  CHECK(t.ok);
  CHECK(t.prefix == "GET /JQ=8700 HTTP/1.1\r\n");
}

TEST(overlong_line_is_queued_and_replayed) {
  // A /JQ= with a long parameter list can exceed the line buffer. The
  // reception must not wait for a '\n' it cannot store: on a full buffer it
  // queues the request, and the main loop must still read every byte, the
  // first LINE_CAP from the replay and the rest from the socket.
  Queue q;
  q.configure(config());
  std::string line = "GET /JQ=8700";
  while (line.size() < 291) line += ",8700";
  line.resize(291);
  line += " HTTP/1.1";
  CHECK_EQ(line.size(), 300u);
  const std::string request = line + "\r\nHost: x\r\n\r\n";
  FakeClient c = connect(q, T0, request.c_str());
  q.poll(T0, false);
  CHECK_EQ(q.queuedCount(), 1);
  Taken t = take(q, T0);
  CHECK(t.ok);
  CHECK_EQ(t.prefix.size(), 256u);
  CHECK(t.prefix == request.substr(0, 256));
  CHECK(drain(t.client) == request.substr(256));
}

TEST(line_timeout_closes_without_response) {
  // Same bound as the existing handler (httpRequestTimeout, ">="): a client
  // that never finishes its request must not hold a slot. It gets no answer,
  // as the existing handler closes such a connection silently too.
  Queue q;
  q.configure(config());
  FakeClient c = connect(q, T0, "GET /");
  q.poll(T0 + kReadTimeout - 1, false);
  CHECK_EQ(c.stopCount(), 0);
  q.poll(T0 + kReadTimeout, false);
  CHECK_EQ(c.stopCount(), 1);
  CHECK(c.written().empty());
  CHECK_EQ(q.queuedCount(), 0);
  CHECK_EQ(q.nextToServe(), -1);

  // The bound covers the headers of a whitelist request too, counted from the
  // connection, not from the end of the request line.
  const unsigned long t1 = T0 + 10000;
  FakeClient w = connect(q, t1, "GET /JL HTT");
  q.poll(t1, false);
  w.feed("P/1.1\r\nHost: x\r\n");
  q.poll(t1 + 4000, false);
  q.poll(t1 + kReadTimeout - 1, false);
  CHECK_EQ(w.stopCount(), 0);
  q.poll(t1 + kReadTimeout, false);
  CHECK_EQ(w.stopCount(), 1);
  CHECK(w.written().empty());
  CHECK_EQ(q.nextToServe(), -1);
  CHECK_EQ(fillFreeSlots(q, t1), 3);
}

TEST(queued_requests_come_out_fifo_with_exact_prefix) {
  // The main loop runs queued requests in the order their request lines
  // completed, whatever slot they sit in, and sees each one exactly as sent:
  // the replay holds the request line, CR LF included, and none of the
  // headers, which are still in the socket.
  Queue q;
  q.configure(config());
  FakeClient a = connect(q, T0);
  FakeClient b = connect(q, T0);
  b.feed("GET /K HTTP/1.1\r\nHost: b\r\n\r\n");
  q.poll(T0 + 1, false);
  a.feed("POST /JS HTTP/1.1\r\nHost: a\r\n\r\n");
  q.poll(T0 + 2, false);
  CHECK_EQ(q.queuedCount(), 2);

  Taken first = take(q, T0 + 3);
  CHECK(first.ok);
  CHECK(sameConnection(first.client, b));
  CHECK(first.prefix == "GET /K HTTP/1.1\r\n");
  CHECK(drain(first.client) == "Host: b\r\n\r\n");
  CHECK_EQ(q.queuedCount(), 1);

  // A newer request, possibly in a lower or higher slot, waits behind a.
  FakeClient c = connect(q, T0 + 4, "GET /C HTTP/1.1\r\n\r\n");
  q.poll(T0 + 4, false);
  Taken second = take(q, T0 + 5);
  CHECK(second.ok);
  CHECK(sameConnection(second.client, a));
  CHECK(second.prefix == "POST /JS HTTP/1.1\r\n");
  CHECK(drain(second.client) == "Host: a\r\n\r\n");

  Taken third = take(q, T0 + 6);
  CHECK(third.ok);
  CHECK(sameConnection(third.client, c));
  CHECK(third.prefix == "GET /C HTTP/1.1\r\n");

  CHECK(!take(q, T0 + 7).ok);
  CHECK_EQ(q.queuedCount(), 0);
}

TEST(overflow_gets_503_and_is_never_handed_over) {
  // At most SLOTS - 1 requests wait for the main loop. One more is refused at
  // once, before anything runs, so that the client can retry later. What the
  // client already sent is read first, up to a bound and without waiting:
  // closing a socket with unread bytes may reset the connection and lose the
  // 503.
  CHECK(std::string(Queue::RESPONSE_503) == kResponse503);
  Queue q;
  q.configure(config());
  FakeClient a = connect(q, T0, "GET /A HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  FakeClient b = connect(q, T0, "GET /B HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  CHECK_EQ(q.queuedCount(), 2);
  FakeClient c = connect(q, T0 + 1, "GET /C HTTP/1.1\r\nHost: x\r\n\r\n");
  q.poll(T0 + 1, false);
  CHECK(c.written() == kResponse503);
  CHECK_EQ(c.stopCount(), 1);
  CHECK_EQ(c.unreadAtStop(), 0u);
  CHECK_EQ(q.queuedCount(), 2);
  CHECK(a.written().empty());
  CHECK(b.written().empty());
  // A large body is drained up to the bound only.
  FakeClient d = connect(q, T0 + 1, ("POST /JS HTTP/1.1\r\n" + std::string(1000, 'x')).c_str());
  q.poll(T0 + 1, false);
  CHECK(d.written() == kResponse503);
  CHECK_EQ(d.unreadAtStop(), 1000 - kBound);

  Taken t1 = take(q, T0 + 2);
  Taken t2 = take(q, T0 + 2);
  CHECK(t1.ok && sameConnection(t1.client, a));
  CHECK(t2.ok && sameConnection(t2.client, b));
  CHECK(!take(q, T0 + 2).ok);
  CHECK(c.written() == kResponse503);
}

TEST(reserved_slot_still_serves_whitelist_when_queue_is_full) {
  // /JL and /JV are what home-automation clients poll: they must keep working
  // while the main loop is busy and the queue is full. This is why the queue
  // never takes the last slot, even when more requests to queue arrive.
  Queue q;
  q.configure(config());
  connect(q, T0, "GET /A HTTP/1.1\r\n\r\n");
  connect(q, T0, "GET /B HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  CHECK(q.canAdmit());
  FakeClient c = connect(q, T0 + 1, "GET /C HTTP/1.1\r\n\r\n");
  q.poll(T0 + 1, false);
  CHECK(c.written() == kResponse503);
  CHECK(q.canAdmit());

  FakeClient w = connect(q, T0 + 2, "GET /JL HTTP/1.1\r\nHost: x\r\n\r\n");
  q.poll(T0 + 2, false);
  int8_t s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  CHECK_EQ(q.routeOf(s), HttpRoute::JsonConfig);
  CHECK(sameConnection(q.clientOf(s), w));
  CHECK_EQ(q.queuedCount(), 2);
}

TEST(expired_request_gets_503) {
  // A request that waited too long gets a 503 and never runs: its client has
  // likely given up or retried, and running a stale command against the
  // heater would be worse than refusing it. The check runs while polling, and
  // again right before a handover.
  Queue q;
  q.configure(config());
  FakeClient a = connect(q, T0, "GET /A HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  q.poll(T0 + kMaxAge + 1, false);
  CHECK(a.written() == kResponse503);
  CHECK_EQ(a.stopCount(), 1);
  CHECK_EQ(a.unreadAtStop(), 0u);  // the rest of the request, drained first
  CHECK_EQ(q.queuedCount(), 0);
  CHECK(!take(q, T0 + kMaxAge + 1).ok);

  // Without a poll in between: takeQueued() refuses the stale request and
  // hands over the next one, still fresh.
  const unsigned long t1 = T0 + 100000;
  FakeClient b = connect(q, t1, ("POST /B HTTP/1.1\r\n" + std::string(1000, 'x')).c_str());
  q.poll(t1, false);
  FakeClient c = connect(q, t1 + 10, "GET /C HTTP/1.1\r\n\r\n");
  q.poll(t1 + 10, false);
  Taken t = take(q, t1 + kMaxAge + 1);
  CHECK(b.written() == kResponse503);
  CHECK_EQ(b.stopCount(), 1);
  CHECK_EQ(b.unreadAtStop(), 1000 - kBound);
  CHECK(t.ok);
  CHECK(sameConnection(t.client, c));
  CHECK(c.written().empty());
  CHECK(!take(q, t1 + kMaxAge + 1).ok);
}

TEST(request_at_exact_max_age_is_handed_over) {
  // Expiry is for "more than" the maximum age, and the age counts from the
  // complete request line, not from the connection: a slow client must not
  // lose queue time for the time it took to send its line.
  Queue q;
  q.configure(config());
  FakeClient a = connect(q, T0, "GET /A");
  q.poll(T0, false);
  a.feed(" HTTP/1.1\r\n\r\n");
  const unsigned long queuedAt = T0 + 4000;
  q.poll(queuedAt, false);
  CHECK_EQ(q.queuedCount(), 1);
  q.poll(queuedAt + kMaxAge, false);
  CHECK(a.written().empty());
  CHECK_EQ(q.queuedCount(), 1);
  Taken t = take(q, queuedAt + kMaxAge);
  CHECK(t.ok);
  CHECK(sameConnection(t.client, a));
  CHECK(a.written().empty());
  CHECK_EQ(a.stopCount(), 0);
}

TEST(whitelist_waits_for_headers_then_is_ready) {
  // The whitelist is served while the main loop is busy, so the reception
  // reads the headers first: the Authorization header is among them, and
  // closing a socket with unread bytes may reset the connection and lose the
  // answer.
  Queue q;
  q.configure(config());
  FakeClient w = connect(q, T0, "GET /JL HTTP/1.1\r\n");
  q.poll(T0, false);
  CHECK_EQ(q.nextToServe(), -1);
  CHECK_EQ(q.queuedCount(), 0);
  w.feed("Host: bsb\r\nAccept: */*\r\n");
  q.poll(T0, false);
  CHECK_EQ(q.nextToServe(), -1);
  w.feed("\r");
  q.poll(T0, false);
  CHECK_EQ(q.nextToServe(), -1);
  w.feed("\n");
  q.poll(T0, false);
  int8_t s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  CHECK_EQ(q.routeOf(s), HttpRoute::JsonConfig);
  CHECK(q.authorized(s));  // no USER_PASS
  CHECK(sameConnection(q.clientOf(s), w));
  CHECK_EQ(w.available(), 0);
  q.releaseServed(s);

  // /JV with bare LF line endings, as some clients send them.
  FakeClient v = connect(q, T0, "HEAD /JV HTTP/1.0\nHost: bsb\n\n");
  q.poll(T0, false);
  s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  CHECK_EQ(q.routeOf(s), HttpRoute::JsonVersion);
  CHECK(sameConnection(q.clientOf(s), v));
}

TEST(whitelist_auth_required_when_configured) {
  // With USER_PASS set, the whitelist applies the same Basic check as the
  // main loop, or it would hand the configuration to anyone. The request is
  // ready either way: the sketch answers 401 when it is not authorized.
  Queue q;
  q.configure(config("", kUserPass64));
  FakeClient good = connect(q, T0, "GET /JL HTTP/1.1\r\nHost: x\r\nAuthorization: Ba");
  q.poll(T0, false);
  good.feed("sic dXNlcjpwYXNz\r\nAccept: */*\r\n\r\n");  // header split over two polls
  q.poll(T0, false);
  int8_t s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  CHECK(sameConnection(q.clientOf(s), good));
  CHECK(q.authorized(s));
  q.releaseServed(s);

  const char* refused[] = {
      "GET /JL HTTP/1.1\r\nHost: x\r\n\r\n",
      "GET /JV HTTP/1.1\r\nAuthorization: Basic d3Jvbmc6cGFzcw==\r\n\r\n",
      // Both halves of the check, but on separate lines.
      "GET /JL HTTP/1.1\r\nX-A: uthorization: Basic\r\nX-B: dXNlcjpwYXNz\r\n\r\n",
  };
  for (const char* request : refused) {
    FakeClient c = connect(q, T0, request);
    q.poll(T0, false);
    s = q.nextToServe();
    CHECK(s >= 0);
    if (s < 0) return;
    CHECK(sameConnection(q.clientOf(s), c));
    CHECK(!q.authorized(s));
    q.releaseServed(s);
  }
}

TEST(dumpstate_ready_without_headers) {
  // During /QD, the status page polls /dumpstate without passkey nor
  // credentials, as today; handleDumpStatusClient() never read the headers
  // either, so the request is ready as soon as its line is in.
  Queue q;
  q.configure(config("1234", kUserPass64));
  FakeClient d = connect(q, T0, "GET /dumpstate HTTP/1.1\r\n");
  q.poll(T0, true);
  int8_t s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  CHECK_EQ(q.routeOf(s), HttpRoute::DumpStatus);
  CHECK(q.authorized(s));
  CHECK(sameConnection(q.clientOf(s), d));
  q.releaseServed(s);

  // Outside a dump, it is an ordinary request for the main loop.
  connect(q, T0, "GET /dumpstate HTTP/1.1\r\n");
  q.poll(T0, false);
  CHECK_EQ(q.nextToServe(), -1);
  CHECK_EQ(q.queuedCount(), 1);
}

TEST(gone_client_is_freed_while_reading) {
  // A client that closes before its request is complete leaves nothing to
  // answer: its slot must come back at once, not after the read timeout.
  Queue q;
  q.configure(config());
  FakeClient a = connect(q, T0, "GET /J");
  a.closeRemote();
  FakeClient b = connect(q, T0, "GET /JL HTTP/1.1\r\nHost: x\r\n");
  b.closeRemote();
  q.poll(T0 + 1, false);
  CHECK_EQ(a.stopCount(), 1);
  CHECK_EQ(b.stopCount(), 1);
  CHECK(a.written().empty());
  CHECK(b.written().empty());
  CHECK_EQ(q.nextToServe(), -1);
  CHECK_EQ(q.queuedCount(), 0);

  // A client that sent its whole request, then closed its side, still gets
  // its answer.
  FakeClient c = connect(q, T0, "GET /JL HTTP/1.1\r\n\r\n");
  c.closeRemote();
  FakeClient d = connect(q, T0, "GET /K HTTP/1.1\r\n\r\n");
  d.closeRemote();
  q.poll(T0 + 2, false);
  CHECK_EQ(c.stopCount(), 0);
  CHECK_EQ(d.stopCount(), 0);
  int8_t s = q.nextToServe();
  CHECK(s >= 0 && sameConnection(q.clientOf(s), c));
  CHECK_EQ(q.queuedCount(), 1);
  CHECK_EQ(fillFreeSlots(q, T0 + 2), 1);
}

TEST(take_does_not_stop_client) {
  // The handover passes the connection on to the main loop, which still has
  // to read the headers and answer. Copies share the socket, as on both
  // targets: stopping the slot's copy would close it for the main loop too.
  // The slot must not keep a copy either.
  Queue q;
  q.configure(config());
  FakeClient a = connect(q, T0, "GET /K HTTP/1.1\r\nHost: x\r\n\r\n");
  q.poll(T0, false);
  Taken t = take(q, T0);
  CHECK(t.ok);
  CHECK_EQ(a.stopCount(), 0);
  CHECK(t.client.connected());
  CHECK(drain(t.client) == "Host: x\r\n\r\n");
  CHECK_EQ(a.handleCount(), 2);  // a and t.client
}

TEST(release_served_stops_client) {
  // After a whitelist answer the connection is closed (the answer ends with
  // the connection, as in the existing handler), and the slot is free.
  Queue q;
  q.configure(config());
  FakeClient w = connect(q, T0, "GET /JV HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  int8_t s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  q.releaseServed(s);
  CHECK_EQ(w.stopCount(), 1);
  CHECK_EQ(w.handleCount(), 1);
  CHECK_EQ(q.nextToServe(), -1);
  CHECK_EQ(fillFreeSlots(q, T0), 3);
}

TEST(whitelist_slots_served_in_ready_order) {
  // When several whitelist requests are ready, the one ready first is served
  // first, whatever slot it sits in.
  Queue q;
  q.configure(config());
  FakeClient a = connect(q, T0, "GET /JL HTTP/1.1\r\n");
  FakeClient b = connect(q, T0, "GET /JV HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  a.feed("\r\n");
  q.poll(T0, false);
  int8_t s = q.nextToServe();
  CHECK(s >= 0 && sameConnection(q.clientOf(s), b));
  if (s < 0) return;
  q.releaseServed(s);
  FakeClient c = connect(q, T0, "GET /JV HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  s = q.nextToServe();
  CHECK(s >= 0 && sameConnection(q.clientOf(s), a));
  if (s < 0) return;
  q.releaseServed(s);
  s = q.nextToServe();
  CHECK(s >= 0 && sameConnection(q.clientOf(s), c));
}

TEST(whitelist_header_line_longer_than_buffer_still_ends_headers) {
  // Browsers send long header lines (cookies, user agents). The reception only
  // keeps the start of each header line but must consume it to its '\n': the
  // end of a long line must not pass for a new, possibly blank, line, and an
  // Authorization header after it must still count.
  Queue q;
  q.configure(config("", kUserPass64));
  for (size_t n = 1; n <= 400; n++) {
    const std::string request = "GET /JL HTTP/1.1\r\nCookie: " + std::string(n, 'x') +
                                "\r\nAuthorization: Basic dXNlcjpwYXNz\r\n\r\n";
    FakeClient c = connect(q, T0, request.c_str());
    for (int i = 0; i < 5 && q.nextToServe() < 0; i++) q.poll(T0, false);
    int8_t s = q.nextToServe();
    CHECK(s >= 0);
    if (s < 0) return;
    CHECK(q.authorized(s));
    CHECK_EQ(c.available(), 0);
    q.releaseServed(s);
    if (testing::currentFailed) {
      printf("  with a %zu-byte cookie\n", n);
      return;
    }
  }
}

TEST(fifo_order_survives_sequence_wraparound) {
  // The arrival order is kept with counters that wrap around on a device that
  // runs for months. Across the wrap, the oldest request must still come
  // first: with "smallest number first", number 0 would overtake 65535. One
  // request stays queued and one stays ready while the next ones arrive, for
  // more rounds than a 16-bit counter has values.
  Queue q;
  q.configure(config());
  FakeClient prevQueued = connect(q, T0, "GET /K HTTP/1.1\r\n");
  FakeClient prevReady = connect(q, T0, "GET /JL HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  for (long round = 1; round <= 70000; round++) {
    FakeClient queued = connect(q, T0, "GET /K HTTP/1.1\r\n");
    q.poll(T0, false);
    Taken t = take(q, T0);
    const bool fifo = t.ok && sameConnection(t.client, prevQueued);

    FakeClient ready = connect(q, T0, "GET /JL HTTP/1.1\r\n\r\n");
    q.poll(T0, false);
    int8_t s = q.nextToServe();
    const bool readyOrder = s >= 0 && sameConnection(q.clientOf(s), prevReady);
    if (s >= 0) q.releaseServed(s);

    if (!fifo || !readyOrder) {
      CHECK(fifo);
      CHECK(readyOrder);
      printf("  at round %ld\n", round);
      return;
    }
    prevQueued = queued;
    prevReady = ready;
  }
}

TEST(millis_wraparound_does_not_expire_early) {
  // millis() wraps around after 49.7 days (unsigned long is 32-bit on both
  // targets, 64-bit here: the test wraps it at its own width). Ages must be
  // computed as now - start in unsigned arithmetic: comparing now with
  // start + limit would time out or expire every request in flight at the wrap.
  Queue q;
  q.configure(config());
  const unsigned long nearWrap = ULONG_MAX - 999;  // 1 s before the wrap

  FakeClient a = connect(q, nearWrap, "GET /");
  q.poll(nearWrap + 500, false);
  CHECK_EQ(a.stopCount(), 0);
  q.poll(nearWrap + kReadTimeout - 1, false);
  CHECK_EQ(a.stopCount(), 0);
  q.poll(nearWrap + kReadTimeout, false);
  CHECK_EQ(a.stopCount(), 1);

  Queue q2;
  q2.configure(config());
  FakeClient b = connect(q2, nearWrap, "GET /B HTTP/1.1\r\n\r\n");
  q2.poll(nearWrap, false);
  FakeClient c = connect(q2, nearWrap + 1, "GET /C HTTP/1.1\r\n\r\n");
  q2.poll(nearWrap + 1, false);
  q2.poll(nearWrap + 500, false);
  q2.poll(nearWrap + kMaxAge, false);
  CHECK(b.written().empty());
  CHECK(c.written().empty());
  Taken t = take(q2, nearWrap + kMaxAge);
  CHECK(t.ok && sameConnection(t.client, b));
  q2.poll(nearWrap + 1 + kMaxAge + 1, false);
  CHECK(c.written() == kResponse503);
}

TEST(served_and_taken_slots_are_reusable) {
  // Slots serve connection after connection for as long as the device runs:
  // nothing of a previous request may leak into the next one in the same
  // slot (its bytes, its route, its authorization), and a freed slot keeps no
  // copy of its old connection.
  Queue q;
  q.configure(config("", kUserPass64));
  const char* authorizedJl = "GET /JL HTTP/1.1\r\nAuthorization: Basic dXNlcjpwYXNz\r\n\r\n";
  FakeClient old[3];
  for (int i = 0; i < 3; i++) old[i] = connect(q, T0, authorizedJl);
  q.poll(T0, false);
  for (int i = 0; i < 3; i++) {
    int8_t s = q.nextToServe();
    CHECK(s >= 0);
    if (s < 0) return;
    CHECK(q.authorized(s));
    q.releaseServed(s);
  }
  // Every slot now gets an unauthorized /JV.
  for (int i = 0; i < 3; i++) old[i] = connect(q, T0, "GET /JV HTTP/1.1\r\n\r\n");
  q.poll(T0, false);
  for (int i = 0; i < 3; i++) {
    int8_t s = q.nextToServe();
    CHECK(s >= 0);
    if (s < 0) return;
    CHECK_EQ(q.routeOf(s), HttpRoute::JsonVersion);
    CHECK(!q.authorized(s));
    q.releaseServed(s);
  }
  for (int i = 0; i < 3; i++) CHECK_EQ(old[i].handleCount(), 1);

  // Long queued lines in every slot (the third one refused: queue full),
  // then short ones: each replay holds its own line only.
  const std::string longLine = "GET /JQ=" + std::string(230, '1') + " HTTP/1.1\r\n";  // 249 bytes
  for (int i = 0; i < 3; i++) {
    old[i] = connect(q, T0, longLine.c_str());
    q.poll(T0, false);
  }
  CHECK(old[2].written() == kResponse503);
  for (int i = 0; i < 2; i++) {
    Taken t = take(q, T0);
    CHECK(t.ok && t.prefix == longLine);
  }
  for (int i = 0; i < 3; i++) CHECK_EQ(old[i].handleCount(), 1);
  for (int round = 0; round < 2; round++) {
    connect(q, T0, "GET /A HTTP/1.1\r\n");
    q.poll(T0, false);
    connect(q, T0, "GET /B HTTP/1.1\r\n");
    q.poll(T0, false);
    FakeClient c = connect(q, T0, "GET /JV HTTP/1.1\r\n\r\n");
    q.poll(T0, false);
    Taken ta = take(q, T0);
    Taken tb = take(q, T0);
    CHECK(ta.ok && ta.prefix == "GET /A HTTP/1.1\r\n");
    CHECK(tb.ok && tb.prefix == "GET /B HTTP/1.1\r\n");
    int8_t s = q.nextToServe();
    CHECK(s >= 0 && sameConnection(q.clientOf(s), c));
    if (s < 0) return;
    q.releaseServed(s);
  }
}

TEST(streaming_headers_are_bounded_and_time_out) {
  // poll() also runs inside the bus driver's wait hook, so one call must do a
  // bounded amount of work whatever a client sends. A client that keeps
  // header bytes coming without ever ending them is read a bounded chunk per
  // poll(), and closed silently at the read timeout like any slow client.
  Queue q;
  q.configure(config());
  FakeClient c = connect(q, T0, "GET /JL HTTP/1.1\r\n");
  q.poll(T0, false);
  const std::string chunk = "X-Pad: " + std::string(1000, 'x') + "\r\n";
  for (unsigned long t = T0; t < T0 + kReadTimeout; t += 10) {
    while (c.available() < 10000) c.feed(chunk.c_str());
    const int before = c.available();
    q.poll(t, false);
    const int consumed = before - c.available();
    CHECK(consumed > 0);
    CHECK(consumed <= static_cast<int>(kBound));
    CHECK_EQ(c.stopCount(), 0);
    if (testing::currentFailed) {
      printf("  at t0 + %lu ms, %d bytes read\n", t - T0, consumed);
      return;
    }
  }
  q.poll(T0 + kReadTimeout, false);
  CHECK_EQ(c.stopCount(), 1);
  CHECK(c.written().empty());
  CHECK_EQ(q.nextToServe(), -1);
}

TEST(stale_now_does_not_close_fresh_connection) {
  // The sketch polls from the main loop and from the bus wait hook, each with
  // its own millis() reading: a now taken just before a connection was
  // admitted must count as no time at all, not as an age of 49 days that
  // closes it at once.
  Queue q;
  q.configure(config());
  FakeClient c = connect(q, T0 + 100, "GET /");
  q.poll(T0, false);
  CHECK_EQ(c.stopCount(), 0);
  // Same while reading the headers of a whitelist request.
  c.feed("JL HTTP/1.1\r\n");
  q.poll(T0 + 100, false);
  q.poll(T0 + 50, false);
  CHECK_EQ(c.stopCount(), 0);
  // The read timeout still counts from admit().
  q.poll(T0 + 100 + kReadTimeout - 1, false);
  CHECK_EQ(c.stopCount(), 0);
  q.poll(T0 + 100 + kReadTimeout, false);
  CHECK_EQ(c.stopCount(), 1);
}

TEST(stale_now_does_not_expire_queued_request) {
  // A stale now, as above, must not make a freshly queued request look
  // expired, neither while polling nor at the handover.
  Queue q;
  q.configure(config());
  FakeClient a = connect(q, T0 + 100, "GET /A HTTP/1.1\r\n\r\n");
  q.poll(T0 + 100, false);
  q.poll(T0, false);
  CHECK(a.written().empty());
  CHECK_EQ(q.queuedCount(), 1);
  Taken t = take(q, T0);
  CHECK(t.ok && sameConnection(t.client, a));
  CHECK(a.written().empty());

  // Expiry still applies to a request that really waited too long.
  FakeClient b = connect(q, T0 + 100, "GET /B HTTP/1.1\r\n\r\n");
  q.poll(T0 + 100, false);
  q.poll(T0 + 100 + kMaxAge + 1, false);
  CHECK(b.written() == kResponse503);
}

TEST(partial_authorization_from_expired_connection_does_not_carry_over) {
  // A connection that times out in the middle of its Authorization header
  // leaves part of it in the slot's header buffer. The next connection in
  // that slot must start from an empty buffer: otherwise its first header
  // line, here "pwYXNz: x" (no credentials at all), would complete the old
  // "Authorization: Basic dXNlcj" into the valid "dXNlcjpwYXNz".
  Queue q;
  q.configure(config("", kUserPass64));
  FakeClient old = connect(q, T0, "GET /JL HTTP/1.1\r\nAuthorization: Basic dXNlcj");
  q.poll(T0, false);
  // Keep the other slots busy, so that the next connection lands in old's.
  connect(q, T0 + 4000);
  connect(q, T0 + 4000);
  q.poll(T0 + kReadTimeout, false);
  CHECK_EQ(old.stopCount(), 1);
  CHECK(q.canAdmit());
  FakeClient next = connect(q, T0 + kReadTimeout, "GET /JL HTTP/1.1\r\npwYXNz: x\r\n\r\n");
  CHECK(!q.canAdmit());
  q.poll(T0 + kReadTimeout, false);
  int8_t s = q.nextToServe();
  CHECK(s >= 0);
  if (s < 0) return;
  CHECK(sameConnection(q.clientOf(s), next));
  CHECK(!q.authorized(s));
}
