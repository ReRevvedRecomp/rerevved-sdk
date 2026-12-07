/**
 ******************************************************************************
 * ReXGlue - High-level Xbox 360 game recompilation framework                 *
 ******************************************************************************
 * Copyright 2026 ReXGlue contributors                                        *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <catch2/catch_test_macros.hpp>

#include <limits>

#include <rex/graphics/diagnostic_util.h>

namespace rex::graphics::diagnostic {

TEST_CASE("Diagnostic fence readiness rejects removal and incomplete waits",
          "[graphics][diagnostic]") {
  CHECK_FALSE(IsFenceCompletionValueValid(std::numeric_limits<uint64_t>::max()));
  CHECK_FALSE(IsFenceWaitReady(std::numeric_limits<uint64_t>::max(), 7, true, true, true));
  CHECK_FALSE(IsFenceWaitReady(7, 7, false, true, true));
  CHECK_FALSE(IsFenceWaitReady(7, 7, true, false, true));
  CHECK_FALSE(IsFenceWaitReady(7, 7, true, true, false));
  CHECK(IsFenceWaitReady(7, 7, true, true, true));

  CHECK_FALSE(IsFenceFailureTerminal(false, false));
  CHECK(IsFenceFailureTerminal(true, false));
  CHECK(IsFenceFailureTerminal(false, true));
  CHECK(IsFenceFailureTerminal(true, true));

  CHECK_FALSE(CanReleaseSubmittedGpuResources(false, false));
  CHECK(CanReleaseSubmittedGpuResources(true, false));
  CHECK(CanReleaseSubmittedGpuResources(false, true));
  CHECK(CanReleaseSubmittedGpuResources(true, true));
}

TEST_CASE("Diagnostic device loss results are the DXGI stop codes", "[graphics][diagnostic]") {
  CHECK(IsDxgiDeviceLossResult(0x887A0005u));        // DXGI_ERROR_DEVICE_REMOVED
  CHECK(IsDxgiDeviceLossResult(0x887A0006u));        // DXGI_ERROR_DEVICE_HUNG
  CHECK(IsDxgiDeviceLossResult(0x887A0007u));        // DXGI_ERROR_DEVICE_RESET
  CHECK(IsDxgiDeviceLossResult(0x887A0020u));        // DXGI_ERROR_DRIVER_INTERNAL_ERROR
  CHECK_FALSE(IsDxgiDeviceLossResult(0));            // S_OK
  CHECK_FALSE(IsDxgiDeviceLossResult(0x887A0001u));  // DXGI_ERROR_INVALID_CALL
  CHECK_FALSE(IsDxgiDeviceLossResult(0x8007000Eu));  // E_OUTOFMEMORY
  CHECK_FALSE(IsDxgiDeviceLossResult(0x80004005u));  // E_FAIL
}

}  // namespace rex::graphics::diagnostic
