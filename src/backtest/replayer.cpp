#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>

#include "backtest/recorder.hpp"

namespace trade {

MdReplayer::~MdReplayer() {
  if (data_ != nullptr) munmap(const_cast<char*>(data_), size_);
}

bool MdReplayer::open(const std::string& path, std::string* error) {
  auto fail = [&](const std::string& msg) {
    if (error != nullptr) *error = msg;
    return false;
  };
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return fail("cannot open " + path);
  struct stat st {};
  if (fstat(fd, &st) != 0 || static_cast<std::size_t>(st.st_size) < sizeof(MdFileHeader)) {
    ::close(fd);
    return fail("file too small: " + path);
  }
  size_ = static_cast<std::size_t>(st.st_size);
  void* p = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) return fail("mmap failed: " + path);
  madvise(p, size_, MADV_SEQUENTIAL);
  data_ = static_cast<const char*>(p);

  MdFileHeader h{};
  std::memcpy(&h, data_, sizeof h);
  if (std::memcmp(h.magic, "TRDMD01", 7) != 0 || h.version != 1) return fail("not a market-data recording: " + path);
  if (h.event_size != sizeof(MdEvent)) return fail("recording was written by an incompatible build");
  pos_ = sizeof h;
  return true;
}

bool MdReplayer::next(MdEvent& out) {
  std::uint16_t n = 0;
  if (pos_ + sizeof n > size_) return false;
  std::memcpy(&n, data_ + pos_, sizeof n);
  if (n > sizeof(MdEvent) || pos_ + sizeof n + n > size_) return false;  // truncated tail (e.g. killed recorder)
  std::memcpy(static_cast<void*>(&out), data_ + pos_ + sizeof n, n);
  pos_ += sizeof n + n;
  return true;
}

std::string MdReplayer::symbol() const {
  if (data_ == nullptr) return {};
  MdFileHeader h{};
  std::memcpy(&h, data_, sizeof h);
  return std::string(h.symbol, strnlen(h.symbol, sizeof h.symbol));
}

std::int64_t MdReplayer::created_ns() const {
  if (data_ == nullptr) return 0;
  MdFileHeader h{};
  std::memcpy(&h, data_, sizeof h);
  return h.created_ns;
}

}  // namespace trade
