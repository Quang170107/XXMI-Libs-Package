// SPDX-License-Identifier: GPL-3.0-or-later
#include "DirectStorageLoader.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dstorage.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef DIRECTSTORAGE_STANDALONE_TEST
#include "../log.h"
#endif

using Microsoft::WRL::ComPtr;

namespace DirectStorageLoader
{

namespace
{

constexpr uint32_t kMaxDStorageChunkBytes = 8u * 1024u * 1024u;
constexpr uint32_t kDStorageQueueCapacity = 2048u;
constexpr size_t kMaxRequestsPerSubmit = 512u;
constexpr size_t kMaxInFlightBatches = 3u;
constexpr DWORD kDStorageTimeoutMs = 30000u;
constexpr size_t kMaxAsyncBatchSize = 24u;
constexpr uint32_t kPriorityPreloadVramPct = 80u;
constexpr uint32_t kScenePreloadVramPct = 65u;
constexpr uint32_t kMaxMipLevels = 16u;
constexpr uint32_t kMaxGddsStreams = 512u;

void LogMsg(const char *msg, HRESULT hr = S_OK)
{
	char line[640];
	if (FAILED(hr))
		std::snprintf(line, sizeof(line), "[DirectStorage] %s (hr=0x%08X)\n", msg, static_cast<unsigned>(hr));
	else
		std::snprintf(line, sizeof(line), "[DirectStorage] %s\n", msg);

#ifdef DIRECTSTORAGE_STANDALONE_TEST
	std::fputs(line, stderr);
	OutputDebugStringA(line);
#else
	if (LogFile) {
		if (FAILED(hr))
			LogWarning("%s", line);
		else
			LogInfo("%s", line);
	}
#endif
}

typedef HRESULT(WINAPI *DStorageGetFactoryFn)(REFIID riid, void **ppv);
typedef HRESULT(WINAPI *DStorageSetConfiguration1Fn)(DSTORAGE_CONFIGURATION1 const *configuration);
typedef HRESULT(WINAPI *DStorageCreateCompressionCodecFn)(DSTORAGE_COMPRESSION_FORMAT format, UINT32 numThreads, REFIID riid, void **ppv);
typedef HRESULT(WINAPI *D3D12CreateDeviceFn)(IUnknown *pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void **ppDevice);

DStorageGetFactoryFn g_pfn_get_factory = nullptr;
DStorageSetConfiguration1Fn g_pfn_set_config1 = nullptr;
DStorageCreateCompressionCodecFn g_pfn_create_codec = nullptr;
D3D12CreateDeviceFn g_pfn_d3d12_create = nullptr;
HMODULE g_h_dstorage_core = nullptr;
HMODULE g_h_dstorage = nullptr;
HMODULE g_h_d3d12 = nullptr;

std::mutex g_config_mutex;
std::atomic<uint64_t> g_config_seq{0};
DirectStorageConfig g_config;

std::mutex g_state_mutex;
std::mutex g_submit_mutex;
std::mutex g_sync_codec_mutex;
std::vector<uint8_t> g_tail_scratch;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_init_failed{false};

ID3D11Device *g_game_device = nullptr;
ComPtr<IDXGIAdapter3> g_adapter3;
ComPtr<ID3D12Device> g_d12dev;
ComPtr<IDStorageFactory> g_ds_factory;
ComPtr<IDStorageCompressionCodec> g_sync_codec;
bool g_is_uma = true;
UINT64 g_detected_vram_budget = 0;
UINT64 g_effective_soft_cap_bytes = 1024ull * 1024ull * 1024ull;
UINT64 g_staging_buffer_bytes = 32ull * 1024ull * 1024ull;
bool g_gpu_decomp_active = false;
bool g_cpu_direct_active = false;
uint32_t g_cpu_direct_workers = 0;
std::atomic<bool> g_cpu_direct_defer_create{false};
std::atomic<uint64_t> g_pending_cpu_bytes{0};
constexpr uint64_t kMaxPendingCpuPreloadBytes = 256ull * 1024ull * 1024ull;

ComPtr<IDStorageQueue> g_ds_queue;
ComPtr<IDStorageQueue> g_ds_mem_queue;
ComPtr<ID3D12Fence> g_shared_fence;
ComPtr<ID3D11Fence> g_shared_fence11;
UINT64 g_fence_value = 0;
HANDLE g_sync_event = nullptr;
// Dedicated fence for the memory (tail-mip) queue. Signalling the shared file-queue fence from a
// second queue lets values go backwards while file batches are in flight, stalling every waiter.
ComPtr<ID3D12Fence> g_tail_fence;
UINT64 g_tail_fence_value = 0;
HANDLE g_tail_fence_event = nullptr;

struct AtomicStats
{
	std::atomic<uint64_t> textures_loaded{0};
	std::atomic<uint64_t> gdds_loaded{0};
	std::atomic<uint64_t> dds_loaded{0};
	std::atomic<uint64_t> shadow_gdds_hits{0};
	std::atomic<uint64_t> fallbacks{0};
	std::atomic<uint64_t> failures{0};
	std::atomic<uint64_t> batches_submitted{0};
	std::atomic<uint64_t> total_bytes_loaded{0};
	std::atomic<uint64_t> total_load_us{0};
} g_stats;

struct AsyncWorkItem
{
	bool is_warmup = false;
	ID3D11Device *device = nullptr;
	std::wstring filename;
	UINT bind_flags = 0;
	UINT misc_flags = 0;
	int color_space_override = 0;
	AsyncPreloadTier tier = AsyncPreloadTier::ON_DEMAND;
	std::shared_ptr<AsyncTextureJob> job;
};

std::mutex g_queue_mutex;
std::condition_variable g_queue_cv;
HANDLE g_queue_wake_event = nullptr;
std::deque<AsyncWorkItem> g_q_ondemand;
std::deque<AsyncWorkItem> g_q_priority;
std::deque<AsyncWorkItem> g_q_scene;
bool g_worker_started = false;
bool g_worker_stop = false;
std::thread g_worker_thread;
std::vector<std::thread> g_extra_workers;

std::wstring GetModuleDirectory()
{
	HMODULE self_mod = nullptr;
	if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&GetModuleDirectory),
			&self_mod)) {
		return L"";
	}
	wchar_t path[MAX_PATH] = {};
	DWORD len = GetModuleFileNameW(self_mod, path, MAX_PATH);
	if (len == 0 || len >= MAX_PATH)
		return L"";
	wchar_t *slash = wcsrchr(path, L'\\');
	if (!slash)
		return L"";
	*slash = L'\0';
	return std::wstring(path);
}

bool LoadRuntimeLibraries()
{
	if (g_pfn_get_factory != nullptr && g_pfn_d3d12_create != nullptr)
		return true;

	std::wstring dir = GetModuleDirectory();

	if (g_h_dstorage_core == nullptr) {
		if (!dir.empty())
			g_h_dstorage_core = LoadLibraryW((dir + L"\\dstoragecore.dll").c_str());
		if (g_h_dstorage_core == nullptr)
			g_h_dstorage_core = LoadLibraryW(L"dstoragecore.dll");
	}

	if (g_h_dstorage == nullptr) {
		if (!dir.empty())
			g_h_dstorage = LoadLibraryW((dir + L"\\dstorage.dll").c_str());
		if (g_h_dstorage == nullptr)
			g_h_dstorage = LoadLibraryW(L"dstorage.dll");
		if (g_h_dstorage == nullptr) {
			LogMsg("LoadLibrary dstorage.dll failed", HRESULT_FROM_WIN32(GetLastError()));
			return false;
		}
	}

	g_pfn_set_config1 = reinterpret_cast<DStorageSetConfiguration1Fn>(
		reinterpret_cast<void *>(GetProcAddress(g_h_dstorage, "DStorageSetConfiguration1")));

	g_pfn_create_codec = reinterpret_cast<DStorageCreateCompressionCodecFn>(
		reinterpret_cast<void *>(GetProcAddress(g_h_dstorage, "DStorageCreateCompressionCodec")));

	g_pfn_get_factory = reinterpret_cast<DStorageGetFactoryFn>(
		reinterpret_cast<void *>(GetProcAddress(g_h_dstorage, "DStorageGetFactory")));
	if (g_pfn_get_factory == nullptr) {
		LogMsg("GetProcAddress DStorageGetFactory failed", HRESULT_FROM_WIN32(GetLastError()));
		return false;
	}

	if (g_h_d3d12 == nullptr) {
		g_h_d3d12 = LoadLibraryW(L"d3d12.dll");
		if (g_h_d3d12 == nullptr) {
			LogMsg("LoadLibrary d3d12.dll failed", HRESULT_FROM_WIN32(GetLastError()));
			return false;
		}
	}

	g_pfn_d3d12_create = reinterpret_cast<D3D12CreateDeviceFn>(
		reinterpret_cast<void *>(GetProcAddress(g_h_d3d12, "D3D12CreateDevice")));
	if (g_pfn_d3d12_create == nullptr) {
		LogMsg("GetProcAddress D3D12CreateDevice failed", HRESULT_FROM_WIN32(GetLastError()));
		return false;
	}

	return true;
}

bool QueryLocalVramStateLocked(UINT64 *out_usage, UINT64 *out_budget)
{
	if (!g_adapter3)
		return false;
	DXGI_QUERY_VIDEO_MEMORY_INFO vmi = {};
	if (FAILED(g_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi)))
		return false;
	if (out_usage)
		*out_usage = vmi.CurrentUsage;
	if (out_budget)
		*out_budget = vmi.Budget;
	return true;
}

UINT64 ComputeAutoSoftCapBytes(bool is_uma, UINT64 budget_bytes, uint32_t override_mb)
{
	if (override_mb > 0)
		return static_cast<UINT64>(override_mb) * 1024ull * 1024ull;

	constexpr UINT64 kMB = 1024ull * 1024ull;
	if (is_uma) {
		if (budget_bytes == 0)
			return 1024ull * kMB;
		const UINT64 pct = (budget_bytes * 15ull) / 100ull;
		return (std::clamp)(pct, 1024ull * kMB, 1536ull * kMB);
	}
	if (budget_bytes == 0)
		return 2048ull * kMB;
	const UINT64 pct = (budget_bytes * 35ull) / 100ull;
	return (std::clamp)(pct, 1536ull * kMB, 4096ull * kMB);
}

