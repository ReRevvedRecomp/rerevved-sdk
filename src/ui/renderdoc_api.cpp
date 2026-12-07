/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/renderdoc_api.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#elif !REX_PLATFORM_MAC
#include <dlfcn.h>
#endif

namespace rex {
namespace ui {
#if !REX_PLATFORM_MAC
namespace {
// An installed RenderDoc starts capturing once its library is loaded, so only
// a library that RenderDoc itself already put in the process counts.
bool RenderDocAttached() {
#if REX_PLATFORM_WIN32
  return GetModuleHandleA(platform::lib_names::kRenderDoc) != nullptr;
#else
  void* library = dlopen(platform::lib_names::kRenderDoc, RTLD_LAZY | RTLD_NOLOAD);
  if (!library) {
    return false;
  }
  dlclose(library);
  return true;
#endif
}
}  // namespace
#endif

std::unique_ptr<RenderDocAPI> RenderDocAPI::CreateIfConnected() {
#if REX_PLATFORM_MAC
  // The vendored RenderDoc app API header doesn't expose a macOS path.
  // Keep RenderDoc optional and simply report "not connected" on this platform.
  return nullptr;
#else
  std::unique_ptr<RenderDocAPI> renderdoc_api(new RenderDocAPI());

  pRENDERDOC_GetAPI get_api = nullptr;

  // The load only takes a reference to the attached library.
  if (!RenderDocAttached() || !renderdoc_api->library_.Load(platform::lib_names::kRenderDoc)) {
    return nullptr;
  }
  get_api = renderdoc_api->library_.GetSymbol<pRENDERDOC_GetAPI>("RENDERDOC_GetAPI");

  // get_api will be null if RenderDoc is not connected, or the API isn't
  // available on this platform, or there was an error.
  if (!get_api || !get_api(eRENDERDOC_API_Version_1_0_0, (void**)&renderdoc_api->api_1_0_0_) ||
      !renderdoc_api->api_1_0_0_) {
    return nullptr;
  }

  REXLOG_INFO("RenderDoc API initialized");

  return renderdoc_api;
#endif
}

RenderDocAPI::~RenderDocAPI() {
  library_.Close();
}

}  // namespace ui
}  // namespace rex
