// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace DirectStorageLoader
{

enum class AsyncJobState : int
{
	PENDING = 0,
	LOADING = 1,
	READY = 2,
	FALLBACK_SYNC = 3,
	FAILED = 4,
	DEFERRED = 5,
};

enum class AsyncPreloadTier : uint8_t
{
	ON_DEMAND = 0,
	PRIORITY_PRELOAD = 1, // Priority / character / active assets
	SCENE_PRELOAD = 2,    // Scene / object / sibling assets
};

struct DirectStorageConfig
{
	bool enabled = true;
	bool async_loading = true;
	bool prefer_shadow_gdds = true;
	bool gdds_only = false;
	uint32_t max_texture_size = 0;          // 0 = full res; >0 skips top mip(s) larger than this when mipmapped
	uint32_t staging_buffer_mb = 0;         // 0 = auto (32 MB UMA / <=8GB, 64 MB dGPU >8GB)
	int gpu_decompression = -1;             // -1 = auto (GPU on dGPU, CPU on UMA), 0 = CPU only, 1 = force GPU
	int cpu_direct_upload = -1;             // -1 = auto (ON on UMA when gpu_decompression <= 0), 0 = D3D12 DirectStorage, 1 = force CPU-Direct native D3D11
	uint32_t cpu_decompression_threads = 0; // 0 = auto
	uint32_t submit_threads = 0;            // 0 = auto (2)
	uint32_t vram_soft_cap_mb = 0;          // 0 = auto from adapter budget & UMA status
	uint32_t eviction_vram_pct = 78;
	uint32_t critical_vram_pct = 88;
	uint32_t scene_idle_seconds = 120;
	uint32_t priority_idle_seconds = 600;
};

struct DirectStorageStats
{
	uint64_t textures_loaded = 0;
	uint64_t gdds_loaded = 0;
	uint64_t dds_loaded = 0;
	uint64_t shadow_gdds_hits = 0;
	uint64_t fallbacks = 0;
	uint64_t failures = 0;
	uint64_t batches_submitted = 0;
	uint64_t total_bytes_loaded = 0;
	uint64_t total_load_us = 0;
};

struct CpuDecodedTexture
{
	D3D11_TEXTURE2D_DESC desc = {};
	std::vector<uint8_t> data;
	UINT mip_count = 0;
	size_t mip_offsets[16] = {};
	UINT mip_row_pitches[16] = {};
	UINT mip_slice_pitches[16] = {};
	uint64_t pending_tracked_bytes = 0;

	~CpuDecodedTexture();
};

struct AsyncTextureJob
{
	std::atomic<AsyncJobState> state{AsyncJobState::PENDING};
	std::atomic<bool> cancelled{false};
	HRESULT hr = S_OK;
	UINT64 fence_value = 0;
	UINT64 byte_size = 0;
	UINT created_bind_flags = 0;
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	std::unique_ptr<CpuDecodedTexture> cpu_tex;

	ID3D11Resource *TakeResource()
	{
		return resource.Detach();
	}

	ID3D11Resource *MaterializeOrTakeResource(ID3D11Device *device);
};

void SetConfig(const DirectStorageConfig &cfg);
DirectStorageConfig GetConfig();
DirectStorageStats GetStats();
void LogStatsSummary();

bool IsUmaAdapter();
UINT64 GetEffectiveSoftCapBytes();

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

void ShutdownForDevice(ID3D11Device *device);
void Shutdown();

} // namespace DirectStorageLoader
