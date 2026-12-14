/**
 * @file        detached_presentation_test.cpp
 * @brief       Detached overlay ownership and application close tests
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/input/input_system.h>
#include <rex/rex_app.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/system/mod_plugin.h>
#include <rex/ui/keybinds.h>

#include "core/close_watchdog_internal.h"

namespace rex {

// Keep Runtime::Setup (guest address-space reservation) and native windows out
// of these tests. The input overload runs the same teardown as the public hook.
struct ReXAppTestAccess {
  static void SetDrawers(ReXApp& app, std::unique_ptr<ui::Window> window,
                         std::unique_ptr<ui::ImmediateDrawer> drawer) {
    app.window_ = std::move(window);
    app.immediate_drawer_ = std::move(drawer);
    app.imgui_drawer_ = std::make_unique<ui::ImGuiDrawer>(app.window_.get(), 64);
    app.imgui_drawer_->SetPresenterAndImmediateDrawer(nullptr, app.immediate_drawer_.get());
  }

  static void SetOverlay(ReXApp& app, std::unique_ptr<ui::ImGuiDialog> dialog) {
    app.achievements_overlay_ = std::move(dialog);
  }

  static void SetRuntime(ReXApp& app) {
    app.runtime_ = std::make_unique<Runtime>(std::filesystem::path{});
    app.runtime_->set_imgui_drawer(app.imgui_drawer_.get());
  }

  static void SetWindow(ReXApp& app, std::unique_ptr<ui::Window> window,
                        std::unique_ptr<ui::ImmediateDrawer> drawer) {
    app.window_ = std::move(window);
    app.immediate_drawer_ = std::move(drawer);
  }

  static void SetupOverlays(ReXApp& app) {
    app.SetupOverlays(nullptr, app.immediate_drawer_.get());
  }

  static bool HasFpsCounter(const ReXApp& app) { return app.fps_counter_overlay_ != nullptr; }

  static bool HasAchievementsOverlay(const ReXApp& app) {
    return app.achievements_overlay_ != nullptr;
  }

  static void SetGraphics(ReXApp& app, std::unique_ptr<system::IGraphicsSystem> graphics) {
    app.config_.graphics = std::move(graphics);
  }

  static void ShutdownOverlays(ReXApp& app, input::InputSystem* input) {
    app.ShutdownOverlays(input);
  }

  static bool InstallBoundedClose(ReXApp& app, const BoundedCloseOptions& options,
                                  std::unique_ptr<CloseWatchdog> watchdog) {
    return app.InstallBoundedClose(options, std::move(watchdog));
  }

  static void SetHardExit(ReXApp& app, std::function<void(std::uint32_t)> hard_exit) {
    app.bounded_hard_exit_for_testing_ = std::move(hard_exit);
  }

  static void AddPlugin(ReXApp& app, std::unique_ptr<system::IModPlugin> plugin) {
    app.mod_plugins_.push_back(std::move(plugin));
  }

  static void PublishDeadlineOnly(ReXApp& app, std::chrono::steady_clock::time_point deadline) {
    app.close_deadline_ticks_.store(deadline.time_since_epoch().count());
  }

  static CloseWatchdog* Watchdog(ReXApp& app) { return app.close_watchdog_.get(); }

  static bool OnInitialize(ReXApp& app) { return app.OnInitialize(); }

  static std::uint32_t BoundedExitCode(const ReXApp& app) { return app.bounded_exit_code_.load(); }

  static std::string DescribeGuestStop(const system::GuestStopResult& result) {
    return ReXApp::DescribeGuestStop(result);
  }
};

}  // namespace rex

namespace {

using Access = rex::ReXAppTestAccess;

class TestContext final : public rex::ui::WindowedAppContext {
 public:
  int quit_count = 0;

 protected:
  void NotifyUILoopOfPendingFunctions() override {}
  void PlatformQuitFromUIThread() override { ++quit_count; }
};

class TestWindow final : public rex::ui::Window {
 public:
  explicit TestWindow(TestContext& context) : Window(context, "detached test", 1280, 720) {}
  ~TestWindow() override { EnterDestructor(); }

 protected:
  bool OpenImpl() override { return false; }
  void RequestCloseImpl() override {}
  std::unique_ptr<rex::ui::Surface> CreateSurfaceImpl(rex::ui::Surface::TypeFlags) override {
    return nullptr;
  }
  void RequestPaintImpl() override {}
};

class TestApp final : public rex::ReXApp {
 public:
  explicit TestApp(TestContext& context) : ReXApp(context, "detached test", {}) {}

  using ReXApp::BuiltinOverlay;
  using ReXApp::CloseBuiltinOverlay;
  using ReXApp::EnableBoundedClose;
  using ReXApp::imgui_drawer;
  using ReXApp::immediate_drawer;
  using ReXApp::IsOverlayInputCaptured;
  using ReXApp::OpenBuiltinOverlay;
  using ReXApp::runtime;

  void ShutdownOverlays() { ReXApp::ShutdownOverlays(); }

  bool accept_close = true;
  int achievements_created = 0;
  int shutdown_count = 0;
  int before_hard_exit_count = 0;

  // Close-order recording. The legacy tests rely on the final hook throwing to stop
  // before the process exit; bounded-close tests turn that off and inject the exit.
  bool throw_in_final_hook = true;
  bool throw_in_before_stop = false;
  bool throw_in_after_stop = false;
  std::vector<std::string> events;
  std::optional<std::chrono::steady_clock::time_point> before_stop_deadline;
  std::optional<std::chrono::steady_clock::time_point> after_stop_deadline;
  std::optional<rex::system::GuestStopResult> after_stop_result;
  bool armed_at_before_stop = false;
  bool reenter_close_in_before_stop = false;
  bool setup_environment_result = true;

 protected:
  bool OnWindowCloseRequested() override { return accept_close; }
  bool SetupEnvironment() override { return setup_environment_result; }
  bool SetupPresentation() override { return true; }
  std::optional<rex::PathConfig> OnFinalizePaths(const rex::PathConfig&,
                                                 std::function<void(rex::PathConfig)>) override {
    return std::nullopt;
  }
  void OnShutdown() override { ++shutdown_count; }
  std::unique_ptr<rex::ui::ImGuiDialog> CreateAchievementsOverlay() override;
  void OnBeforeGuestStop(std::chrono::steady_clock::time_point deadline) override {
    events.push_back("before_stop");
    before_stop_deadline = deadline;
    armed_at_before_stop = close_deadline().has_value();
    if (reenter_close_in_before_stop) {
      rex::ui::UIEvent nested;
      static_cast<rex::ui::WindowListener&>(*this).OnClosing(nested);
    }
    if (throw_in_before_stop) {
      throw std::runtime_error("before stop");
    }
  }
  void OnAfterGuestStop(const rex::system::GuestStopResult& result,
                        std::chrono::steady_clock::time_point deadline) override {
    events.push_back("after_stop");
    after_stop_result = result;
    after_stop_deadline = deadline;
    if (throw_in_after_stop) {
      throw std::runtime_error("after stop");
    }
  }
  void OnBeforeHardExit() override {
    ++before_hard_exit_count;
    events.push_back("final_hook");
    // Intercept the runtime path before process termination, including if a
    // regression accidentally routes the no-runtime fixture through it.
    if (throw_in_final_hook) {
      throw std::runtime_error("runtime hard exit reached");
    }
  }
};

// Stands in for an SDK graphics backend; none of its methods is reached.
class TestGraphics final : public rex::system::IGraphicsSystem {
 public:
  rex::X_STATUS SetupPresentation(rex::ui::WindowedAppContext*) override { return 0; }
  rex::X_STATUS SetupGuestGpu(rex::runtime::FunctionDispatcher*,
                              rex::system::KernelState*) override {
    return 0;
  }
  bool has_presentation() const override { return false; }
  void Shutdown() override {}
};

class TestDrawer final : public rex::ui::ImmediateDrawer {
 public:
  explicit TestDrawer(std::function<void()> on_destroy = {}) : on_destroy_(std::move(on_destroy)) {}
  ~TestDrawer() override {
    if (on_destroy_) {
      on_destroy_();
    }
  }

  std::unique_ptr<rex::ui::ImmediateTexture> CreateTexture(uint32_t, uint32_t,
                                                           rex::ui::ImmediateTextureFilter, bool,
                                                           const uint8_t*) override {
    return nullptr;
  }
  void BeginDrawBatch(const rex::ui::ImmediateDrawBatch&) override {}
  void Draw(const rex::ui::ImmediateDraw&) override {}
  void EndDrawBatch() override {}

 private:
  std::function<void()> on_destroy_;
};

class TestDialog final : public rex::ui::ImGuiDialog {
 public:
  explicit TestDialog(rex::ui::ImGuiDrawer* drawer, std::function<void()> on_destroy = {})
      : ImGuiDialog(drawer), on_destroy_(std::move(on_destroy)) {}
  ~TestDialog() override {
    if (on_destroy_) {
      on_destroy_();
    }
  }

 private:
  std::function<void()> on_destroy_;
};

std::unique_ptr<rex::ui::ImGuiDialog> TestApp::CreateAchievementsOverlay() {
  ++achievements_created;
  return std::make_unique<TestDialog>(imgui_drawer());
}

class TestInputDriver final : public rex::input::InputDriver {
 public:
  TestInputDriver() : InputDriver(nullptr, 0) {}
  bool IsActive() const { return is_active(); }

  rex::X_STATUS Setup() override { return 0; }
  void EnumerateDevices(std::vector<rex::input::DeviceInfo>&) override {}
  rex::X_RESULT GetDeviceState(rex::input::DeviceId, rex::input::X_INPUT_STATE*) override {
    return 0;
  }
  rex::X_RESULT GetDeviceCapabilities(rex::input::DeviceId, uint32_t,
                                      rex::input::X_INPUT_CAPABILITIES*) override {
    return 0;
  }
  rex::X_RESULT SetDeviceVibration(rex::input::DeviceId, rex::input::X_INPUT_VIBRATION*) override {
    return 0;
  }
  rex::X_RESULT GetDeviceKeystroke(rex::input::DeviceId, uint32_t,
                                   rex::input::X_INPUT_KEYSTROKE*) override {
    return 0;
  }
};

bool DispatchKey(rex::ui::VirtualKey key) {
  rex::ui::KeyEvent event(nullptr, key, 1, false, false, false, false, false);
  return rex::ui::ProcessKeyEvent(event);
}

}  // namespace

TEST_CASE("Detached overlays shut down safely before setup", "[ui][detached]") {
  TestContext context;
  TestApp app(context);
  app.ShutdownOverlays();
  app.ShutdownOverlays();
  app.InvokeOnDestroy();
  CHECK(app.imgui_drawer() == nullptr);
  CHECK(app.immediate_drawer() == nullptr);
  CHECK_FALSE(app.IsOverlayInputCaptured());
  CHECK(app.shutdown_count == 1);
}

TEST_CASE("Detached overlays release borrowed access before destruction", "[ui][detached]") {
  TestContext context;
  rex::input::InputSystem input(nullptr);
  auto driver = std::make_unique<TestInputDriver>();
  auto* driver_ptr = driver.get();
  input.AddDriver(std::move(driver));
  int callback_calls = 0;
  int bind_calls = 0;
  std::vector<std::string> destroyed;
  bool callback_cleared = false;
  bool runtime_drawer_cleared = false;
  bool binds_cleared = false;
  bool imgui_destroyed_before_drawer = false;
  TestApp app(context);
  Access::SetDrawers(app, std::make_unique<TestWindow>(context), std::make_unique<TestDrawer>([&] {
                       imgui_destroyed_before_drawer = app.imgui_drawer() == nullptr;
                       destroyed.push_back("drawer");
                     }));
  Access::SetRuntime(app);

  const std::array binds = {
      std::pair{"bind_debug_overlay", "F3"}, std::pair{"bind_console", "Backtick"},
      std::pair{"bind_settings", "F4"},      std::pair{"bind_mod_manager", "F1"},
      std::pair{"bind_achievements", "F7"},  std::pair{"bind_fps_counter", "F12"}};
  for (const auto& [name, key] : binds) {
    rex::ui::RegisterBind(name, key, "Detached test bind", [&] { ++bind_calls; });
    CHECK(DispatchKey(rex::ui::ParseVirtualKey(key)));
  }
  CHECK(bind_calls == 6);

  Access::SetOverlay(app, std::make_unique<TestDialog>(app.imgui_drawer(), [&] {
                       callback_cleared = driver_ptr->IsActive() && callback_calls == 1;
                       runtime_drawer_cleared = app.runtime()->imgui_drawer() == nullptr;
                       binds_cleared = true;
                       for (const auto& [name, key] : binds) {
                         binds_cleared &= !DispatchKey(rex::ui::ParseVirtualKey(key));
                       }
                       destroyed.push_back("dialog");
                     }));
  app.imgui_drawer()->GetIO().WantCaptureKeyboard = true;
  input.SetActiveCallback([&] {
    ++callback_calls;
    return !app.IsOverlayInputCaptured();
  });
  CHECK_FALSE(driver_ptr->IsActive());

  Access::ShutdownOverlays(app, &input);
  CHECK(callback_cleared);
  CHECK(runtime_drawer_cleared);
  CHECK(binds_cleared);
  CHECK(bind_calls == 6);
  CHECK(imgui_destroyed_before_drawer);
  CHECK(destroyed == std::vector<std::string>{"dialog", "drawer"});
  CHECK(app.imgui_drawer() == nullptr);
  CHECK(app.immediate_drawer() == nullptr);

  // A second call must not clear a callback installed by the next owner.
  input.SetActiveCallback([] { return false; });
  Access::ShutdownOverlays(app, &input);
  app.ShutdownOverlays();
  app.InvokeOnDestroy();
  CHECK_FALSE(driver_ptr->IsActive());
  CHECK(destroyed.size() == 2);
  for (const auto& [name, key] : binds) {
    rex::cvar::UnregisterFlag(name);
  }
}

TEST_CASE("Detached overlay capture includes mouse and keyboard", "[ui][detached]") {
  TestContext context;
  TestApp app(context);
  CHECK_FALSE(app.IsOverlayInputCaptured());
  Access::SetDrawers(app, std::make_unique<TestWindow>(context), std::make_unique<TestDrawer>());

  for (bool attached : {false, true}) {
    // A title-owned dialog exercises the same predicate as built-in overlays.
    auto dialog = attached ? std::make_unique<TestDialog>(app.imgui_drawer()) : nullptr;
    for (bool mouse : {false, true}) {
      for (bool keyboard : {false, true}) {
        CAPTURE(attached, mouse, keyboard);
        auto& io = app.imgui_drawer()->GetIO();
        io.WantCaptureMouse = mouse;
        io.WantCaptureKeyboard = keyboard;
        CHECK(app.IsOverlayInputCaptured() == (attached && (mouse || keyboard)));
      }
    }
  }
  // Capture flags can outlive the last dialog until the next ImGui frame.
  CHECK_FALSE(app.IsOverlayInputCaptured());
  app.ShutdownOverlays();
  CHECK_FALSE(app.IsOverlayInputCaptured());
}

TEST_CASE("ImGui drawer processes modifier down and up events across frames", "[ui][detached]") {
  TestContext context;
  TestWindow window(context);
  rex::ui::ImGuiDrawer drawer(&window, 64);
  auto& listener = static_cast<rex::ui::WindowInputListener&>(drawer);
  auto& io = drawer.GetIO();
  io.DisplaySize = ImVec2(1280, 720);
  REQUIRE(io.Fonts->Build());
  struct Modifier {
    rex::ui::VirtualKey key;
    ImGuiKey modifier;
    bool ImGuiIO::* state;
  };
  const Modifier modifiers[] = {
      {rex::ui::VirtualKey::kControl, ImGuiMod_Ctrl, &ImGuiIO::KeyCtrl},
      {rex::ui::VirtualKey::kShift, ImGuiMod_Shift, &ImGuiIO::KeyShift},
      {rex::ui::VirtualKey::kMenu, ImGuiMod_Alt, &ImGuiIO::KeyAlt},
      {rex::ui::VirtualKey::kLWin, ImGuiMod_Super, &ImGuiIO::KeySuper},
  };
  for (const auto& modifier : modifiers) {
    CAPTURE(modifier.modifier);
    for (bool down : {true, false}) {
      CAPTURE(down);
      rex::ui::KeyEvent event(&window, modifier.key, 1, false, false, false, false, false);
      if (down) {
        listener.OnKeyDown(event);
      } else {
        listener.OnKeyUp(event);
      }
      ImGui::NewFrame();
      CHECK(io.*modifier.state == down);
      CHECK(ImGui::IsKeyDown(modifier.modifier) == down);
      ImGui::EndFrame();
    }
  }
}

TEST_CASE("Detached no-runtime close quits normally", "[ui][detached]") {
  TestContext context;
  TestApp app(context);
  rex::ui::UIEvent event;
  auto& listener = static_cast<rex::ui::WindowListener&>(app);
  bool pending_ran = false;
  context.CallInUIThreadDeferred([&] { pending_ran = true; });

  REQUIRE_NOTHROW(listener.OnClosing(event));
  CHECK(context.HasQuitFromUIThread());
  CHECK(context.quit_count == 1);
  CHECK(pending_ran);
  CHECK(app.before_hard_exit_count == 0);
  CHECK(app.shutdown_count == 0);
  app.InvokeOnDestroy();
  CHECK(app.shutdown_count == 1);
}

TEST_CASE("Detached runtime close offers a final cleanup hook", "[ui][detached]") {
  TestContext context;
  TestApp app(context);
  Access::SetRuntime(app);
  rex::ui::UIEvent event;
  auto& listener = static_cast<rex::ui::WindowListener&>(app);

  app.accept_close = false;
  CHECK_FALSE(listener.OnCloseRequested(event));
  CHECK(app.before_hard_exit_count == 0);
  app.accept_close = true;
  CHECK(listener.OnCloseRequested(event));
  CHECK_THROWS_AS(listener.OnClosing(event), std::runtime_error);
  CHECK(app.before_hard_exit_count == 1);
  CHECK_FALSE(context.HasQuitFromUIThread());
  app.InvokeOnDestroy();
}

TEST_CASE("Presenter-backed close without a runtime keeps the hard exit", "[ui][detached]") {
  TestContext context;
  TestApp app(context);
  Access::SetGraphics(app, std::make_unique<TestGraphics>());
  rex::ui::UIEvent event;
  auto& listener = static_cast<rex::ui::WindowListener&>(app);

  // The hook throws just before the process exit, so reaching it proves the
  // runtime-less presenter-backed close did not take the ordinary quit path.
  CHECK_THROWS_AS(listener.OnClosing(event), std::runtime_error);
  CHECK(app.before_hard_exit_count == 1);
  CHECK_FALSE(context.HasQuitFromUIThread());
  CHECK(context.quit_count == 0);
}

TEST_CASE("Overlay setup re-arms shutdown after an early call", "[ui][detached]") {
  TestContext context;
  TestApp app(context);
  Access::SetWindow(app, std::make_unique<TestWindow>(context), std::make_unique<TestDrawer>());

  app.ShutdownOverlays();
  Access::SetupOverlays(app);
  REQUIRE(app.imgui_drawer() != nullptr);

  const std::array binds = {
      std::pair{"bind_debug_overlay", "F3"}, std::pair{"bind_console", "Backtick"},
      std::pair{"bind_settings", "F4"},      std::pair{"bind_mod_manager", "F1"},
      std::pair{"bind_achievements", "F7"},  std::pair{"bind_fps_counter", "F12"}};
  for (const auto& [name, key] : binds) {
    CHECK(DispatchKey(rex::ui::ParseVirtualKey(key)));
  }

  app.InvokeOnDestroy();
  CHECK(app.imgui_drawer() == nullptr);
  CHECK(app.immediate_drawer() == nullptr);
  for (const auto& [name, key] : binds) {
    CHECK_FALSE(DispatchKey(rex::ui::ParseVirtualKey(key)));
    rex::cvar::UnregisterFlag(name);
  }
  // F12 toggled the counter on; keep later tests on the default.
  CHECK(rex::cvar::GetFlagByName("show_fps_counter") == "true");
  rex::cvar::ResetToDefault("show_fps_counter");
}

TEST_CASE("Queued FPS counter work does not outlive overlay shutdown", "[ui][detached]") {
  TestContext context;
  auto app = std::make_unique<TestApp>(context);
  Access::SetWindow(*app, std::make_unique<TestWindow>(context), std::make_unique<TestDrawer>());
  Access::SetupOverlays(*app);
  CHECK_FALSE(Access::HasFpsCounter(*app));

  REQUIRE(rex::cvar::SetFlagByName("show_fps_counter", "true"));
  context.ExecutePendingFunctionsFromUIThread();
  CHECK(Access::HasFpsCounter(*app));

  // Queue a change, then tear the app down before the UI loop runs it.
  REQUIRE(rex::cvar::SetFlagByName("show_fps_counter", "false"));
  app->InvokeOnDestroy();
  CHECK_FALSE(Access::HasFpsCounter(*app));
  app.reset();
  context.ExecutePendingFunctionsFromUIThread();

  for (const char* name : {"bind_debug_overlay", "bind_console", "bind_settings",
                           "bind_mod_manager", "bind_achievements", "bind_fps_counter"}) {
    rex::cvar::UnregisterFlag(name);
  }
  rex::cvar::ResetToDefault("show_fps_counter");
}

TEST_CASE("Opening a built-in overlay leaves an open one alone", "[ui][detached]") {
  TestContext context;
  auto app = std::make_unique<TestApp>(context);
  app->OpenBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
  context.ExecutePendingFunctionsFromUIThread();
  CHECK(app->achievements_created == 0);

  Access::SetWindow(*app, std::make_unique<TestWindow>(context), std::make_unique<TestDrawer>());
  Access::SetupOverlays(*app);
  for (int i = 0; i < 2; ++i) {
    app->OpenBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
    context.ExecutePendingFunctionsFromUIThread();
    CHECK(Access::HasAchievementsOverlay(*app));
  }
  CHECK(app->achievements_created == 1);

  CHECK(DispatchKey(rex::ui::VirtualKey::kF7));
  CHECK_FALSE(Access::HasAchievementsOverlay(*app));

  app->OpenBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
  app->InvokeOnDestroy();
  app.reset();
  context.ExecutePendingFunctionsFromUIThread();

  for (const char* name : {"bind_debug_overlay", "bind_console", "bind_settings",
                           "bind_mod_manager", "bind_achievements", "bind_fps_counter"}) {
    rex::cvar::UnregisterFlag(name);
  }
}

TEST_CASE("Closing a built-in overlay follows earlier requests", "[ui][detached]") {
  TestContext context;
  auto app = std::make_unique<TestApp>(context);
  app->CloseBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
  context.ExecutePendingFunctionsFromUIThread();

  Access::SetWindow(*app, std::make_unique<TestWindow>(context), std::make_unique<TestDrawer>());
  Access::SetupOverlays(*app);
  app->CloseBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
  context.ExecutePendingFunctionsFromUIThread();
  CHECK_FALSE(Access::HasAchievementsOverlay(*app));

  app->OpenBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
  context.ExecutePendingFunctionsFromUIThread();
  CHECK(Access::HasAchievementsOverlay(*app));
  app->CloseBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
  context.ExecutePendingFunctionsFromUIThread();
  CHECK_FALSE(Access::HasAchievementsOverlay(*app));

  app->OpenBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
  context.ExecutePendingFunctionsFromUIThread();
  app->CloseBuiltinOverlay(TestApp::BuiltinOverlay::kAchievements);
  app->InvokeOnDestroy();
  app.reset();
  context.ExecutePendingFunctionsFromUIThread();

  for (const char* name : {"bind_debug_overlay", "bind_console", "bind_settings",
                           "bind_mod_manager", "bind_achievements", "bind_fps_counter"}) {
    rex::cvar::UnregisterFlag(name);
  }
}

TEST_CASE("Application bind defaults replace registered defaults", "[ui][keybinds]") {
  int calls = 0;
  rex::ui::SetBindDefault("bind_app_default_test", "F9");
  rex::ui::RegisterBind("bind_app_default_test", "F3", "App default test bind", [&] { ++calls; });

  CHECK(DispatchKey(rex::ui::VirtualKey::kF9));
  CHECK_FALSE(DispatchKey(rex::ui::VirtualKey::kF3));
  CHECK(calls == 1);
  const auto* info = rex::cvar::GetFlagInfo("bind_app_default_test");
  REQUIRE(info != nullptr);
  CHECK(info->default_value == "F9");
  CHECK_FALSE(rex::cvar::HasNonDefaultValue("bind_app_default_test"));

  // A saved key still wins over the application default.
  rex::cvar::SetFlagByName("bind_app_default_test", "F11");
  CHECK(DispatchKey(rex::ui::VirtualKey::kF11));
  CHECK(calls == 2);

  rex::ui::UnregisterBind("bind_app_default_test");
  rex::cvar::UnregisterFlag("bind_app_default_test");
}

namespace {

// Fake watchdog: injected clock and a recording terminate, so no test can end the process.
struct WatchdogFixture {
  std::mutex mutex;
  std::condition_variable cv;
  int calls = 0;
  std::uint32_t code = 0;
  std::int64_t fake_ticks = 0;

  std::unique_ptr<rex::CloseWatchdog> Make(std::shared_ptr<WatchdogFixture> self,
                                           std::uint32_t exit_code) {
    rex::CloseWatchdogTestOptions options;
    options.terminate = [self](std::uint32_t c) {
      std::lock_guard<std::mutex> lock(self->mutex);
      ++self->calls;
      self->code = c;
      self->cv.notify_all();
    };
    options.clock = [self] {
      std::lock_guard<std::mutex> lock(self->mutex);
      return std::chrono::steady_clock::time_point(std::chrono::nanoseconds(self->fake_ticks));
    };
    options.slice = std::chrono::milliseconds(1);
    return rex::CloseWatchdogInternal::Create(exit_code, options);
  }

  void SetNow(std::chrono::steady_clock::time_point t) {
    std::lock_guard<std::mutex> lock(mutex);
    fake_ticks = t.time_since_epoch().count();
  }

  int Calls() {
    std::lock_guard<std::mutex> lock(mutex);
    return calls;
  }

  bool WaitForCall() {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, std::chrono::seconds(30), [&] { return calls > 0; });
  }
};

class RecordingPlugin final : public rex::system::IModPlugin {
 public:
  explicit RecordingPlugin(std::vector<std::string>* events, bool throws = false)
      : events_(events), throws_(throws) {}
  void OnShutdown() override {
    events_->push_back("plugin_shutdown");
    if (throws_) {
      throw std::runtime_error("plugin shutdown");
    }
  }

 private:
  std::vector<std::string>* events_;
  bool throws_;
};

const rex::BoundedCloseOptions kBoundedOptions{std::chrono::milliseconds(10000),
                                               std::chrono::milliseconds(3000), 9};

// Destroys on a helper thread so a hang fails after a bounded wait instead of blocking the suite;
// on timeout the object is intentionally leaked with the stuck thread.
template <typename T>
bool DestroyWithin(std::unique_ptr<T> object) {
  auto done = std::make_shared<std::promise<void>>();
  auto finished = done->get_future();
  std::shared_ptr<T> owned(std::move(object));
  std::thread destroyer([owned = std::move(owned), done]() mutable {
    owned.reset();
    done->set_value();
  });
  if (finished.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
    destroyer.detach();
    return false;
  }
  destroyer.join();
  return true;
}

struct BoundedApp {
  TestContext context;
  TestApp app{context};
  std::shared_ptr<WatchdogFixture> watchdog_state = std::make_shared<WatchdogFixture>();
  std::vector<std::uint32_t> exit_codes;

  BoundedApp() {
    watchdog_state->SetNow(std::chrono::steady_clock::time_point{});
    REQUIRE(
        Access::InstallBoundedClose(app, kBoundedOptions, watchdog_state->Make(watchdog_state, 9)));
    Access::SetHardExit(app, [this](std::uint32_t code) { exit_codes.push_back(code); });
    app.throw_in_final_hook = false;
  }

  ~BoundedApp() {
    if (app.close_deadline() && watchdog_state->Calls() == 0) {
      watchdog_state->SetNow(std::chrono::steady_clock::time_point::max());
      watchdog_state->WaitForCall();
    }
  }
};

}  // namespace

TEST_CASE("Close without bounded close keeps the legacy order", "[ui][close]") {
  TestContext context;
  TestApp app(context);
  Access::SetRuntime(app);
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events));
  bool exit_called = false;
  Access::SetHardExit(app, [&](std::uint32_t) { exit_called = true; });
  rex::ui::UIEvent event;

  CHECK_FALSE(app.ArmCloseDeadline());
  CHECK_FALSE(app.close_deadline().has_value());
  CHECK_THROWS_AS(static_cast<rex::ui::WindowListener&>(app).OnClosing(event), std::runtime_error);
  CHECK(app.events == std::vector<std::string>{"plugin_shutdown", "final_hook"});
  CHECK_FALSE(exit_called);
  CHECK_FALSE(app.close_deadline().has_value());
}

TEST_CASE("Bounded close runs the callbacks in order under one deadline", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  Access::SetRuntime(app);
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events));
  rex::ui::UIEvent event;

  REQUIRE_NOTHROW(static_cast<rex::ui::WindowListener&>(app).OnClosing(event));
  CHECK(app.events ==
        std::vector<std::string>{"before_stop", "after_stop", "plugin_shutdown", "final_hook"});
  CHECK(app.armed_at_before_stop);
  REQUIRE(app.close_deadline().has_value());
  CHECK(app.before_stop_deadline == app.close_deadline());
  CHECK(app.after_stop_deadline == app.close_deadline());
  REQUIRE(app.after_stop_result.has_value());
  CHECK(app.after_stop_result->status == rex::system::GuestStopStatus::kStopped);
  CHECK(app.after_stop_result->parked_count == 0);
  CHECK(app.after_stop_result->unstarted_count == 0);
  CHECK(app.after_stop_result->stragglers.empty());
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{0});
  CHECK_FALSE(fx.context.HasQuitFromUIThread());
}

TEST_CASE("Bounded close ignores callback exceptions and still exits", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  Access::SetRuntime(app);
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events, true));
  app.throw_in_before_stop = true;
  app.throw_in_after_stop = true;
  app.throw_in_final_hook = true;
  rex::ui::UIEvent event;

  REQUIRE_NOTHROW(static_cast<rex::ui::WindowListener&>(app).OnClosing(event));
  CHECK(app.events ==
        std::vector<std::string>{"before_stop", "after_stop", "plugin_shutdown", "final_hook"});
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{0});
  CHECK(app.close_deadline().has_value());
}

TEST_CASE("Bounded close of a presenter-backed title without a runtime still stops",
          "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  Access::SetGraphics(app, std::make_unique<TestGraphics>());
  rex::ui::UIEvent event;

  REQUIRE_NOTHROW(static_cast<rex::ui::WindowListener&>(app).OnClosing(event));
  CHECK(app.events == std::vector<std::string>{"before_stop", "after_stop", "final_hook"});
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{0});
}

TEST_CASE("Bounded close keeps the detached no-runtime normal unwind", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events));
  rex::ui::UIEvent event;

  REQUIRE_NOTHROW(static_cast<rex::ui::WindowListener&>(app).OnClosing(event));
  CHECK(app.events == std::vector<std::string>{"plugin_shutdown"});
  CHECK(fx.context.quit_count == 1);
  CHECK(fx.exit_codes.empty());
  CHECK(app.close_deadline().has_value());
}

TEST_CASE("ArmCloseDeadline is one-shot and never moves the deadline", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  CHECK_FALSE(app.close_deadline().has_value());

  const auto before = std::chrono::steady_clock::now();
  REQUIRE(app.ArmCloseDeadline());
  const auto after = std::chrono::steady_clock::now();
  const auto first = app.close_deadline();
  REQUIRE(first.has_value());
  CHECK(*first >= before + kBoundedOptions.total_timeout);
  CHECK(*first <= after + kBoundedOptions.total_timeout);

  CHECK(app.ArmCloseDeadline());
  CHECK(app.close_deadline() == first);

  Access::SetRuntime(app);
  rex::ui::UIEvent event;
  static_cast<rex::ui::WindowListener&>(app).OnClosing(event);
  CHECK(app.close_deadline() == first);
  CHECK(app.before_stop_deadline == first);
}

TEST_CASE("Concurrent ArmCloseDeadline calls agree on one deadline", "[ui][close]") {
  // Callers hold the fixture, so a timeout cannot destroy what a late caller still touches.
  auto fixture = std::make_shared<BoundedApp>();
  auto& app = fixture->app;
  constexpr int kThreads = 8;
  struct Shared {
    std::mutex mutex;
    std::condition_variable cv;
    int done = 0;
    int armed = 0;
    std::vector<std::optional<std::chrono::steady_clock::time_point>> seen =
        std::vector<std::optional<std::chrono::steady_clock::time_point>>(kThreads);
  };
  auto shared = std::make_shared<Shared>();
  auto ready = std::make_shared<std::latch>(kThreads);
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([fixture, shared, ready, i] {
      auto& app = fixture->app;
      ready->arrive_and_wait();
      const bool ok = app.ArmCloseDeadline();
      const auto deadline = app.close_deadline();
      std::lock_guard<std::mutex> lock(shared->mutex);
      shared->armed += ok ? 1 : 0;
      shared->seen[i] = deadline;
      ++shared->done;
      shared->cv.notify_all();
    });
  }
  bool finished;
  {
    std::unique_lock<std::mutex> lock(shared->mutex);
    finished = shared->cv.wait_for(lock, std::chrono::seconds(30),
                                   [&] { return shared->done == kThreads; });
  }
  if (!finished) {
    for (auto& t : threads) {
      t.detach();
    }
    FAIL("ArmCloseDeadline callers did not finish");
  }
  for (auto& t : threads) {
    t.join();
  }
  CHECK(shared->armed == kThreads);
  for (const auto& deadline : shared->seen) {
    REQUIRE(deadline.has_value());
    CHECK(deadline == app.close_deadline());
  }
  CHECK(Access::Watchdog(app)->armed());
}

TEST_CASE("A later ArmCloseDeadline arms the watchdog when the publisher has not", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  const auto published = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  Access::PublishDeadlineOnly(app, published);
  REQUIRE(app.close_deadline() == published);
  CHECK_FALSE(Access::Watchdog(app)->armed());

  REQUIRE(app.ArmCloseDeadline());
  CHECK(Access::Watchdog(app)->armed());
  CHECK(app.close_deadline() == published);
  fx.watchdog_state->SetNow(published - std::chrono::nanoseconds(1));
  CHECK(fx.watchdog_state->Calls() == 0);
  fx.watchdog_state->SetNow(published);
  REQUIRE(fx.watchdog_state->WaitForCall());
}

TEST_CASE("Bounded close runs once however it is entered", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  Access::SetRuntime(app);
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events));
  app.reenter_close_in_before_stop = true;
  rex::ui::UIEvent event;
  auto& listener = static_cast<rex::ui::WindowListener&>(app);

  REQUIRE_NOTHROW(listener.OnClosing(event));
  CHECK(app.events ==
        std::vector<std::string>{"before_stop", "after_stop", "plugin_shutdown", "final_hook"});
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{0});

  listener.OnClosing(event);
  CHECK(app.events.size() == 4);
  CHECK(fx.exit_codes.size() == 1);
}

TEST_CASE("OnDestroy with a live runtime runs the bounded sequence", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  Access::SetRuntime(app);
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events));

  app.InvokeOnDestroy();
  CHECK(app.events ==
        std::vector<std::string>{"before_stop", "after_stop", "plugin_shutdown", "final_hook"});
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{0});
  CHECK(app.shutdown_count == 0);
}

TEST_CASE("OnDestroy after a finished bounded close tears down normally", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  rex::ui::UIEvent event;
  static_cast<rex::ui::WindowListener&>(app).OnClosing(event);
  app.InvokeOnDestroy();
  CHECK(app.shutdown_count == 1);
  CHECK(app.events.empty());
  CHECK(fx.exit_codes.empty());
}

TEST_CASE("A throwing plugin does not skip the other plugins", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  Access::SetRuntime(app);
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events, true));
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events));
  rex::ui::UIEvent event;

  REQUIRE_NOTHROW(static_cast<rex::ui::WindowListener&>(app).OnClosing(event));
  CHECK(app.events == std::vector<std::string>{"before_stop", "after_stop", "plugin_shutdown",
                                               "plugin_shutdown", "final_hook"});
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{0});
}

TEST_CASE("The final close line states the real stop status", "[ui][close]") {
  rex::system::GuestStopResult result;
  result.status = rex::system::GuestStopStatus::kIncomplete;
  result.parked_count = 3;
  result.exited_count = 2;
  result.unstarted_count = 1;
  result.stragglers.resize(4);
  const std::string text = Access::DescribeGuestStop(result);
  CHECK(text.find("incomplete") != std::string::npos);
  CHECK(text.find("parked=3 exited=2 unstarted=1 stragglers=4") != std::string::npos);
  CHECK(text.find("stopped") == std::string::npos);

  result.status = rex::system::GuestStopStatus::kUnknown;
  CHECK(Access::DescribeGuestStop(result).find("unknown") != std::string::npos);
  result.status = rex::system::GuestStopStatus::kStopped;
  CHECK(Access::DescribeGuestStop(result).find("Guest stop stopped") != std::string::npos);
}

TEST_CASE("The armed deadline drives the watchdog", "[ui][close]") {
  BoundedApp fx;
  CHECK(fx.watchdog_state->Calls() == 0);
  REQUIRE(fx.app.ArmCloseDeadline());
  const auto deadline = *fx.app.close_deadline();
  fx.watchdog_state->SetNow(deadline - std::chrono::nanoseconds(1));
  CHECK(fx.watchdog_state->Calls() == 0);
  fx.watchdog_state->SetNow(deadline);
  REQUIRE(fx.watchdog_state->WaitForCall());
  CHECK(fx.watchdog_state->code == 9);
}

TEST_CASE("EnableBoundedClose rejects invalid options and double enable", "[ui][close]") {
  using std::chrono::hours;
  using std::chrono::milliseconds;
  struct Holder {
    TestContext context;
    TestApp app{context};
  };
  auto holder = std::make_unique<Holder>();
  auto& app = holder->app;
  CHECK_FALSE(app.EnableBoundedClose({milliseconds(0), milliseconds(100), 1}));
  CHECK_FALSE(app.EnableBoundedClose({milliseconds(-5), milliseconds(100), 1}));
  CHECK_FALSE(app.EnableBoundedClose({milliseconds(1000), milliseconds(0), 1}));
  CHECK_FALSE(app.EnableBoundedClose({milliseconds(1000), milliseconds(-1), 1}));
  CHECK_FALSE(app.EnableBoundedClose({hours(25), milliseconds(100), 1}));
  CHECK_FALSE(app.EnableBoundedClose({milliseconds(1000), hours(25), 1}));
  CHECK_FALSE(app.ArmCloseDeadline());
  CHECK_FALSE(app.close_deadline().has_value());

  REQUIRE(app.EnableBoundedClose({milliseconds(1000), milliseconds(500), 1}));
  CHECK_FALSE(app.EnableBoundedClose({milliseconds(2000), milliseconds(500), 1}));
  CHECK_FALSE(Access::InstallBoundedClose(app, kBoundedOptions, nullptr));
  CHECK(DestroyWithin(std::move(holder)));
}

TEST_CASE("A no-runtime close does not suppress the stop steps for a later runtime",
          "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  Access::AddPlugin(app, std::make_unique<RecordingPlugin>(&app.events));
  rex::ui::UIEvent event;
  auto& listener = static_cast<rex::ui::WindowListener&>(app);

  listener.OnClosing(event);
  CHECK(app.events == std::vector<std::string>{"plugin_shutdown"});
  CHECK(fx.exit_codes.empty());

  Access::SetRuntime(app);
  app.InvokeOnDestroy();
  CHECK(app.events ==
        std::vector<std::string>{"plugin_shutdown", "before_stop", "after_stop", "final_hook"});
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{0});
}

TEST_CASE("A start that succeeds leaves the close unarmed with exit code 0", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  app.setup_environment_result = true;

  REQUIRE(Access::OnInitialize(app));
  CHECK_FALSE(app.close_deadline().has_value());
  CHECK(Access::BoundedExitCode(app) == 0);

  Access::SetRuntime(app);
  rex::ui::UIEvent event;
  static_cast<rex::ui::WindowListener&>(app).OnClosing(event);
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{0});
}

TEST_CASE("A start failure that ends in quit arms and exits with failure", "[ui][close]") {
  BoundedApp fx;
  auto& app = fx.app;
  app.setup_environment_result = false;

  CHECK_FALSE(Access::OnInitialize(app));
  CHECK(app.close_deadline().has_value());
  CHECK(Access::BoundedExitCode(app) == static_cast<std::uint32_t>(EXIT_FAILURE));

  Access::SetRuntime(app);
  app.InvokeOnDestroy();
  CHECK(fx.exit_codes == std::vector<std::uint32_t>{static_cast<std::uint32_t>(EXIT_FAILURE)});
}