bool EnsureInitializedLocked(ID3D11Device *device)
{
	if (g_initialized.load(std::memory_order_acquire)) {
		if (g_game_device != device) {
			LogMsg("Device mismatch on DirectStorageLoader");
			return false;
		}
		return true;
	}
	if (g_init_failed.load(std::memory_order_acquire))
		return false;
	if (!device)
		return false;

	const DirectStorageConfig cfg = GetConfig();
	if (!cfg.enabled)
		return false;

	if (!LoadRuntimeLibraries()) {
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	ComPtr<IDXGIDevice> dxgi_dev;
	ComPtr<IDXGIAdapter> adapter;
	HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dxgi_dev));
	if (FAILED(hr) || FAILED(hr = dxgi_dev->GetAdapter(&adapter))) {
		LogMsg("Failed to retrieve IDXGIAdapter from D3D11 device", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	DXGI_ADAPTER_DESC adesc = {};
	adapter->GetDesc(&adesc);

	ComPtr<IDXGIAdapter3> adapter3;
	adapter.As(&adapter3);

	UINT64 budget_bytes = 0;
	if (adapter3) {
		DXGI_QUERY_VIDEO_MEMORY_INFO vmi = {};
		if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi)))
			budget_bytes = vmi.Budget;
	}

	DWORD logical_cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	if (logical_cpus == 0)
		logical_cpus = 4;

	bool is_uma = true;
	D3D11_FEATURE_DATA_D3D11_OPTIONS2 d11_opts2 = {};
	if (SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &d11_opts2, sizeof(d11_opts2))))
		is_uma = (d11_opts2.UnifiedMemoryArchitecture != FALSE);
	else if (adesc.DedicatedVideoMemory > 512ull * 1024ull * 1024ull)
		is_uma = false;

	const bool single_threaded_d11 = (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) != 0;
	const bool want_cpu_direct =
		g_pfn_create_codec != nullptr &&
		((cfg.cpu_direct_upload > 0) || (cfg.cpu_direct_upload < 0 && is_uma && cfg.gpu_decompression <= 0));

	if (want_cpu_direct) {
		const uint32_t workers = (cfg.cpu_decompression_threads > 0)
		                             ? (std::clamp)(cfg.cpu_decompression_threads, 1u, 16u)
		                             : (std::clamp)(static_cast<uint32_t>(logical_cpus / 2u), 4u, 8u);
		ComPtr<IDStorageCompressionCodec> sync_codec;
		if (SUCCEEDED(g_pfn_create_codec(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, 1u, IID_PPV_ARGS(&sync_codec))) && sync_codec) {
			g_adapter3 = std::move(adapter3);
			g_game_device = device;
			g_is_uma = is_uma;
			g_detected_vram_budget = budget_bytes;
			g_staging_buffer_bytes = 0;
			g_cpu_direct_active = true;
			g_cpu_direct_workers = workers;
			g_cpu_direct_defer_create.store(single_threaded_d11, std::memory_order_release);
			g_gpu_decomp_active = false;
			g_effective_soft_cap_bytes = ComputeAutoSoftCapBytes(is_uma, budget_bytes, cfg.vram_soft_cap_mb);
			{
				std::lock_guard<std::mutex> sc_lock(g_sync_codec_mutex);
				g_sync_codec = std::move(sync_codec);
			}
			g_initialized.store(true, std::memory_order_release);

			char adapter_utf8[160] = {};
			WideCharToMultiByte(CP_UTF8, 0, adesc.Description, -1, adapter_utf8, sizeof(adapter_utf8), nullptr, nullptr);

			char init_msg[512];
			std::snprintf(
				init_msg, sizeof(init_msg),
				"Initialized (%s, %s, CPU-Direct native D3D11%s, workers=%u, budget=%lluMB, softCap=%lluMB, maxTex=%u)",
				adapter_utf8[0] ? adapter_utf8 : "Unknown GPU",
				is_uma ? "UMA" : "dGPU",
				single_threaded_d11 ? " [render-thread upload]" : "",
				workers,
				static_cast<unsigned long long>(budget_bytes / (1024ull * 1024ull)),
				static_cast<unsigned long long>(g_effective_soft_cap_bytes / (1024ull * 1024ull)),
				cfg.max_texture_size);
			LogMsg(init_msg);
			return true;
		}
	}

	ComPtr<ID3D12Device> d12dev;
	hr = g_pfn_d3d12_create(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d12dev));
	if (FAILED(hr)) {
		LogMsg("D3D12CreateDevice failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	D3D12_FEATURE_DATA_ARCHITECTURE arch = {};
	if (SUCCEEDED(d12dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch))))
		is_uma = (arch.UMA != FALSE);

	const uint32_t submit_threads = (cfg.submit_threads > 0) ? (std::clamp)(cfg.submit_threads, 1u, 8u) : 0u;
	const uint32_t cpu_decomp_threads = (cfg.cpu_decompression_threads > 0)
	                                        ? (std::clamp)(cfg.cpu_decompression_threads, 1u, 16u)
	                                        : (std::clamp)(static_cast<uint32_t>(logical_cpus / 3u), 2u, 6u);
	const bool gpu_decomp = (cfg.gpu_decompression > 0) || (cfg.gpu_decompression < 0 && !is_uma);

	if (g_pfn_set_config1 != nullptr) {
		DSTORAGE_CONFIGURATION1 dscfg = {};
		dscfg.NumSubmitThreads = submit_threads;
		dscfg.NumBuiltInCpuDecompressionThreads = static_cast<INT32>(cpu_decomp_threads);
		dscfg.ForceMappingLayer = FALSE;
		dscfg.DisableBypassIO = FALSE;
		dscfg.DisableTelemetry = TRUE;
		dscfg.DisableGpuDecompressionMetacommand = gpu_decomp ? FALSE : TRUE;
		dscfg.DisableGpuDecompression = gpu_decomp ? FALSE : TRUE;
		dscfg.ForceFileBuffering = FALSE;
		HRESULT cfg_hr = g_pfn_set_config1(&dscfg);
		if (FAILED(cfg_hr))
			LogMsg("DStorageSetConfiguration1 skipped/failed (continuing with defaults)", cfg_hr);
	}

	ComPtr<IDStorageFactory> ds_factory;
	hr = g_pfn_get_factory(IID_PPV_ARGS(&ds_factory));
	if (FAILED(hr)) {
		LogMsg("DStorageGetFactory failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	const uint32_t staging_mb = (cfg.staging_buffer_mb > 0)
	                                ? (std::clamp)(cfg.staging_buffer_mb, 16u, 256u)
	                                : ((is_uma || budget_bytes == 0 || budget_bytes <= 8ull * 1024ull * 1024ull * 1024ull) ? 32u : 64u);
	ds_factory->SetStagingBufferSize(staging_mb * 1024u * 1024u);

	DSTORAGE_QUEUE_DESC qd = {};
	qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
	qd.Capacity = kDStorageQueueCapacity;
	qd.Priority = DSTORAGE_PRIORITY_NORMAL;
	qd.Name = "xxmi-dstorage";
	qd.Device = d12dev.Get();

	ComPtr<IDStorageQueue> ds_queue;
	hr = ds_factory->CreateQueue(&qd, IID_PPV_ARGS(&ds_queue));
	if (FAILED(hr)) {
		LogMsg("IDStorageFactory::CreateQueue failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	DSTORAGE_QUEUE_DESC mqd = {};
	mqd.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
	mqd.Capacity = 1024u;
	mqd.Priority = DSTORAGE_PRIORITY_NORMAL;
	mqd.Name = "xxmi-dstorage-mem";
	mqd.Device = d12dev.Get();

	ComPtr<IDStorageQueue> ds_mem_queue;
	hr = ds_factory->CreateQueue(&mqd, IID_PPV_ARGS(&ds_mem_queue));
	if (FAILED(hr)) {
		LogMsg("IDStorageFactory::CreateQueue(MEMORY) failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	const char *gdeflate_path = gpu_decomp ? "AUTO" : "CPU_ONLY";
	ComPtr<IDStorageQueue2> ds_q2;
	if (SUCCEEDED(ds_queue.As(&ds_q2))) {
		const DSTORAGE_COMPRESSION_SUPPORT sup = ds_q2->GetCompressionSupport(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE);
		if ((sup & DSTORAGE_COMPRESSION_SUPPORT_GPU_OPTIMIZED) != 0)
			gdeflate_path = "GPU_OPT";
		else if ((sup & DSTORAGE_COMPRESSION_SUPPORT_GPU_FALLBACK) != 0)
			gdeflate_path = "GPU_FB";
		else if ((sup & DSTORAGE_COMPRESSION_SUPPORT_CPU_FALLBACK) != 0)
			gdeflate_path = "CPU_FB";
		else
			gdeflate_path = "NONE";
	}

	ComPtr<ID3D12Fence> shared_fence;
	hr = d12dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence));
	if (FAILED(hr)) {
		LogMsg("D3D12 CreateFence(SHARED) failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	HANDLE fence_handle = nullptr;
	hr = d12dev->CreateSharedHandle(shared_fence.Get(), nullptr, GENERIC_ALL, nullptr, &fence_handle);
	if (FAILED(hr)) {
		LogMsg("D3D12 fence CreateSharedHandle failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	ComPtr<ID3D12Fence> tail_fence;
	hr = d12dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&tail_fence));
	if (FAILED(hr)) {
		CloseHandle(fence_handle);
		LogMsg("D3D12 CreateFence(tail) failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	ComPtr<ID3D11Device5> d11v5;
	ComPtr<ID3D11Fence> shared_fence11;
	hr = device->QueryInterface(IID_PPV_ARGS(&d11v5));
	if (SUCCEEDED(hr))
		hr = d11v5->OpenSharedFence(fence_handle, IID_PPV_ARGS(&shared_fence11));
	CloseHandle(fence_handle);
	if (FAILED(hr)) {
		LogMsg("ID3D11Device5::OpenSharedFence failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	{
		std::lock_guard<std::mutex> submit_lock(g_submit_mutex);
		g_ds_queue = std::move(ds_queue);
		g_ds_mem_queue = std::move(ds_mem_queue);
		g_shared_fence = std::move(shared_fence);
		g_shared_fence11 = std::move(shared_fence11);
		g_fence_value = 0;
		g_tail_fence = std::move(tail_fence);
		g_tail_fence_value = 0;
		if (!g_sync_event)
			g_sync_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (!g_tail_fence_event)
			g_tail_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	}

	g_adapter3 = std::move(adapter3);
	g_d12dev = std::move(d12dev);
	g_ds_factory = std::move(ds_factory);
	g_game_device = device;
	g_is_uma = is_uma;
	g_detected_vram_budget = budget_bytes;
	g_staging_buffer_bytes = static_cast<UINT64>(staging_mb) * 1024ull * 1024ull;
	g_gpu_decomp_active = gpu_decomp;
	g_cpu_direct_active = false;
	g_cpu_direct_workers = 0;
	g_cpu_direct_defer_create.store(false, std::memory_order_release);
	g_effective_soft_cap_bytes = ComputeAutoSoftCapBytes(is_uma, budget_bytes, cfg.vram_soft_cap_mb);
	g_initialized.store(true, std::memory_order_release);

	char adapter_utf8[160] = {};
	WideCharToMultiByte(CP_UTF8, 0, adesc.Description, -1, adapter_utf8, sizeof(adapter_utf8), nullptr, nullptr);

	char init_msg[512];
	std::snprintf(
		init_msg, sizeof(init_msg),
		"Initialized (%s, %s, budget=%lluMB, staging=%uMB, softCap=%lluMB, maxTex=%u, gpuDecomp=%s [%s], cpuThreads=%u, submitThreads=%u, qCap=%u, inFlight=%zu)",
		adapter_utf8[0] ? adapter_utf8 : "Unknown GPU",
		is_uma ? "UMA" : "dGPU",
		static_cast<unsigned long long>(budget_bytes / (1024ull * 1024ull)),
		staging_mb,
		static_cast<unsigned long long>(g_effective_soft_cap_bytes / (1024ull * 1024ull)),
		cfg.max_texture_size,
		gpu_decomp ? "ON" : "OFF",
		gdeflate_path,
		cpu_decomp_threads,
		submit_threads,
		kDStorageQueueCapacity,
		kMaxInFlightBatches);
	LogMsg(init_msg);
	return true;
}

bool IsVramHighForPreloadStateLocked(AsyncPreloadTier tier)
{
	if (tier == AsyncPreloadTier::ON_DEMAND)
		return false;
	UINT64 usage = 0, budget = 0;
	if (!QueryLocalVramStateLocked(&usage, &budget) || budget == 0)
		return false;
	const uint32_t pct = (tier == AsyncPreloadTier::PRIORITY_PRELOAD)
	                         ? kPriorityPreloadVramPct
	                         : kScenePreloadVramPct;
	return usage >= (budget * pct) / 100ull;
}

bool IsBlockCompressed(DXGI_FORMAT fmt)
{
	switch (fmt) {
	case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
	case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
	case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
	case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
	case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
		return true;
	default:
		return false;
	}
}

uint32_t FormatElementBytes(DXGI_FORMAT fmt)
{
	switch (fmt) {
	case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
		return 8;
	case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
	case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
	case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
	case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
		return 16;
	case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
		return 16;
	case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
		return 8;
	case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
	case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
	case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT:
	case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
	case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
	case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
		return 4;
	case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT:
	case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_UINT:
		return 2;
	case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT:
	case DXGI_FORMAT_A8_UNORM:
		return 1;
	default:
		return 0;
	}
}

DXGI_FORMAT ApplyColorSpaceOverride(DXGI_FORMAT fmt, int override_cs)
{
	if (override_cs == 1) {
		switch (fmt) {
		case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
		case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
		case DXGI_FORMAT_BC1_UNORM:      return DXGI_FORMAT_BC1_UNORM_SRGB;
		case DXGI_FORMAT_BC2_UNORM:      return DXGI_FORMAT_BC2_UNORM_SRGB;
		case DXGI_FORMAT_BC3_UNORM:      return DXGI_FORMAT_BC3_UNORM_SRGB;
		case DXGI_FORMAT_BC7_UNORM:      return DXGI_FORMAT_BC7_UNORM_SRGB;
		default:                         return fmt;
		}
	}
	if (override_cs == 2) {
		switch (fmt) {
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
		case DXGI_FORMAT_BC1_UNORM_SRGB:      return DXGI_FORMAT_BC1_UNORM;
		case DXGI_FORMAT_BC2_UNORM_SRGB:      return DXGI_FORMAT_BC2_UNORM;
		case DXGI_FORMAT_BC3_UNORM_SRGB:      return DXGI_FORMAT_BC3_UNORM;
		case DXGI_FORMAT_BC7_UNORM_SRGB:      return DXGI_FORMAT_BC7_UNORM;
		default:                              return fmt;
		}
	}
	return fmt;
}

bool CreateSharedTexturePair(
	ID3D11Device *device,
	ID3D12Device *d12dev,
	UINT width,
	UINT height,
	UINT mip_levels,
	UINT array_size,
	DXGI_FORMAT fmt,
	UINT bind_flags,
	ComPtr<ID3D11Texture2D> &d11,
	ComPtr<ID3D12Resource> &d12,
	HRESULT *out_hr)
{
	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = mip_levels;
	desc.ArraySize = array_size;
	desc.Format = fmt;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags != 0 ? bind_flags : D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

	HRESULT hr = device->CreateTexture2D(&desc, nullptr, &d11);
	if (FAILED(hr)) {
		if (out_hr) *out_hr = hr;
		return false;
	}

	ComPtr<IDXGIResource1> res1;
	hr = d11.As(&res1);
	if (FAILED(hr)) {
		if (out_hr) *out_hr = hr;
		return false;
	}

	HANDLE shared_handle = nullptr;
	hr = res1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared_handle);
	if (FAILED(hr)) {
		if (out_hr) *out_hr = hr;
		return false;
	}

	hr = d12dev->OpenSharedHandle(shared_handle, IID_PPV_ARGS(&d12));
	CloseHandle(shared_handle);
	if (FAILED(hr) || !d12) {
		if (out_hr) *out_hr = FAILED(hr) ? hr : E_FAIL;
		return false;
	}

	if (out_hr) *out_hr = S_OK;
	return true;
}

std::mutex g_zombie_mx;

void KeepAliveOnTimeout(const ComPtr<ID3D11Texture2D> &d11, const ComPtr<ID3D12Resource> &d12)
{
	static std::vector<ComPtr<ID3D11Texture2D>> zombie_tex;
	static std::vector<ComPtr<ID3D12Resource>> zombie_res;
	std::lock_guard<std::mutex> lk(g_zombie_mx);
	zombie_tex.push_back(d11);
	zombie_res.push_back(d12);
}

void KeepAliveBufferOnTimeout(std::vector<uint8_t> &&buf)
{
	if (buf.empty())
		return;
	static std::vector<std::vector<uint8_t>> zombie_bufs;
	std::lock_guard<std::mutex> lk(g_zombie_mx);
	zombie_bufs.push_back(std::move(buf));
}

bool ReadFilePrefix(const wchar_t *path, size_t max_bytes, std::vector<uint8_t> &out_buf, uint64_t &out_file_size)
{
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER sz = {};
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0) {
		CloseHandle(h);
		return false;
	}
	out_file_size = static_cast<uint64_t>(sz.QuadPart);
	const size_t to_read = static_cast<size_t>((std::min<uint64_t>)(out_file_size, max_bytes));
	out_buf.resize(to_read);
	DWORD got = 0;
	BOOL ok = ReadFile(h, out_buf.data(), static_cast<DWORD>(to_read), &got, nullptr);
	CloseHandle(h);
	if (!ok)
		return false;
	out_buf.resize(got);
	return true;
}

struct GddsStream
{
	uint64_t offset = 0;
	uint32_t compressed = 0;
	uint32_t uncompressed = 0;
};

struct GddsHeaderInfo
{
	UINT width = 0;
	UINT height = 0;
	UINT mips = 1;
	UINT array_size = 1;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	std::vector<GddsStream> streams;
	uint64_t total_uncompressed = 0;
};

bool ParseGddsHeader(const std::vector<uint8_t> &buf, uint64_t file_size, GddsHeaderInfo &out)
{
	if (buf.size() < 164 || std::memcmp(buf.data(), "GDDS", 4) != 0)
		return false;

	const uint8_t *dds = buf.data() + 4;
	std::memcpy(&out.height, dds + 8, sizeof(uint32_t));
	std::memcpy(&out.width, dds + 12, sizeof(uint32_t));
	std::memcpy(&out.mips, dds + 24, sizeof(uint32_t));
	if (out.mips == 0)
		out.mips = 1;

	const uint8_t *dxt10 = buf.data() + 128;
	uint32_t fmt_raw = 0;
	std::memcpy(&fmt_raw, dxt10, sizeof(uint32_t));
	out.format = static_cast<DXGI_FORMAT>(fmt_raw);
	std::memcpy(&out.array_size, dxt10 + 12, sizeof(uint32_t));
	if (out.array_size == 0)
		out.array_size = 1;

	uint32_t stream_count = 0;
	std::memcpy(&stream_count, buf.data() + 124, sizeof(uint32_t));
	if (stream_count == 0 || stream_count > kMaxGddsStreams)
		return false;

	const size_t records_end = 148 + static_cast<size_t>(stream_count) * 16;
	if (buf.size() < records_end)
		return false;

	out.streams.clear();
	out.streams.reserve(stream_count);
	out.total_uncompressed = 0;
	for (uint32_t i = 0; i < stream_count; ++i) {
		const uint8_t *rec = buf.data() + 148 + static_cast<size_t>(i) * 16;
		GddsStream s;
		std::memcpy(&s.offset, rec + 0, sizeof(uint64_t));
		std::memcpy(&s.compressed, rec + 8, sizeof(uint32_t));
		std::memcpy(&s.uncompressed, rec + 12, sizeof(uint32_t));
		if (s.offset < records_end || s.compressed == 0 || s.uncompressed == 0)
			return false;
		if (s.offset + s.compressed > file_size)
			return false;
		if (s.offset + 2 <= buf.size() && (buf[s.offset] != 0x04 || buf[s.offset + 1] != 0xFB))
			return false;
		out.streams.push_back(s);
		out.total_uncompressed += s.uncompressed;
	}
	return out.width > 0 && out.height > 0;
}

#pragma pack(push, 1)
struct DdsPixelFormat
{
	uint32_t size;
	uint32_t flags;
	uint32_t fourCC;
	uint32_t rgbBitCount;
	uint32_t rBitMask;
	uint32_t gBitMask;
	uint32_t bBitMask;
	uint32_t aBitMask;
};

struct DdsHeader
{
	uint32_t size;
	uint32_t flags;
	uint32_t height;
	uint32_t width;
	uint32_t pitchOrLinearSize;
	uint32_t depth;
	uint32_t mipMapCount;
	uint32_t reserved1[11];
	DdsPixelFormat ddspf;
	uint32_t caps;
	uint32_t caps2;
	uint32_t caps3;
	uint32_t caps4;
	uint32_t reserved2;
};

struct DdsHeaderDxt10
{
	uint32_t dxgiFormat;
	uint32_t resourceDimension;
	uint32_t miscFlag;
	uint32_t arraySize;
	uint32_t miscFlags2;
};
#pragma pack(pop)

constexpr uint32_t MakeFourCC(char a, char b, char c, char d)
{
	return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

struct DdsParsedInfo
{
	UINT width = 0;
	UINT height = 0;
	UINT mips = 1;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	uint64_t data_offset = 0;
};

bool ParseStandard2dDds(const std::vector<uint8_t> &buf, DdsParsedInfo &out)
{
	if (buf.size() < 4 + sizeof(DdsHeader))
		return false;

	uint32_t magic = 0;
	std::memcpy(&magic, buf.data(), sizeof(uint32_t));
	if (magic != MakeFourCC('D', 'D', 'S', ' '))
		return false;

	DdsHeader hdr = {};
	std::memcpy(&hdr, buf.data() + 4, sizeof(DdsHeader));
	if (hdr.size != sizeof(DdsHeader) || hdr.ddspf.size != sizeof(DdsPixelFormat))
		return false;

	constexpr uint32_t kDdsCaps2Cubemap = 0x00000200u;
	constexpr uint32_t kDdsCaps2Volume = 0x00200000u;
	constexpr uint32_t kDdsFlagsVolume = 0x00800000u;
	if ((hdr.caps2 & (kDdsCaps2Cubemap | kDdsCaps2Volume)) != 0 || (hdr.flags & kDdsFlagsVolume) != 0)
		return false;
	if (hdr.depth > 1 || hdr.width == 0 || hdr.height == 0)
		return false;

	out.width = hdr.width;
	out.height = hdr.height;
	out.mips = (hdr.mipMapCount == 0) ? 1u : hdr.mipMapCount;
	if (out.mips > kMaxMipLevels)
		return false;

	constexpr uint32_t kDdpfFourCC = 0x00000004u;
	constexpr uint32_t kDdpfRgb = 0x00000040u;
	constexpr uint32_t kDdpfAlphaPixels = 0x00000001u;
	constexpr uint32_t kDdpfLuminance = 0x00020000u;

	if ((hdr.ddspf.flags & kDdpfFourCC) != 0) {
		if (hdr.ddspf.fourCC == MakeFourCC('D', 'X', '1', '0')) {
			if (buf.size() < 4 + sizeof(DdsHeader) + sizeof(DdsHeaderDxt10))
				return false;
			DdsHeaderDxt10 dxt10 = {};
			std::memcpy(&dxt10, buf.data() + 4 + sizeof(DdsHeader), sizeof(DdsHeaderDxt10));
			if (dxt10.resourceDimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D ||
			    dxt10.arraySize != 1 ||
			    (dxt10.miscFlag & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0) {
				return false;
			}
			out.format = static_cast<DXGI_FORMAT>(dxt10.dxgiFormat);
			out.data_offset = 4 + sizeof(DdsHeader) + sizeof(DdsHeaderDxt10);
		} else {
			out.data_offset = 4 + sizeof(DdsHeader);
			switch (hdr.ddspf.fourCC) {
			case MakeFourCC('D', 'X', 'T', '1'): out.format = DXGI_FORMAT_BC1_UNORM; break;
			case MakeFourCC('D', 'X', 'T', '2'):
			case MakeFourCC('D', 'X', 'T', '3'): out.format = DXGI_FORMAT_BC2_UNORM; break;
			case MakeFourCC('D', 'X', 'T', '4'):
			case MakeFourCC('D', 'X', 'T', '5'): out.format = DXGI_FORMAT_BC3_UNORM; break;
			case MakeFourCC('A', 'T', 'I', '1'):
			case MakeFourCC('B', 'C', '4', 'U'): out.format = DXGI_FORMAT_BC4_UNORM; break;
			case MakeFourCC('B', 'C', '4', 'S'): out.format = DXGI_FORMAT_BC4_SNORM; break;
			case MakeFourCC('A', 'T', 'I', '2'):
			case MakeFourCC('B', 'C', '5', 'U'): out.format = DXGI_FORMAT_BC5_UNORM; break;
			case MakeFourCC('B', 'C', '5', 'S'): out.format = DXGI_FORMAT_BC5_SNORM; break;
			case 36:  out.format = DXGI_FORMAT_R16G16B16A16_UNORM; break;
			case 110: out.format = DXGI_FORMAT_R16G16B16A16_SNORM; break;
			case 111: out.format = DXGI_FORMAT_R16_FLOAT; break;
			case 112: out.format = DXGI_FORMAT_R16G16_FLOAT; break;
			case 113: out.format = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
			case 114: out.format = DXGI_FORMAT_R32_FLOAT; break;
			case 115: out.format = DXGI_FORMAT_R32G32_FLOAT; break;
			case 116: out.format = DXGI_FORMAT_R32G32B32A32_FLOAT; break;
			default: return false;
			}
		}
	} else if ((hdr.ddspf.flags & kDdpfRgb) != 0 && hdr.ddspf.rgbBitCount == 32) {
		out.data_offset = 4 + sizeof(DdsHeader);
		if (hdr.ddspf.rBitMask == 0x000000FFu && hdr.ddspf.gBitMask == 0x0000FF00u &&
		    hdr.ddspf.bBitMask == 0x00FF0000u && hdr.ddspf.aBitMask == 0xFF000000u) {
			out.format = DXGI_FORMAT_R8G8B8A8_UNORM;
		} else if (hdr.ddspf.rBitMask == 0x00FF0000u && hdr.ddspf.gBitMask == 0x0000FF00u &&
		           hdr.ddspf.bBitMask == 0x000000FFu) {
			out.format = ((hdr.ddspf.flags & kDdpfAlphaPixels) != 0 && hdr.ddspf.aBitMask == 0xFF000000u)
			                 ? DXGI_FORMAT_B8G8R8A8_UNORM
			                 : DXGI_FORMAT_B8G8R8X8_UNORM;
		} else {
			return false;
		}
	} else if ((hdr.ddspf.flags & kDdpfLuminance) != 0 && hdr.ddspf.rgbBitCount == 8 && hdr.ddspf.rBitMask == 0xFFu) {
		out.data_offset = 4 + sizeof(DdsHeader);
		out.format = DXGI_FORMAT_R8_UNORM;
	} else {
		return false;
	}

	return FormatElementBytes(out.format) != 0;
}

bool HasExtensionNoCase(const std::wstring &path, const wchar_t *ext)
{
	const size_t elen = std::wcslen(ext);
	if (path.size() < elen)
		return false;
	return _wcsicmp(path.c_str() + (path.size() - elen), ext) == 0;
}

bool TryResolveShadowGdds(const std::wstring &dds_path, std::wstring &out_gdds_path)
{
	if (!GetConfig().prefer_shadow_gdds || !HasExtensionNoCase(dds_path, L".dds"))
		return false;
	std::wstring candidate = dds_path.substr(0, dds_path.size() - 4) + L".gdds";
	const DWORD attrs = GetFileAttributesW(candidate.c_str());
	if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
		return false;
	out_gdds_path = std::move(candidate);
	return true;
}

struct PreparedRequest
{
	uint64_t file_offset = 0;
	uint32_t file_bytes = 0;
	uint32_t uncompressed_bytes = 0;
	UINT subresource = 0;
	D3D12_BOX box = {};
	bool compressed = false;
	bool dest_memory = false;
	size_t mem_offset = 0;
};

struct MipMemSlice
{
	UINT subresource = 0;
	UINT aligned_w = 0;
	UINT aligned_h = 0;
	uint32_t row_bytes = 0;
	uint32_t num_rows = 0;
	size_t mem_offset = 0;
	uint32_t byte_size = 0;
};

struct PreparedTexture
{
	AsyncWorkItem item;
	ComPtr<ID3D11Texture2D> d11;
	ComPtr<ID3D12Resource> d12;
	ComPtr<IDStorageFile> ds_file;
	UINT64 resident_bytes = 0;
	bool is_gdds = false;
	bool used_shadow_gdds = false;
	bool is_mem_dest = false;
	D3D11_TEXTURE2D_DESC tex_desc = {};
	std::vector<uint8_t> mem_buffer;
	std::vector<MipMemSlice> mem_mips;
	std::vector<MipMemSlice> tail_mips;
	std::vector<PreparedRequest> requests;
};

D3D11_TEXTURE2D_DESC MakeTexture2DDesc(UINT width, UINT height, UINT mip_levels, DXGI_FORMAT fmt, UINT bind_flags)
{
	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = mip_levels;
	desc.ArraySize = 1;
	desc.Format = fmt;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags != 0 ? bind_flags : D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = 0;
	return desc;
}

HRESULT PrepareGdds(
	const AsyncWorkItem &item,
	const std::wstring &file_path,
	ID3D12Device *d12dev,
	IDStorageFactory *ds_factory,
	PreparedTexture &out)
{
	std::vector<uint8_t> header_buf;
	uint64_t file_size = 0;
	if (!ReadFilePrefix(file_path.c_str(), 512, header_buf, file_size))
		return HRESULT_FROM_WIN32(GetLastError());

	if (header_buf.size() >= 148 && std::memcmp(header_buf.data(), "GDDS", 4) == 0) {
		uint32_t stream_count = 0;
		std::memcpy(&stream_count, header_buf.data() + 124, sizeof(uint32_t));
		if (stream_count > 0 && stream_count <= kMaxGddsStreams) {
			const size_t needed = 148 + static_cast<size_t>(stream_count) * 16 + 16;
			if (needed > header_buf.size()) {
				if (!ReadFilePrefix(file_path.c_str(), needed, header_buf, file_size))
					return HRESULT_FROM_WIN32(GetLastError());
			}
		}
	}

	GddsHeaderInfo info;
	if (!ParseGddsHeader(header_buf, file_size, info))
		return E_FAIL;
	if (info.array_size != 1 || info.mips == 0 || info.mips > kMaxMipLevels)
		return E_NOTIMPL;

	const DXGI_FORMAT final_format = ApplyColorSpaceOverride(info.format, item.color_space_override);
	const uint32_t elem_bytes = FormatElementBytes(final_format);
	if (elem_bytes == 0)
		return E_NOTIMPL;
	const bool is_bc = IsBlockCompressed(final_format);
	const uint32_t block_h = is_bc ? 4u : 1u;

	struct MipLayout
	{
		UINT mip_index = 0;
		UINT aligned_w = 0;
		UINT aligned_h = 0;
		uint32_t row_bytes = 0;
		uint32_t num_rows = 0;
		uint64_t tight_bytes = 0;
	};
	std::vector<MipLayout> mips(info.mips);
	uint64_t expected_tight_total = 0;
	for (UINT m = 0; m < info.mips; ++m) {
		const UINT mw = (std::max)(1u, info.width >> m);
		const UINT mh = (std::max)(1u, info.height >> m);
		const uint32_t row_blocks = is_bc ? ((mw + 3u) / 4u) : mw;
		const uint32_t num_rows = is_bc ? ((mh + 3u) / 4u) : mh;
		const uint32_t row_bytes = row_blocks * elem_bytes;
		const uint64_t tight_bytes = static_cast<uint64_t>(row_bytes) * num_rows;

		mips[m].mip_index = m;
		mips[m].aligned_w = is_bc ? ((mw + 3u) & ~3u) : mw;
		mips[m].aligned_h = is_bc ? ((mh + 3u) & ~3u) : mh;
		mips[m].row_bytes = row_bytes;
		mips[m].num_rows = num_rows;
		mips[m].tight_bytes = tight_bytes;
		expected_tight_total += tight_bytes;
	}

	ComPtr<IDStorageFile> ds_file;
	HRESULT hr = ds_factory->OpenFile(file_path.c_str(), IID_PPV_ARGS(&ds_file));
	if (FAILED(hr))
		return hr;

	const uint32_t max_tex_size = GetConfig().max_texture_size;
	UINT skip_mips = 0;
	if (max_tex_size > 0 && info.mips > 1 && info.total_uncompressed == expected_tight_total) {
		while (skip_mips + 1 < info.mips &&
		       ((info.width >> skip_mips) > max_tex_size || (info.height >> skip_mips) > max_tex_size)) {
			++skip_mips;
		}
	}
	const UINT eff_w = (std::max)(1u, info.width >> skip_mips);
	const UINT eff_h = (std::max)(1u, info.height >> skip_mips);
	const UINT eff_mips = info.mips - skip_mips;

	bool use_mem_dest = (mips[skip_mips].row_bytes % 256u) != 0;
	ComPtr<ID3D11Texture2D> d11;
	ComPtr<ID3D12Resource> d12;
	if (!use_mem_dest) {
		HRESULT share_hr = S_OK;
		if (!CreateSharedTexturePair(item.device, d12dev, eff_w, eff_h, eff_mips, 1, final_format, item.bind_flags, d11, d12, &share_hr)) {
			if (share_hr == E_INVALIDARG || share_hr == DXGI_ERROR_UNSUPPORTED)
				use_mem_dest = true;
			else
				return share_hr;
		}
	}

	std::vector<PreparedRequest> reqs;
	reqs.reserve(info.streams.size());
	uint64_t kept_resident_bytes = expected_tight_total;

	if (info.total_uncompressed == expected_tight_total) {
		std::vector<MipMemSlice> mem_mips;
		std::vector<MipMemSlice> tail_mips;
		size_t total_mem_buf = 0;
		kept_resident_bytes = 0;

		if (use_mem_dest) {
			mem_mips.resize(eff_mips);
			for (UINT m = skip_mips; m < info.mips; ++m) {
				const UINT dst_m = m - skip_mips;
				mem_mips[dst_m].subresource = dst_m;
				mem_mips[dst_m].aligned_w = mips[m].aligned_w;
				mem_mips[dst_m].aligned_h = mips[m].aligned_h;
				mem_mips[dst_m].row_bytes = mips[m].row_bytes;
				mem_mips[dst_m].num_rows = mips[m].num_rows;
				mem_mips[dst_m].mem_offset = total_mem_buf;
				mem_mips[dst_m].byte_size = static_cast<uint32_t>(mips[m].tight_bytes);
				total_mem_buf += static_cast<size_t>(mips[m].tight_bytes);
				kept_resident_bytes += mips[m].tight_bytes;
			}
		} else {
			for (UINT m = skip_mips; m < info.mips; ++m) {
				kept_resident_bytes += mips[m].tight_bytes;
				if ((mips[m].row_bytes % 256u) != 0) {
					MipMemSlice sl;
					sl.subresource = m - skip_mips;
					sl.aligned_w = mips[m].aligned_w;
					sl.aligned_h = mips[m].aligned_h;
					sl.row_bytes = mips[m].row_bytes;
					sl.num_rows = mips[m].num_rows;
					sl.mem_offset = total_mem_buf;
					sl.byte_size = static_cast<uint32_t>(mips[m].tight_bytes);
					tail_mips.push_back(sl);
					total_mem_buf += static_cast<size_t>(mips[m].tight_bytes);
				}
			}
		}

		auto find_tail_offset = [&](UINT mip_idx, size_t &out_off) -> bool {
			for (const auto &tm : tail_mips) {
				if (tm.subresource == mip_idx) {
					out_off = tm.mem_offset;
					return true;
				}
			}
			return false;
		};

		UINT cur_mip = 0;
		uint64_t mip_acc = 0;
		for (const GddsStream &s : info.streams) {
			while (cur_mip < info.mips && mip_acc >= mips[cur_mip].tight_bytes) {
				mip_acc = 0;
				++cur_mip;
			}
			if (cur_mip >= info.mips)
				return E_FAIL;

			const MipLayout &ml = mips[cur_mip];
			if (s.uncompressed > ml.tight_bytes - mip_acc || ml.row_bytes == 0)
				return E_FAIL;
			if ((mip_acc % ml.row_bytes) != 0 || (s.uncompressed % ml.row_bytes) != 0)
				return E_FAIL;

			if (cur_mip >= skip_mips) {
				const UINT dst_mip = cur_mip - skip_mips;
				PreparedRequest req;
				req.file_offset = s.offset;
				req.file_bytes = s.compressed;
				req.uncompressed_bytes = s.uncompressed;
				req.compressed = true;

				if (use_mem_dest) {
					req.dest_memory = true;
					req.mem_offset = mem_mips[dst_mip].mem_offset + static_cast<size_t>(mip_acc);
				} else {
					size_t tail_base = 0;
					if (find_tail_offset(dst_mip, tail_base)) {
						req.dest_memory = true;
						req.mem_offset = tail_base + static_cast<size_t>(mip_acc);
					} else {
						const UINT top_px = static_cast<UINT>((mip_acc / ml.row_bytes) * block_h);
						const UINT bot_px = (std::min)(ml.aligned_h, static_cast<UINT>(((mip_acc + s.uncompressed) / ml.row_bytes) * block_h));
						req.dest_memory = false;
						req.subresource = dst_mip;
						req.box = {0, top_px, 0, ml.aligned_w, bot_px, 1};
					}
				}
				reqs.push_back(req);
			}

			mip_acc += s.uncompressed;
			if (mip_acc == ml.tight_bytes) {
				mip_acc = 0;
				++cur_mip;
			}
		}
		if (cur_mip != info.mips || mip_acc != 0)
			return E_FAIL;

		out.is_mem_dest = use_mem_dest;
		out.tex_desc = MakeTexture2DDesc(eff_w, eff_h, eff_mips, final_format, item.bind_flags);
		if (total_mem_buf > 0)
			out.mem_buffer.resize(total_mem_buf);
		out.mem_mips = std::move(mem_mips);
		out.tail_mips = std::move(tail_mips);
	} else if (info.mips == 1 && !use_mem_dest) {
		// Backward compatibility for v1 single-mip .gdds generated with 256-byte D3D12 RowPitch
		D3D12_RESOURCE_DESC texdesc = d12->GetDesc();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
		UINT64 total_bytes = 0;
		d12dev->GetCopyableFootprints(&texdesc, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);
		if (info.total_uncompressed != total_bytes || fp.Footprint.RowPitch == 0 ||
		    (info.total_uncompressed % fp.Footprint.RowPitch) != 0) {
			return E_FAIL;
		}
		const UINT64 row_pitch = fp.Footprint.RowPitch;
		uint64_t acc = 0;
		for (const GddsStream &s : info.streams) {
			if ((s.uncompressed % row_pitch) != 0)
				return E_FAIL;
			const UINT top_px = static_cast<UINT>((acc / row_pitch) * block_h);
			const UINT bot_px = (std::min)(mips[0].aligned_h, static_cast<UINT>(((acc + s.uncompressed) / row_pitch) * block_h));

			PreparedRequest req;
			req.file_offset = s.offset;
			req.file_bytes = s.compressed;
			req.uncompressed_bytes = s.uncompressed;
			req.subresource = 0;
			req.box = {0, top_px, 0, mips[0].aligned_w, bot_px, 1};
			req.compressed = true;
			reqs.push_back(req);
			acc += s.uncompressed;
		}
		out.is_mem_dest = false;
	} else {
		return E_FAIL;
	}

	out.d11 = std::move(d11);
	out.d12 = std::move(d12);
	out.ds_file = std::move(ds_file);
	out.resident_bytes = kept_resident_bytes;
	out.is_gdds = true;
	out.requests = std::move(reqs);
	return S_OK;
}

HRESULT PrepareDds(
	const AsyncWorkItem &item,
	ID3D12Device *d12dev,
	IDStorageFactory *ds_factory,
	PreparedTexture &out)
{
	std::vector<uint8_t> header_buf;
	uint64_t file_size = 0;
	if (!ReadFilePrefix(item.filename.c_str(), 512, header_buf, file_size))
		return HRESULT_FROM_WIN32(GetLastError());

	DdsParsedInfo info;
	if (!ParseStandard2dDds(header_buf, info))
		return E_NOTIMPL;

	const DXGI_FORMAT final_format = ApplyColorSpaceOverride(info.format, item.color_space_override);
	const bool is_bc = IsBlockCompressed(final_format);
	const uint32_t elem_bytes = FormatElementBytes(final_format);
	if (elem_bytes == 0)
		return E_NOTIMPL;
	const uint32_t block_h = is_bc ? 4u : 1u;

	const uint32_t max_tex_size = GetConfig().max_texture_size;
	UINT skip_mips = 0;
	if (max_tex_size > 0 && info.mips > 1) {
		while (skip_mips + 1 < info.mips &&
		       ((info.width >> skip_mips) > max_tex_size || (info.height >> skip_mips) > max_tex_size)) {
			++skip_mips;
		}
	}
	const UINT eff_w = (std::max)(1u, info.width >> skip_mips);
	const UINT eff_h = (std::max)(1u, info.height >> skip_mips);
	const UINT eff_mips = info.mips - skip_mips;

	const uint32_t mip_skip_row_blocks = is_bc ? ((eff_w + 3u) / 4u) : eff_w;
	const uint32_t mip_skip_row_bytes = mip_skip_row_blocks * elem_bytes;

	bool use_mem_dest = (mip_skip_row_bytes % 256u) != 0;
	ComPtr<ID3D11Texture2D> d11;
	ComPtr<ID3D12Resource> d12;
	if (!use_mem_dest) {
		HRESULT share_hr = S_OK;
		if (!CreateSharedTexturePair(item.device, d12dev, eff_w, eff_h, eff_mips, 1, final_format, item.bind_flags, d11, d12, &share_hr)) {
			if (share_hr == E_INVALIDARG || share_hr == DXGI_ERROR_UNSUPPORTED)
				use_mem_dest = true;
			else
				return share_hr;
		}
	}

	ComPtr<IDStorageFile> ds_file;
	HRESULT hr = ds_factory->OpenFile(item.filename.c_str(), IID_PPV_ARGS(&ds_file));
	if (FAILED(hr))
		return hr;

	std::vector<PreparedRequest> reqs;
	std::vector<MipMemSlice> mem_mips;
	std::vector<MipMemSlice> tail_mips;
	uint64_t cur_offset = info.data_offset;
	uint64_t total_resident_bytes = 0;
	size_t total_mem_buf = 0;

	for (UINT m = 0; m < info.mips; ++m) {
		const UINT mw = (std::max)(1u, info.width >> m);
		const UINT mh = (std::max)(1u, info.height >> m);
		const UINT aligned_w = is_bc ? ((mw + 3u) & ~3u) : mw;
		const UINT aligned_h = is_bc ? ((mh + 3u) & ~3u) : mh;
		const uint32_t row_blocks = is_bc ? ((mw + 3u) / 4u) : mw;
		const uint32_t num_rows = is_bc ? ((mh + 3u) / 4u) : mh;
		const uint32_t row_bytes = row_blocks * elem_bytes;
		const uint64_t mip_bytes = static_cast<uint64_t>(row_bytes) * num_rows;

		if (cur_offset + mip_bytes > file_size)
			return E_FAIL;

		if (m < skip_mips) {
			cur_offset += mip_bytes;
			continue;
		}

		const UINT dst_mip = m - skip_mips;
		const bool mip_needs_mem = use_mem_dest || ((row_bytes % 256u) != 0);
		size_t slice_base = 0;
		if (mip_needs_mem) {
			MipMemSlice sl;
			sl.subresource = dst_mip;
			sl.aligned_w = aligned_w;
			sl.aligned_h = aligned_h;
			sl.row_bytes = row_bytes;
			sl.num_rows = num_rows;
			sl.mem_offset = total_mem_buf;
			sl.byte_size = static_cast<uint32_t>(mip_bytes);
			slice_base = sl.mem_offset;
			total_mem_buf += static_cast<size_t>(mip_bytes);
			if (use_mem_dest)
				mem_mips.push_back(sl);
			else
				tail_mips.push_back(sl);
		}

		uint32_t rows_per_chunk = kMaxDStorageChunkBytes / (row_bytes ? row_bytes : 1u);
		if (rows_per_chunk == 0)
			rows_per_chunk = 1;

		uint32_t row_idx = 0;
		while (row_idx < num_rows) {
			const uint32_t chunk_rows = (std::min)(rows_per_chunk, num_rows - row_idx);
			const uint64_t chunk_offset = cur_offset + static_cast<uint64_t>(row_idx) * row_bytes;
			const uint32_t chunk_bytes = chunk_rows * row_bytes;

			PreparedRequest req;
			req.file_offset = chunk_offset;
			req.file_bytes = chunk_bytes;
			req.uncompressed_bytes = chunk_bytes;
			req.compressed = false;
			if (mip_needs_mem) {
				req.dest_memory = true;
				req.mem_offset = slice_base + static_cast<size_t>(row_idx) * row_bytes;
			} else {
				const UINT top_px = row_idx * block_h;
				const UINT bot_px = (std::min)(aligned_h, (row_idx + chunk_rows) * block_h);
				req.dest_memory = false;
				req.subresource = dst_mip;
				req.box = {0, top_px, 0, aligned_w, bot_px, 1};
			}
			reqs.push_back(req);

			row_idx += chunk_rows;
		}

		cur_offset += mip_bytes;
		total_resident_bytes += mip_bytes;
	}

	out.d11 = std::move(d11);
	out.d12 = std::move(d12);
	out.ds_file = std::move(ds_file);
	out.resident_bytes = total_resident_bytes;
	out.is_gdds = false;
	out.is_mem_dest = use_mem_dest;
	out.tex_desc = MakeTexture2DDesc(eff_w, eff_h, eff_mips, final_format, item.bind_flags);
	if (total_mem_buf > 0)
		out.mem_buffer.resize(total_mem_buf);
	out.mem_mips = std::move(mem_mips);
	out.tail_mips = std::move(tail_mips);
	out.requests = std::move(reqs);
	return S_OK;
}

bool EnqueuePreparedRequestsSubmitLocked(PreparedTexture &pt)
{
	if (!g_ds_queue)
		return false;
	for (const PreparedRequest &r : pt.requests) {
		DSTORAGE_REQUEST req = {};
		req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
		req.Options.CompressionFormat = r.compressed ? DSTORAGE_COMPRESSION_FORMAT_GDEFLATE : DSTORAGE_COMPRESSION_FORMAT_NONE;
		req.Source.File.Source = pt.ds_file.Get();
		req.Source.File.Offset = r.file_offset;
		req.Source.File.Size = r.file_bytes;
		req.UncompressedSize = r.uncompressed_bytes;
		if (r.dest_memory) {
			req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
			req.Destination.Memory.Buffer = pt.mem_buffer.data() + r.mem_offset;
			req.Destination.Memory.Size = r.uncompressed_bytes;
		} else {
			req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
			req.Destination.Texture.Resource = pt.d12.Get();
			req.Destination.Texture.SubresourceIndex = r.subresource;
			req.Destination.Texture.Region = r.box;
		}
		g_ds_queue->EnqueueRequest(&req);
	}
	return true;
}

HRESULT FinalizeTailAndMemTexturesSubmitLocked(
	ID3D12Device *d12dev,
	std::vector<PreparedTexture *> &items,
	UINT64 &inout_fence_val)
{
	struct PendingTailCopy
	{
		ID3D12Resource *d12 = nullptr;
		UINT subresource = 0;
		UINT aligned_w = 0;
		UINT aligned_h = 0;
		const uint8_t *src = nullptr;
		uint32_t row_bytes = 0;
		uint32_t num_rows = 0;
		uint32_t row_pitch = 0;
		size_t scratch_offset = 0;
		UINT32 total_bytes = 0;
	};
	std::vector<PendingTailCopy> tail_copies;
	std::vector<ComPtr<ID3D11Texture2D>> tail_d11s;
	std::vector<ComPtr<ID3D12Resource>> tail_d12s;
	size_t total_scratch_bytes = 0;

	for (PreparedTexture *pt : items) {
		if (pt->is_mem_dest) {
			if (pt->d11)
				continue;
			std::vector<D3D11_SUBRESOURCE_DATA> init_data(pt->mem_mips.size());
			for (size_t i = 0; i < pt->mem_mips.size(); ++i) {
				init_data[i].pSysMem = pt->mem_buffer.data() + pt->mem_mips[i].mem_offset;
				init_data[i].SysMemPitch = pt->mem_mips[i].row_bytes;
				init_data[i].SysMemSlicePitch = pt->mem_mips[i].byte_size;
			}
			HRESULT hr = pt->item.device->CreateTexture2D(&pt->tex_desc, init_data.data(), &pt->d11);
			if (FAILED(hr))
				return hr;
			continue;
		}

		if (pt->tail_mips.empty())
			continue;

		if (!g_ds_mem_queue || !g_shared_fence)
			return E_ABORT;

		D3D12_RESOURCE_DESC texdesc = pt->d12->GetDesc();
		for (const MipMemSlice &tm : pt->tail_mips) {
			D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
			UINT64 total_bytes = 0;
			d12dev->GetCopyableFootprints(&texdesc, tm.subresource, 1, 0, &fp, nullptr, nullptr, &total_bytes);
			const uint32_t row_pitch = fp.Footprint.RowPitch;
			if (row_pitch < tm.row_bytes || total_bytes == 0)
				return E_FAIL;

			PendingTailCopy tc;
			tc.d12 = pt->d12.Get();
			tc.subresource = tm.subresource;
			tc.aligned_w = tm.aligned_w;
			tc.aligned_h = tm.aligned_h;
			tc.src = pt->mem_buffer.data() + tm.mem_offset;
			tc.row_bytes = tm.row_bytes;
			tc.num_rows = tm.num_rows;
			tc.row_pitch = row_pitch;
			tc.scratch_offset = total_scratch_bytes;
			tc.total_bytes = static_cast<UINT32>(total_bytes);
			tail_copies.push_back(tc);
			total_scratch_bytes += static_cast<size_t>(total_bytes);
		}
		tail_d11s.push_back(pt->d11);
		tail_d12s.push_back(pt->d12);
	}

	if (tail_copies.empty()) {
		bool any_shared = false;
		for (const PreparedTexture *pt : items) {
			if (!pt->is_mem_dest) {
				any_shared = true;
				break;
			}
		}
		if (!any_shared)
			inout_fence_val = 0;
		return S_OK;
	}

	if (g_tail_scratch.size() < total_scratch_bytes)
		g_tail_scratch.resize(total_scratch_bytes);

	for (const PendingTailCopy &tc : tail_copies) {
		uint8_t *dst = g_tail_scratch.data() + tc.scratch_offset;
		std::memset(dst, 0, tc.total_bytes);
		for (uint32_t r = 0; r < tc.num_rows; ++r) {
			std::memcpy(
				dst + static_cast<size_t>(r) * tc.row_pitch,
				tc.src + static_cast<size_t>(r) * tc.row_bytes,
				tc.row_bytes);
		}

		DSTORAGE_REQUEST req = {};
		req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
		req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
		req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
		req.Source.Memory.Source = dst;
		req.Source.Memory.Size = tc.total_bytes;
		req.Destination.Texture.Resource = tc.d12;
		req.Destination.Texture.SubresourceIndex = tc.subresource;
		req.Destination.Texture.Region = {0, 0, 0, tc.aligned_w, tc.aligned_h, 1};
		req.UncompressedSize = tc.total_bytes;
		g_ds_mem_queue->EnqueueRequest(&req);
	}

	if (!g_ds_mem_queue || !g_tail_fence)
		return E_ABORT;

	ComPtr<IDStorageQueue1> q1;
	HRESULT hr = g_ds_mem_queue.As(&q1);
	if (FAILED(hr))
		return hr;

	if (!g_sync_event) {
		g_sync_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (!g_sync_event)
			return HRESULT_FROM_WIN32(GetLastError());
	}
	ResetEvent(g_sync_event);

	const UINT64 tail_fence = ++g_tail_fence_value;
	g_ds_mem_queue->EnqueueSignal(g_tail_fence.Get(), tail_fence);
	q1->EnqueueSetEvent(g_sync_event);
	g_ds_mem_queue->Submit();

	DWORD wr = WaitForSingleObject(g_sync_event, kDStorageTimeoutMs);

	if (wr != WAIT_OBJECT_0) {
		// Detach the timed-out event so DirectStorage cannot signal a reused handle later.
		g_sync_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		for (size_t i = 0; i < tail_d11s.size(); ++i)
			KeepAliveOnTimeout(tail_d11s[i], tail_d12s[i]);
		KeepAliveBufferOnTimeout(std::move(g_tail_scratch));
		return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
	}

	HANDLE err_evt = g_ds_mem_queue->GetErrorEvent();
	if (err_evt && WaitForSingleObject(err_evt, 0) == WAIT_OBJECT_0) {
		DSTORAGE_ERROR_RECORD rec = {};
		g_ds_mem_queue->RetrieveErrorRecord(&rec);
		LogMsg("DirectStorage memory-tail request failed", rec.FirstFailure.HResult);
		return FAILED(rec.FirstFailure.HResult) ? rec.FirstFailure.HResult : E_FAIL;
	}

	// Tail copies are tiny; make sure their GPU writes are done here on the worker so the job only
	// has to carry the (monotonic) file-queue fence value for the D3D11 GPU-side wait.
	if (g_tail_fence->GetCompletedValue() < tail_fence) {
		if (!g_tail_fence_event)
			g_tail_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!g_tail_fence_event || FAILED(g_tail_fence->SetEventOnCompletion(tail_fence, g_tail_fence_event)) ||
		    WaitForSingleObject(g_tail_fence_event, kDStorageTimeoutMs) != WAIT_OBJECT_0) {
			g_tail_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			for (size_t i = 0; i < tail_d11s.size(); ++i)
				KeepAliveOnTimeout(tail_d11s[i], tail_d12s[i]);
			KeepAliveBufferOnTimeout(std::move(g_tail_scratch));
			return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
		}
	}

	return S_OK;
}

HRESULT SubmitBatchSubmitLocked(
	const std::vector<ComPtr<ID3D11Texture2D>> &d11s,
	const std::vector<ComPtr<ID3D12Resource>> &d12s,
	std::vector<PreparedTexture> &items,
	UINT64 &out_fence_val)
{
	out_fence_val = 0;
	if (!g_ds_queue || !g_shared_fence)
		return E_FAIL;

	ComPtr<IDStorageQueue1> q1;
	HRESULT hr = g_ds_queue.As(&q1);
	if (FAILED(hr))
		return hr;

	if (!g_sync_event) {
		g_sync_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (!g_sync_event)
			return HRESULT_FROM_WIN32(GetLastError());
	}
	ResetEvent(g_sync_event);

	const UINT64 fence_val = ++g_fence_value;
	g_ds_queue->EnqueueSignal(g_shared_fence.Get(), fence_val);
	q1->EnqueueSetEvent(g_sync_event);
	g_ds_queue->Submit();
	g_stats.batches_submitted.fetch_add(1, std::memory_order_relaxed);

	DWORD wr = WaitForSingleObject(g_sync_event, kDStorageTimeoutMs);

	if (wr != WAIT_OBJECT_0) {
		g_sync_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		for (size_t i = 0; i < d11s.size(); ++i)
			KeepAliveOnTimeout(d11s[i], d12s[i]);
		for (PreparedTexture &pt : items)
			KeepAliveBufferOnTimeout(std::move(pt.mem_buffer));
		LogMsg("DirectStorage queue wait timed out (resources kept alive)", HRESULT_FROM_WIN32(WAIT_TIMEOUT));
		return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
	}

	HANDLE err_evt = g_ds_queue->GetErrorEvent();
	if (err_evt && WaitForSingleObject(err_evt, 0) == WAIT_OBJECT_0) {
		DSTORAGE_ERROR_RECORD rec = {};
		g_ds_queue->RetrieveErrorRecord(&rec);
		LogMsg("DirectStorage request failed", rec.FirstFailure.HResult);
		return FAILED(rec.FirstFailure.HResult) ? rec.FirstFailure.HResult : E_FAIL;
	}

	out_fence_val = fence_val;
	return S_OK;
}

void RecordLoadSuccessStats(const PreparedTexture &pt, uint64_t elapsed_us)
{
	g_stats.textures_loaded.fetch_add(1, std::memory_order_relaxed);
	if (pt.is_gdds)
		g_stats.gdds_loaded.fetch_add(1, std::memory_order_relaxed);
	else
		g_stats.dds_loaded.fetch_add(1, std::memory_order_relaxed);
	if (pt.used_shadow_gdds)
		g_stats.shadow_gdds_hits.fetch_add(1, std::memory_order_relaxed);
	g_stats.total_bytes_loaded.fetch_add(pt.resident_bytes, std::memory_order_relaxed);
	g_stats.total_load_us.fetch_add(elapsed_us, std::memory_order_relaxed);
}

void FinishJobFromError(const std::shared_ptr<AsyncTextureJob> &job, HRESULT hr)
{
	job->hr = hr;
	if (hr == E_NOTIMPL) {
		g_stats.fallbacks.fetch_add(1, std::memory_order_relaxed);
		job->state.store(AsyncJobState::FALLBACK_SYNC, std::memory_order_release);
	} else {
		g_stats.failures.fetch_add(1, std::memory_order_relaxed);
		job->state.store(AsyncJobState::FAILED, std::memory_order_release);
	}
}

struct InFlightBatch
{
	HANDLE event = nullptr;
	ComPtr<ID3D12Device> d12dev;
	std::vector<PreparedTexture> items;
	std::vector<ComPtr<ID3D11Texture2D>> d11s;
	std::vector<ComPtr<ID3D12Resource>> d12s;
	UINT64 fence_val = 0;
	uint64_t bytes = 0;
	std::chrono::steady_clock::time_point t0;
};

void RetryBatchOneByOne(ID3D12Device *d12dev, std::vector<PreparedTexture> &items)
{
	size_t ok_count = 0;
	for (PreparedTexture &pt : items) {
		if (pt.item.job->cancelled.load(std::memory_order_acquire))
			continue;

		if (pt.is_mem_dest && pt.d11) {
			pt.item.job->resource = pt.d11;
			pt.item.job->fence_value = 0;
			pt.item.job->byte_size = pt.resident_bytes;
			pt.item.job->hr = S_OK;
			pt.item.job->state.store(AsyncJobState::READY, std::memory_order_release);
			RecordLoadSuccessStats(pt, 0);
			++ok_count;
			continue;
		}

		const auto t_one = std::chrono::steady_clock::now();
		UINT64 one_fence = 0;
		HRESULT one_hr = E_FAIL;
		{
			std::lock_guard<std::mutex> submit_lock(g_submit_mutex);
			std::vector<ComPtr<ID3D11Texture2D>> one_d11;
			std::vector<ComPtr<ID3D12Resource>> one_d12;
			if (pt.d11 && pt.d12) {
				one_d11.push_back(pt.d11);
				one_d12.push_back(pt.d12);
			}
			std::vector<PreparedTexture> one_vec;
			one_vec.push_back(std::move(pt));
			std::vector<PreparedTexture *> one_ptr{&one_vec[0]};
			if (EnqueuePreparedRequestsSubmitLocked(one_vec[0])) {
				one_hr = SubmitBatchSubmitLocked(one_d11, one_d12, one_vec, one_fence);
				if (SUCCEEDED(one_hr))
					one_hr = FinalizeTailAndMemTexturesSubmitLocked(d12dev, one_ptr, one_fence);
			} else {
				one_hr = E_ABORT;
			}
			pt = std::move(one_vec[0]);
		}
		if (SUCCEEDED(one_hr)) {
			const uint64_t one_us = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t_one).count());
			pt.item.job->resource = pt.d11;
			pt.item.job->fence_value = pt.is_mem_dest ? 0 : one_fence;
			pt.item.job->byte_size = pt.resident_bytes;
			pt.item.job->hr = S_OK;
			pt.item.job->state.store(AsyncJobState::READY, std::memory_order_release);
			RecordLoadSuccessStats(pt, one_us);
			++ok_count;
		} else {
			FinishJobFromError(pt.item.job, one_hr);
		}
	}
	if (ok_count > 0) {
		char msg[160];
		std::snprintf(msg, sizeof(msg), "Async fallback isolated %zu/%zu texture(s)", ok_count, items.size());
		LogMsg(msg);
	}
}

void RetireInFlightBatch(
	InFlightBatch &&slot,
	std::deque<InFlightBatch> &in_flight,
	std::vector<HANDLE> &free_events)
{
	DWORD wr = WaitForSingleObject(slot.event, kDStorageTimeoutMs);
	if (wr != WAIT_OBJECT_0) {
		for (size_t i = 0; i < slot.d11s.size(); ++i)
			KeepAliveOnTimeout(slot.d11s[i], slot.d12s[i]);
		for (PreparedTexture &pt : slot.items)
			KeepAliveBufferOnTimeout(std::move(pt.mem_buffer));
		LogMsg("DirectStorage queue wait timed out (resources kept alive)", HRESULT_FROM_WIN32(WAIT_TIMEOUT));
		// Replace timed-out event rather than reusing it while GPU might still signal it.
		HANDLE replacement = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (replacement)
			free_events.push_back(replacement);
		for (PreparedTexture &pt : slot.items) {
			if (!pt.item.job->cancelled.load(std::memory_order_acquire))
				FinishJobFromError(pt.item.job, HRESULT_FROM_WIN32(WAIT_TIMEOUT));
		}
		return;
	}

	free_events.push_back(slot.event);

	HRESULT batch_hr = S_OK;
	{
		std::lock_guard<std::mutex> submit_lock(g_submit_mutex);
		HANDLE err_evt = g_ds_queue ? g_ds_queue->GetErrorEvent() : nullptr;
		if (err_evt && WaitForSingleObject(err_evt, 0) == WAIT_OBJECT_0) {
			DSTORAGE_ERROR_RECORD rec = {};
			g_ds_queue->RetrieveErrorRecord(&rec);
			LogMsg("DirectStorage request failed", rec.FirstFailure.HResult);
			batch_hr = FAILED(rec.FirstFailure.HResult) ? rec.FirstFailure.HResult : E_FAIL;
		} else {
			std::vector<PreparedTexture *> pt_ptrs;
			pt_ptrs.reserve(slot.items.size());
			for (PreparedTexture &pt : slot.items)
				pt_ptrs.push_back(&pt);
			batch_hr = FinalizeTailAndMemTexturesSubmitLocked(slot.d12dev.Get(), pt_ptrs, slot.fence_val);
		}
	}

	if (SUCCEEDED(batch_hr)) {
		const uint64_t total_us = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - slot.t0).count());
		const uint64_t per_tex_us = slot.items.empty() ? 0 : (total_us / slot.items.size());
		size_t gdds_cnt = 0;
		size_t dds_cnt = 0;
		for (PreparedTexture &pt : slot.items) {
			if (pt.item.job->cancelled.load(std::memory_order_acquire))
				continue;
			if (pt.is_gdds)
				++gdds_cnt;
			else
				++dds_cnt;
			pt.item.job->resource = pt.d11;
			pt.item.job->fence_value = pt.is_mem_dest ? 0 : slot.fence_val;
			pt.item.job->byte_size = pt.resident_bytes;
			pt.item.job->hr = S_OK;
			pt.item.job->state.store(AsyncJobState::READY, std::memory_order_release);
			RecordLoadSuccessStats(pt, per_tex_us);
		}
		const double ms = static_cast<double>(total_us) / 1000.0;
		char msg[192];
		std::snprintf(msg, sizeof(msg), "Async batch loaded %zu texture(s) [gdds=%zu, dds=%zu] in %.2f ms", slot.items.size(), gdds_cnt, dds_cnt, ms);
		LogMsg(msg);
		return;
	}

	if (slot.items.size() == 1) {
		if (!slot.items[0].item.job->cancelled.load(std::memory_order_acquire))
			FinishJobFromError(slot.items[0].item.job, batch_hr);
		return;
	}

	// Drain other in-flight batches so g_ds_queue is quiescent before one-by-one isolation.
	while (!in_flight.empty()) {
		InFlightBatch other = std::move(in_flight.front());
		in_flight.pop_front();
		RetireInFlightBatch(std::move(other), in_flight, free_events);
	}
	RetryBatchOneByOne(slot.d12dev.Get(), slot.items);
}

void DrainCompletedInFlight(std::deque<InFlightBatch> &in_flight, std::vector<HANDLE> &free_events)
{
	while (!in_flight.empty() && WaitForSingleObject(in_flight.front().event, 0) == WAIT_OBJECT_0) {
		InFlightBatch done = std::move(in_flight.front());
		in_flight.pop_front();
		RetireInFlightBatch(std::move(done), in_flight, free_events);
	}
}

void SubmitSubBatchAsync(
	ID3D12Device *d12dev,
	std::vector<PreparedTexture> &sub_batch,
	uint64_t sub_bytes,
	uint64_t staging_bytes,
	bool gpu_decomp_active,
	const std::chrono::steady_clock::time_point &batch_t0,
	std::deque<InFlightBatch> &in_flight,
	std::vector<HANDLE> &free_events)
{
	if (sub_batch.empty())
		return;

	const size_t max_in_flight = gpu_decomp_active ? 1u : kMaxInFlightBatches;
	const uint64_t staging_budget = (staging_bytes > 8ull * 1024ull * 1024ull)
	                                    ? (staging_bytes - 4ull * 1024ull * 1024ull)
	                                    : staging_bytes;
	auto calc_in_flight_bytes = [&]() {
		uint64_t sum = 0;
		for (const InFlightBatch &s : in_flight)
			sum += s.bytes;
		return sum;
	};

	DrainCompletedInFlight(in_flight, free_events);
	while (!in_flight.empty() &&
	       (in_flight.size() >= max_in_flight ||
	        free_events.empty() ||
	        calc_in_flight_bytes() + sub_bytes > staging_budget)) {
		InFlightBatch oldest = std::move(in_flight.front());
		in_flight.pop_front();
		RetireInFlightBatch(std::move(oldest), in_flight, free_events);
	}

	InFlightBatch slot;
	slot.event = free_events.back();
	free_events.pop_back();
	ResetEvent(slot.event);
	slot.d12dev = d12dev;
	slot.bytes = sub_bytes;
	slot.t0 = batch_t0;
	slot.d11s.reserve(sub_batch.size());
	slot.d12s.reserve(sub_batch.size());

	HRESULT submit_hr = E_FAIL;
	{
		std::lock_guard<std::mutex> submit_lock(g_submit_mutex);
		bool enq_ok = true;
		for (PreparedTexture &pt : sub_batch) {
			if (!EnqueuePreparedRequestsSubmitLocked(pt)) {
				enq_ok = false;
				break;
			}
			if (pt.d11 && pt.d12) {
				slot.d11s.push_back(pt.d11);
				slot.d12s.push_back(pt.d12);
			}
		}
		if (enq_ok && g_ds_queue && g_shared_fence) {
			ComPtr<IDStorageQueue1> q1;
			submit_hr = g_ds_queue.As(&q1);
			if (SUCCEEDED(submit_hr)) {
				slot.fence_val = ++g_fence_value;
				g_ds_queue->EnqueueSignal(g_shared_fence.Get(), slot.fence_val);
				q1->EnqueueSetEvent(slot.event);
				g_ds_queue->Submit();
				g_stats.batches_submitted.fetch_add(1, std::memory_order_relaxed);
			}
		} else {
			submit_hr = E_ABORT;
		}
	}

	if (FAILED(submit_hr)) {
		free_events.push_back(slot.event);
		for (PreparedTexture &pt : sub_batch) {
			if (!pt.item.job->cancelled.load(std::memory_order_acquire))
				FinishJobFromError(pt.item.job, submit_hr);
		}
		return;
	}

	slot.items = std::move(sub_batch);
	in_flight.push_back(std::move(slot));
}

void ProcessBatch(
	std::vector<AsyncWorkItem> &batch,
	std::deque<InFlightBatch> &in_flight,
	std::vector<HANDLE> &free_events)
{
	if (batch.empty())
		return;

	const auto t0 = std::chrono::steady_clock::now();

	ComPtr<ID3D12Device> d12dev;
	ComPtr<IDStorageFactory> ds_factory;
	bool init_ok = false;
	bool priority_vram_high = false;
	bool scene_vram_high = false;
	bool gpu_decomp_active = false;
	uint64_t staging_bytes = 32ull * 1024ull * 1024ull;
	ID3D11Device *first_dev = nullptr;
	for (const AsyncWorkItem &item : batch) {
		if (item.device) {
			first_dev = item.device;
			break;
		}
	}

	{
		std::lock_guard<std::mutex> state_lock(g_state_mutex);
		for (const AsyncWorkItem &item : batch) {
			if (item.is_warmup)
				EnsureInitializedLocked(item.device);
		}
		if (first_dev && EnsureInitializedLocked(first_dev)) {
			init_ok = true;
			d12dev = g_d12dev;
			ds_factory = g_ds_factory;
			staging_bytes = g_staging_buffer_bytes;
			gpu_decomp_active = g_gpu_decomp_active;
			priority_vram_high = IsVramHighForPreloadStateLocked(AsyncPreloadTier::PRIORITY_PRELOAD);
			scene_vram_high = IsVramHighForPreloadStateLocked(AsyncPreloadTier::SCENE_PRELOAD);
		}
	}

	std::vector<PreparedTexture> prepared;
	prepared.reserve(batch.size());
	const bool gdds_only_cfg = GetConfig().gdds_only;

	for (AsyncWorkItem &item : batch) {
		if (item.is_warmup)
			continue;
		if (!item.job || item.job->cancelled.load(std::memory_order_acquire))
			continue;

		item.job->state.store(AsyncJobState::LOADING, std::memory_order_release);

		if (item.misc_flags != 0) {
			FinishJobFromError(item.job, E_NOTIMPL);
			continue;
		}

		bool item_ok = init_ok && d12dev && ds_factory;
		if (item_ok && item.device != first_dev) {
			std::lock_guard<std::mutex> state_lock(g_state_mutex);
			item_ok = EnsureInitializedLocked(item.device);
			if (item_ok) {
				d12dev = g_d12dev;
				ds_factory = g_ds_factory;
			}
		}
		if (!item_ok) {
			FinishJobFromError(item.job, E_NOTIMPL);
			continue;
		}

		if ((item.tier == AsyncPreloadTier::PRIORITY_PRELOAD && priority_vram_high) ||
		    (item.tier == AsyncPreloadTier::SCENE_PRELOAD && scene_vram_high)) {
			item.job->hr = E_PENDING;
			item.job->state.store(AsyncJobState::DEFERRED, std::memory_order_release);
			continue;
		}

		PreparedTexture pt;
		pt.item = item;
		HRESULT hr = E_NOTIMPL;

		if (HasExtensionNoCase(item.filename, L".gdds")) {
			hr = PrepareGdds(item, item.filename, d12dev.Get(), ds_factory.Get(), pt);
		} else if (HasExtensionNoCase(item.filename, L".dds")) {
			std::wstring shadow_gdds;
			if (TryResolveShadowGdds(item.filename, shadow_gdds)) {
				hr = PrepareGdds(item, shadow_gdds, d12dev.Get(), ds_factory.Get(), pt);
				if (SUCCEEDED(hr)) {
					pt.used_shadow_gdds = true;
				} else {
					pt = PreparedTexture{};
					pt.item = item;
				}
			}
			if (!pt.used_shadow_gdds) {
				if (gdds_only_cfg)
					hr = E_NOTIMPL;
				else
					hr = PrepareDds(item, d12dev.Get(), ds_factory.Get(), pt);
			}
		}

		if (FAILED(hr) || pt.requests.empty()) {
			FinishJobFromError(item.job, FAILED(hr) ? hr : E_FAIL);
			continue;
		}

		prepared.push_back(std::move(pt));
	}

	if (prepared.empty())
		return;

	std::vector<PreparedTexture> sub_batch;
	size_t req_count = 0;
	uint64_t batch_bytes = 0;
	const uint64_t max_submit_bytes = (std::max)(8ull * 1024ull * 1024ull, staging_bytes / 2ull);
	auto sub_t0 = t0;

	for (PreparedTexture &pt : prepared) {
		const size_t pt_reqs = pt.requests.size();
		const uint64_t pt_bytes = pt.resident_bytes;
		if (pt_reqs > kMaxRequestsPerSubmit) {
			if (!sub_batch.empty()) {
				SubmitSubBatchAsync(d12dev.Get(), sub_batch, batch_bytes, staging_bytes, gpu_decomp_active, sub_t0, in_flight, free_events);
				sub_batch.clear();
				req_count = 0;
				batch_bytes = 0;
				sub_t0 = std::chrono::steady_clock::now();
			}
			FinishJobFromError(pt.item.job, E_NOTIMPL);
			continue;
		}
		if (!sub_batch.empty() && (req_count + pt_reqs > kMaxRequestsPerSubmit || batch_bytes + pt_bytes > max_submit_bytes)) {
			SubmitSubBatchAsync(d12dev.Get(), sub_batch, batch_bytes, staging_bytes, gpu_decomp_active, sub_t0, in_flight, free_events);
			sub_batch.clear();
			req_count = 0;
			batch_bytes = 0;
			sub_t0 = std::chrono::steady_clock::now();
		}
		req_count += pt_reqs;
		batch_bytes += pt_bytes;
		sub_batch.push_back(std::move(pt));
	}

	if (!sub_batch.empty())
		SubmitSubBatchAsync(d12dev.Get(), sub_batch, batch_bytes, staging_bytes, gpu_decomp_active, sub_t0, in_flight, free_events);
}

bool ReadExactFromHandle(HANDLE h, uint8_t *dst, size_t bytes)
{
	size_t done = 0;
	while (done < bytes) {
		const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(bytes - done, 64u * 1024u * 1024u));
		DWORD got = 0;
		if (!ReadFile(h, dst + done, chunk, &got, nullptr) || got == 0)
			return false;
		done += got;
	}
	return true;
}

HRESULT CreateTextureFromCpuMeta(
	ID3D11Device *device,
	const CpuDecodedTexture &meta,
	const uint8_t *pixels,
	ComPtr<ID3D11Texture2D> &out_tex)
{
	if (!device || !pixels || meta.mip_count == 0 || meta.mip_count > kMaxMipLevels)
		return E_INVALIDARG;

	D3D11_SUBRESOURCE_DATA init_data[kMaxMipLevels] = {};
	for (UINT m = 0; m < meta.mip_count; ++m) {
		init_data[m].pSysMem = pixels + meta.mip_offsets[m];
		init_data[m].SysMemPitch = meta.mip_row_pitches[m];
		init_data[m].SysMemSlicePitch = meta.mip_slice_pitches[m];
	}
	return device->CreateTexture2D(&meta.desc, init_data, &out_tex);
}

HRESULT DecodeGddsToCpuImpl(
	const std::wstring &file_path,
	UINT bind_flags,
	int color_space_override,
	IDStorageCompressionCodec *codec,
	std::vector<uint8_t> &file_buf,
	std::vector<uint8_t> &decomp_buf,
	CpuDecodedTexture &out_meta,
	UINT64 &out_resident_bytes)
{
	out_resident_bytes = 0;
	if (!codec)
		return E_INVALIDARG;

	HANDLE h = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());

	LARGE_INTEGER fsz_li = {};
	if (!GetFileSizeEx(h, &fsz_li) || fsz_li.QuadPart <= 0) {
		CloseHandle(h);
		return E_FAIL;
	}
	const uint64_t file_size = static_cast<uint64_t>(fsz_li.QuadPart);
	const size_t init_read = static_cast<size_t>((std::min<uint64_t>)(file_size, 512u));
	file_buf.resize(init_read);
	if (!ReadExactFromHandle(h, file_buf.data(), init_read)) {
		const HRESULT err = HRESULT_FROM_WIN32(GetLastError());
		CloseHandle(h);
		return FAILED(err) ? err : E_FAIL;
	}

	if (file_buf.size() >= 148 && std::memcmp(file_buf.data(), "GDDS", 4) == 0) {
		uint32_t stream_count = 0;
		std::memcpy(&stream_count, file_buf.data() + 124, sizeof(uint32_t));
		if (stream_count > 0 && stream_count <= kMaxGddsStreams) {
			const size_t needed = (std::min<size_t>)(static_cast<size_t>(file_size), 148 + static_cast<size_t>(stream_count) * 16 + 16);
			if (needed > file_buf.size()) {
				const size_t prev = file_buf.size();
				file_buf.resize(needed);
				if (!ReadExactFromHandle(h, file_buf.data() + prev, needed - prev)) {
					const HRESULT err = HRESULT_FROM_WIN32(GetLastError());
					CloseHandle(h);
					return FAILED(err) ? err : E_FAIL;
				}
			}
		}
	}

	GddsHeaderInfo info;
	if (!ParseGddsHeader(file_buf, file_size, info)) {
		CloseHandle(h);
		return E_FAIL;
	}
	if (info.array_size != 1 || info.mips == 0 || info.mips > kMaxMipLevels) {
		CloseHandle(h);
		return E_NOTIMPL;
	}

	const DXGI_FORMAT final_format = ApplyColorSpaceOverride(info.format, color_space_override);
	const uint32_t elem_bytes = FormatElementBytes(final_format);
	if (elem_bytes == 0) {
		CloseHandle(h);
		return E_NOTIMPL;
	}
	const bool is_bc = IsBlockCompressed(final_format);

	struct MipLayoutCpu
	{
		uint32_t row_bytes = 0;
		uint32_t num_rows = 0;
		uint64_t tight_bytes = 0;
	};
	MipLayoutCpu mips[kMaxMipLevels] = {};
	uint64_t expected_tight_total = 0;
	for (UINT m = 0; m < info.mips; ++m) {
		const UINT mw = (std::max)(1u, info.width >> m);
		const UINT mh = (std::max)(1u, info.height >> m);
		const uint32_t row_blocks = is_bc ? ((mw + 3u) / 4u) : mw;
		const uint32_t num_rows = is_bc ? ((mh + 3u) / 4u) : mh;
		const uint32_t row_bytes = row_blocks * elem_bytes;
		const uint64_t tight_bytes = static_cast<uint64_t>(row_bytes) * num_rows;
		mips[m].row_bytes = row_bytes;
		mips[m].num_rows = num_rows;
		mips[m].tight_bytes = tight_bytes;
		expected_tight_total += tight_bytes;
	}

	struct KeptStream
	{
		uint64_t file_offset = 0;
		uint32_t compressed = 0;
		uint32_t uncompressed = 0;
		size_t dst_offset = 0;
	};
	std::vector<KeptStream> kept_streams;
	kept_streams.reserve(info.streams.size());

	UINT skip_mips = 0;
	UINT eff_w = info.width;
	UINT eff_h = info.height;
	UINT eff_mips = info.mips;
	uint64_t total_decomp_bytes = 0;

	if (info.total_uncompressed == expected_tight_total) {
		const uint32_t max_tex_size = GetConfig().max_texture_size;
		if (max_tex_size > 0 && info.mips > 1) {
			while (skip_mips + 1 < info.mips &&
			       ((info.width >> skip_mips) > max_tex_size || (info.height >> skip_mips) > max_tex_size)) {
				++skip_mips;
			}
		}
		eff_w = (std::max)(1u, info.width >> skip_mips);
		eff_h = (std::max)(1u, info.height >> skip_mips);
		eff_mips = info.mips - skip_mips;

		size_t mip_dst_offsets[kMaxMipLevels] = {};
		for (UINT m = skip_mips; m < info.mips; ++m) {
			const UINT dst_m = m - skip_mips;
			mip_dst_offsets[dst_m] = static_cast<size_t>(total_decomp_bytes);
			total_decomp_bytes += mips[m].tight_bytes;
		}

		UINT cur_mip = 0;
		uint64_t mip_acc = 0;
		for (const GddsStream &s : info.streams) {
			while (cur_mip < info.mips && mip_acc >= mips[cur_mip].tight_bytes) {
				mip_acc = 0;
				++cur_mip;
			}
			if (cur_mip >= info.mips) {
				CloseHandle(h);
				return E_FAIL;
			}
			const MipLayoutCpu &ml = mips[cur_mip];
			if (s.uncompressed > ml.tight_bytes - mip_acc || ml.row_bytes == 0 ||
			    (mip_acc % ml.row_bytes) != 0 || (s.uncompressed % ml.row_bytes) != 0) {
				CloseHandle(h);
				return E_FAIL;
			}
			if (cur_mip >= skip_mips) {
				const UINT dst_m = cur_mip - skip_mips;
				kept_streams.push_back({s.offset, s.compressed, s.uncompressed, mip_dst_offsets[dst_m] + static_cast<size_t>(mip_acc)});
			}
			mip_acc += s.uncompressed;
			if (mip_acc == ml.tight_bytes) {
				mip_acc = 0;
				++cur_mip;
			}
		}
		if (cur_mip != info.mips || mip_acc != 0 || kept_streams.empty()) {
			CloseHandle(h);
			return E_FAIL;
		}
		out_resident_bytes = total_decomp_bytes;
	} else if (info.mips == 1 && mips[0].num_rows > 0) {
		const uint32_t row_pitch = (mips[0].row_bytes + 255u) & ~255u;
		const uint64_t full_pitched = static_cast<uint64_t>(row_pitch) * mips[0].num_rows;
		const uint64_t min_pitched = static_cast<uint64_t>(row_pitch) * (mips[0].num_rows - 1u) + mips[0].row_bytes;
		if (info.total_uncompressed != full_pitched && info.total_uncompressed != min_pitched) {
			CloseHandle(h);
			return E_FAIL;
		}
		total_decomp_bytes = info.total_uncompressed;
		uint64_t acc = 0;
		for (const GddsStream &s : info.streams) {
			kept_streams.push_back({s.offset, s.compressed, s.uncompressed, static_cast<size_t>(acc)});
			acc += s.uncompressed;
		}
		out_resident_bytes = expected_tight_total;
	} else {
		CloseHandle(h);
		return E_FAIL;
	}

	uint64_t min_off = kept_streams[0].file_offset;
	uint64_t max_end = kept_streams[0].file_offset + kept_streams[0].compressed;
	for (const KeptStream &ks : kept_streams) {
		if (ks.file_offset < min_off)
			min_off = ks.file_offset;
		if (ks.file_offset + ks.compressed > max_end)
			max_end = ks.file_offset + ks.compressed;
	}

	const uint64_t span = max_end - min_off;
	LARGE_INTEGER seek_li = {};
	seek_li.QuadPart = static_cast<LONGLONG>(min_off);
	if (span == 0 || !SetFilePointerEx(h, seek_li, nullptr, FILE_BEGIN)) {
		CloseHandle(h);
		return E_FAIL;
	}
	if (file_buf.size() < span)
		file_buf.resize(static_cast<size_t>(span));
	const bool read_ok = ReadExactFromHandle(h, file_buf.data(), static_cast<size_t>(span));
	const HRESULT read_err = read_ok ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	CloseHandle(h);
	if (!read_ok)
		return FAILED(read_err) ? read_err : E_FAIL;

	if (decomp_buf.size() < total_decomp_bytes)
		decomp_buf.resize(static_cast<size_t>(total_decomp_bytes));

	for (const KeptStream &ks : kept_streams) {
		size_t got = 0;
		HRESULT hr = codec->DecompressBuffer(
			file_buf.data() + static_cast<size_t>(ks.file_offset - min_off),
			ks.compressed,
			decomp_buf.data() + ks.dst_offset,
			ks.uncompressed,
			&got);
		if (FAILED(hr) || got != ks.uncompressed)
			return FAILED(hr) ? hr : E_FAIL;
	}

	out_meta.desc = MakeTexture2DDesc(eff_w, eff_h, eff_mips, final_format, bind_flags);
	out_meta.mip_count = eff_mips;
	if (info.total_uncompressed == expected_tight_total) {
		size_t cur_off = 0;
		for (UINT dst_m = 0; dst_m < eff_mips; ++dst_m) {
			const MipLayoutCpu &ml = mips[skip_mips + dst_m];
			out_meta.mip_offsets[dst_m] = cur_off;
			out_meta.mip_row_pitches[dst_m] = ml.row_bytes;
			out_meta.mip_slice_pitches[dst_m] = static_cast<UINT>(ml.tight_bytes);
			cur_off += static_cast<size_t>(ml.tight_bytes);
		}
	} else {
		const uint32_t row_pitch = (mips[0].row_bytes + 255u) & ~255u;
		out_meta.mip_offsets[0] = 0;
		out_meta.mip_row_pitches[0] = row_pitch;
		out_meta.mip_slice_pitches[0] = static_cast<UINT>(info.total_uncompressed);
	}
	return S_OK;
}

HRESULT DecodeGddsToCpu(
	const std::wstring &file_path,
	UINT bind_flags,
	int color_space_override,
	IDStorageCompressionCodec *codec,
	std::vector<uint8_t> &file_buf,
	std::unique_ptr<CpuDecodedTexture> &out_cpu,
	UINT64 &out_resident_bytes)
{
	auto cpu = std::make_unique<CpuDecodedTexture>();
	const HRESULT hr = DecodeGddsToCpuImpl(file_path, bind_flags, color_space_override, codec, file_buf, cpu->data, *cpu, out_resident_bytes);
	if (FAILED(hr))
		return hr;
	out_cpu = std::move(cpu);
	return S_OK;
}

HRESULT LoadGddsCpuDirect(
	ID3D11Device *device,
	const std::wstring &file_path,
	UINT bind_flags,
	int color_space_override,
	IDStorageCompressionCodec *codec,
	std::vector<uint8_t> &file_buf,
	std::vector<uint8_t> &decomp_buf,
	ComPtr<ID3D11Texture2D> &out_tex,
	UINT64 &out_resident_bytes)
{
	out_tex.Reset();
	if (!device)
		return E_INVALIDARG;
	CpuDecodedTexture meta;
	const HRESULT hr = DecodeGddsToCpuImpl(file_path, bind_flags, color_space_override, codec, file_buf, decomp_buf, meta, out_resident_bytes);
	if (FAILED(hr))
		return hr;
	return CreateTextureFromCpuMeta(device, meta, decomp_buf.data(), out_tex);
}

HRESULT DecodeDdsToCpuImpl(
	const std::wstring &file_path,
	UINT bind_flags,
	int color_space_override,
	std::vector<uint8_t> &decomp_buf,
	CpuDecodedTexture &out_meta,
	UINT64 &out_resident_bytes)
{
	out_resident_bytes = 0;

	HANDLE h = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());

	LARGE_INTEGER fsz_li = {};
	if (!GetFileSizeEx(h, &fsz_li) || fsz_li.QuadPart <= 0) {
		CloseHandle(h);
		return E_FAIL;
	}
	const uint64_t file_size = static_cast<uint64_t>(fsz_li.QuadPart);
	const size_t hdr_bytes = static_cast<size_t>((std::min<uint64_t>)(file_size, 512u));
	std::vector<uint8_t> hdr_buf(hdr_bytes);
	if (!ReadExactFromHandle(h, hdr_buf.data(), hdr_bytes)) {
		const HRESULT err = HRESULT_FROM_WIN32(GetLastError());
		CloseHandle(h);
		return FAILED(err) ? err : E_FAIL;
	}

	DdsParsedInfo info;
	if (!ParseStandard2dDds(hdr_buf, info)) {
		CloseHandle(h);
		return E_NOTIMPL;
	}

	const DXGI_FORMAT final_format = ApplyColorSpaceOverride(info.format, color_space_override);
	const bool is_bc = IsBlockCompressed(final_format);
	const uint32_t elem_bytes = FormatElementBytes(final_format);
	if (elem_bytes == 0) {
		CloseHandle(h);
		return E_NOTIMPL;
	}

	const uint32_t max_tex_size = GetConfig().max_texture_size;
	UINT skip_mips = 0;
	if (max_tex_size > 0 && info.mips > 1) {
		while (skip_mips + 1 < info.mips &&
		       ((info.width >> skip_mips) > max_tex_size || (info.height >> skip_mips) > max_tex_size)) {
			++skip_mips;
		}
	}
	const UINT eff_w = (std::max)(1u, info.width >> skip_mips);
	const UINT eff_h = (std::max)(1u, info.height >> skip_mips);
	const UINT eff_mips = info.mips - skip_mips;

	uint64_t cur_offset = info.data_offset;
	uint64_t read_start_offset = 0;
	uint64_t total_kept_bytes = 0;

	struct KeptMipCpu { uint32_t row_bytes; uint64_t mip_bytes; };
	KeptMipCpu kept_mips[kMaxMipLevels] = {};

	for (UINT m = 0; m < info.mips; ++m) {
		const UINT mw = (std::max)(1u, info.width >> m);
		const UINT mh = (std::max)(1u, info.height >> m);
		const uint32_t row_blocks = is_bc ? ((mw + 3u) / 4u) : mw;
		const uint32_t num_rows = is_bc ? ((mh + 3u) / 4u) : mh;
		const uint32_t row_bytes = row_blocks * elem_bytes;
		const uint64_t mip_bytes = static_cast<uint64_t>(row_bytes) * num_rows;

		if (cur_offset + mip_bytes > file_size) {
			CloseHandle(h);
			return E_FAIL;
		}
		if (m >= skip_mips) {
			if (m == skip_mips)
				read_start_offset = cur_offset;
			const UINT dst_m = m - skip_mips;
			kept_mips[dst_m].row_bytes = row_bytes;
			kept_mips[dst_m].mip_bytes = mip_bytes;
			total_kept_bytes += mip_bytes;
		}
		cur_offset += mip_bytes;
	}

	if (total_kept_bytes == 0) {
		CloseHandle(h);
		return E_FAIL;
	}

	LARGE_INTEGER seek_li = {};
	seek_li.QuadPart = static_cast<LONGLONG>(read_start_offset);
	if (!SetFilePointerEx(h, seek_li, nullptr, FILE_BEGIN)) {
		CloseHandle(h);
		return E_FAIL;
	}
	if (decomp_buf.size() < total_kept_bytes)
		decomp_buf.resize(static_cast<size_t>(total_kept_bytes));
	const bool read_ok = ReadExactFromHandle(h, decomp_buf.data(), static_cast<size_t>(total_kept_bytes));
	const HRESULT read_err = read_ok ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	CloseHandle(h);
	if (!read_ok)
		return FAILED(read_err) ? read_err : E_FAIL;

	out_resident_bytes = total_kept_bytes;
	out_meta.desc = MakeTexture2DDesc(eff_w, eff_h, eff_mips, final_format, bind_flags);
	out_meta.mip_count = eff_mips;
	size_t mem_off = 0;
	for (UINT dst_m = 0; dst_m < eff_mips; ++dst_m) {
		out_meta.mip_offsets[dst_m] = mem_off;
		out_meta.mip_row_pitches[dst_m] = kept_mips[dst_m].row_bytes;
		out_meta.mip_slice_pitches[dst_m] = static_cast<UINT>(kept_mips[dst_m].mip_bytes);
		mem_off += static_cast<size_t>(kept_mips[dst_m].mip_bytes);
	}
	return S_OK;
}

