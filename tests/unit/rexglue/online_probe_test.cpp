#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include "rexglue/commands/online_probe_command.h"

namespace pm = rex::port_mapping;
using rexglue::cli::ClassifyProbe;
using rexglue::cli::ProbeExitCode;
using rexglue::cli::ProbeJson;
using rexglue::cli::ProbeOutcome;

namespace {
pm::Status Make(pm::State state, pm::Failure failure = pm::Failure::kNone) {
  pm::Status status;
  status.state = state;
  status.failure = failure;
  return status;
}
}  // namespace

TEST_CASE("probe json names every state", "[online_probe]") {
  CHECK(ProbeJson(Make(pm::State::kOpen)).starts_with(R"({"state":"open")"));
  CHECK(ProbeJson(Make(pm::State::kFailed)).starts_with(R"({"state":"failed")"));
  CHECK(ProbeJson(Make(pm::State::kOpening)).starts_with(R"({"state":"timeout")"));
  CHECK(ProbeJson(Make(pm::State::kClosed)).starts_with(R"({"state":"timeout")"));
}

TEST_CASE("probe json names every failure", "[online_probe]") {
  const std::pair<pm::Failure, const char*> names[] = {
      {pm::Failure::kNone, "none"},
      {pm::Failure::kNoNetwork, "no_network"},
      {pm::Failure::kNoDiscovery, "no_discovery"},
      {pm::Failure::kNoRouter, "no_router"},
      {pm::Failure::kPortsTaken, "ports_taken"},
      {pm::Failure::kSharedAddress, "shared_address"},
      {pm::Failure::kRefused, "refused"},
  };
  for (const auto& [failure, name] : names) {
    CHECK(ProbeJson(Make(pm::State::kFailed, failure)) ==
          std::string(R"({"state":"failed","failure":")") + name +
              R"(","address":"","port":0,"public_network":false})");
  }
}

TEST_CASE("probe json carries address, port and network", "[online_probe]") {
  auto status = Make(pm::State::kOpen);
  status.address = "203.0.113.7";
  status.port = 30103;
  status.public_network = true;
  CHECK(
      ProbeJson(status) ==
      R"({"state":"open","failure":"none","address":"203.0.113.7","port":30103,"public_network":true})");
}

TEST_CASE("probe json escapes the address", "[online_probe]") {
  auto status = Make(pm::State::kOpen);
  status.address = std::string("a\"b\\c\n\t\x01", 8);
  CHECK(
      ProbeJson(status) ==
      R"({"state":"open","failure":"none","address":"a\"b\\c\n\t\u0001","port":0,"public_network":false})");
}

TEST_CASE("probe exit codes follow the outcome", "[online_probe]") {
  CHECK(ProbeExitCode(ClassifyProbe(Make(pm::State::kOpen))) == 0);
  CHECK(ProbeExitCode(ClassifyProbe(Make(pm::State::kFailed))) == 1);
  CHECK(ProbeExitCode(ClassifyProbe(Make(pm::State::kOpening))) == 2);
  CHECK(ProbeExitCode(ClassifyProbe(Make(pm::State::kClosed))) == 2);
  CHECK(ProbeExitCode(ProbeOutcome::kOpen) == 0);
  CHECK(ProbeExitCode(ProbeOutcome::kFailed) == 1);
  CHECK(ProbeExitCode(ProbeOutcome::kTimeout) == 2);
}

TEST_CASE("probe text names the same facts", "[online_probe]") {
  auto status = Make(pm::State::kFailed, pm::Failure::kNoRouter);
  status.public_network = true;
  CHECK(rexglue::cli::ProbeText(status) ==
        "State: failed\nFailure: no_router\nAddress: none\nPort: 0\nPublic network: yes\n");
}

TEST_CASE("probe reports a failed Open as failed with no failure", "[online_probe]") {
  const auto status = rexglue::cli::OpenErrorStatus();
  CHECK(ProbeExitCode(ClassifyProbe(status)) == 1);
  CHECK(ProbeJson(status) ==
        R"({"state":"failed","failure":"none","address":"","port":0,"public_network":false})");
}

namespace {
struct FakeProbe {
  std::vector<std::string> events;
  std::vector<std::string> output;
  std::string errors;
  rex::VoidResult open_result = rex::Ok();
  pm::Status status;
  std::chrono::steady_clock::time_point clock{};

  rexglue::cli::ProbeIo Io() {
    rexglue::cli::ProbeIo io;
    io.open = [this](const pm::Options& options) {
      events.push_back("open");
      CHECK(options.name == "Online game check");
      return open_result;
    };
    io.current = [this] { return status; };
    io.close = [this] { events.push_back("close"); };
    io.now = [this] { return clock; };
    io.sleep = [this](std::chrono::milliseconds time) { clock += time; };
    io.write_output = [this](const std::string& text) {
      events.push_back("output");
      output.push_back(text);
      return true;
    };
    io.write_error = [this](const std::string& text) { errors += text; };
    return io;
  }
};
}  // namespace

TEST_CASE("probe run reports an Open error once, after Close", "[online_probe]") {
  FakeProbe fake;
  fake.open_result = rex::Err(rex::ErrorCategory::Runtime, "already open");
  const auto result = rexglue::cli::RunProbe({.json = true}, fake.Io());
  CHECK(fake.events == std::vector<std::string>{"open", "close", "output"});
  REQUIRE(fake.output.size() == 1);
  CHECK(fake.output[0] ==
        "{\"state\":\"failed\",\"failure\":\"none\",\"address\":\"\",\"port\":0,"
        "\"public_network\":false}\n");
  CHECK(fake.errors.find("already open") != std::string::npos);
  REQUIRE(!result);
  CHECK(result.error().category == rex::ErrorCategory::Runtime);
}

TEST_CASE("probe run closes before it reports an open port", "[online_probe]") {
  FakeProbe fake;
  fake.status = Make(pm::State::kOpen);
  fake.status.address = "203.0.113.7";
  fake.status.port = 30100;
  const auto result = rexglue::cli::RunProbe({.json = true}, fake.Io());
  CHECK(result);
  CHECK(fake.events == std::vector<std::string>{"open", "close", "output"});
  CHECK(fake.output[0].starts_with(R"({"state":"open")"));
  CHECK(fake.errors.empty());
}

TEST_CASE("probe run times out on the fake clock", "[online_probe]") {
  FakeProbe fake;
  fake.status = Make(pm::State::kOpening);
  const auto result = rexglue::cli::RunProbe({.timeout_seconds = 3, .json = true}, fake.Io());
  REQUIRE(!result);
  CHECK(result.error().category == rex::ErrorCategory::UserAbort);
  CHECK(fake.clock - std::chrono::steady_clock::time_point{} >= std::chrono::seconds(3));
  CHECK(fake.events == std::vector<std::string>{"open", "close", "output"});
  CHECK(fake.output[0].starts_with(R"({"state":"timeout")"));
}
