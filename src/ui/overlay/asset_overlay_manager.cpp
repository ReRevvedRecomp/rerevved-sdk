

/**
 * @file        ui/overlay/asset_overlay_manager.cpp
 * @brief       Profile-local asset-overlay loadout manager
 */

#include <rex/ui/overlay/asset_overlay_manager.h>

#include <algorithm>
#include <cstdio>

#include <imgui.h>

#include <rex/runtime.h>
#include <rex/ui/overlay/window_chrome.h>

namespace rex::ui {
namespace {

constexpr ImVec4 kHeaderText{0.60f, 0.85f, 1.00f, 1.00f};
constexpr ImVec4 kMutedText{0.60f, 0.62f, 0.66f, 1.00f};
constexpr ImVec4 kErrorText{1.00f, 0.82f, 0.30f, 1.00f};

AssetOverlayLoadoutSource RuntimeAssetSource(rex::Runtime* runtime) {
  AssetOverlayLoadoutSource source;
  source.title = "Asset Overrides";
  source.noun = "asset overrides";
  source.kind = "asset overlay";
  source.order_file = "asset_order.txt";
  if (!runtime) {
    return source;
  }
  source.catalog = [runtime]() -> const rex::system::AssetOverlayCatalog& {
    return runtime->asset_overlay_catalog();
  };
  source.order_ids = [runtime]() { return runtime->asset_order_ids(); };
  source.validate = [runtime](std::span<const std::string> ids) {
    return runtime->ValidateAssetOverlayLoadout(ids);
  };
  source.apply = [runtime](std::span<const std::string> ids, bool replace_invalid_current) {
    return runtime->ApplyAssetOverlayLoadout(ids, replace_invalid_current);
  };
  source.rescan = [runtime]() { runtime->RescanAssetOverlayCatalog(); };
  source.diagnostics = [runtime]() { return runtime->asset_loadout_diagnostics(); };
  source.file_exists = [runtime]() { return runtime->asset_order_file_exists(); };
  source.file_invalid = [runtime]() { return runtime->asset_order_file_invalid(); };
  source.restart_required = [runtime]() { return runtime->asset_overlay_restart_required(); };
  return source;
}

}  // namespace

AssetOverlayManagerPane::AssetOverlayManagerPane(rex::Runtime* runtime,
                                                 std::function<void()> close_callback)
    : AssetOverlayManagerPane(RuntimeAssetSource(runtime), std::move(close_callback)) {}

AssetOverlayManagerPane::AssetOverlayManagerPane(AssetOverlayLoadoutSource source,
                                                 std::function<void()> close_callback)
    : source_(std::move(source)), close_callback_(std::move(close_callback)) {
  // The ID suffix keeps this pane's modals apart from every other pane's and the
  // Gameplay section's, whatever their visible titles.
  char suffix[32];
  std::snprintf(suffix, sizeof(suffix), "##pane-%p", static_cast<const void*>(this));
  discard_title_ = "Discard " + source_.kind + " changes?" + suffix;
  replace_title_ = "Replace invalid " + source_.order_file + "?" + suffix;
  if (source_.catalog) {
    saved_ids_ = source_.order_ids();
    staged_ids_ = saved_ids_;
  }
}

void AssetOverlayManagerPane::SyncSaved() {
  if (!source_.catalog) {
    return;
  }
  auto saved = source_.order_ids();
  if (saved == saved_ids_) {
    return;
  }
  if (staged_ids_ == saved_ids_) {
    staged_ids_ = saved;
  }
  saved_ids_ = std::move(saved);
}

AssetOverlayManagerPane::~AssetOverlayManagerPane() = default;

bool AssetOverlayManagerPane::IsDirty() const {
  return source_.catalog && staged_ids_ != source_.order_ids();
}

void AssetOverlayManagerPane::ClearStatus() {
  status_message_.clear();
  replacement_popup_ = false;
}

bool AssetOverlayManagerPane::RequestClose() {
  if (!IsDirty()) {
    return true;
  }
  discard_popup_ = true;
  return false;
}

void AssetOverlayManagerPane::ApplyStaged(bool replace_invalid_current) {
  if (!source_.catalog) {
    return;
  }
  const auto result = source_.apply(staged_ids_, replace_invalid_current);
  if (result.status == rex::system::AssetOverlayLoadoutApplyStatus::kInvalidCurrent) {
    replacement_popup_ = true;
    return;
  }
  if (result.succeeded()) {
    SyncSaved();
    status_message_.clear();
    return;
  }
  status_message_ = result.diagnostics.empty() ? "Could not save the " + source_.kind + " loadout."
                                               : result.diagnostics.front().message;
}

void AssetOverlayManagerPane::DrawDiscardPopup(const Style& style) {
  const bool was_open = ImGui::IsPopupOpen(discard_title_.c_str());
  if (discard_popup_) {
    ImGui::OpenPopup(discard_title_.c_str());
  }
  if (!ImGui::BeginPopupModal(discard_title_.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    return;
  }
  if (was_open && OverlayPadBackPressed()) {
    discard_popup_ = false;
    ImGui::CloseCurrentPopup();
  }
  ImGui::TextWrapped("Discard %s enable and priority changes?", source_.kind.c_str());
  if (OverlayButton(style, "Discard")) {
    staged_ids_ = source_.catalog ? source_.order_ids() : std::vector<std::string>{};
    discard_popup_ = false;
    ImGui::CloseCurrentPopup();
    if (close_callback_) {
      close_callback_();
    }
  }
  ImGui::SameLine();
  if (OverlayButton(style, "Keep editing")) {
    discard_popup_ = false;
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndPopup();
}

void AssetOverlayManagerPane::DrawReplacementPopup(const Style& style) {
  const bool was_open = ImGui::IsPopupOpen(replace_title_.c_str());
  if (replacement_popup_) {
    ImGui::OpenPopup(replace_title_.c_str());
  }
  if (!ImGui::BeginPopupModal(replace_title_.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    return;
  }
  if (was_open && OverlayPadBackPressed()) {
    replacement_popup_ = false;
    ImGui::CloseCurrentPopup();
  }
  ImGui::TextWrapped("The current %s loadout has errors. Replace it with the selected packs?",
                     source_.kind.c_str());
  if (OverlayButton(style, "Replace and save")) {
    replacement_popup_ = false;
    ImGui::CloseCurrentPopup();
    ApplyStaged(true);
  }
  ImGui::SameLine();
  if (OverlayButton(style, "Keep current file")) {
    replacement_popup_ = false;
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndPopup();
}

bool AssetOverlayManagerPane::CanSave() const {
  return source_.catalog && (IsDirty() || !source_.file_exists() || source_.file_invalid()) &&
         source_.validate(staged_ids_).IsValid();
}

void AssetOverlayManagerPane::Save() {
  if (!source_.catalog) {
    return;
  }
  if (source_.file_invalid()) {
    replacement_popup_ = true;
  } else {
    ApplyStaged(false);
  }
}

LoadoutStatus AssetOverlayManagerPane::Status() const {
  if (!status_message_.empty()) {
    return {LoadoutStatusKind::kSaveFailed, status_message_};
  }
  if (source_.catalog && !source_.validate(staged_ids_).IsValid()) {
    return {IsDirty() ? LoadoutStatusKind::kValidationError : LoadoutStatusKind::kStandingError,
            "Fix errors before saving."};
  }
  if (IsDirty()) {
    return {LoadoutStatusKind::kUnsaved, "Unsaved changes"};
  }
  if (source_.catalog && source_.restart_required()) {
    return {LoadoutStatusKind::kRestartRequired, "Restart required for saved changes."};
  }
  return {};
}

void AssetOverlayManagerPane::DrawContents(const Style& style) {
  DrawList(style, false);
  DrawFooter(style);
}

void AssetOverlayManagerPane::DrawList(const Style& style, bool as_section) {
  const auto* catalog = source_.catalog ? &source_.catalog() : nullptr;
  const auto staged =
      source_.catalog ? source_.validate(staged_ids_) : rex::system::AssetOverlayLoadoutSelection{};
  const float footer_height =
      ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y + 16.0f;
  const auto begin_list = [&](const char* id) {
    if (!as_section) {
      ImGui::BeginChild(id, ImVec2(0.0f, -footer_height), ImGuiChildFlags_NavFlattened);
    }
  };
  const auto end_list = [&]() {
    if (!as_section) {
      ImGui::EndChild();
    }
  };

  if (editing_priority_) {
    ImGui::PushStyleColor(ImGuiCol_Text, kHeaderText);
    ImGui::Text("Priority order");
    ImGui::PopStyleColor();
    ImGui::TextColored(kMutedText, "Top = highest priority.");
  } else {
    ImGui::PushStyleColor(ImGuiCol_Text, kHeaderText);
    ImGui::Text("%zu installed | %zu enabled", catalog ? catalog->packages.size() : 0,
                staged_ids_.size());
    ImGui::PopStyleColor();
    ImGui::TextColored(kMutedText, "Enable or disable %s, then save changes.",
                       source_.noun.c_str());
    if (source_.catalog && OverlayButton(style, "Rescan")) {
      source_.rescan();
      SyncSaved();
      ClearStatus();
    }
    if (source_.catalog) {
      ImGui::SameLine();
      if (OverlayButton(style, "Edit Order")) {
        editing_priority_ = true;
      }
    }
    ImGui::Separator();
  }

  if (editing_priority_) {
    begin_list("##assetpriority");
    if (staged_ids_.empty()) {
      ImGui::TextDisabled("No enabled %s.", source_.noun.c_str());
    }
    for (size_t order = 0; order < staged_ids_.size(); ++order) {
      const auto& id = staged_ids_[order];
      const auto* package = catalog ? catalog->Find(id) : nullptr;
      ImGui::PushID(static_cast<int>(order));
      ImGui::Text("%zu. %s", order + 1, package ? package->display_name.c_str() : id.c_str());
      const float controls_width = ImGui::GetFrameHeight() * 2.0f + ImGui::GetStyle().ItemSpacing.x;
      const float available_width = ImGui::GetContentRegionAvail().x;
      const float controls_x = ImGui::GetCursorPosX() + available_width - controls_width;
      ImGui::SameLine(controls_x);
      if (order > 0) {
        if (ImGui::ArrowButton("##up", ImGuiDir_Up)) {
          std::swap(staged_ids_[order], staged_ids_[order - 1]);
          ClearStatus();
        }
      } else {
        ImGui::BeginDisabled();
        ImGui::ArrowButton("##up", ImGuiDir_Up);
        ImGui::EndDisabled();
      }
      ImGui::SameLine();
      if (order + 1 < staged_ids_.size()) {
        if (ImGui::ArrowButton("##down", ImGuiDir_Down)) {
          std::swap(staged_ids_[order], staged_ids_[order + 1]);
          ClearStatus();
        }
      } else {
        ImGui::BeginDisabled();
        ImGui::ArrowButton("##down", ImGuiDir_Down);
        ImGui::EndDisabled();
      }
      ImGui::Separator();
      ImGui::PopID();
    }
    end_list();
  } else {
    begin_list("##assetlist");
    if (!staged.IsValid()) {
      ImGui::TextColored(kErrorText, "Selected loadout has errors:");
      for (const auto& diagnostic : staged.diagnostics) {
        ImGui::TextWrapped("- %s", diagnostic.message.c_str());
      }
      ImGui::Separator();
    }
    const auto current_diagnostics =
        source_.catalog ? source_.diagnostics()
                        : std::vector<rex::system::AssetOverlayLoadoutDiagnostic>{};
    if (!current_diagnostics.empty()) {
      ImGui::TextColored(kErrorText, "Current %s has errors:", source_.order_file.c_str());
      for (const auto& diagnostic : current_diagnostics) {
        ImGui::TextWrapped("- %s", diagnostic.message.c_str());
      }
      ImGui::Separator();
    }
    if (catalog) {
      std::vector<const rex::system::AssetOverlayPackage*> packages;
      for (const auto& package : catalog->packages) {
        packages.push_back(&package);
      }
      std::sort(packages.begin(), packages.end(), [](const auto* left, const auto* right) {
        if (left->display_name != right->display_name) {
          return left->display_name < right->display_name;
        }
        return left->folder_name < right->folder_name;
      });
      for (const auto* package : packages) {
        bool enabled =
            std::find(staged_ids_.begin(), staged_ids_.end(), package->id) != staged_ids_.end();
        ImGui::PushID(package->id.c_str());
        if (ImGui::Checkbox("##enabled", &enabled)) {
          if (enabled) {
            staged_ids_.push_back(package->id);
          } else {
            staged_ids_.erase(std::remove(staged_ids_.begin(), staged_ids_.end(), package->id),
                              staged_ids_.end());
          }
          ClearStatus();
        }
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::Text("%s", package->display_name.c_str());
        if (!package->version.empty()) {
          ImGui::SameLine();
          ImGui::TextColored(kMutedText, "v%s", package->version.c_str());
        }
        if (!package->author.empty()) {
          ImGui::SameLine();
          ImGui::TextColored(kMutedText, "Author: %s", package->author.c_str());
        }
        for (const auto& diagnostic : package->diagnostics) {
          ImGui::TextWrapped("%s", diagnostic.message.c_str());
        }
        if (!package->description.empty()) {
          ImGui::TextWrapped("%s", package->description.c_str());
        }
        ImGui::EndGroup();
        ImGui::Separator();
        ImGui::PopID();
      }
    }
    end_list();
  }
}

void AssetOverlayManagerPane::DrawFooter(const Style& style) {
  ImGui::Separator();
  const bool can_save = CanSave();
  if (editing_priority_) {
    if (OverlayButton(style, "Done")) {
      editing_priority_ = false;
    }
    ImGui::SameLine();
  }
  if (!can_save) {
    ImGui::BeginDisabled();
  }
  if (OverlayButton(style, "Save changes")) {
    Save();
  }
  if (!can_save) {
    ImGui::EndDisabled();
  }
  const LoadoutStatus status = Status();
  if (status.kind != LoadoutStatusKind::kNone) {
    ImGui::SameLine();
    ImGui::TextColored(status.kind == LoadoutStatusKind::kUnsaved ? kMutedText : kErrorText, "%s",
                       status.text.c_str());
  }
}

void AssetOverlayManagerPane::DrawPopups(const Style& style) {
  DrawDiscardPopup(style);
  DrawReplacementPopup(style);
}

}  // namespace rex::ui