HRESULT DecodeDdsToCpu(
	const std::wstring &file_path,
	UINT bind_flags,
	int color_space_override,
	std::unique_ptr<CpuDecodedTexture> &out_cpu,
	UINT64 &out_resident_bytes)
{
	auto cpu = std::make_unique<CpuDecodedTexture>();
	const HRESULT hr = DecodeDdsToCpuImpl(file_path, bind_flags, color_space_override, cpu->data, *cpu, out_resident_bytes);
	if (FAILED(hr))
		return hr;
	out_cpu = std::move(cpu);
	return S_OK;
}

HRESULT LoadDdsCpuDirect(
	ID3D11Device *device,
	const std::wstring &file_path,
	UINT bind_flags,
	int color_space_override,
	std::vector<uint8_t> &decomp_buf,
	ComPtr<ID3D11Texture2D> &out_tex,
	UINT64 &out_resident_bytes)
{
	out_tex.Reset();
	if (!device)
		return E_INVALIDARG;
	CpuDecodedTexture meta;
	const HRESULT hr = DecodeDdsToCpuImpl(file_path, bind_flags, color_space_override, decomp_buf, meta, out_resident_bytes);
	if (FAILED(hr))
		return hr;
	return CreateTextureFromCpuMeta(device, meta, decomp_buf.data(), out_tex);
}

