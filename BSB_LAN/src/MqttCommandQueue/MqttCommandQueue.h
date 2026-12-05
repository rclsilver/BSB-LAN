#ifndef MQTT_COMMAND_QUEUE_H
#define MQTT_COMMAND_QUEUE_H

// Queue of the MQTT messages received from the broker, so that the
// PubSubClient callback only copies them and returns: the commands run later
// from the main loop, one per pass, and the callback may also run inside the
// bus driver's wait hook, where the bus must not be used. Header-only, without
// Arduino dependencies nor dynamic allocation, so that the host tests can use
// it.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// N entries of TOPIC_CAP + PAYLOAD_CAP bytes. A topic of TOPIC_CAP characters
// or more, or a payload of PAYLOAD_CAP bytes or more, is refused rather than
// truncated: both are stored NUL-terminated.
template <uint8_t N, uint16_t TOPIC_CAP, uint16_t PAYLOAD_CAP>
class MqttCommandQueue {
  static_assert(N >= 1, "the queue needs at least one entry");

 public:
  bool hasRoom() const { return count < N; }

  bool empty() const { return count == 0; }

  // Copies topic (NUL-terminated) and the length bytes of payload (not
  // necessarily NUL-terminated) to the back of the queue. Returns false,
  // and changes nothing, when the queue is full or either one is too long.
  bool push(const char* topic, const uint8_t* payload, unsigned int length) {
    if (count >= N) return false;
    size_t topicLen = strlen(topic);
    if (topicLen >= TOPIC_CAP || length >= PAYLOAD_CAP) return false;
    Entry& e = entries[(head + count) % N];
    memcpy(e.topic, topic, topicLen + 1);
    memcpy(e.payload, payload, length);
    e.payload[length] = '\0';
    e.length = length;
    count++;
    return true;
  }

  // The oldest entry, in place: payload[length] is a NUL that the caller may
  // overwrite. The pointers stay valid, and the contents unchanged, while
  // push() adds other entries, until popFront(). Returns false when empty.
  bool front(char*& topic, uint8_t*& payload, unsigned int& length) {
    if (count == 0) return false;
    Entry& e = entries[head];
    topic = e.topic;
    payload = e.payload;
    length = e.length;
    return true;
  }

  // Drops the oldest entry; does nothing when empty.
  void popFront() {
    if (count == 0) return;
    head = (head + 1) % N;
    count--;
  }

 private:
  struct Entry {
    char topic[TOPIC_CAP];
    uint8_t payload[PAYLOAD_CAP];
    unsigned int length;
  };

  Entry entries[N];
  uint8_t head = 0;
  uint8_t count = 0;
};

// True for the echoes of BSB-LAN's own publications, which it receives back
// since it subscribes to "<prefix>/#": "<prefix>/<device>/<category>/
// <parameter>/status" (mqtt_sendtoBroker()), the will topic "<prefix>/status"
// and the birth message "<prefix>/meta/<client id>". The prefix must be
// followed by '/'. Command topics end with "/set", "/inf" or "/poll", or are
// the prefix itself.
inline bool mqttIsOwnPublication(const char* topic, const char* prefix) {
  size_t prefixLen = strlen(prefix);
  if (strncmp(topic, prefix, prefixLen) || topic[prefixLen] != '/') return false;
  const char* rest = topic + prefixLen;
  if (!strncmp(rest, "/meta/", 6)) return true;
  size_t restLen = strlen(rest);
  return restLen >= 7 && !strcmp(rest + restLen - 7, "/status");
}

#endif
