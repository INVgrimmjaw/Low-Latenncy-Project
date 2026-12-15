#pragma once
// Asynchronous logging through Quill. A LOG_* call on a hot thread only copies
// its arguments into a thread-local lock-free queue; formatting and I/O run on
// Quill's backend thread.

#include <string>

#include "quill/LogMacros.h"
#include "quill/Logger.h"

namespace trade {

// Starts the backend thread (optionally pinned) and creates the root logger,
// writing to the console and to `log_file` (empty = console only).
// `backend_sleep_ms` > 0 makes the idle backend sleep that long between polls.
// Quill's default (0.5 us) keeps it near a third of a core busy: fine on a
// trading box, too much for a small burstable VM.
void init_logging(const std::string& log_file, int backend_core = -1, int backend_sleep_ms = 0);

// Pre-allocates the calling thread's log queue so its first log call does not
// allocate. Call at the start of every hot thread.
void prepare_thread_logging();

void flush_logging();

quill::Logger* logger();

}  // namespace trade

#define TLOG_DEBUG(fmt, ...) LOG_DEBUG(::trade::logger(), fmt __VA_OPT__(, ) __VA_ARGS__)
#define TLOG_INFO(fmt, ...) LOG_INFO(::trade::logger(), fmt __VA_OPT__(, ) __VA_ARGS__)
#define TLOG_WARN(fmt, ...) LOG_WARNING(::trade::logger(), fmt __VA_OPT__(, ) __VA_ARGS__)
#define TLOG_ERROR(fmt, ...) LOG_ERROR(::trade::logger(), fmt __VA_OPT__(, ) __VA_ARGS__)
