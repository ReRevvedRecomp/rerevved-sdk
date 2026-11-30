#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include <rex/port_mapping.h>

#include "../cli_utils.h"

namespace CLI {
class App;
}

namespace rexglue::cli {
enum class ProbeOutcome { kOpen, kFailed, kTimeout };

rex::port_mapping::Status OpenErrorStatus();

ProbeOutcome ClassifyProbe(const rex::port_mapping::Status& status);
int ProbeExitCode(ProbeOutcome outcome);
std::string ProbeJson(const rex::port_mapping::Status& status);
std::string ProbeText(const rex::port_mapping::Status& status);

struct ProbeRequest {
  uint16_t port = 30100;
  int timeout_seconds = 20;
  bool json = false;
};

struct ProbeIo {
  std::function<rex::VoidResult(const rex::port_mapping::Options&)> open;
  std::function<rex::port_mapping::Status()> current;
  std::function<void()> close;
  std::function<std::chrono::steady_clock::time_point()> now;
  std::function<void(std::chrono::milliseconds)> sleep;
  std::function<bool(const std::string&)> write_output;
  std::function<void(const std::string&)> write_error;
};

rex::VoidResult RunProbe(const ProbeRequest& request, const ProbeIo& io);

void RegisterOnlineProbe(CLI::App& parent, DeferredAction& pending);
}  // namespace rexglue::cli
