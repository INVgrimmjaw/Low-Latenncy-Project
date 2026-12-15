#pragma once
// Binary market-data recorder and replayer.
//
// File layout: a 64-byte header, then records of [u16 length][first `length`
// bytes of an MdEvent]. Only the populated part of each event is stored, so a
// top-of-book update takes ~100 bytes instead of the full event size.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "marketdata/md_events.hpp"

namespace trade {

struct MdFileHeader {
  char magic[8];            // "TRDMD01\0"
  std::uint32_t version;    // 1
  std::uint32_t event_size; // sizeof(MdEvent) of the writer
  char symbol[16];
  std::int64_t created_ns;
  std::uint8_t reserved[24];
};
static_assert(sizeof(MdFileHeader) == 64);

class MdRecorder {
 public:
  MdRecorder() = default;
  ~MdRecorder();
  MdRecorder(const MdRecorder&) = delete;
  MdRecorder& operator=(const MdRecorder&) = delete;

  bool open(const std::string& path, const std::string& symbol);
  void write(const MdEvent& e);
  void flush();
  void close();

  std::uint64_t events() const noexcept { return events_; }
  std::uint64_t bytes() const noexcept { return bytes_; }
  const std::string& path() const noexcept { return path_; }

 private:
  FILE* f_{nullptr};
  std::vector<char> buf_;
  std::size_t used_{0};
  std::uint64_t events_{0};
  std::uint64_t bytes_{0};
  std::string path_;
};

// Reads a recording through mmap.
class MdReplayer {
 public:
  MdReplayer() = default;
  ~MdReplayer();
  MdReplayer(const MdReplayer&) = delete;
  MdReplayer& operator=(const MdReplayer&) = delete;

  bool open(const std::string& path, std::string* error = nullptr);
  // Copies the next event into `out`. Returns false at the end of the file.
  bool next(MdEvent& out);
  void rewind() noexcept { pos_ = sizeof(MdFileHeader); }

  std::string symbol() const;
  // Wall-clock time the recorder opened the file (0 if nothing is open).
  std::int64_t created_ns() const;
  std::size_t size_bytes() const noexcept { return size_; }

 private:
  const char* data_{nullptr};
  std::size_t size_{0};
  std::size_t pos_{0};
};

}  // namespace trade
