#include <catch2/catch_test_macros.hpp>

#include <array>
#include <vector>

#include "ui/overlay/loadout_sections.h"

namespace ls = rex::ui::loadout_sections;
using rex::ui::LoadoutStatus;
using rex::ui::LoadoutStatusKind;
using Saves = std::vector<size_t>;

TEST_CASE("save visits only edited sections when any has edits", "[loadout_sections]") {
  const std::array<ls::SaveState, 2> gameplay_edited{{{true, true}, {false, true}}};
  CHECK(ls::SectionsToSave(gameplay_edited) == Saves{0});
  const std::array<ls::SaveState, 2> visuals_edited{{{false, true}, {true, true}}};
  CHECK(ls::SectionsToSave(visuals_edited) == Saves{1});
  const std::array<ls::SaveState, 2> both_edited{{{true, true}, {true, true}}};
  CHECK(ls::SectionsToSave(both_edited) == Saves{0, 1});
}

TEST_CASE("save skips an edited section that cannot save", "[loadout_sections]") {
  const std::array<ls::SaveState, 2> locked_gameplay{{{true, false}, {true, true}}};
  CHECK(ls::SectionsToSave(locked_gameplay) == Saves{1});
  const std::array<ls::SaveState, 2> only_blocked{{{true, false}, {false, true}}};
  CHECK(ls::SectionsToSave(only_blocked).empty());
}

TEST_CASE("save visits every savable section when nothing is edited", "[loadout_sections]") {
  const std::array<ls::SaveState, 2> missing_files{{{false, true}, {false, true}}};
  CHECK(ls::SectionsToSave(missing_files) == Saves{0, 1});
  const std::array<ls::SaveState, 2> one_missing{{{false, false}, {false, true}}};
  CHECK(ls::SectionsToSave(one_missing) == Saves{1});
  const std::array<ls::SaveState, 2> none{{{false, false}, {false, false}}};
  CHECK(ls::SectionsToSave(none).empty());
}

TEST_CASE("status ranks save failure over validation over standing over unsaved over restart",
          "[loadout_sections]") {
  const LoadoutStatus none;
  const LoadoutStatus restart{LoadoutStatusKind::kRestartRequired, "restart"};
  const LoadoutStatus unsaved{LoadoutStatusKind::kUnsaved, "unsaved"};
  const LoadoutStatus standing{LoadoutStatusKind::kStandingError, "standing"};
  const LoadoutStatus validation{LoadoutStatusKind::kValidationError, "validation"};
  const LoadoutStatus failed{LoadoutStatusKind::kSaveFailed, "failed"};

  CHECK(ls::PickStatus(std::array{none, none}).kind == LoadoutStatusKind::kNone);
  CHECK(ls::PickStatus(std::array{none, restart}).text == "restart");
  CHECK(ls::PickStatus(std::array{restart, unsaved}).text == "unsaved");
  CHECK(ls::PickStatus(std::array{unsaved, standing}).text == "standing");
  CHECK(ls::PickStatus(std::array{standing, validation}).text == "validation");
  CHECK(ls::PickStatus(std::array{validation, failed}).text == "failed");
  CHECK(ls::PickStatus(std::array{failed, validation}).text == "failed");
}

TEST_CASE("status ties go to the earlier section", "[loadout_sections]") {
  const LoadoutStatus first{LoadoutStatusKind::kSaveFailed, "gameplay"};
  const LoadoutStatus second{LoadoutStatusKind::kSaveFailed, "visuals"};
  CHECK(ls::PickStatus(std::array{first, second}).text == "gameplay");
}

TEST_CASE("a visuals save failure shows over a standing gameplay diagnostic",
          "[loadout_sections]") {
  const LoadoutStatus locked_invalid{LoadoutStatusKind::kStandingError, "invalid loadout"};
  const LoadoutStatus assets{LoadoutStatusKind::kSaveFailed, "disk full"};
  CHECK(ls::PickStatus(std::array{locked_invalid, assets}).text == "disk full");
}

TEST_CASE("an invalid visuals selection outranks unsaved gameplay edits", "[loadout_sections]") {
  const LoadoutStatus mods{LoadoutStatusKind::kUnsaved, "Unsaved changes"};
  const LoadoutStatus assets{LoadoutStatusKind::kValidationError, "Fix errors before saving."};
  CHECK(ls::PickStatus(std::array{mods, assets}).text == "Fix errors before saving.");
}

TEST_CASE("queued saves wait for an open question and stop once cleared", "[loadout_sections]") {
  Saves pending{0, 1};
  CHECK_FALSE(ls::TakeNextSave(pending, true).has_value());
  CHECK(pending == Saves{0, 1});
  CHECK(ls::TakeNextSave(pending, false) == 0);
  CHECK(ls::TakeNextSave(pending, false) == 1);
  CHECK_FALSE(ls::TakeNextSave(pending, false).has_value());

  pending = {0, 1};
  CHECK(ls::TakeNextSave(pending, false) == 0);
  pending.clear();  // a close request or accepted discard
  CHECK_FALSE(ls::TakeNextSave(pending, false).has_value());
}
