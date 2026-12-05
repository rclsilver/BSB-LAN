// Logging reads one parameter per loop() pass instead of a whole batch, so
// that a queued HTTP request or MQTT command waits for at most one logging
// bus read, not for a batch of up to 40 (9.6 s each without a heater).
//
// LogBatch is the cursor of one batch: each logged parameter must be read
// once, in list order, and the batch must end with the step that reads its
// last parameter, because the sketch finalizes it (lastLogTime, avgCounter,
// averages file) as soon as it is no longer active. nextNonEmpty() is one
// step: unused list entries must not cost a pass. logIntervalDue() is the
// start condition of the MQTT and SD/UDP batches, unchanged from the inline
// test it replaces. LogStepArbiter shares the passes between the three
// sources (MQTT, SD/UDP, 24 h averages): at most one bus read per pass, and no
// source may starve another.
#include <stdint.h>

#include "LogBatch/LogBatch.h"
#include "test.h"

namespace {

struct Param {
  float number;
  int16_t dest_addr;
};

const uint8_t kMqtt = LogStepArbiter::MQTT;
const uint8_t kSdUdp = LogStepArbiter::SD_UDP;
const uint8_t kAverages = LogStepArbiter::AVERAGES;
const uint8_t kNone = 0xFF;

// One loop() pass in which the given sources have a batch running. They ask
// for their step in the sketch's order (MQTT, SD/UDP, averages). Returns the
// source that got the step, or kNone.
uint8_t pass(LogStepArbiter& arbiter, bool mqtt, bool sdUdp, bool averages) {
  arbiter.beginPass();
  uint8_t stepped = kNone;
  if (mqtt && arbiter.request(kMqtt)) stepped = kMqtt;
  if (sdUdp && arbiter.request(kSdUdp)) stepped = kSdUdp;
  if (averages && arbiter.request(kAverages)) stepped = kAverages;
  return stepped;
}

}  // namespace

TEST(batch_visits_each_index_once_in_order) {
  // Every logged parameter is read once per batch, in list order: the SD log
  // and the MQTT publications keep the order of the configured list.
  LogBatch batch;
  batch.start();
  CHECK_EQ(batch.next(4), 0);
  CHECK_EQ(batch.next(4), 1);
  CHECK_EQ(batch.next(4), 2);
  CHECK_EQ(batch.next(4), 3);
  CHECK_EQ(batch.next(4), -1);
}

TEST(batch_is_inactive_after_last_index) {
  // The sketch finalizes a batch in the step that sees it inactive, and only
  // starts a new one when it is inactive: the batch must end with its last
  // index, not one pass later.
  LogBatch batch;
  CHECK(!batch.active());
  batch.start();
  CHECK(batch.active());
  CHECK_EQ(batch.next(3), 0);
  CHECK(batch.active());
  CHECK_EQ(batch.next(3), 1);
  CHECK(batch.active());
  CHECK_EQ(batch.next(3), 2);
  CHECK(!batch.active());

  // A new batch starts over from the first parameter.
  batch.start();
  CHECK(batch.active());
  CHECK_EQ(batch.next(3), 0);
}

TEST(next_on_empty_count_returns_minus_one) {
  // An empty list ends the batch at once, and an inactive batch never hands
  // out an index.
  LogBatch batch;
  CHECK_EQ(batch.next(3), -1);
  CHECK(!batch.active());
  batch.start();
  CHECK_EQ(batch.next(0), -1);
  CHECK(!batch.active());
}

TEST(count_shrinking_during_a_batch_ends_it) {
  // If the list gets shorter while a batch runs, the batch must end rather
  // than read past the end of the list.
  LogBatch batch;
  batch.start();
  CHECK_EQ(batch.next(5), 0);
  CHECK_EQ(batch.next(5), 1);
  CHECK_EQ(batch.next(2), -1);
  CHECK(!batch.active());

  // Shrinking to one past the cursor: that index is the last one.
  batch.start();
  CHECK_EQ(batch.next(5), 0);
  CHECK_EQ(batch.next(2), 1);
  CHECK(!batch.active());
}

TEST(empty_entries_are_skipped_in_one_step) {
  // Unused entries (number <= 0) are skipped within the step: they neither
  // read the bus nor cost a loop() pass.
  const Param params[] = {{0, -1}, {8700, -1}, {-1, -1}, {8740, -1}};
  LogBatch batch;
  batch.start();
  CHECK_EQ(nextNonEmpty(batch, params, 4), 1);
  CHECK(batch.active());
  CHECK_EQ(nextNonEmpty(batch, params, 4), 3);
  CHECK(!batch.active());
}

TEST(trailing_empty_entries_end_the_batch_without_an_index) {
  // The default lists have a few parameters followed by unused entries: the
  // step after the last parameter finds none, returns -1 and ends the batch,
  // so the sketch must finalize on -1 too.
  const Param params[] = {{8700, -1}, {8743, 0}, {0, -1}, {0, -1}};
  LogBatch batch;
  batch.start();
  CHECK_EQ(nextNonEmpty(batch, params, 4), 0);
  CHECK_EQ(nextNonEmpty(batch, params, 4), 1);
  CHECK(batch.active());
  CHECK_EQ(nextNonEmpty(batch, params, 4), -1);
  CHECK(!batch.active());
}