void ProcessOneCpuDirectItem(
	AsyncWorkItem &item,
	IDStorageCompressionCodec *codec,
	std::vector<uint8_t> &file_buf,
	std::vector<uint8_t> &decomp_buf)
{
	if (item.is_warmup) {
		std::lock_guard<std::mutex> state_lock(g_state_mutex);
		EnsureInitializedLocked(item.device);
		return;
	}
	if (!item.job || item.job->cancelled.load(std::memory_order_acquire))
		return;

	item.job->state.store(AsyncJobState::LOADING, std::memory_order_release);

	if (item.misc_flags != 0 || !item.device) {
		FinishJobFromError(item.job, E_NOTIMPL);
		return;
	}

	if (!g_initialized.load(std::memory_order_acquire)) {
		std::lock_guard<std::mutex> state_lock(g_state_mutex);
		if (!EnsureInitializedLocked(item.device)) {
			FinishJobFromError(item.job, E_NOTIMPL);
			return;
		}
	}

	if (item.tier != AsyncPreloadTier::ON_DEMAND) {
		bool vram_high = false;
		{
			std::lock_guard<std::mutex> state_lock(g_state_mutex);
			vram_high = IsVramHighForPreloadStateLocked(item.tier);
		}
		if (vram_high) {
			item.job->hr = E_PENDING;
			item.job->state.store(AsyncJobState::DEFERRED, std::memory_order_release);
			return;
		}
	}

	const bool defer_create = g_cpu_direct_defer_create.load(std::memory_order_acquire);
	if (defer_create && item.tier != AsyncPreloadTier::ON_DEMAND &&
	    g_pending_cpu_bytes.load(std::memory_order_relaxed) >= kMaxPendingCpuPreloadBytes) {
		item.job->hr = E_PENDING;
		item.job->state.store(AsyncJobState::DEFERRED, std::memory_order_release);
		return;
	}

	const auto t0 = std::chrono::steady_clock::now();
	ComPtr<ID3D11Texture2D> tex;
	std::unique_ptr<CpuDecodedTexture> cpu_tex;
	UINT64 resident_bytes = 0;
	bool is_gdds = false;
	bool used_shadow_gdds = false;
	HRESULT hr = E_NOTIMPL;

	if (HasExtensionNoCase(item.filename, L".gdds")) {
		is_gdds = true;
		if (defer_create)
			hr = DecodeGddsToCpu(item.filename, item.bind_flags, item.color_space_override, codec, file_buf, cpu_tex, resident_bytes);
		else
			hr = LoadGddsCpuDirect(item.device, item.filename, item.bind_flags, item.color_space_override, codec, file_buf, decomp_buf, tex, resident_bytes);
	} else if (HasExtensionNoCase(item.filename, L".dds")) {
		std::wstring shadow_gdds;
		if (TryResolveShadowGdds(item.filename, shadow_gdds)) {
			if (defer_create)
				hr = DecodeGddsToCpu(shadow_gdds, item.bind_flags, item.color_space_override, codec, file_buf, cpu_tex, resident_bytes);
			else
				hr = LoadGddsCpuDirect(item.device, shadow_gdds, item.bind_flags, item.color_space_override, codec, file_buf, decomp_buf, tex, resident_bytes);
			if (SUCCEEDED(hr) && (defer_create ? static_cast<bool>(cpu_tex) : static_cast<bool>(tex))) {
				is_gdds = true;
				used_shadow_gdds = true;
			}
		}
		if (!used_shadow_gdds) {
			if (GetConfig().gdds_only) {
				hr = E_NOTIMPL;
			} else if (defer_create) {
				hr = DecodeDdsToCpu(item.filename, item.bind_flags, item.color_space_override, cpu_tex, resident_bytes);
			} else {
				hr = LoadDdsCpuDirect(item.device, item.filename, item.bind_flags, item.color_space_override, decomp_buf, tex, resident_bytes);
			}
		}
	}

	if (FAILED(hr) || (defer_create ? !cpu_tex : !tex)) {
		FinishJobFromError(item.job, FAILED(hr) ? hr : E_FAIL);
		return;
	}

	if (item.job->cancelled.load(std::memory_order_acquire))
		return;

	const uint64_t elapsed_us = static_cast<uint64_t>(
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());

	if (defer_create) {
		cpu_tex->pending_tracked_bytes = cpu_tex->data.size();
		g_pending_cpu_bytes.fetch_add(cpu_tex->pending_tracked_bytes, std::memory_order_relaxed);
		item.job->cpu_tex = std::move(cpu_tex);
	} else {
		item.job->resource = tex;
	}
	item.job->fence_value = 0;
	item.job->byte_size = resident_bytes;
	item.job->hr = S_OK;
	item.job->state.store(AsyncJobState::READY, std::memory_order_release);

	g_stats.textures_loaded.fetch_add(1, std::memory_order_relaxed);
	if (is_gdds)
		g_stats.gdds_loaded.fetch_add(1, std::memory_order_relaxed);
	else
		g_stats.dds_loaded.fetch_add(1, std::memory_order_relaxed);
	if (used_shadow_gdds)
		g_stats.shadow_gdds_hits.fetch_add(1, std::memory_order_relaxed);
	g_stats.batches_submitted.fetch_add(1, std::memory_order_relaxed);
	g_stats.total_bytes_loaded.fetch_add(resident_bytes, std::memory_order_relaxed);
	g_stats.total_load_us.fetch_add(elapsed_us, std::memory_order_relaxed);
}

