#include "core/log.hpp"

#include <chrono>
#include <filesystem>
#include <utility>

#include "quill/Backend.h"
#include "quill/Frontend.h"
#include "quill/sinks/ConsoleSink.h"
#include "quill/sinks/FileSink.h"

namespace trade {

namespace {
quill::Logger* g_logger = nullptr;
}

void init_logging(const std::string& log_file, int backend_core, int backend_sleep_ms) {
  if (g_logger != nullptr) return;

  quill::BackendOptions opts;
  if (backend_core >= 0) opts.cpu_affinity = static_cast<std::uint16_t>(backend_core);
  if (backend_sleep_ms > 0) opts.sleep_duration = std::chrono::milliseconds(backend_sleep_ms);
  quill::Backend::start(opts);

  auto console = quill::Frontend::create_or_get_sink<quill::ConsoleSink>("console");
  if (log_file.empty()) {
    g_logger = quill::Frontend::create_or_get_logger("trade", std::move(console));
  } else {
    std::filesystem::path p(log_file);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
    auto file = quill::Frontend::create_or_get_sink<quill::FileSink>(
        log_file,
        [] {
          quill::FileSinkConfig cfg;
          cfg.set_open_mode('w');
          cfg.set_filename_append_option(quill::FilenameAppendOption::StartDateTime);
          return cfg;
        }(),
        quill::FileEventNotifier{});
    g_logger = quill::Frontend::create_or_get_logger("trade", {std::move(console), std::move(file)});
  }
}

void prepare_thread_logging() { quill::Frontend::preallocate(); }

void flush_logging() {
  if (g_logger != nullptr) g_logger->flush_log();
}

quill::Logger* logger() {
  if (g_logger == nullptr) [[unlikely]] init_logging("");  // tests and tools: console only
  return g_logger;
}

}  // namespace trade
