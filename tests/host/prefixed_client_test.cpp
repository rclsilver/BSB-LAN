// PrefixedClient hands a request over to the existing, synchronous request
// handler after the non-blocking reception has already consumed its first
// line. The handler reads the connection with available(), read(), peek() and
// connected(), exactly as it reads a fresh socket: it must get the consumed
// bytes first, then the socket's, with nothing lost, duplicated or reordered.
#include <string.h>

#include <vector>

#include "HttpQueue/PrefixedClient.h"
#include "fake_client.h"
#include "test.h"

namespace {

typedef PrefixedClient<FakeClient> Wrapped;

std::vector<uint8_t> bytesOf(const char* s) { return std::vector<uint8_t>(s, s + strlen(s)); }

void setPrefix(Wrapped& c, const char* s) {
  c.setPrefix(reinterpret_cast<const uint8_t*>(s), static_cast<uint16_t>(strlen(s)));
}

// Reads the way the request handler does: one byte whenever available() says
// there is one.
template <typename C>
std::vector<uint8_t> drain(C& c) {
  std::vector<uint8_t> out;
  while (c.available()) out.push_back(static_cast<uint8_t>(c.read()));
  return out;
}

}  // namespace

TEST(prefix_bytes_come_first) {
  // The handler parses the request line byte by byte: the bytes the reception
  // already consumed must come back first, then the headers still in the socket.
  FakeClient socket;
  socket.feed("Host: bsb\r\n\r\n");
  Wrapped c;
  c = socket;
  // The reception's line buffer is reused right after the handover: the
  // wrapper must keep its own copy.
  char line[] = "GET /K HTTP/1.1\r\n";
  setPrefix(c, line);
  memset(line, 'x', strlen(line));
  CHECK_EQ(drain(c), bytesOf("GET /K HTTP/1.1\r\nHost: bsb\r\n\r\n"));
  CHECK_EQ(c.read(), -1);
}

TEST(available_counts_prefix_and_socket) {
  // The handler only calls read() once available() is non-zero: replay bytes
  // must count, even while the socket has nothing new.
  FakeClient socket;
  Wrapped c;
  c = socket;
  setPrefix(c, "GET /\r\n");
  CHECK_EQ(c.available(), 7);
  socket.feed("Host");
  CHECK_EQ(c.available(), 11);
  c.read();
  c.read();
  CHECK_EQ(c.available(), 9);
  for (int i = 0; i < 5; i++) c.read();
  CHECK_EQ(c.available(), 4);
}

TEST(bulk_read_spans_prefix_and_socket) {
  // Bulk readers (NetworkClient::readBytes() on ESP32) must get the replay
  // bytes and the socket's in one call, in order.
  FakeClient socket;
  socket.feed("Host: bsb\r\n");
  Wrapped c;
  c = socket;
  setPrefix(c, "GET / HTTP/1.1\r\n");
  uint8_t buf[64];
  int n = c.read(buf, sizeof(buf));
  CHECK_EQ(n, 16 + 11);
  CHECK_EQ(std::vector<uint8_t>(buf, buf + n), bytesOf("GET / HTTP/1.1\r\nHost: bsb\r\n"));

  // An idle socket answers -1 (EthernetClient): that must not be subtracted
  // from the replay bytes already copied.
  FakeClient idle;
  Wrapped d;
  d = idle;
  setPrefix(d, "GET");
  CHECK_EQ(d.read(buf, sizeof(buf)), 3);
  CHECK_EQ(std::vector<uint8_t>(buf, buf + 3), bytesOf("GET"));
}

TEST(peek_does_not_consume) {
  // The JSON body parser looks one byte ahead with peek() (to spot
  // "Parameter"): peeking must not eat the byte it reads next.
  FakeClient socket;
  Wrapped c;
  c = socket;
  setPrefix(c, "Pa");
  CHECK_EQ(c.peek(), 'P');
  CHECK_EQ(c.peek(), 'P');
  CHECK_EQ(c.available(), 2);
  CHECK_EQ(c.read(), 'P');
  CHECK_EQ(c.peek(), 'a');
  CHECK_EQ(c.read(), 'a');
}