TEST(due_when_interval_elapsed) {
  // Same test as the code it replaces: due once log_interval seconds have
  // elapsed since the last batch, not before.
  const unsigned long last = 1000000;
  CHECK(!logIntervalDue(last + 299999, last, 300, false));
  CHECK(logIntervalDue(last + 300000, last, 300, false));
  CHECK(logIntervalDue(last + 300001, last, 300, false));
}

TEST(never_due_with_zero_interval_unless_forced) {
  // log_interval = 0 disables periodic logging; /LN (log_now) still logs.
  CHECK(!logIntervalDue(4000000000UL, 0, 0, false));
  CHECK(logIntervalDue(4000000000UL, 0, 0, true));
}

TEST(forced_is_due) {
  // log_now logs at once, even right after a batch.
  CHECK(logIntervalDue(1000, 1000, 300, true));
}

TEST(due_across_millis_wraparound) {
  // millis() wraps around after about 49.7 days on the 32-bit targets. The
  // elapsed time must be computed modulo the width of unsigned long (64 bits
  // on the host, so the test wraps that), not by comparing timestamps.
  const unsigned long last = 0UL - 1000;  // 1 s before the wrap
  CHECK(!logIntervalDue(0UL - 500, last, 1, false));  // 0.5 s elapsed, before the wrap
  CHECK(logIntervalDue(500, last, 1, false));         // 1.5 s elapsed, after the wrap
  CHECK(!logIntervalDue(500, last, 2, false));        // not yet 2 s
  CHECK(logIntervalDue(500, 0UL - 5000, 1, false));   // 5.5 s elapsed
}

TEST(single_source_steps_every_pass) {
  // A batch alone is not slowed down by the arbiter: one step per pass.
  LogStepArbiter arbiter;
  for (int i = 0; i < 10; i++) {
    CHECK_EQ(pass(arbiter, false, true, false), kSdUdp);
  }
}

TEST(three_sources_rotate) {
  // Three batches running at once take turns, one step per pass.
  LogStepArbiter arbiter;
  const uint8_t expected[] = {kMqtt, kSdUdp, kAverages, kMqtt, kSdUdp, kAverages};
  for (uint8_t want : expected) {
    CHECK_EQ(pass(arbiter, true, true, true), want);
  }
}

TEST(at_most_one_step_per_pass) {
  // One logging bus read per pass at most, whatever the sources ask.
  LogStepArbiter arbiter;
  arbiter.beginPass();  // nobody wanted a step before: first come, first served
  CHECK(arbiter.request(kSdUdp));
  CHECK(!arbiter.request(kAverages));
  CHECK(!arbiter.request(kSdUdp));
  CHECK(!arbiter.request(kMqtt));

  arbiter.beginPass();  // SD/UDP and averages wanted one: it is the averages' turn
  CHECK(!arbiter.request(kMqtt));
  CHECK(!arbiter.request(kSdUdp));
  CHECK(arbiter.request(kAverages));
  CHECK(!arbiter.request(kAverages));
}

TEST(new_source_gets_turn_within_one_pass) {
  // A batch that starts while another one runs gets a step in the next pass,
  // wherever it sits in the circular order.
  LogStepArbiter arbiter;
  for (int i = 0; i < 5; i++) {
    CHECK_EQ(pass(arbiter, true, false, false), kMqtt);
  }
  CHECK_EQ(pass(arbiter, true, false, true), kMqtt);  // averages starts
  CHECK_EQ(pass(arbiter, true, false, true), kAverages);

  LogStepArbiter other;
  for (int i = 0; i < 5; i++) {
    CHECK_EQ(pass(other, false, false, true), kAverages);
  }
  CHECK_EQ(pass(other, true, false, true), kAverages);  // MQTT starts
  CHECK_EQ(pass(other, true, false, true), kMqtt);
}

TEST(finished_batch_gives_its_turns_back) {
  // A source whose batch has ended no longer asks: the batches still running
  // get every pass again, instead of waiting for turns nobody takes.
  LogStepArbiter arbiter;
  CHECK_EQ(pass(arbiter, true, true, false), kMqtt);
  CHECK_EQ(pass(arbiter, true, true, false), kSdUdp);
  CHECK_EQ(pass(arbiter, true, true, false), kMqtt);  // MQTT's last step
  for (int i = 0; i < 5; i++) {
    CHECK_EQ(pass(arbiter, false, true, false), kSdUdp);
  }
}

TEST(arbiter_does_not_starve_a_source_that_keeps_wanting) {
  // Over many passes with the three batches always running, each gets the
  // same share of the bus.
  LogStepArbiter arbiter;
  int steps[3] = {0, 0, 0};
  for (int i = 0; i < 300; i++) {
    uint8_t stepped = pass(arbiter, true, true, true);
    CHECK(stepped < 3);
    if (stepped < 3) steps[stepped]++;
  }
  CHECK_EQ(steps[kMqtt], 100);
  CHECK_EQ(steps[kSdUdp], 100);
  CHECK_EQ(steps[kAverages], 100);
}
