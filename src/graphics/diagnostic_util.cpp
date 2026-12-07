/**
 ******************************************************************************
 * ReXGlue - High-level Xbox 360 game recompilation framework                 *
 ******************************************************************************
 * Copyright 2026 ReXGlue contributors                                        *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <rex/graphics/diagnostic_util.h>

#include <limits>

namespace rex::graphics::diagnostic {

bool IsFenceCompletionValueValid(uint64_t completed_value) {
  return completed_value != std::numeric_limits<uint64_t>::max();
}

bool IsFenceWaitReady(uint64_t completed_value, uint64_t awaited_value, bool value_was_signaled,
                      bool event_was_armed, bool wait_succeeded) {
  return value_was_signaled && event_was_armed && wait_succeeded &&
         IsFenceCompletionValueValid(completed_value) && completed_value >= awaited_value;
}

bool IsFenceFailureTerminal(bool tracking_is_unrecoverable, bool device_is_removed) {
  return tracking_is_unrecoverable || device_is_removed;
}

bool IsDxgiDeviceLossResult(uint32_t hresult) {
  switch (hresult) {
    case 0x887A0005u:  // DXGI_ERROR_DEVICE_REMOVED
    case 0x887A0006u:  // DXGI_ERROR_DEVICE_HUNG
    case 0x887A0007u:  // DXGI_ERROR_DEVICE_RESET
    case 0x887A0020u:  // DXGI_ERROR_DRIVER_INTERNAL_ERROR
      return true;
    default:
      return false;
  }
}

bool CanReleaseSubmittedGpuResources(bool queue_is_idle, bool device_is_removed) {
  return queue_is_idle || device_is_removed;
}

}  // namespace rex::graphics::diagnostic