TEST(assigning_base_clears_prefix) {
  // The global client is reused for every request: a connection assigned
  // straight from accept() must not replay the previous request's leftovers.
  FakeClient first;
  Wrapped c;
  c = first;
  setPrefix(c, "GET /old HTTP/1.1\r\n");
  c.read();
  FakeClient next;
  next.feed("GET /new HTTP/1.1\r\n");
  c = next;
  CHECK_EQ(c.available(), 19);
  CHECK_EQ(drain(c), bytesOf("GET /new HTTP/1.1\r\n"));
  // And c now drives the new connection, not the old one.
  c.stop();
  CHECK_EQ(next.stopCount(), 1);
  CHECK_EQ(first.stopCount(), 0);
}

TEST(connected_while_prefix_remains) {
  // A peer may send its request and close its side at once. The handler loops
  // on connected(): it must still read the replayed bytes, although the socket
  // alone already reports the connection as gone.
  FakeClient socket;
  socket.closeRemote();
  CHECK(!socket.connected());
  Wrapped c;
  c = socket;
  setPrefix(c, "GET /\r\n");
  for (int i = 0; i < 6; i++) {
    CHECK(c.connected());
    c.read();
  }
  CHECK(c.connected());
  CHECK_EQ(c.read(), '\n');
  CHECK(!c.connected());
}

TEST(prefix_longer_than_capacity_is_clamped) {
  // setPrefix() must never write past its fixed buffer: it keeps the first
  // CAP bytes and drops the rest.
  FakeClient socket;
  socket.feed("Z");
  PrefixedClient<FakeClient, 4> c;
  c = socket;
  c.setPrefix(reinterpret_cast<const uint8_t*>("ABCDEFGH"), 8);
  CHECK_EQ(c.available(), 4 + 1);
  CHECK_EQ(drain(c), bytesOf("ABCDZ"));
}

TEST(bulk_read_smaller_than_prefix) {
  // A short bulk read takes from the prefix only and leaves the socket alone,
  // so that the next read still gets the bytes in order.
  FakeClient socket;
  socket.feed("XYZ");
  Wrapped c;
  c = socket;
  setPrefix(c, "ABCDEF");
  uint8_t buf[4];
  CHECK_EQ(c.read(buf, sizeof(buf)), 4);
  CHECK_EQ(std::vector<uint8_t>(buf, buf + 4), bytesOf("ABCD"));
  CHECK_EQ(socket.available(), 3);
  CHECK_EQ(c.read(buf, sizeof(buf)), 4);
  CHECK_EQ(std::vector<uint8_t>(buf, buf + 4), bytesOf("EFXY"));
  CHECK_EQ(c.read(buf, sizeof(buf)), 1);
  CHECK_EQ(buf[0], 'Z');
}

TEST(peek_at_prefix_socket_boundary) {
  // On the last replay byte, peek() must show that byte, not the socket's;
  // right after it, the socket's next byte, still without consuming it.
  FakeClient socket;
  socket.feed("C");
  Wrapped c;
  c = socket;
  setPrefix(c, "AB");
  CHECK_EQ(c.read(), 'A');
  CHECK_EQ(c.peek(), 'B');
  CHECK_EQ(c.read(), 'B');
  CHECK_EQ(c.peek(), 'C');
  CHECK_EQ(c.peek(), 'C');
  CHECK_EQ(socket.available(), 1);
  CHECK_EQ(c.read(), 'C');
  CHECK_EQ(c.peek(), -1);
}

TEST(copy_keeps_prefix) {
  // A copy of the wrapper is the same request: it must replay the same unread
  // bytes (and not those already read), then continue on the shared socket.
  FakeClient socket;
  socket.feed("\r\n");
  Wrapped c;
  c = socket;
  setPrefix(c, "GET /");
  CHECK_EQ(c.read(), 'G');
  Wrapped copy(c);
  CHECK_EQ(copy.available(), 4 + 2);
  CHECK_EQ(drain(copy), bytesOf("ET /\r\n"));
}

TEST(stop_drops_prefix) {
  // Code that rejects a client calls stop() and may still loop on connected():
  // the replayed request must not be readable after stop().
  FakeClient socket;
  socket.feed("Host: x\r\n");
  Wrapped c;
  c = socket;
  setPrefix(c, "GET /JS HTTP/1.1\r\n");
  c.stop();
  CHECK(!c.connected());
  CHECK_EQ(c.available(), 0);
  CHECK_EQ(socket.stopCount(), 1);
}
