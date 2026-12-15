#include "backtest/recorder.hpp"

#include <cstring>
#include <filesystem>

#include "core/tsc_clock.hpp"

namespace trade {

namespace {
constexpr char kMagic[8] = {'T', 'R', 'D', 'M', 'D', '0', '1', '\0'};
constexpr std::size_t kBufSize = 1 << 20;
}  // namespace

MdRecorder::~MdRecorder() { close(); }

bool MdRecorder::open(const std::string& path, const std::string& symbol) {
  close();
  std::filesystem::path p(path);
  if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
  f_ = std::fopen(path.c_str(), "wb");
  if (f_ == nullptr) return false;
  path_ = path;
  buf_.resize(kBufSize);
  used_ = 0;

  MdFileHeader h{};
  std::memcpy(h.magic, kMagic, sizeof kMagic);
  h.version = 1;
  h.event_size = sizeof(MdEvent);
  std::strncpy(h.symbol, symbol.c_str(), sizeof(h.symbol) - 1);
  h.created_ns = wall_ns();
  std::fwrite(&h, sizeof h, 1, f_);
  bytes_ = sizeof h;
  return true;
}

void MdRecorder::write(const MdEvent& e) {
  if (f_ == nullptr) return;
  const auto n = static_cast<std::uint16_t>(e.used_bytes());
  if (used_ + sizeof n + n > buf_.size()) flush();
  std::memcpy(buf_.data() + used_, &n, sizeof n);
  std::memcpy(buf_.data() + used_ + sizeof n, &e, n);
  used_ += sizeof n + n;
  bytes_ += sizeof n + n;
  ++events_;
}

void MdRecorder::flush() {
  if (f_ == nullptr || used_ == 0) return;
  std::fwrite(buf_.data(), 1, used_, f_);
  std::fflush(f_);
  used_ = 0;
}

void MdRecorder::close() {
  if (f_ == nullptr) return;
  flush();
  std::fclose(f_);
  f_ = nullptr;
}

}  // namespace trade
