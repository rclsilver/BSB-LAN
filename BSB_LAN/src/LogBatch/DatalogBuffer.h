#ifndef DATALOG_BUFFER_H
#define DATALOG_BUFFER_H

// The SD/UDP logging batch logs one line per loop() pass, but the datalog file
// must not be opened for each line: on LittleFS, each opening in append mode
// rewrites the last, incomplete block of the file (a 4 KB flash erase), and on
// FAT, each opening walks the cluster chain of the file. The lines are thus
// kept in RAM and written to the file in as few chunks as possible, with the
// file closed between two loop() passes. Header-only, without Arduino
// dependencies, so that the host tests can use it.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Up to CAP bytes of text waiting to be written. flushFn(const char* data,
// size_t len) writes them: the bytes passed to it, call after call, are always
// exactly the appended texts, concatenated in order.
template <uint16_t CAP>
class DatalogBuffer {
 public:
  // Appends text. When it does not fit in the remaining space, first passes
  // the buffered bytes to flushFn. Text longer than CAP is then passed to
  // flushFn directly.
  template <typename FlushFn>
  void append(const char* text, FlushFn flushFn) {
    size_t len = strlen(text);
    size_t room = CAP - used;
    if (len > room) {
      flush(flushFn);
      if (len > CAP) {
        flushFn(text, len);
        return;
      }
    }
    memcpy(buf + used, text, len);
    used += len;
  }

  // Passes the buffered bytes, if any, to flushFn and empties the buffer.
  template <typename FlushFn>
  void flush(FlushFn flushFn) {
    if (used == 0) return;
    flushFn(buf, used);
    used = 0;
  }

  // The number of buffered bytes.
  uint16_t pending() const { return used; }

 private:
  char buf[CAP];
  uint16_t used = 0;
};

#endif
