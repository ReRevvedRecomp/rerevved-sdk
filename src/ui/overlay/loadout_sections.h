/**
 * @file        ui/overlay/loadout_sections.h
 *
 * @brief       Status ranking and save selection across the Mods tab sections.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include <rex/ui/overlay/asset_overlay_manager.h>

namespace rex::ui::loadout_sections {

struct SaveState {
  bool dirty = false;
  bool can_save = false;
};

// Sections one Save changes press visits, in section order. With unsaved edits
// anywhere only edited sections save; otherwise every section that can save does,
// which writes a missing order file or replaces an invalid one.
inline std::vector<size_t> SectionsToSave(std::span<const SaveState> sections) {
  bool any_dirty = false;
  for (const auto& section : sections) {
    any_dirty = any_dirty || section.dirty;
  }
  std::vector<size_t> result;
  for (size_t i = 0; i < sections.size(); ++i) {
    if (sections[i].can_save && (!any_dirty || sections[i].dirty)) {
      result.push_back(i);
    }
  }
  return result;
}

// Pops the next queued section unless a question is open; the dialog clears the
// queue whenever a close is requested or a discard is accepted.
inline std::optional<size_t> TakeNextSave(std::vector<size_t>& pending, bool prompt_open) {
  if (prompt_open || pending.empty()) {
    return std::nullopt;
  }
  const size_t section = pending.front();
  pending.erase(pending.begin());
  return section;
}

// The most important status: save failure, validation error, standing diagnostic, unsaved, then
// restart required. Ties go to the earlier section.
inline const LoadoutStatus& PickStatus(std::span<const LoadoutStatus> sections) {
  static const LoadoutStatus kNone;
  const LoadoutStatus* best = &kNone;
  for (const auto& status : sections) {
    if (status.kind > best->kind) {
      best = &status;
    }
  }
  return *best;
}

}  // namespace rex::ui::loadout_sections
