#ifndef LOG_BATCH_H
#define LOG_BATCH_H

// Logging in steps: loop() reads at most one logged parameter per pass, for
// one of the three logging sources (MQTT, SD card/UDP, 24 h averages), so
// that queued HTTP requests and MQTT commands do not wait for a whole batch
// of bus reads. Header-only, without Arduino dependencies, so that the host
// tests can use it.

#include <stdint.h>

// The cursor of one batch over a list of count parameters.
class LogBatch {
 public:
  bool active() const { return cursor >= 0; }

  // Starts a batch at the first parameter.
  void start() { cursor = 0; }

  // The index of the next parameter to log, or -1 when there is none left
  // (the list may also have become shorter since the batch started). The
  // batch is no longer active as soon as it has handed out its last index.
  int16_t next(int16_t count) {
    if (cursor < 0 || cursor >= count) {
      cursor = -1;
      return -1;
    }
    int16_t index = cursor++;
    if (cursor >= count) cursor = -1;
    return index;
  }

 private:
  int16_t cursor = -1;
};

// Whether a logging batch is due: every intervalSec seconds (never when 0),
// or at once when forced. Correct across the wraparound of millis().
inline bool logIntervalDue(unsigned long now, unsigned long last,
                           unsigned long intervalSec, bool force) {
  return ((now - last >= intervalSec * 1000) && intervalSec > 0) || force;
}

// One step of a batch over params[0..count-1]: the index of the next
// parameter with a number > 0, or -1 when the batch has none left. Unused
// entries are skipped within the same step.
template <typename P>
int16_t nextNonEmpty(LogBatch& batch, const P* params, int16_t count) {
  int16_t i;
  while ((i = batch.next(count)) >= 0) {
    if (params[i].number > 0) return i;
  }
  return -1;
}

// Allows at most one logging step per loop() pass, and shares the passes
// between the sources that have a batch running: the source allowed in a
// pass is the first one, in circular order after the last source that
// stepped, among those that wanted a step in the previous pass. When none
// did, the first source asking in this pass gets the step. A source that
// keeps asking thus waits for at most one step of each other source.
class LogStepArbiter {
 public:
  static const uint8_t MQTT = 0;
  static const uint8_t SD_UDP = 1;
  static const uint8_t AVERAGES = 2;
  static const uint8_t SOURCES = 3;

  // Call at the start of every loop() pass.
  void beginPass() {
    allowed = ANY;
    for (uint8_t k = 1; k <= SOURCES; k++) {
      uint8_t source = (last + k) % SOURCES;
      if (wanted & (1 << source)) {
        allowed = source;
        break;
      }
    }
    wanted = 0;
    stepped = false;
  }

  // Records that source wants a step in this pass. True if it may do its
  // single step now.
  bool request(uint8_t source) {
    wanted |= 1 << source;
    if (stepped || (allowed != ANY && allowed != source)) return false;
    stepped = true;
    last = source;
    return true;
  }

 private:
  static const uint8_t ANY = 0xFF;

  uint8_t wanted = 0;          // one bit per source that asked in this pass
  uint8_t allowed = ANY;       // the source that may step in this pass, or ANY
  uint8_t last = SOURCES - 1;  // the source that stepped last
  bool stepped = false;        // a source has stepped in this pass
};

#endif