void CpuDirectWorkerLoop()
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

	ComPtr<IDStorageCompressionCodec> codec;
	if (g_pfn_create_codec)
		g_pfn_create_codec(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, 1u, IID_PPV_ARGS(&codec));

	std::vector<uint8_t> file_buf;
	std::vector<uint8_t> decomp_buf;

	for (;;) {
		AsyncWorkItem item;
		bool have_item = false;
		bool should_exit = false;
		{
			std::unique_lock<std::mutex> lock(g_queue_mutex);
			g_queue_cv.wait(lock, []() {
				return g_worker_stop || !g_q_ondemand.empty() || !g_q_priority.empty() || !g_q_scene.empty();
			});

			auto pop_one = [&](std::deque<AsyncWorkItem> &q) -> bool {
				while (!q.empty()) {
					item = std::move(q.front());
					q.pop_front();
					if (item.is_warmup || (item.job && !item.job->cancelled.load(std::memory_order_acquire)))
						return true;
				}
				return false;
			};

			have_item = pop_one(g_q_ondemand) || pop_one(g_q_priority) || pop_one(g_q_scene);
			if (!have_item && g_worker_stop && g_q_ondemand.empty() && g_q_priority.empty() && g_q_scene.empty())
				should_exit = true;
		}

		if (should_exit)
			break;
		if (have_item)
			ProcessOneCpuDirectItem(item, codec.Get(), file_buf, decomp_buf);
	}
}

