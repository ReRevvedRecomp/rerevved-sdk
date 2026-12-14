/**
 * @file        rex/rex_app.h
 * @brief       ReXApp - base class for recompiled windowed applications
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <rex/close_watchdog.h>
#include <rex/image_info.h>
#include <rex/runtime.h>
#include <rex/system/guest_stop.h>
#include <rex/system/mod_plugin.h>
#include <rex/system/mod_catalog.h>
#include <rex/system/profile.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>
#include <rex/ui/overlay/debug_overlay.h>
#include <rex/ui/overlay/asset_overlay_manager.h>
#include <rex/ui/overlay/fps_counter_overlay.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>
#include <rex/ui/windowed_app.h>

namespace rex {

class LogCaptureSink;

namespace input {
class InputSystem;
}  // namespace input

/// Content path configuration, passed to OnConfigurePaths().
/// All paths start with sensible defaults derived from CLI args and cvars.
/// Subclasses may override any field before Runtime is constructed.
struct PathConfig {
  std::filesystem::path game_data_root;
  std::filesystem::path user_data_root;
  std::filesystem::path update_data_root;
  std::filesystem::path cache_root;
  std::filesystem::path metadata_root;
  std::filesystem::path config_path;
  // Shared base root (B). user_data_root remains the active root (P).
  std::filesystem::path base_user_data_root;
  // Empty denotes the established default environment.
  std::string profile_id;
};

struct BoundedCloseOptions {
  std::chrono::milliseconds total_timeout;
  std::chrono::milliseconds guest_stop_timeout;
  /// Keep within 0-255 for portability.
  std::uint32_t watchdog_exit_code;
};

namespace ui {
class AchievementNotificationDialog;
class ConsoleDialog;
class SettingsDialog;
struct SettingsLayout;
}  // namespace ui

/// Base class for recompiled Xbox 360 applications.
///
/// OnInitialize is a thin coordinator that runs four phases in order:
///
///   SetupEnvironment  -> paths, config, logging
///   SetupPresentation -> window, graphics presentation, ImGui drawer
///   OnFinalizePaths   -> hook for wizard-driven path resolution (sync or async)
///   ConstructRuntime  -> Runtime, guest GPU init, XEX load, rexcrt heap
///   LaunchModule      -> shader cache, PrepareModuleLaunch, background wait
///
/// Each phase is a protected virtual; consumers override selectively without
/// re-implementing the whole flow.
///
/// Subclass skeleton:
/// @code
///   // src/my_app_app.h (yours to customize)
///   class MyApp : public rex::ReXApp {
///   public:
///       using rex::ReXApp::ReXApp;
///       static std::unique_ptr<rex::ui::WindowedApp> Create(
///           rex::ui::WindowedAppContext& ctx) {
///         return std::unique_ptr<MyApp>(new MyApp(ctx, "my_app",
///             PPCImageConfig));
///       }
///       // Override hooks: OnPreSetup, OnPostSetup, OnCreateDialogs,
///       // OnConfigureFonts, OnFinalizePaths, etc.
///   };
///
///   // src/main.cpp
///   #include "generated/my_app_init.h"
///   #include "my_app_app.h"
///   REX_DEFINE_APP(my_app, MyApp::Create)
/// @endcode
class ReXApp : public ui::WindowedApp, public ui::WindowListener, public ui::WindowInputListener {
 public:
  ~ReXApp() override;

  /// Any thread, including a guest thread in a title hook; allocates, locks and logs nothing.
  /// One-shot; false when bounded close is not enabled. A title that quits the UI loop directly
  /// must call this first, since queued UI work drains before teardown.
  bool ArmCloseDeadline() noexcept;

  std::optional<std::chrono::steady_clock::time_point> close_deadline() const noexcept;

 protected:
  ReXApp(ui::WindowedAppContext& ctx, std::string_view name, PPCImageInfo ppc_info,
         std::string_view usage = "");

  // --- Virtual hooks for customization ---

  /// Called before Runtime::Setup(). Override to modify backend config.
  virtual void OnPreSetup(RuntimeConfig& config) {}

  /// Called before Runtime::LoadXexImage(). Override to modify xex image.
  virtual void OnLoadXexImage(std::string& xex_image) {}

  /// Called after runtime is fully initialized, before window creation.
  virtual void OnPostSetup() {}

  /// Called after ImGui drawer is created. Add custom dialogs here.
  virtual void OnCreateDialogs(ui::ImGuiDrawer* drawer) { (void)drawer; }

  /// Called before cleanup begins. Release custom resources here.
  virtual void OnShutdown() {}

  /// Called on the UI thread after close is accepted, mod plugins shut down and
  /// the title is terminated, immediately before the hard exit. Default does
  /// nothing. Straggler guest threads may still poll input, so only drain and
  /// release the title's own presentation resources here; do not call
  /// ShutdownOverlays. For asynchronous draining, first veto
  /// OnWindowCloseRequested and call window()->RequestClose() once ready.
  /// Not called when a detached title closes without a Runtime; that path quits
  /// the UI loop and ordinary teardown runs OnShutdown, ShutdownOverlays and
  /// OnDestroy.
  virtual void OnBeforeHardExit() {}

  /// Only with EnableBoundedClose. Runs on the UI thread with guest threads still running; an
  /// exception is logged and the close continues.
  virtual void OnBeforeGuestStop(std::chrono::steady_clock::time_point deadline) { (void)deadline; }

  /// Only with EnableBoundedClose. Runs on the UI thread after the park attempt. Parked threads
  /// keep their locks, so do not wait on them. An exception is logged and the close continues.
  virtual void OnAfterGuestStop(const system::GuestStopResult& result,
                                std::chrono::steady_clock::time_point deadline) {
    (void)result;
    (void)deadline;
  }

  /// Called after path defaults are computed, before Runtime is constructed.
  /// Override to adjust game/user/update data paths programmatically.
  virtual void OnConfigurePaths(PathConfig& paths) { (void)paths; }

  /// Returns the default base user-data root when no cvar override is set.
  virtual std::filesystem::path GetDefaultUserDataRoot() const;

  /// Supplies the title-specific facts used by an explicitly requested copy
  /// from the default environment. The SDK derives every generic allowlist
  /// path from these facts. Return nullopt when the title does not support the
  /// copy operation.
  virtual std::optional<system::ProfileCopySpecification> GetProfileCopySpecification() const {
    return std::nullopt;
  }

  /// Called after SetupPresentation returns (window and ImGui drawer are live)
  /// and before Runtime construction. Override to resolve paths from user
  /// input shown through an ImGui dialog.
  ///
  /// Return a PathConfig to continue initialization synchronously. Return
  /// std::nullopt and invoke `resume(path_config)` later (e.g. from a wizard
  /// completion handler) to continue asynchronously. `resume` must be called
  /// on the UI thread. Calling `resume` after the app has begun shutdown is
  /// a no-op.
  ///
  /// Default implementation returns `defaults` unchanged.
  virtual std::optional<PathConfig> OnFinalizePaths(const PathConfig& defaults,
                                                    std::function<void(PathConfig)> resume) {
    (void)resume;
    return defaults;
  }

  /// Called from the ImGui drawer's Initialize() after the default font is
  /// registered and before the atlas is built. Override to add additional
  /// fonts via AddFontFromMemoryTTF() or similar.
  virtual void OnConfigureFonts(ImFontAtlas* atlas) { (void)atlas; }

  /// Called from the ImGui drawer's Initialize() after the SDK defaults have
  /// been applied. `imgui_style` is the live global ImGuiStyle: patch fields,
  /// or call ImGui::StyleColorsDark(&imgui_style) first to start from a clean
  /// slate. `ui_style` carries the per-overlay colors that ImGuiStyle cannot
  /// express (achievements, toast, console, debug, settings).
  virtual void OnConfigureStyle(ImGuiStyle& imgui_style, ui::Style& ui_style) {
    (void)imgui_style;
    (void)ui_style;
  }

  /// Called each time the settings overlay opens. Fill `layout` with tabs,
  /// audience overrides and labels; leaving it empty keeps the category tree.
  virtual void OnConfigureSettings(ui::SettingsLayout& layout) { (void)layout; }

  /// On each mod manager opening, add sources to `tabs` after the Mods tab.
  virtual void OnConfigureModManager(std::vector<ui::AssetOverlayLoadoutSource>& tabs) {
    (void)tabs;
  }

  /// Called after the config is loaded and logging is up, immediately before
  /// the online startup settings freeze. Set session options such as
  /// `live_invite` here, for example after waiting for a chat client's join
  /// event; later changes take effect only after a restart.
  virtual void OnPreSystemLinkInit() {}

  /// Called after logging is initialized. Add log sinks here.
  virtual void OnPostInitLogging() {}

  /// Called after Runtime::LoadXexImage() succeeds. The XEX is loaded and
  /// mapped into guest memory but the module has not launched.
  /// Use this for data patches and recomp-specific achievement registration.
  virtual void OnPostLoadXexImage() {}

  /// Called immediately before the main guest thread is created.
  /// Everything is set up -- last chance to patch guest memory/code.
  virtual void OnPreLaunchModule() {}

  /// Called after the main guest thread is created but before it starts
  /// executing. The thread is suspended -- attach debuggers/monitors here.
  virtual void OnPostLaunchModule(system::XThread* thread) { (void)thread; }

  /// Called when the main guest thread exits. The runtime is still alive.
  /// Use for cleanup that depends on runtime resources.
  virtual void OnGuestThreadExit(system::XThread* thread) { (void)thread; }

  /// Detached overlay mode ("bring your own renderer"). Called once from
  /// SetupPresentation when the SDK has no graphics backend
  /// (config.graphics == nullptr, typically cleared in OnPreSetup) and the app
  /// renders the guest itself. Return a unique_ptr to a ui::ImmediateDrawer
  /// subclass that creates textures and submits via your renderer. ReXApp owns
  /// the returned drawer (stored in immediate_drawer_, torn down after
  /// imgui_drawer_).
  ///
  /// Construct the drawer presenter-less. REQUIRED CONTRACT: your CreateTexture
  /// override MUST return nullptr (never crash or assert) when its GPU device
  /// is not yet available, because the SDK uploads the ImGui font atlas lazily
  /// on the first Draw and the device may only come up later (e.g. in the guest
  /// D3D device-creation hook). NOTE: ImmediateDrawer::OnEnterPresenter() /
  /// OnLeavePresenter() are NOT invoked in detached mode (the SDK never calls
  /// SetPresenter with a non-null presenter on your drawer), so perform any
  /// per-renderer GPU init lazily (on first CreateTexture/Begin), not in
  /// OnEnterPresenter. You also own present timing / vsync / letterbox in this
  /// mode.
  ///
  /// See ui::AppUIDrawContext for the per-frame draw-context handoff. Default:
  /// no overlay (SDK presenter mode; this hook is never reached).
  virtual std::unique_ptr<ui::ImmediateDrawer> OnCreateImmediateDrawer() { return nullptr; }

  // --- Window event hooks (delivered on the UI thread) ---

  /// Logical (DPI-independent) client size changed.
  virtual void OnWindowResized(uint32_t logical_width, uint32_t logical_height) {
    (void)logical_width;
    (void)logical_height;
  }

  /// Physical pixel size changed. Use this to resize swap chains.
  virtual void OnWindowPixelSizeChanged(uint32_t pixel_width, uint32_t pixel_height) {
    (void)pixel_width;
    (void)pixel_height;
  }

  /// The user asked to close the window (close button, Alt+F4). Return false
  /// to veto and close later explicitly (window()->RequestClose()) after
  /// stopping guest threads and draining renderers. Default accepts; the
  /// window then closes and the app quits via the OnClosing path.
  virtual bool OnWindowCloseRequested() { return true; }

  virtual void OnWindowFocusChanged(bool focused) { (void)focused; }

  /// Display scale changed (window moved to a monitor with different DPI).
  /// scale is 1.0 at 96 DPI.
  virtual void OnDpiScaleChanged(float scale) { (void)scale; }

  virtual void OnWindowMinimized() {}
  virtual void OnWindowRestored() {}

  /// Creates the overlay toggled by bind_achievements. Override to replace the
  /// built-in achievement UI. Returning nullptr disables the overlay.
  virtual std::unique_ptr<ui::ImGuiDialog> CreateAchievementsOverlay();

  /// Creates the achievement notification UI. Override to replace the
  /// built-in toast renderer. Returning nullptr disables notifications.
  virtual std::unique_ptr<ui::AchievementNotificationDialog> CreateAchievementNotificationDialog();

  // --- Init phase methods (called in order from OnInitialize) ---

  /// Resolve path defaults, load config TOML, initialize logging.
  /// Populates `resolved_defaults_` with the PathConfig produced by
  /// OnConfigurePaths.
  virtual bool SetupEnvironment();

  /// Construct Runtime with the given paths, call runtime_->Setup, load the
  /// XEX image, initialize the rexcrt heap. Runs OnPostSetup at the end.
  virtual bool ConstructRuntime(const PathConfig& paths);

  /// Create the window, stand up graphics presentation, create the ImGui
  /// drawer, register overlay keybinds, run OnCreateDialogs.
  virtual bool SetupPresentation();

  /// Kick off the deferred module launch: shader storage init,
  /// PrepareModuleLaunch, main thread resume, background wait.
  virtual void LaunchModule();

  /// Opts in to the bounded close. Call during initialization, before guest code runs. Returns
  /// false and keeps the ordinary close when a timeout is not positive, it is already enabled, or
  /// the watchdog cannot be created.
  bool EnableBoundedClose(const BoundedCloseOptions& options);

  // --- Accessors for subclass use ---
  Runtime* runtime() const { return runtime_.get(); }
  ui::Window* window() const { return window_.get(); }
  ui::ImGuiDrawer* imgui_drawer() const { return imgui_drawer_.get(); }
  ui::ImmediateDrawer* immediate_drawer() const { return immediate_drawer_.get(); }
  system::AchievementManager& achievements() const;

  const std::filesystem::path& game_data_root() const { return game_data_root_; }
  const std::filesystem::path& base_user_data_root() const { return base_user_data_root_; }
  const std::filesystem::path& user_data_root() const { return user_data_root_; }
  const std::string& active_profile_id() const { return active_profile_id_; }
  const std::filesystem::path& update_data_root() const { return update_data_root_; }
  const std::filesystem::path& cache_root() const { return cache_root_; }
  const std::filesystem::path& metadata_root() const { return metadata_root_; }

  /// Set a callback that provides guest frame stats to the debug overlay and
  /// FPS counter. An empty provider restores the presenter's guest output
  /// refresh rate.
  void SetGuestFrameStats(ui::DebugOverlayDialog::FrameStatsProvider provider);

  enum class BuiltinOverlay { kSettings, kModManager, kAchievements };

  /// Any thread; queued to the UI thread, dropped before setup or after shutdown.
  void OpenBuiltinOverlay(BuiltinOverlay overlay);

  /// Any thread; queued to the UI thread. A mod manager with unsaved work may refuse.
  void CloseBuiltinOverlay(BuiltinOverlay overlay);

  /// Release overlay binds, runtime input/drawer references, SDK dialogs and
  /// both drawers. Safe to call again from OnDestroy, and re-armed by the next
  /// overlay setup. Call on the UI thread after stopping input polling and
  /// draining UI/GPU work, while the host device lives. Release title/mod-owned
  /// dialogs before calling this. Not for OnBeforeHardExit, where guest threads
  /// may still poll input.
  void ShutdownOverlays();

  /// Whether attached ImGui dialogs capture mouse or keyboard input. Used by
  /// the runtime input drivers' active callback; does not guarantee controller
  /// isolation or gate input paths that do not consult that callback.
  bool IsOverlayInputCaptured() const;

 private:
  friend struct ReXAppTestAccess;

  bool window_minimized_ = false;

  std::function<void(PathConfig)> MakeResumeCallback();
  void ShutdownModPlugins();
  bool InstallBoundedClose(const BoundedCloseOptions& options,
                           std::unique_ptr<CloseWatchdog> watchdog);
  void RunBoundedClose();
  // Records a failed start for the exit code and arms the deadline. Call only where the app has
  // decided to quit, never in a helper whose failure a caller can recover from.
  void NoteStartFailure() noexcept;
  void ShutdownModPluginsBounded();
  static std::string DescribeGuestStop(const system::GuestStopResult& result);
  void ShutdownOverlays(input::InputSystem* input_system);

  // Stand up the ImGui overlay stack (drawer, F3/Backtick/F4 binds, dialogs)
  // independently of how the presenter/drawer were obtained. `presenter` may be
  // null (detached mode).
  void SetupOverlays(ui::Presenter* presenter, ui::ImmediateDrawer* drawer);
  // The title provider when set, otherwise the overlay presenter's rate.
  ui::DebugOverlayDialog::FrameStatsProvider EffectiveFrameStatsProvider() const;
  // Creates or destroys the FPS counter to match show_fps_counter.
  void SyncFpsCounter();
  // Runs fn on the UI thread unless ShutdownOverlays runs first.
  void DeferWhileOverlaysAlive(std::function<void()> fn);
  // UI thread only; no-op if already in the target state or overlays are shut down.
  void CreateBuiltinOverlay(BuiltinOverlay overlay);
  void DestroyBuiltinOverlay(BuiltinOverlay overlay);

  // WindowedApp overrides
  bool OnInitialize() override;
  void OnDestroy() override;

  // WindowListener overrides
  void OnClosing(ui::UIEvent& e) override;
  bool OnCloseRequested(ui::UIEvent& e) override;
  void OnResize(ui::UISetupEvent& e) override;
  void OnDpiChanged(ui::UISetupEvent& e) override;
  void OnGotFocus(ui::UISetupEvent& e) override;
  void OnLostFocus(ui::UISetupEvent& e) override;
  void OnMinimized(ui::UIEvent& e) override;
  void OnRestored(ui::UIEvent& e) override;

  // Republishes the presented size to the graphics system; a minimized window
  // or an unknown size is 0x0.
  void PublishDisplaySurfaceSize(bool minimized);

  // WindowInputListener overrides
  void OnKeyDown(ui::KeyEvent& e) override;

  PPCImageInfo ppc_info_;
  PathConfig resolved_defaults_;
  RuntimeConfig config_;
  std::filesystem::path game_data_root_;
  std::filesystem::path base_user_data_root_;
  std::filesystem::path user_data_root_;
  std::string active_profile_id_;
  std::filesystem::path update_data_root_;
  std::filesystem::path cache_root_;
  std::filesystem::path metadata_root_;
  std::unique_ptr<Runtime> runtime_;
  std::unique_ptr<ui::Window> window_;
  std::thread module_thread_;
  std::atomic<bool> shutting_down_{false};
  // Written once before guest code runs; the flag publishes the rest.
  std::atomic<bool> bounded_close_enabled_{false};
  BoundedCloseOptions bounded_close_options_{};
  std::unique_ptr<CloseWatchdog> close_watchdog_;
  std::atomic<std::int64_t> close_deadline_ticks_{0};
  std::atomic<bool> bounded_stop_started_{false};
  // 0, or EXIT_FAILURE after a failed start; read only by the bounded hard exit.
  std::atomic<std::uint32_t> bounded_exit_code_{0};
  std::function<void(std::uint32_t)> bounded_hard_exit_for_testing_;
  std::unique_ptr<ui::ImmediateDrawer> immediate_drawer_;
  std::unique_ptr<ui::ImGuiDrawer> imgui_drawer_;
  bool overlays_shutdown_ = false;
  // Revoked by ShutdownOverlays so queued overlay work never runs afterwards.
  std::shared_ptr<int> overlay_lifetime_;

  // Built-in overlays
  std::shared_ptr<LogCaptureSink> log_sink_;
  std::unique_ptr<ui::DebugOverlayDialog> debug_overlay_;
  std::unique_ptr<ui::ConsoleDialog> console_overlay_;
  std::unique_ptr<ui::SettingsDialog> settings_overlay_;
  std::unique_ptr<ui::ImGuiDialog> achievements_overlay_;
  std::unique_ptr<ui::ImGuiDialog> mod_manager_overlay_;
  std::unique_ptr<ui::FpsCounterDialog> fps_counter_overlay_;
  // Draws rex::ui::PostNotification toasts.
  std::unique_ptr<ui::ImGuiDialog> notification_toast_;
  // Borrowed from the graphics system; null in detached mode.
  ui::Presenter* overlay_presenter_ = nullptr;
  std::shared_ptr<ui::AchievementNotificationDialog> achievement_notification_;
  uint64_t achievement_notification_listener_ = 0;
  ui::DebugOverlayDialog::FrameStatsProvider frame_stats_provider_;
  std::filesystem::path config_path_;

  // These values back the borrowed strings passed through ModHostContext.
  std::vector<system::ModPackage> mod_infos_;
  std::vector<std::string> mod_root_strings_;
  std::vector<std::unique_ptr<system::IModPlugin>> mod_plugins_;
  std::vector<std::string> mod_plugin_ids_;
};

}  // namespace rex
