// MQTT commands are copied into a queue by the PubSubClient callback and
// executed later by the main loop, one per pass. The callback also runs
// inside the bus driver's wait hook, while the main loop is in the middle of
// executing the front command. So the queue must hand out stable,
// NUL-terminated copies, never lose nor reorder a command it accepted, and
// refuse what it cannot hold rather than truncate it.
//
// mqttIsOwnPublication() drops the echoes of BSB-LAN's own publications:
// BSB-LAN subscribes to "<prefix>/#", so every "<prefix>/.../status" it
// publishes (one per logged parameter, and the will topic) and its birth
// message "<prefix>/meta/<client id>" come back to it. Queued, they would fill
// the queue and delay the commands behind them. A command must never be taken
// for an echo: it would be silently lost.
#include <string.h>

#include <string>

#include "MqttCommandQueue/MqttCommandQueue.h"
#include "test.h"

namespace {

const unsigned int kTopicCap = 32;
// Odd, so that a payload array one byte too short would leave no alignment
// padding after it, where a one-byte overrun would go unnoticed.
const unsigned int kPayloadCap = 17;
typedef MqttCommandQueue<2, kTopicCap, kPayloadCap> Queue;

const char kPrefix[] = "BSB-LAN";

bool pushText(Queue& q, const char* topic, const char* payload) {
  return q.push(topic, (const uint8_t*)payload, strlen(payload));
}

struct Front {
  bool ok;
  char* topic;
  uint8_t* payload;
  unsigned int length;
};

Front frontOf(Queue& q) {
  Front f = {false, nullptr, nullptr, 0};
  f.ok = q.front(f.topic, f.payload, f.length);
  return f;
}

std::string str(const char* s) { return std::string(s); }
std::string str(const uint8_t* s) { return std::string((const char*)s); }

bool own(const char* topic) { return mqttIsOwnPublication(topic, kPrefix); }

}  // namespace

TEST(push_until_full_then_refuse) {
  // The callback cannot wait for room. The sketch only reads a new message
  // from the broker when hasRoom(), and a push beyond capacity must fail
  // rather than overwrite a command that has not run yet.
  Queue q;
  CHECK(q.empty());
  CHECK(q.hasRoom());
  CHECK(pushText(q, "BSB-LAN/0/1/700/set", "1"));
  CHECK(!q.empty());
  CHECK(q.hasRoom());
  CHECK(pushText(q, "BSB-LAN/0/1/710/set", "21.5"));
  CHECK(!q.hasRoom());
  CHECK(!pushText(q, "BSB-LAN/0/1/720/set", "3"));
  CHECK(!q.hasRoom());

  // The refused push left both commands as they were.
  Front f = frontOf(q);
  CHECK(f.ok);
  CHECK_EQ(str(f.topic), str("BSB-LAN/0/1/700/set"));
  q.popFront();
  f = frontOf(q);
  CHECK(f.ok);
  CHECK_EQ(str(f.topic), str("BSB-LAN/0/1/710/set"));
  CHECK_EQ(str(f.payload), str("21.5"));
  q.popFront();
  CHECK(q.empty());
}

TEST(fifo_order) {
  // Commands run in the order the broker sent them: a set followed by a poll
  // of the same parameter must read the new value. Pushes and pops are
  // interleaved so that the entries are reused in turn.
  Queue q;
  CHECK(pushText(q, "BSB-LAN/0/1/700/set", "1"));
  CHECK(pushText(q, "BSB-LAN/0/1/700/poll", ""));
  CHECK_EQ(str(frontOf(q).topic), str("BSB-LAN/0/1/700/set"));
  q.popFront();
  CHECK(pushText(q, "BSB-LAN/0/1/710/set", "21.5"));
  CHECK_EQ(str(frontOf(q).topic), str("BSB-LAN/0/1/700/poll"));
  q.popFront();
  CHECK(pushText(q, "BSB-LAN/poll", "700,710"));
  CHECK_EQ(str(frontOf(q).topic), str("BSB-LAN/0/1/710/set"));
  CHECK_EQ(str(frontOf(q).payload), str("21.5"));
  q.popFront();
  CHECK_EQ(str(frontOf(q).topic), str("BSB-LAN/poll"));
  CHECK_EQ(str(frontOf(q).payload), str("700,710"));
  q.popFront();
  CHECK(q.empty());
}