bool PopFromQueue(std::deque<AsyncWorkItem> &q, std::vector<AsyncWorkItem> &batch, bool &only_preload_so_far)
{
	while (!q.empty() && batch.size() < kMaxAsyncBatchSize) {
		AsyncWorkItem item = std::move(q.front());
		q.pop_front();
		if (item.is_warmup) {
			batch.push_back(std::move(item));
			continue;
		}
		if (item.job && !item.job->cancelled.load(std::memory_order_acquire)) {
			if (item.tier == AsyncPreloadTier::ON_DEMAND)
				only_preload_so_far = false;
			batch.push_back(std::move(item));
		}
	}
	return batch.size() >= kMaxAsyncBatchSize;
}

void AsyncWorkerLoop()
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

	std::deque<InFlightBatch> in_flight;
	std::vector<HANDLE> free_events;
	free_events.reserve(kMaxInFlightBatches);
	for (size_t i = 0; i < kMaxInFlightBatches; ++i) {
		HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (ev)
			free_events.push_back(ev);
	}

	for (;;) {
		DrainCompletedInFlight(in_flight, free_events);

		std::vector<AsyncWorkItem> batch;
		bool should_exit = false;
		{
			std::unique_lock<std::mutex> lock(g_queue_mutex);

			bool only_preload_so_far = true;
			auto pop_all_tiers = [&]() {
				if (!PopFromQueue(g_q_ondemand, batch, only_preload_so_far))
					if (!PopFromQueue(g_q_priority, batch, only_preload_so_far))
						PopFromQueue(g_q_scene, batch, only_preload_so_far);
			};

			pop_all_tiers();

			if (!g_worker_stop && !batch.empty() && in_flight.empty() && only_preload_so_far &&
			    batch.size() < kMaxAsyncBatchSize && g_q_ondemand.empty()) {
				g_queue_cv.wait_for(lock, std::chrono::milliseconds(1), [&]() {
					const size_t queued = g_q_ondemand.size() + g_q_priority.size() + g_q_scene.size();
					return g_worker_stop || !g_q_ondemand.empty() || queued + batch.size() >= kMaxAsyncBatchSize;
				});
				pop_all_tiers();
			}

			should_exit = g_worker_stop && batch.empty() && g_q_ondemand.empty() && g_q_priority.empty() && g_q_scene.empty();
		}

		if (should_exit)
			break;

		if (!batch.empty()) {
			bool cpu_direct_mode = false;
			{
				ID3D11Device *first_dev = nullptr;
				for (const AsyncWorkItem &it : batch) {
					if (it.device) {
						first_dev = it.device;
						break;
					}
				}
				std::lock_guard<std::mutex> state_lock(g_state_mutex);
				for (const AsyncWorkItem &it : batch) {
					if (it.is_warmup)
						EnsureInitializedLocked(it.device);
				}
				if (first_dev)
					EnsureInitializedLocked(first_dev);
				cpu_direct_mode = g_cpu_direct_active;
			}

			if (cpu_direct_mode) {
				uint32_t worker_cnt = 1;
				{
					std::lock_guard<std::mutex> state_lock(g_state_mutex);
					worker_cnt = g_cpu_direct_workers;
				}
				{
					std::lock_guard<std::mutex> qlock(g_queue_mutex);
					for (auto rit = batch.rbegin(); rit != batch.rend(); ++rit) {
						if (rit->is_warmup || !rit->job || rit->job->cancelled.load(std::memory_order_acquire))
							continue;
						switch (rit->tier) {
						case AsyncPreloadTier::ON_DEMAND:
							g_q_ondemand.push_front(std::move(*rit));
							break;
						case AsyncPreloadTier::PRIORITY_PRELOAD:
							g_q_priority.push_front(std::move(*rit));
							break;
						case AsyncPreloadTier::SCENE_PRELOAD:
						default:
							g_q_scene.push_front(std::move(*rit));
							break;
						}
					}
					if (!g_worker_stop && g_extra_workers.empty() && worker_cnt > 1) {
						for (uint32_t w = 1; w < worker_cnt; ++w)
							g_extra_workers.emplace_back(CpuDirectWorkerLoop);
					}
				}
				g_queue_cv.notify_all();
				for (HANDLE ev : free_events) {
					if (ev)
						CloseHandle(ev);
				}
				free_events.clear();
				CpuDirectWorkerLoop();
				return;
			}

			ProcessBatch(batch, in_flight, free_events);
			continue;
		}

		HANDLE waits[2] = {};
		DWORD wait_count = 0;
		if (g_queue_wake_event)
			waits[wait_count++] = g_queue_wake_event;
		if (!in_flight.empty() && in_flight.front().event)
			waits[wait_count++] = in_flight.front().event;
		if (wait_count > 0)
			WaitForMultipleObjects(wait_count, waits, FALSE, INFINITE);
		else
			Sleep(1);
	}

	while (!in_flight.empty()) {
		InFlightBatch slot = std::move(in_flight.front());
		in_flight.pop_front();
		RetireInFlightBatch(std::move(slot), in_flight, free_events);
	}

	for (HANDLE ev : free_events) {
		if (ev)
			CloseHandle(ev);
	}
}

