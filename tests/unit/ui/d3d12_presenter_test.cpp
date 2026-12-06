/**
 * @file        d3d12_presenter_test.cpp
 * @brief       GPU guest output ticket retirement tests
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include <catch2/catch_test_macros.hpp>

#include <memory>

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <rex/ui/d3d12/d3d12_presenter.h>

namespace rex::ui::d3d12::detail {
struct GpuGuestOutputTestAccess {
  static std::shared_ptr<GpuGuestOutputTicket> Pending() {
    return std::shared_ptr<GpuGuestOutputTicket>(new GpuGuestOutputTicket);
  }
  static void Claim(GpuGuestOutputTicket& ticket) { ticket.Claim(); }
  static void Cancel(GpuGuestOutputTicket& ticket) { ticket.Cancel(); }
  static void Fail(GpuGuestOutputTicket& ticket) { ticket.Fail(); }
  static void Submit(GpuGuestOutputTicket& ticket, ID3D12Device* device, ID3D12Fence* fence,
                     uint64_t value) {
    ticket.Claim();
    ticket.Submit(device, fence, value);
  }
};
}  // namespace rex::ui::d3d12::detail

TEST_CASE("D3D12 GPU output retirement rejects incomplete and failed copies") {
  using Access = rex::ui::d3d12::detail::GpuGuestOutputTestAccess;
  using Status = rex::ui::d3d12::GpuGuestOutputTicket::Status;
  auto canceled = Access::Pending();
  CHECK_FALSE(canceled->AwaitRetirement(0));
  CHECK_FALSE(canceled->AwaitRetirement(INFINITE));
  CHECK(canceled->status() == Status::kPending);
  Access::Claim(*canceled);
  CHECK_FALSE(canceled->AwaitRetirement(0));
  Access::Cancel(*canceled);
  CHECK(canceled->AwaitRetirement(0));
  CHECK(canceled->status() == Status::kCanceled);
  auto failed = Access::Pending();
  Access::Claim(*failed);
  Access::Fail(*failed);
  CHECK_FALSE(failed->AwaitRetirement(0));
  CHECK(failed->status() == Status::kFailed);
  CHECK(failed->copy_fence_value() == 0);
}

namespace {
Microsoft::WRL::ComPtr<ID3D12Device> CreateWarpDevice() {
  Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
  Microsoft::WRL::ComPtr<IDXGIAdapter> warp;
  Microsoft::WRL::ComPtr<ID3D12Device> device;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
      FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
      FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
    return nullptr;
  }
  return device;
}
}  // namespace

TEST_CASE("D3D12 GPU output ticket waits for its submitted copy fence") {
  using Access = rex::ui::d3d12::detail::GpuGuestOutputTestAccess;
  using Status = rex::ui::d3d12::GpuGuestOutputTicket::Status;
  auto device = CreateWarpDevice();
  if (!device) {
    SKIP("no WARP D3D12 device is available");
  }
  Microsoft::WRL::ComPtr<ID3D12Fence> fence;
  REQUIRE(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
  auto incomplete = Access::Pending();
  Access::Submit(*incomplete, device.Get(), fence.Get(), 1);
  CHECK_FALSE(incomplete->AwaitRetirement(1));
  CHECK(incomplete->status() == Status::kSubmitted);
  REQUIRE(SUCCEEDED(fence->Signal(1)));
  CHECK(incomplete->AwaitRetirement(0));
  CHECK(incomplete->status() == Status::kCompleted);
}

TEST_CASE("D3D12 GPU output ticket fails when the device is removed before its fence signals") {
  using Access = rex::ui::d3d12::detail::GpuGuestOutputTestAccess;
  using Status = rex::ui::d3d12::GpuGuestOutputTicket::Status;
  auto device = CreateWarpDevice();
  if (!device) {
    SKIP("no WARP D3D12 device is available");
  }
  Microsoft::WRL::ComPtr<ID3D12Fence> fence;
  REQUIRE(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
  auto removed = Access::Pending();
  Access::Submit(*removed, device.Get(), fence.Get(), 2);
  Microsoft::WRL::ComPtr<ID3D12Device5> removable;
  REQUIRE(SUCCEEDED(device.As(&removable)));
  removable->RemoveDevice();
  CHECK(FAILED(device->GetDeviceRemovedReason()));
  CHECK_FALSE(removed->AwaitRetirement(1));
  CHECK(removed->status() == Status::kFailed);
}