TEST(front_is_stable_while_pushing) {
  // mqtt_process_queued_command() runs the front command in place. During
  // its bus waits, mqtt_service_in_wait() may push the next message: the
  // topic and payload being parsed must neither move nor change. Three
  // rounds, so that the front is in each entry and the push wraps around.
  const char* topics[] = {"BSB-LAN/0/1/700/set", "BSB-LAN/0/1/710/set", "BSB-LAN/0/1/720/set", "BSB-LAN/0/1/730/set"};
  const char* payloads[] = {"1", "21.5", "0", "18"};
  Queue q;
  CHECK(pushText(q, topics[0], payloads[0]));
  for (int i = 0; i < 3; i++) {
    Front f = frontOf(q);
    CHECK(f.ok);
    CHECK(pushText(q, topics[i + 1], payloads[i + 1]));
    CHECK_EQ(str(f.topic), str(topics[i]));
    CHECK_EQ(str(f.payload), str(payloads[i]));
    CHECK_EQ(f.length, (unsigned int)strlen(payloads[i]));
    Front again = frontOf(q);
    CHECK(again.topic == f.topic);
    CHECK(again.payload == f.payload);
    CHECK_EQ(again.length, f.length);
    q.popFront();
  }
}

TEST(payload_is_copied_and_nul_terminated) {
  // PubSubClient hands over pointers into its own buffer, which its next
  // loop() overwrites, and a payload without terminator. The command body
  // parses the payload as a C string.
  Queue q;
  // Leave longer contents in both entries first, so that a missing
  // terminator would show.
  CHECK(pushText(q, "BSB-LAN/0/1/700/set", "123456789012345"));
  CHECK(pushText(q, "BSB-LAN/0/1/700/set", "123456789012345"));
  q.popFront();
  q.popFront();

  char topic[] = "BSB-LAN/0/1/710/set";
  uint8_t payload[] = {'2', '1', '.', '5'};  // the message is "21"
  CHECK(q.push(topic, payload, 2));
  topic[16] = 'x';
  payload[0] = 'X';
  payload[1] = 'Y';
  payload[2] = 'Z';

  Front f = frontOf(q);
  CHECK(f.ok);
  CHECK_EQ(str(f.topic), str("BSB-LAN/0/1/710/set"));
  CHECK_EQ(f.length, 2u);
  CHECK_EQ(f.payload[2], 0);
  CHECK_EQ(str(f.payload), str("21"));
}

TEST(too_long_topic_is_refused) {
  // A truncated topic could name another parameter or command: refuse it.
  Queue q;
  std::string longest(kTopicCap - 1, 'a');  // fits with its terminator
  CHECK(pushText(q, longest.c_str(), "1"));
  CHECK_EQ(str(frontOf(q).topic), longest);
  q.popFront();

  std::string tooLong(kTopicCap, 'a');
  CHECK(!pushText(q, tooLong.c_str(), "1"));
  CHECK(q.empty());
}

TEST(max_payload_is_accepted) {
  // In the sketch, PAYLOAD_CAP is the size of the PubSubClient buffer: every
  // payload it delivers is shorter, and must be queued whole. One byte more
  // would leave no room for the terminator.
  Queue q;
  std::string longest(kPayloadCap - 1, 'p');
  CHECK(pushText(q, "BSB-LAN/poll", longest.c_str()));
  Front f = frontOf(q);
  CHECK(f.ok);
  CHECK_EQ(f.length, kPayloadCap - 1);
  CHECK_EQ(str(f.payload), longest);
  q.popFront();

  std::string tooLong(kPayloadCap, 'p');
  CHECK(!pushText(q, "BSB-LAN/poll", tooLong.c_str()));
  CHECK(q.empty());
}