void EnsureWorkerStartedLocked()
{
	if (!g_queue_wake_event)
		g_queue_wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!g_worker_started) {
		g_worker_stop = false;
		g_worker_started = true;
		g_worker_thread = std::thread(AsyncWorkerLoop);
	}
}

} // namespace

CpuDecodedTexture::~CpuDecodedTexture()
{
	if (pending_tracked_bytes > 0) {
		g_pending_cpu_bytes.fetch_sub(pending_tracked_bytes, std::memory_order_relaxed);
		pending_tracked_bytes = 0;
	}
}

ID3D11Resource *AsyncTextureJob::MaterializeOrTakeResource(ID3D11Device *device)
{
	if (resource)
		return resource.Detach();
	if (!cpu_tex || !device)
		return nullptr;

	ComPtr<ID3D11Texture2D> tex;
	const HRESULT create_hr = CreateTextureFromCpuMeta(device, *cpu_tex, cpu_tex->data.data(), tex);
	cpu_tex.reset();
	if (FAILED(create_hr) || !tex) {
		this->hr = FAILED(create_hr) ? create_hr : E_FAIL;
		return nullptr;
	}
	return tex.Detach();
}

void SetConfig(const DirectStorageConfig &cfg)
{
	std::lock_guard<std::mutex> lock(g_config_mutex);
	g_config_seq.fetch_add(1, std::memory_order_release);
	g_config = cfg;
	g_config_seq.fetch_add(1, std::memory_order_release);
}

DirectStorageConfig GetConfig()
{
	DirectStorageConfig out;
	for (;;) {
		const uint64_t s1 = g_config_seq.load(std::memory_order_acquire);
		if ((s1 & 1ull) != 0) {
			std::this_thread::yield();
			continue;
		}
		out = g_config;
		std::atomic_thread_fence(std::memory_order_acquire);
		const uint64_t s2 = g_config_seq.load(std::memory_order_relaxed);
		if (s1 == s2)
			break;
	}
	return out;
}

DirectStorageStats GetStats()
{
	DirectStorageStats s;
	s.textures_loaded = g_stats.textures_loaded.load(std::memory_order_relaxed);
	s.gdds_loaded = g_stats.gdds_loaded.load(std::memory_order_relaxed);
	s.dds_loaded = g_stats.dds_loaded.load(std::memory_order_relaxed);
	s.shadow_gdds_hits = g_stats.shadow_gdds_hits.load(std::memory_order_relaxed);
	s.fallbacks = g_stats.fallbacks.load(std::memory_order_relaxed);
	s.failures = g_stats.failures.load(std::memory_order_relaxed);
	s.batches_submitted = g_stats.batches_submitted.load(std::memory_order_relaxed);
	s.total_bytes_loaded = g_stats.total_bytes_loaded.load(std::memory_order_relaxed);
	s.total_load_us = g_stats.total_load_us.load(std::memory_order_relaxed);
	return s;
}

void LogStatsSummary()
{
	const DirectStorageStats s = GetStats();
	if (s.textures_loaded == 0 && s.fallbacks == 0 && s.failures == 0)
		return;
	const double mb = static_cast<double>(s.total_bytes_loaded) / (1024.0 * 1024.0);
	const double avg_ms = s.textures_loaded ? (static_cast<double>(s.total_load_us) / 1000.0 / static_cast<double>(s.textures_loaded)) : 0.0;
	char msg[320];
	std::snprintf(
		msg, sizeof(msg),
		"Stats: loaded=%llu (gdds=%llu, dds=%llu, shadowHits=%llu), fallbacks=%llu, failures=%llu, batches=%llu, data=%.1fMB, avg=%.2fms/tex",
		static_cast<unsigned long long>(s.textures_loaded),
		static_cast<unsigned long long>(s.gdds_loaded),
		static_cast<unsigned long long>(s.dds_loaded),
		static_cast<unsigned long long>(s.shadow_gdds_hits),
		static_cast<unsigned long long>(s.fallbacks),
		static_cast<unsigned long long>(s.failures),
		static_cast<unsigned long long>(s.batches_submitted),
		mb,
		avg_ms);
	LogMsg(msg);
}

