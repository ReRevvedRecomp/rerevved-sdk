#include <catch2/catch_test_macros.hpp>

#include <rex/ui/renderdoc_api.h>

// Tests never run under RenderDoc, so an API here means an installed copy was loaded.
TEST_CASE("RenderDoc is used only when it is attached", "[ui]") {
  CHECK(rex::ui::RenderDocAPI::CreateIfConnected() == nullptr);
}
