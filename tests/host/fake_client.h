// Scriptable stand-in for NetworkClient (ESP32) and EthernetClient (Due) in
// host tests. Like a real client, it is a handle on a connection: copies share
// the incoming bytes, the output and the state, because the code under test
// copies clients around (accept(), queue slots, handover to the main loop).
#ifndef FAKE_CLIENT_H
#define FAKE_CLIENT_H

#include <Arduino.h>

#include <algorithm>
#include <memory>
#include <string>

class FakeClient : public Stream {
 public:
  FakeClient() : conn(std::make_shared<Connection>()) {}

  // Scripting and inspection, seen by every copy.
  void feed(const char* bytes) { conn->incoming += bytes; }
  void closeRemote() { conn->remoteClosed = true; }  // the peer sent FIN
  const std::string& written() const { return conn->written; }
  int stopCount() const { return conn->stops; }
  // Number of copies on this connection. A copy left behind keeps the
  // connection's resources alive (on ESP32, NetworkClient's socket handle and
  // receive buffer).
  long handleCount() const { return conn.use_count(); }
  // Bytes still unread when stop() was last called: closing a socket with
  // unread data makes lwIP send a RST, which may discard the reply in flight.
  size_t unreadAtStop() const { return conn->unreadAtStop; }

  // The Client interface. Every method is virtual, as in Client on the targets.
  int available() override { return static_cast<int>(conn->incoming.size()); }

  // Goes through the virtual read(buf, 1), as NetworkClient::read() does.
  int read() override {
    uint8_t b;
    return read(&b, 1) > 0 ? b : -1;
  }

  // With nothing to read: -1 while the connection is up, 0 at end of stream,
  // as EthernetClient::read(buf, size).
  virtual int read(uint8_t* buf, size_t size) {
    if (conn->incoming.empty()) return conn->remoteClosed || conn->stopped ? 0 : -1;
    size_t n = std::min(size, conn->incoming.size());
    memcpy(buf, conn->incoming.data(), n);
    conn->incoming.erase(0, n);
    return static_cast<int>(n);
  }

  int peek() override {
    return conn->incoming.empty() ? -1 : static_cast<uint8_t>(conn->incoming[0]);
  }

  // Still connected after the peer's FIN while unread bytes remain, as both
  // targets report it.
  virtual uint8_t connected() {
    return !conn->stopped && (!conn->remoteClosed || !conn->incoming.empty());
  }

  // Closes the connection for every copy, as on both targets.
  virtual void stop() {
    conn->stops++;
    conn->stopped = true;
    conn->unreadAtStop = conn->incoming.size();
    conn->incoming.clear();
  }

  size_t write(uint8_t b) override {
    conn->written += static_cast<char>(b);
    return 1;
  }

  size_t write(const uint8_t* buf, size_t size) override {
    conn->written.append(reinterpret_cast<const char*>(buf), size);
    return size;
  }

 private:
  struct Connection {
    std::string incoming;  // received, not read yet
    std::string written;   // everything the code under test wrote
    bool remoteClosed = false;
    bool stopped = false;
    int stops = 0;
    size_t unreadAtStop = 0;
  };

  std::shared_ptr<Connection> conn;
};

#endif