bool IsUmaAdapter()
{
	std::lock_guard<std::mutex> lock(g_state_mutex);
	return g_is_uma;
}

UINT64 GetEffectiveSoftCapBytes()
{
	const DirectStorageConfig cfg = GetConfig();
	std::lock_guard<std::mutex> lock(g_state_mutex);
	return ComputeAutoSoftCapBytes(g_is_uma, g_detected_vram_budget, cfg.vram_soft_cap_mb);
}

HRESULT CreateGddsTextureFromFileEx(
	ID3D11Device *device,
	const wchar_t *filename,
	UINT bind_flags,
	UINT misc_flags,
	int color_space_override,
	ID3D11Resource **out_resource)
{
	if (!device || !filename || !out_resource)
		return E_INVALIDARG;
	*out_resource = nullptr;

	if (misc_flags != 0 || !GetConfig().enabled)
		return E_NOTIMPL;

	const auto t0 = std::chrono::steady_clock::now();

	AsyncWorkItem item;
	item.device = device;
	item.filename = filename;
	item.bind_flags = bind_flags;
	item.misc_flags = misc_flags;
	item.color_space_override = color_space_override;

	ComPtr<ID3D12Device> d12dev;
	ComPtr<IDStorageFactory> ds_factory;
	ComPtr<IDStorageCompressionCodec> sync_codec;
	bool use_cpu_direct = false;
	{
		std::lock_guard<std::mutex> state_lock(g_state_mutex);
		if (!EnsureInitializedLocked(device))
			return E_FAIL;
		use_cpu_direct = g_cpu_direct_active;
		d12dev = g_d12dev;
		ds_factory = g_ds_factory;
	}

	if (use_cpu_direct) {
		std::lock_guard<std::mutex> sc_lock(g_sync_codec_mutex);
		sync_codec = g_sync_codec;
		if (!sync_codec)
			return E_FAIL;
		ComPtr<ID3D11Texture2D> tex;
		UINT64 resident_bytes = 0;
		std::vector<uint8_t> file_buf, decomp_buf;
		HRESULT hr = LoadGddsCpuDirect(device, filename, bind_flags, color_space_override, sync_codec.Get(), file_buf, decomp_buf, tex, resident_bytes);
		if (FAILED(hr) || !tex)
			return FAILED(hr) ? hr : E_FAIL;
		const uint64_t elapsed_us = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
		g_stats.textures_loaded.fetch_add(1, std::memory_order_relaxed);
		g_stats.gdds_loaded.fetch_add(1, std::memory_order_relaxed);
		g_stats.total_bytes_loaded.fetch_add(resident_bytes, std::memory_order_relaxed);
		g_stats.total_load_us.fetch_add(elapsed_us, std::memory_order_relaxed);
		*out_resource = tex.Detach();
		return S_OK;
	}

	PreparedTexture pt;
	pt.item = item;
	HRESULT hr = PrepareGdds(item, item.filename, d12dev.Get(), ds_factory.Get(), pt);
	if (FAILED(hr) || pt.requests.empty())
		return FAILED(hr) ? hr : E_FAIL;
	if (pt.requests.size() > kMaxRequestsPerSubmit)
		return E_NOTIMPL;

	UINT64 fence_val = 0;
	{
		std::lock_guard<std::mutex> submit_lock(g_submit_mutex);
		std::vector<ComPtr<ID3D11Texture2D>> d11s;
		std::vector<ComPtr<ID3D12Resource>> d12s;
		if (pt.d11 && pt.d12) {
			d11s.push_back(pt.d11);
			d12s.push_back(pt.d12);
		}
		std::vector<PreparedTexture> pt_vec;
		pt_vec.push_back(std::move(pt));
		std::vector<PreparedTexture *> pt_ptrs{&pt_vec[0]};
		if (EnqueuePreparedRequestsSubmitLocked(pt_vec[0])) {
			hr = SubmitBatchSubmitLocked(d11s, d12s, pt_vec, fence_val);
			if (SUCCEEDED(hr))
				hr = FinalizeTailAndMemTexturesSubmitLocked(d12dev.Get(), pt_ptrs, fence_val);
		} else {
			hr = E_ABORT;
		}
		pt = std::move(pt_vec[0]);
	}
	if (FAILED(hr))
		return hr;

	WaitFenceOnImmediateContext(device, pt.is_mem_dest ? 0 : fence_val);
	const uint64_t elapsed_us = static_cast<uint64_t>(
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
	RecordLoadSuccessStats(pt, elapsed_us);

	*out_resource = pt.d11.Detach();
	return S_OK;
}

HRESULT CreateDdsTextureFromFileEx(
	ID3D11Device *device,
	const wchar_t *filename,
	UINT bind_flags,
	UINT misc_flags,
	int color_space_override,
	ID3D11Resource **out_resource)
{
	if (!device || !filename || !out_resource)
		return E_INVALIDARG;
	*out_resource = nullptr;

	if (misc_flags != 0 || !GetConfig().enabled)
		return E_NOTIMPL;

	const auto t0 = std::chrono::steady_clock::now();

	AsyncWorkItem item;
	item.device = device;
	item.filename = filename;
	item.bind_flags = bind_flags;
	item.misc_flags = misc_flags;
	item.color_space_override = color_space_override;

	ComPtr<ID3D12Device> d12dev;
	ComPtr<IDStorageFactory> ds_factory;
	ComPtr<IDStorageCompressionCodec> sync_codec;
	bool use_cpu_direct = false;
	{
		std::lock_guard<std::mutex> state_lock(g_state_mutex);
		if (!EnsureInitializedLocked(device))
			return E_FAIL;
		use_cpu_direct = g_cpu_direct_active;
		d12dev = g_d12dev;
		ds_factory = g_ds_factory;
	}

	if (use_cpu_direct) {
		ComPtr<ID3D11Texture2D> tex;
		UINT64 resident_bytes = 0;
		bool is_gdds = false;
		bool used_shadow_gdds = false;
		HRESULT hr = E_NOTIMPL;
		std::wstring shadow_gdds;
		if (TryResolveShadowGdds(item.filename, shadow_gdds)) {
			std::lock_guard<std::mutex> sc_lock(g_sync_codec_mutex);
			sync_codec = g_sync_codec;
			if (sync_codec) {
				std::vector<uint8_t> file_buf, decomp_buf;
				hr = LoadGddsCpuDirect(device, shadow_gdds, bind_flags, color_space_override, sync_codec.Get(), file_buf, decomp_buf, tex, resident_bytes);
				if (SUCCEEDED(hr) && tex) {
					is_gdds = true;
					used_shadow_gdds = true;
				}
			}
		}
		if (!used_shadow_gdds) {
			if (GetConfig().gdds_only)
				return E_NOTIMPL;
			std::vector<uint8_t> decomp_buf;
			hr = LoadDdsCpuDirect(device, item.filename, bind_flags, color_space_override, decomp_buf, tex, resident_bytes);
		}
		if (FAILED(hr) || !tex)
			return FAILED(hr) ? hr : E_FAIL;
		const uint64_t elapsed_us = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
		g_stats.textures_loaded.fetch_add(1, std::memory_order_relaxed);
		if (is_gdds)
			g_stats.gdds_loaded.fetch_add(1, std::memory_order_relaxed);
		else
			g_stats.dds_loaded.fetch_add(1, std::memory_order_relaxed);
		if (used_shadow_gdds)
			g_stats.shadow_gdds_hits.fetch_add(1, std::memory_order_relaxed);
		g_stats.total_bytes_loaded.fetch_add(resident_bytes, std::memory_order_relaxed);
		g_stats.total_load_us.fetch_add(elapsed_us, std::memory_order_relaxed);
		*out_resource = tex.Detach();
		return S_OK;
	}

	PreparedTexture pt;
	pt.item = item;
	HRESULT hr = E_NOTIMPL;
	std::wstring shadow_gdds;
	if (TryResolveShadowGdds(item.filename, shadow_gdds)) {
		hr = PrepareGdds(item, shadow_gdds, d12dev.Get(), ds_factory.Get(), pt);
		if (SUCCEEDED(hr)) {
			pt.used_shadow_gdds = true;
		} else {
			pt = PreparedTexture{};
			pt.item = item;
		}
	}
	if (!pt.used_shadow_gdds) {
		if (GetConfig().gdds_only)
			return E_NOTIMPL;
		hr = PrepareDds(item, d12dev.Get(), ds_factory.Get(), pt);
	}

	if (FAILED(hr) || pt.requests.empty())
		return FAILED(hr) ? hr : E_FAIL;
	if (pt.requests.size() > kMaxRequestsPerSubmit)
		return E_NOTIMPL;

	UINT64 fence_val = 0;
	{
		std::lock_guard<std::mutex> submit_lock(g_submit_mutex);
		std::vector<ComPtr<ID3D11Texture2D>> d11s;
		std::vector<ComPtr<ID3D12Resource>> d12s;
		if (pt.d11 && pt.d12) {
			d11s.push_back(pt.d11);
			d12s.push_back(pt.d12);
		}
		std::vector<PreparedTexture> pt_vec;
		pt_vec.push_back(std::move(pt));
		std::vector<PreparedTexture *> pt_ptrs{&pt_vec[0]};
		if (EnqueuePreparedRequestsSubmitLocked(pt_vec[0])) {
			hr = SubmitBatchSubmitLocked(d11s, d12s, pt_vec, fence_val);
			if (SUCCEEDED(hr))
				hr = FinalizeTailAndMemTexturesSubmitLocked(d12dev.Get(), pt_ptrs, fence_val);
		} else {
			hr = E_ABORT;
		}
		pt = std::move(pt_vec[0]);
	}
	if (FAILED(hr))
		return hr;

	WaitFenceOnImmediateContext(device, pt.is_mem_dest ? 0 : fence_val);
	const uint64_t elapsed_us = static_cast<uint64_t>(
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
	RecordLoadSuccessStats(pt, elapsed_us);

	*out_resource = pt.d11.Detach();
	return S_OK;
}

void WarmupAsync(ID3D11Device *device)
{
	if (!device || !GetConfig().enabled || g_initialized.load(std::memory_order_acquire) || g_init_failed.load(std::memory_order_acquire))
		return;

	AsyncWorkItem item;
	item.is_warmup = true;
	item.device = device;

	{
		std::lock_guard<std::mutex> lock(g_queue_mutex);
		EnsureWorkerStartedLocked();
		g_q_ondemand.push_front(std::move(item));
		if (g_queue_wake_event)
			SetEvent(g_queue_wake_event);
	}
	g_queue_cv.notify_one();
}

std::shared_ptr<AsyncTextureJob> EnqueueAsync(
	ID3D11Device *device,
	const wchar_t *filename,
	UINT bind_flags,
	UINT misc_flags,
	int color_space_override,
	AsyncPreloadTier tier)
{
	auto job = std::make_shared<AsyncTextureJob>();
	if (!device || !filename || !filename[0]) {
		job->hr = E_INVALIDARG;
		job->state.store(AsyncJobState::FAILED, std::memory_order_release);
		return job;
	}
	const DirectStorageConfig cfg = GetConfig();
	if (!cfg.enabled || !cfg.async_loading || misc_flags != 0 || g_init_failed.load(std::memory_order_acquire)) {
		job->hr = E_NOTIMPL;
		job->state.store(AsyncJobState::FALLBACK_SYNC, std::memory_order_release);
		return job;
	}

	job->created_bind_flags = (bind_flags != 0) ? bind_flags : D3D11_BIND_SHADER_RESOURCE;

	AsyncWorkItem item;
	item.is_warmup = false;
	item.device = device;
	item.filename = filename;
	item.bind_flags = bind_flags;
	item.misc_flags = misc_flags;
	item.color_space_override = color_space_override;
	item.tier = tier;
	item.job = job;

	{
		std::lock_guard<std::mutex> lock(g_queue_mutex);
		EnsureWorkerStartedLocked();
		switch (tier) {
		case AsyncPreloadTier::ON_DEMAND:
			g_q_ondemand.push_back(std::move(item));
			break;
		case AsyncPreloadTier::PRIORITY_PRELOAD:
			g_q_priority.push_back(std::move(item));
			break;
		case AsyncPreloadTier::SCENE_PRELOAD:
		default:
			g_q_scene.push_back(std::move(item));
			break;
		}
		if (g_queue_wake_event)
			SetEvent(g_queue_wake_event);
	}
	g_queue_cv.notify_one();
	return job;
}

bool QueryLocalVramUsage(UINT64 *out_usage_bytes, UINT64 *out_budget_bytes)
{
	std::unique_lock<std::mutex> lock(g_state_mutex, std::try_to_lock);
	if (!lock.owns_lock() || !g_initialized.load(std::memory_order_acquire))
		return false;
	return QueryLocalVramStateLocked(out_usage_bytes, out_budget_bytes);
}

void WaitFenceOnImmediateContext(ID3D11Device *device, UINT64 fence_value)
{
	if (!device || fence_value == 0)
		return;

	ComPtr<ID3D12Fence> fence12;
	ComPtr<ID3D11Fence> fence11;
	{
		std::lock_guard<std::mutex> lock(g_state_mutex);
		if (g_game_device != device)
			return;
		fence12 = g_shared_fence;
		fence11 = g_shared_fence11;
	}
	if (!fence12 || fence12->GetCompletedValue() >= fence_value)
		return;

	ComPtr<ID3D11DeviceContext> imm_ctx;
	ComPtr<ID3D11DeviceContext4> ctx4;
	device->GetImmediateContext(&imm_ctx);
	if (imm_ctx && SUCCEEDED(imm_ctx.As(&ctx4)) && fence11)
		ctx4->Wait(fence11.Get(), fence_value);
}

void ShutdownForDevice(ID3D11Device *device)
{
	if (!device)
		return;
	bool matches = false;
	{
		std::lock_guard<std::mutex> lock(g_state_mutex);
		matches = (g_game_device == device);
	}
	if (matches)
		Shutdown();
}

void Shutdown()
{
	LogStatsSummary();

	std::thread worker_to_join;
	std::vector<std::thread> extra_workers_to_join;
	{
		std::lock_guard<std::mutex> qlock(g_queue_mutex);
		auto drain_queue = [](std::deque<AsyncWorkItem> &q) {
			while (!q.empty()) {
				AsyncWorkItem item = std::move(q.front());
				q.pop_front();
				if (item.job) {
					item.job->hr = E_ABORT;
					item.job->state.store(AsyncJobState::FAILED, std::memory_order_release);
				}
			}
		};
		drain_queue(g_q_ondemand);
		drain_queue(g_q_priority);
		drain_queue(g_q_scene);

		g_worker_stop = true;
		if (g_queue_wake_event)
			SetEvent(g_queue_wake_event);
		if (g_worker_started && g_worker_thread.joinable()) {
			if (g_worker_thread.get_id() != std::this_thread::get_id())
				worker_to_join = std::move(g_worker_thread);
			else
				g_worker_thread.detach();
		}
		g_worker_started = false;
	}
	g_queue_cv.notify_all();
	if (worker_to_join.joinable())
		worker_to_join.join();

	{
		std::lock_guard<std::mutex> qlock(g_queue_mutex);
		extra_workers_to_join = std::move(g_extra_workers);
		g_extra_workers.clear();
		if (g_queue_wake_event) {
			CloseHandle(g_queue_wake_event);
			g_queue_wake_event = nullptr;
		}
	}
	g_queue_cv.notify_all();
	for (auto &ew : extra_workers_to_join) {
		if (ew.joinable())
			ew.join();
	}

	{
		std::lock_guard<std::mutex> sc_lock(g_sync_codec_mutex);
		g_sync_codec.Reset();
	}
	std::scoped_lock locks(g_state_mutex, g_submit_mutex);
	g_tail_scratch.clear();
	g_tail_scratch.shrink_to_fit();
	if (g_sync_event) {
		CloseHandle(g_sync_event);
		g_sync_event = nullptr;
	}
	if (g_tail_fence_event) {
		CloseHandle(g_tail_fence_event);
		g_tail_fence_event = nullptr;
	}
	g_tail_fence.Reset();
	g_tail_fence_value = 0;
	g_shared_fence11.Reset();
	g_shared_fence.Reset();
	g_ds_mem_queue.Reset();
	g_ds_queue.Reset();
	g_ds_factory.Reset();
	g_d12dev.Reset();
	g_adapter3.Reset();
	g_game_device = nullptr;
	g_fence_value = 0;
	g_is_uma = true;
	g_detected_vram_budget = 0;
	g_staging_buffer_bytes = 32ull * 1024ull * 1024ull;
	g_gpu_decomp_active = false;
	g_cpu_direct_active = false;
	g_cpu_direct_workers = 0;
	g_cpu_direct_defer_create.store(false, std::memory_order_release);
	g_init_failed.store(false, std::memory_order_release);
	g_initialized.store(false, std::memory_order_release);
}

} // namespace DirectStorageLoader