TEST(front_payload_is_writable_one_past_length) {
  // mqtt_process_command() writes payload[length] = '\0', as the callback
  // did on PubSubClient's buffer. For the longest payloads, that byte must
  // still belong to the entry: neither its length nor the other entry may
  // change.
  Queue q;
  std::string first(kPayloadCap - 1, 'a');
  std::string second(kPayloadCap - 1, 'b');
  CHECK(pushText(q, "BSB-LAN/poll", first.c_str()));
  CHECK(pushText(q, "BSB-LAN/0/1/700/set", second.c_str()));

  Front f = frontOf(q);
  f.payload[f.length] = '\0';
  f = frontOf(q);
  CHECK_EQ(f.length, kPayloadCap - 1);
  CHECK_EQ(str(f.payload), first);
  q.popFront();

  f = frontOf(q);
  f.payload[f.length] = '\0';
  f = frontOf(q);
  CHECK(f.ok);
  CHECK_EQ(str(f.topic), str("BSB-LAN/0/1/700/set"));
  CHECK_EQ(f.length, kPayloadCap - 1);
  CHECK_EQ(str(f.payload), second);
  q.popFront();
  CHECK(q.empty());
}

TEST(pop_removes_exactly_one) {
  // Each loop() pass executes one command and pops it: the next command must
  // stay queued for the next pass.
  Queue q;
  CHECK(pushText(q, "BSB-LAN/0/1/700/set", "1"));
  CHECK(pushText(q, "BSB-LAN/0/1/710/set", "21.5"));
  q.popFront();
  CHECK(!q.empty());
  CHECK(q.hasRoom());
  CHECK_EQ(str(frontOf(q).topic), str("BSB-LAN/0/1/710/set"));
  q.popFront();
  CHECK(q.empty());
  CHECK(!frontOf(q).ok);

  // Popping an empty queue changes nothing.
  q.popFront();
  CHECK(q.empty());
  CHECK(q.hasRoom());
  CHECK(!frontOf(q).ok);
  CHECK(pushText(q, "BSB-LAN/0/1/720/set", "0"));
  CHECK_EQ(str(frontOf(q).topic), str("BSB-LAN/0/1/720/set"));
  q.popFront();
  CHECK(q.empty());
}

TEST(status_topic_is_own) {
  // mqtt_sendtoBroker(): "<prefix>/<device>/<category>/<parameter>/status".
  CHECK(own("BSB-LAN/0/1/700/status"));
  CHECK(own("BSB-LAN/0/51/8700.1/status"));
  CHECK(mqttIsOwnPublication("home/BSB-LAN/0/1/700/status", "home/BSB-LAN"));
}

TEST(main_status_is_own) {
  // mqtt_get_will_topic(): "online" from mqtt_connect(), "offline" from
  // mqtt_disconnect() and from the broker as last will.
  CHECK(own("BSB-LAN/status"));
}

TEST(meta_is_own) {
  // Birth message published by mqtt_connect().
  CHECK(own("BSB-LAN/meta/BSB-LAN-A1B2C3"));
  CHECK(own("BSB-LAN/meta/"));
}

TEST(set_command_is_not_own) {
  CHECK(!own("BSB-LAN/0/1/700/set"));
  CHECK(!own("BSB-LAN/0/1/700/inf"));
  CHECK(!own("BSB-LAN/0/1/700/poll"));
  CHECK(!own("BSB-LAN/0/51/8700.1/set"));
}

TEST(main_poll_is_not_own) {
  // Comma-separated parameters to update at once.
  CHECK(!own("BSB-LAN/poll"));
}

TEST(legacy_prefix_topic_is_not_own) {
  // URL-style commands ("S700=1") published to the prefix itself.
  CHECK(!own("BSB-LAN"));
}

TEST(other_prefix_is_not_own) {
  // Only what BSB-LAN publishes under its own prefix is an echo.
  CHECK(!own("heating/0/1/700/status"));
  CHECK(!own("heating/status"));
  CHECK(!own("heating/meta/BSB-LAN-A1B2C3"));
  CHECK(!mqttIsOwnPublication("BSB-LAN/status", "heating"));
}

TEST(own_publication_requires_exact_prefix) {
  // The prefix must be a whole topic level: "BSB-LAN2" is another
  // installation's prefix (or a command topic of a client that happens to
  // share the first characters), not an echo of "BSB-LAN".
  CHECK(!own("BSB-LAN2/status"));
  CHECK(!own("BSB-LAN2/0/1/700/status"));
  CHECK(!own("BSB-LAN-2/meta/BSB-LAN-A1B2C3"));
  CHECK(!own("BSB-LANstatus"));
}
