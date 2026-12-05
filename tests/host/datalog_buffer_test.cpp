// The SD/UDP logging batch logs one line per loop() pass, and the datalog file
// is closed between two passes. Opening it for each line would cost a 4 KB
// flash erase per line on LittleFS and a cluster chain walk per line on FAT,
// so DatalogBuffer keeps the lines in RAM and the sketch writes them in as few
// chunks as possible: at the end of the batch, at a date change (the datalog
// index stores the file size), before /D reads the file, or when the buffer
// is full.
//
// What matters: the file receives exactly the appended texts, in order, with
// nothing lost, doubled or reordered (the /D graph and the index offsets rely
// on it); and the file is only opened when needed, never for nothing.
#include <stdint.h>

#include <random>
#include <string>
#include <vector>

#include "LogBatch/DatalogBuffer.h"
#include "test.h"

namespace {

// Records each call of the flush function, as the sketch would write one
// chunk to the file per call (one opening of the file).
struct Recorder {
  std::vector<std::string> chunks;
  size_t bytes = 0;

  // The flush function passed to the buffer, which takes it by value.
  auto fn() {
    return [this](const char* data, size_t len) {
      chunks.emplace_back(data, len);
      bytes += len;
    };
  }

  std::string written() const {
    std::string all;
    for (const std::string& chunk : chunks) all += chunk;
    return all;
  }
};

}  // namespace

TEST(small_appends_are_kept_until_flush) {
  // Lines that fit stay in RAM: the file is not opened per line.
  DatalogBuffer<16> buffer;
  Recorder file;
  buffer.append("abc", file.fn());
  buffer.append("de", file.fn());
  CHECK_EQ(file.chunks.size(), 0u);
  CHECK_EQ(buffer.pending(), 5);

  // One flush writes them all, with one opening of the file.
  buffer.flush(file.fn());
  CHECK_EQ(file.chunks.size(), 1u);
  CHECK_EQ(file.written(), std::string("abcde"));
  CHECK_EQ(buffer.pending(), 0);
}

TEST(text_filling_the_buffer_exactly_is_kept) {
  // The buffer is only written when a text does not fit: up to CAP bytes,
  // exactly, are kept, including a single text of CAP bytes.
  DatalogBuffer<8> buffer;
  Recorder file;
  buffer.append("abcd", file.fn());
  buffer.append("efgh", file.fn());
  CHECK_EQ(file.chunks.size(), 0u);
  CHECK_EQ(buffer.pending(), 8);

  DatalogBuffer<8> single;
  single.append("01234567", file.fn());
  CHECK_EQ(file.chunks.size(), 0u);
  CHECK_EQ(single.pending(), 8);

  // A text of CAP bytes that does not fit after pending bytes is kept too,
  // once these are written: only a text that can never fit is written
  // directly.
  DatalogBuffer<8> after;
  after.append("ab", file.fn());
  after.append("01234567", file.fn());
  CHECK_EQ(file.chunks.size(), 1u);
  CHECK_EQ(file.written(), std::string("ab"));
  CHECK_EQ(after.pending(), 8);
}

TEST(append_that_does_not_fit_writes_the_previous_bytes_first) {
  // When a text does not fit, exactly the bytes buffered so far go to the
  // file, before the new text, which is then kept.
  DatalogBuffer<8> buffer;
  Recorder file;
  buffer.append("abcde", file.fn());
  buffer.append("fghi", file.fn());
  CHECK_EQ(file.chunks.size(), 1u);
  if (file.chunks.size() == 1) CHECK_EQ(file.chunks[0], std::string("abcde"));
  CHECK_EQ(buffer.pending(), 4);

  buffer.flush(file.fn());
  CHECK_EQ(file.chunks.size(), 2u);
  CHECK_EQ(file.written(), std::string("abcdefghi"));
  CHECK_EQ(buffer.pending(), 0);
}

TEST(text_longer_than_the_buffer_follows_the_pending_bytes) {
  // A text that can never fit is written directly, but after the bytes
  // appended before it: the order of the lines in the file is kept.
  DatalogBuffer<8> buffer;
  Recorder file;
  buffer.append("ab", file.fn());
  buffer.append("0123456789", file.fn());
  CHECK_EQ(file.chunks.size(), 2u);
  if (file.chunks.size() == 2) {
    CHECK_EQ(file.chunks[0], std::string("ab"));
    CHECK_EQ(file.chunks[1], std::string("0123456789"));
  }
  CHECK_EQ(buffer.pending(), 0);

  // Appending goes on normally afterwards.
  buffer.append("cd", file.fn());
  CHECK_EQ(buffer.pending(), 2);
  buffer.flush(file.fn());
  CHECK_EQ(file.written(), std::string("ab0123456789cd"));
}

TEST(text_longer_than_the_empty_buffer_is_written_once) {
  // With nothing pending, a too long text costs a single write, without an
  // empty one before it.
  DatalogBuffer<4> buffer;
  Recorder file;
  buffer.append("0123456789", file.fn());
  CHECK_EQ(file.chunks.size(), 1u);
  CHECK_EQ(file.written(), std::string("0123456789"));
  CHECK_EQ(buffer.pending(), 0);
}

TEST(flush_without_pending_bytes_does_not_write) {
  // The sketch flushes at the end of every batch and before every /D
  // request: with nothing pending, the file must not be opened.
  DatalogBuffer<8> buffer;
  Recorder file;
  buffer.flush(file.fn());
  CHECK_EQ(file.chunks.size(), 0u);

  buffer.append("", file.fn());
  buffer.flush(file.fn());
  CHECK_EQ(file.chunks.size(), 0u);

  buffer.append("abc", file.fn());
  buffer.flush(file.fn());
  buffer.flush(file.fn());
  CHECK_EQ(file.chunks.size(), 1u);
  CHECK_EQ(file.written(), std::string("abc"));
}

TEST(written_bytes_are_the_appended_texts_in_order) {
  // Any sequence of appends and flushes: the file receives exactly the
  // concatenation of the appended texts, and pending() is what is not written
  // yet. No chunk is empty, and the only chunks larger than the buffer are the
  // too long texts, each written alone.
  const size_t cap = 64;
  DatalogBuffer<cap> buffer;
  Recorder file;
  std::mt19937 random(20261204);
  std::string appended;
  std::vector<std::string> tooLong;
  for (int step = 0; step < 5000; step++) {
    if (random() % 10 == 0) {
      buffer.flush(file.fn());
    } else {
      size_t len = random() % (cap + cap / 2);  // 0 .. 1.5 * cap - 1
      std::string text;
      for (size_t k = 0; k < len; k++) text += static_cast<char>('a' + random() % 26);
      buffer.append(text.c_str(), file.fn());
      appended += text;
      if (len > cap) tooLong.push_back(text);
    }
    CHECK_EQ(file.bytes + buffer.pending(), appended.size());
  }
  buffer.flush(file.fn());
  CHECK_EQ(buffer.pending(), 0);
  CHECK(!tooLong.empty());  // the sequence covers too long texts
  CHECK_EQ(file.written(), appended);
  std::vector<std::string> largeChunks;
  for (const std::string& chunk : file.chunks) {
    CHECK(!chunk.empty());
    if (chunk.size() > cap) largeChunks.push_back(chunk);
  }
  CHECK(largeChunks == tooLong);
}
