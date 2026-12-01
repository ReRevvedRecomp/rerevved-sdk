#include "online_probe_command.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>

#include <CLI/CLI.hpp>
#include <fmt/format.h>

namespace rexglue::cli {
namespace pm = rex::port_mapping;
namespace {
const char* OutcomeName(ProbeOutcome outcome) {
  switch (outcome) {
    case ProbeOutcome::kOpen:
      return "open";
    case ProbeOutcome::kFailed:
      return "failed";
    case ProbeOutcome::kTimeout:
      break;
  }
  return "timeout";
}

const char* FailureName(pm::Failure failure) {
  switch (failure) {
    case pm::Failure::kNone:
      return "none";
    case pm::Failure::kNoNetwork:
      return "no_network";
    case pm::Failure::kNoDiscovery:
      return "no_discovery";
    case pm::Failure::kNoRouter:
      return "no_router";
    case pm::Failure::kPortsTaken:
      return "ports_taken";
    case pm::Failure::kSharedAddress:
      return "shared_address";
    case pm::Failure::kRefused:
      return "refused";
  }
  return "none";
}

std::string Escape(const std::string& text) {
  std::string out;
  for (const char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20)
          out += fmt::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
        else
          out += c;
    }
  }
  return out;
}

rex::VoidResult Run(const ProbeRequest& request) {
  ProbeIo io;
  io.open = pm::Open;
  io.current = pm::Current;
  io.close = pm::Close;
  io.now = [] { return std::chrono::steady_clock::now(); };
  io.sleep = [](std::chrono::milliseconds time) { std::this_thread::sleep_for(time); };
  io.write_output = [](const std::string& text) {
    return std::fputs(text.c_str(), stdout) >= 0 && std::fflush(stdout) == 0;
  };
  io.write_error = [](const std::string& text) { std::fputs(text.c_str(), stderr); };
  return RunProbe(request, io);
}
}  // namespace

pm::Status OpenErrorStatus() {
  pm::Status status;
  status.state = pm::State::kFailed;
  return status;
}

ProbeOutcome ClassifyProbe(const pm::Status& status) {
  if (status.state == pm::State::kOpen)
    return ProbeOutcome::kOpen;
  if (status.state == pm::State::kFailed)
    return ProbeOutcome::kFailed;
  return ProbeOutcome::kTimeout;
}

int ProbeExitCode(ProbeOutcome outcome) {
  switch (outcome) {
    case ProbeOutcome::kOpen:
      return 0;
    case ProbeOutcome::kFailed:
      return 1;
    case ProbeOutcome::kTimeout:
      break;
  }
  return 2;
}

std::string ProbeJson(const pm::Status& status) {
  return fmt::format(
      R"({{"state":"{}","failure":"{}","address":"{}","port":{},"public_network":{}}})",
      OutcomeName(ClassifyProbe(status)), FailureName(status.failure), Escape(status.address),
      status.port, status.public_network ? "true" : "false");
}

std::string ProbeText(const pm::Status& status) {
  return fmt::format("State: {}\nFailure: {}\nAddress: {}\nPort: {}\nPublic network: {}\n",
                     OutcomeName(ClassifyProbe(status)), FailureName(status.failure),
                     status.address.empty() ? "none" : status.address, status.port,
                     status.public_network ? "yes" : "no");
}

rex::VoidResult RunProbe(const ProbeRequest& request, const ProbeIo& io) {
  pm::Options open;
  open.port = request.port;
  open.name = "Online game check";
  pm::Status status;
  if (auto opened = io.open(open); !opened) {
    io.write_error(fmt::format("Cannot start the router check: {}\n", opened.error().what()));
    status = OpenErrorStatus();
  } else {
    const auto deadline = io.now() + std::chrono::seconds(request.timeout_seconds);
    status = io.current();
    while (status.state != pm::State::kOpen && status.state != pm::State::kFailed &&
           io.now() < deadline) {
      io.sleep(std::chrono::milliseconds(100));
      status = io.current();
    }
  }
  io.close();

  if (!io.write_output(request.json ? ProbeJson(status) + "\n" : ProbeText(status)))
    return rex::Err(rex::ErrorCategory::IO, "Cannot write the probe result to stdout");

  switch (ClassifyProbe(status)) {
    case ProbeOutcome::kOpen:
      return rex::Ok();
    case ProbeOutcome::kFailed:
      return rex::Err(rex::ErrorCategory::Runtime, "The router did not open the port");
    case ProbeOutcome::kTimeout:
      break;
  }
  // main() exits with 2 for UserAbort.
  return rex::Err(rex::ErrorCategory::UserAbort, "The router did not answer in time");
}

void RegisterOnlineProbe(CLI::App& parent, DeferredAction& pending) {
  auto options = std::make_shared<ProbeRequest>();
  auto* probe = parent.add_subcommand("online-probe",
                                      "Check whether the home router opens the online server port");
  probe->add_option("--port", options->port, "UDP port (default: 30100)")
      ->check(CLI::Range(1, 65535));
  probe->add_option("--timeout", options->timeout_seconds, "Seconds to wait (default: 20)")
      ->check(CLI::Range(1, 120));
  probe->add_flag("--json", options->json, "Print one JSON object on stdout");
  probe->callback([options, &pending] { pending = [options] { return Run(*options); }; });
}
}  // namespace rexglue::cli
