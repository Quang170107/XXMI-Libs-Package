// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>

namespace DirectStorageLoader
{

enum class AsyncJobState : int
{
	PENDING = 0,
	LOADING = 1,
	READY = 2,
	FALLBACK_SYNC = 3,
	FAILED = 4,
};

enum class AsyncPreloadTier : uint8_t
{
	ON_DEMAND = 0,
	PRIORITY_PRELOAD = 1, // Character / Equipment assets (up to 80% VRAM budget)
	SCENE_PRELOAD = 2,    // NPC / Object assets (up to 65% VRAM budget)
};

struct AsyncTextureJob
{
	std::atomic<AsyncJobState> state{AsyncJobState::PENDING};
	std::atomic<bool> cancelled{false};
	HRESULT hr = S_OK;
	UINT64 fence_value = 0;
	UINT64 byte_size = 0;
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;

	ID3D11Resource *TakeResource()
	{
		return resource.Detach();
	}
};

// color_space_override matches CustomColorSpace values:
//   0 = DEFAULT, 1 = FORCE_SRGB, 2 = IGNORE_SRGB (Linear)
HRESULT CreateGddsTextureFromFileEx(
	ID3D11Device *device,
	const wchar_t *filename,
	UINT bind_flags,
	UINT misc_flags,
	int color_space_override,
	ID3D11Resource **out_resource);

HRESULT CreateDdsTextureFromFileEx(
	ID3D11Device *device,
	const wchar_t *filename,
	UINT bind_flags,
	UINT misc_flags,
	int color_space_override,
	ID3D11Resource **out_resource);

void WarmupAsync(ID3D11Device *device);

std::shared_ptr<AsyncTextureJob> EnqueueAsync(
	ID3D11Device *device,
	const wchar_t *filename,
	UINT bind_flags,
	UINT misc_flags,
	int color_space_override,
	AsyncPreloadTier tier = AsyncPreloadTier::ON_DEMAND);

bool QueryLocalVramUsage(UINT64 *out_usage_bytes, UINT64 *out_budget_bytes);

void WaitFenceOnImmediateContext(ID3D11Device *device, UINT64 fence_value);

void Shutdown();

} // namespace DirectStorageLoader
