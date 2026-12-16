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
constexpr uint32_t kStagingBufferBytes = 32u * 1024u * 1024u; // Tuned for 16 GB UMA + 8 MB DS chunks
constexpr DWORD kDStorageTimeoutMs = 30000u;
constexpr size_t kMaxAsyncBatchSize = 16u;
constexpr uint32_t kPriorityPreloadVramPct = 80u;
constexpr uint32_t kScenePreloadVramPct = 65u;

void LogMsg(const char *msg, HRESULT hr = S_OK)
{
	char line[512];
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
typedef HRESULT(WINAPI *D3D12CreateDeviceFn)(IUnknown *pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void **ppDevice);

DStorageGetFactoryFn g_pfn_get_factory = nullptr;
DStorageSetConfiguration1Fn g_pfn_set_config1 = nullptr;
D3D12CreateDeviceFn g_pfn_d3d12_create = nullptr;
HMODULE g_h_dstorage_core = nullptr;
HMODULE g_h_dstorage = nullptr;
HMODULE g_h_d3d12 = nullptr;

std::mutex g_mutex;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_init_failed{false};

ID3D11Device *g_game_device = nullptr;
ComPtr<IDXGIAdapter3> g_adapter3;
ComPtr<ID3D12Device> g_d12dev;
ComPtr<IDStorageFactory> g_ds_factory;
ComPtr<IDStorageQueue> g_ds_queue;
ComPtr<ID3D12Fence> g_shared_fence;
ComPtr<ID3D11Fence> g_shared_fence11;
ComPtr<ID3D12CommandQueue> g_signal_queue;
UINT64 g_fence_value = 0;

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
std::deque<AsyncWorkItem> g_async_queue;
bool g_worker_started = false;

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

	ComPtr<IDXGIAdapter3> adapter3;
	adapter.As(&adapter3);

	hr = g_pfn_d3d12_create(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_d12dev));
	if (FAILED(hr)) {
		LogMsg("D3D12CreateDevice failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	// Tuned for Intel Core i5-12500H + BIWIN NVMe SSD + Windows 11 Build 26100 (BypassIO):
	if (g_pfn_set_config1 != nullptr) {
		DSTORAGE_CONFIGURATION1 cfg = {};
		cfg.NumSubmitThreads = 2;
		cfg.NumBuiltInCpuDecompressionThreads = 4;
		cfg.ForceMappingLayer = FALSE;
		cfg.DisableBypassIO = FALSE;
		cfg.DisableTelemetry = TRUE;
		cfg.DisableGpuDecompressionMetacommand = FALSE;
		cfg.DisableGpuDecompression = FALSE;
		cfg.ForceFileBuffering = FALSE;
		HRESULT cfg_hr = g_pfn_set_config1(&cfg);
		if (FAILED(cfg_hr))
			LogMsg("DStorageSetConfiguration1 skipped/failed (continuing with defaults)", cfg_hr);
	}

	hr = g_pfn_get_factory(IID_PPV_ARGS(&g_ds_factory));
	if (FAILED(hr)) {
		LogMsg("DStorageGetFactory failed", hr);
		g_d12dev.Reset();
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	g_ds_factory->SetStagingBufferSize(kStagingBufferBytes);

	DSTORAGE_QUEUE_DESC qd = {};
	qd.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
	qd.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
	qd.Priority = DSTORAGE_PRIORITY_NORMAL;
	qd.Name = "xxmi-dstorage";
	qd.Device = g_d12dev.Get();
	hr = g_ds_factory->CreateQueue(&qd, IID_PPV_ARGS(&g_ds_queue));
	if (FAILED(hr)) {
		LogMsg("IDStorageFactory::CreateQueue failed", hr);
		g_ds_factory.Reset();
		g_d12dev.Reset();
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	hr = g_d12dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g_shared_fence));
	if (FAILED(hr)) {
		LogMsg("D3D12 CreateFence(SHARED) failed", hr);
		g_ds_queue.Reset();
		g_ds_factory.Reset();
		g_d12dev.Reset();
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	HANDLE fence_handle = nullptr;
	hr = g_d12dev->CreateSharedHandle(g_shared_fence.Get(), nullptr, GENERIC_ALL, nullptr, &fence_handle);
	if (FAILED(hr)) {
		LogMsg("D3D12 fence CreateSharedHandle failed", hr);
		g_shared_fence.Reset();
		g_ds_queue.Reset();
		g_ds_factory.Reset();
		g_d12dev.Reset();
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	ComPtr<ID3D11Device5> d11v5;
	hr = device->QueryInterface(IID_PPV_ARGS(&d11v5));
	if (SUCCEEDED(hr))
		hr = d11v5->OpenSharedFence(fence_handle, IID_PPV_ARGS(&g_shared_fence11));
	CloseHandle(fence_handle);
	if (FAILED(hr)) {
		LogMsg("ID3D11Device5::OpenSharedFence failed", hr);
		g_shared_fence11.Reset();
		g_shared_fence.Reset();
		g_ds_queue.Reset();
		g_ds_factory.Reset();
		g_d12dev.Reset();
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	D3D12_COMMAND_QUEUE_DESC cqd = {};
	cqd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
	hr = g_d12dev->CreateCommandQueue(&cqd, IID_PPV_ARGS(&g_signal_queue));
	if (FAILED(hr)) {
		LogMsg("D3D12 CreateCommandQueue(COPY) failed", hr);
		g_shared_fence11.Reset();
		g_shared_fence.Reset();
		g_ds_queue.Reset();
		g_ds_factory.Reset();
		g_d12dev.Reset();
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	g_adapter3 = adapter3;
	g_game_device = device;
	g_initialized.store(true, std::memory_order_release);
	LogMsg("Initialized D3D11/D3D12 DirectStorage GPU loader (BypassIO, 32MB staging)");
	return true;
}

bool QueryLocalVramLocked(UINT64 *out_usage, UINT64 *out_budget)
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

bool IsVramHighForPreloadLocked(AsyncPreloadTier tier)
{
	if (tier == AsyncPreloadTier::ON_DEMAND)
		return false;
	UINT64 usage = 0, budget = 0;
	if (!QueryLocalVramLocked(&usage, &budget) || budget == 0)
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
	case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM:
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

	hr = g_d12dev->OpenSharedHandle(shared_handle, IID_PPV_ARGS(&d12));
	CloseHandle(shared_handle);
	if (FAILED(hr) || !d12) {
		if (out_hr) *out_hr = FAILED(hr) ? hr : E_FAIL;
		return false;
	}

	if (out_hr) *out_hr = S_OK;
	return true;
}

void KeepAliveOnTimeout(const ComPtr<ID3D11Texture2D> &d11, const ComPtr<ID3D12Resource> &d12)
{
	static std::mutex zombie_mx;
	static std::vector<ComPtr<ID3D11Texture2D>> zombie_tex;
	static std::vector<ComPtr<ID3D12Resource>> zombie_res;
	std::lock_guard<std::mutex> lk(zombie_mx);
	zombie_tex.push_back(d11);
	zombie_res.push_back(d12);
}

HRESULT SubmitBatchLocked(
	const std::vector<ComPtr<ID3D11Texture2D>> &d11s,
	const std::vector<ComPtr<ID3D12Resource>> &d12s,
	UINT64 &out_fence_val)
{
	out_fence_val = 0;
	ComPtr<IDStorageQueue1> q1;
	HRESULT hr = g_ds_queue.As(&q1);
	if (FAILED(hr))
		return hr;

	HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!ev)
		return HRESULT_FROM_WIN32(GetLastError());

	q1->EnqueueSetEvent(ev);
	g_ds_queue->Submit();
	DWORD wr = WaitForSingleObject(ev, kDStorageTimeoutMs);
	CloseHandle(ev);

	if (wr != WAIT_OBJECT_0) {
		for (size_t i = 0; i < d11s.size(); ++i)
			KeepAliveOnTimeout(d11s[i], d12s[i]);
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

	const UINT64 fence_val = ++g_fence_value;
	g_signal_queue->Signal(g_shared_fence.Get(), fence_val);

	if (g_shared_fence->GetCompletedValue() < fence_val) {
		HANDLE fence_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (fence_ev) {
			if (SUCCEEDED(g_shared_fence->SetEventOnCompletion(fence_val, fence_ev)))
				WaitForSingleObject(fence_ev, 500);
			CloseHandle(fence_ev);
		}
	}

	out_fence_val = fence_val;
	return S_OK;
}

bool ReadFilePrefix(const wchar_t *path, size_t max_bytes, std::vector<uint8_t> &out_buf, uint64_t &out_file_size)
{
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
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
	if (buf.size() < 200 || std::memcmp(buf.data(), "GDDS", 4) != 0)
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
	if (stream_count == 0 || stream_count > 64)
		return false;

	const size_t records_end = 148 + static_cast<size_t>(stream_count) * 16;
	if (buf.size() < records_end)
		return false;

	out.streams.clear();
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
			case 113: out.format = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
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

struct PreparedTexture
{
	AsyncWorkItem item;
	ComPtr<ID3D11Texture2D> d11;
	ComPtr<ID3D12Resource> d12;
	ComPtr<IDStorageFile> ds_file;
	UINT64 resident_bytes = 0;
	bool is_gdds = false;
	GddsHeaderInfo gdds_info;
	DXGI_FORMAT final_format = DXGI_FORMAT_UNKNOWN;
	UINT dds_width = 0;
	UINT dds_height = 0;
	uint64_t dds_offset = 0;
	uint32_t dds_row_bytes = 0;
	uint32_t dds_num_rows = 0;
	uint32_t dds_block_h = 1;
};

HRESULT PrepareGddsLocked(
	const AsyncWorkItem &item,
	PreparedTexture &out)
{
	std::vector<uint8_t> header_buf;
	uint64_t file_size = 0;
	if (!ReadFilePrefix(item.filename.c_str(), 4096, header_buf, file_size))
		return HRESULT_FROM_WIN32(GetLastError());

	GddsHeaderInfo info;
	if (!ParseGddsHeader(header_buf, file_size, info))
		return E_FAIL;
	if (info.mips != 1 || info.array_size != 1)
		return E_NOTIMPL;

	const DXGI_FORMAT final_format = ApplyColorSpaceOverride(info.format, item.color_space_override);

	ComPtr<ID3D11Texture2D> d11;
	ComPtr<ID3D12Resource> d12;
	HRESULT hr = S_OK;
	if (!CreateSharedTexturePair(item.device, info.width, info.height, 1, 1, final_format, item.bind_flags, d11, d12, &hr))
		return (hr == E_INVALIDARG || hr == DXGI_ERROR_UNSUPPORTED) ? E_NOTIMPL : hr;

	ComPtr<IDStorageFile> ds_file;
	hr = g_ds_factory->OpenFile(item.filename.c_str(), IID_PPV_ARGS(&ds_file));
	if (FAILED(hr))
		return hr;

	D3D12_RESOURCE_DESC texdesc = d12->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
	UINT64 total_bytes = 0;
	g_d12dev->GetCopyableFootprints(&texdesc, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);

	if (info.total_uncompressed != total_bytes)
		return E_FAIL;
	if (fp.Footprint.RowPitch == 0 || (info.total_uncompressed % fp.Footprint.RowPitch) != 0)
		return E_FAIL;

	out.d11 = std::move(d11);
	out.d12 = std::move(d12);
	out.ds_file = std::move(ds_file);
	out.resident_bytes = info.total_uncompressed;
	out.is_gdds = true;
	out.gdds_info = std::move(info);
	out.final_format = final_format;
	return S_OK;
}

HRESULT PrepareDdsLocked(
	const AsyncWorkItem &item,
	PreparedTexture &out)
{
	std::vector<uint8_t> header_buf;
	uint64_t file_size = 0;
	if (!ReadFilePrefix(item.filename.c_str(), 512, header_buf, file_size))
		return HRESULT_FROM_WIN32(GetLastError());

	DdsParsedInfo info;
	if (!ParseStandard2dDds(header_buf, info))
		return E_NOTIMPL;
	if (info.mips != 1)
		return E_NOTIMPL;

	const DXGI_FORMAT final_format = ApplyColorSpaceOverride(info.format, item.color_space_override);
	const bool is_bc = IsBlockCompressed(final_format);
	const uint32_t elem_bytes = FormatElementBytes(final_format);
	const uint32_t block_h = is_bc ? 4u : 1u;
	const uint32_t row_blocks = is_bc ? ((info.width + 3u) / 4u) : info.width;
	const uint32_t num_rows = is_bc ? ((info.height + 3u) / 4u) : info.height;
	const uint32_t row_bytes = row_blocks * elem_bytes;
	const uint64_t bytes = static_cast<uint64_t>(row_bytes) * num_rows;

	if (info.data_offset + bytes > file_size)
		return E_FAIL;

	ComPtr<ID3D11Texture2D> d11;
	ComPtr<ID3D12Resource> d12;
	HRESULT hr = S_OK;
	if (!CreateSharedTexturePair(item.device, info.width, info.height, 1, 1, final_format, item.bind_flags, d11, d12, &hr))
		return (hr == E_INVALIDARG || hr == DXGI_ERROR_UNSUPPORTED) ? E_NOTIMPL : hr;

	ComPtr<IDStorageFile> ds_file;
	hr = g_ds_factory->OpenFile(item.filename.c_str(), IID_PPV_ARGS(&ds_file));
	if (FAILED(hr))
		return hr;

	out.d11 = std::move(d11);
	out.d12 = std::move(d12);
	out.ds_file = std::move(ds_file);
	out.resident_bytes = bytes;
	out.is_gdds = false;
	out.final_format = final_format;
	out.dds_width = info.width;
	out.dds_height = info.height;
	out.dds_offset = info.data_offset;
	out.dds_row_bytes = row_bytes;
	out.dds_num_rows = num_rows;
	out.dds_block_h = block_h;
	return S_OK;
}

void EnqueuePreparedRequestsLocked(const PreparedTexture &pt)
{
	if (pt.is_gdds) {
		D3D12_RESOURCE_DESC texdesc = pt.d12->GetDesc();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
		UINT64 total_bytes = 0;
		g_d12dev->GetCopyableFootprints(&texdesc, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);

		const UINT64 row_pitch = fp.Footprint.RowPitch;
		const UINT block_h = IsBlockCompressed(pt.final_format) ? 4u : 1u;
		uint64_t acc = 0;
		for (const GddsStream &s : pt.gdds_info.streams) {
			const UINT top_px = static_cast<UINT>((acc / row_pitch) * block_h);
			const UINT bot_px = static_cast<UINT>(((acc + s.uncompressed) / row_pitch) * block_h);

			DSTORAGE_REQUEST req = {};
			req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
			req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
			req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
			req.Source.File.Source = pt.ds_file.Get();
			req.Source.File.Offset = s.offset;
			req.Source.File.Size = s.compressed;
			req.Destination.Texture.Resource = pt.d12.Get();
			req.Destination.Texture.SubresourceIndex = 0;
			req.Destination.Texture.Region = {0, top_px, 0, pt.gdds_info.width, bot_px, 1};
			req.UncompressedSize = s.uncompressed;

			g_ds_queue->EnqueueRequest(&req);
			acc += s.uncompressed;
		}
		return;
	}

	uint32_t rows_per_chunk = kMaxDStorageChunkBytes / (pt.dds_row_bytes ? pt.dds_row_bytes : 1u);
	if (rows_per_chunk == 0)
		rows_per_chunk = 1;

	uint32_t row_idx = 0;
	while (row_idx < pt.dds_num_rows) {
		const uint32_t chunk_rows = (std::min)(rows_per_chunk, pt.dds_num_rows - row_idx);
		const uint64_t chunk_offset = pt.dds_offset + static_cast<uint64_t>(row_idx) * pt.dds_row_bytes;
		const uint32_t chunk_bytes = chunk_rows * pt.dds_row_bytes;
		const UINT top_px = row_idx * pt.dds_block_h;
		const UINT bot_px = (std::min)(pt.dds_height, (row_idx + chunk_rows) * pt.dds_block_h);

		DSTORAGE_REQUEST req = {};
		req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
		req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
		req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
		req.Source.File.Source = pt.ds_file.Get();
		req.Source.File.Offset = chunk_offset;
		req.Source.File.Size = chunk_bytes;
		req.Destination.Texture.Resource = pt.d12.Get();
		req.Destination.Texture.SubresourceIndex = 0;
		req.Destination.Texture.Region = {0, top_px, 0, pt.dds_width, bot_px, 1};
		req.UncompressedSize = chunk_bytes;

		g_ds_queue->EnqueueRequest(&req);
		row_idx += chunk_rows;
	}
}

void FinishJobFromError(const std::shared_ptr<AsyncTextureJob> &job, HRESULT hr)
{
	job->hr = hr;
	if (hr == E_NOTIMPL)
		job->state.store(AsyncJobState::FALLBACK_SYNC, std::memory_order_release);
	else
		job->state.store(AsyncJobState::FAILED, std::memory_order_release);
}

void ProcessBatch(std::vector<AsyncWorkItem> &batch)
{
	if (batch.empty())
		return;

	const auto t0 = std::chrono::steady_clock::now();
	std::lock_guard<std::mutex> lock(g_mutex);

	std::vector<PreparedTexture> prepared;
	prepared.reserve(batch.size());

	for (AsyncWorkItem &item : batch) {
		if (item.is_warmup) {
			EnsureInitializedLocked(item.device);
			continue;
		}
		if (!item.job || item.job->cancelled.load(std::memory_order_acquire))
			continue;

		item.job->state.store(AsyncJobState::LOADING, std::memory_order_release);

		if (item.misc_flags != 0) {
			FinishJobFromError(item.job, E_NOTIMPL);
			continue;
		}

		if (!EnsureInitializedLocked(item.device)) {
			FinishJobFromError(item.job, E_NOTIMPL);
			continue;
		}

		if (IsVramHighForPreloadLocked(item.tier)) {
			FinishJobFromError(item.job, E_NOTIMPL);
			continue;
		}

		PreparedTexture pt;
		pt.item = item;
		HRESULT hr = E_NOTIMPL;
		if (HasExtensionNoCase(item.filename, L".gdds"))
			hr = PrepareGddsLocked(item, pt);
		else if (HasExtensionNoCase(item.filename, L".dds"))
			hr = PrepareDdsLocked(item, pt);

		if (FAILED(hr)) {
			FinishJobFromError(item.job, hr);
			continue;
		}

		prepared.push_back(std::move(pt));
	}

	if (prepared.empty())
		return;

	std::vector<ComPtr<ID3D11Texture2D>> d11s;
	std::vector<ComPtr<ID3D12Resource>> d12s;
	d11s.reserve(prepared.size());
	d12s.reserve(prepared.size());

	for (const PreparedTexture &pt : prepared) {
		EnqueuePreparedRequestsLocked(pt);
		d11s.push_back(pt.d11);
		d12s.push_back(pt.d12);
	}

	UINT64 fence_val = 0;
	HRESULT batch_hr = SubmitBatchLocked(d11s, d12s, fence_val);
	if (SUCCEEDED(batch_hr)) {
		for (PreparedTexture &pt : prepared) {
			if (pt.item.job->cancelled.load(std::memory_order_acquire))
				continue;
			pt.item.job->resource = pt.d11;
			pt.item.job->fence_value = fence_val;
			pt.item.job->byte_size = pt.resident_bytes;
			pt.item.job->hr = S_OK;
			pt.item.job->state.store(AsyncJobState::READY, std::memory_order_release);
		}
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		char msg[160];
		std::snprintf(msg, sizeof(msg), "Async batch loaded %zu texture(s) in %.2f ms", prepared.size(), ms);
		LogMsg(msg);
		return;
	}

	if (prepared.size() == 1) {
		FinishJobFromError(prepared[0].item.job, batch_hr);
		return;
	}

	size_t ok_count = 0;
	for (PreparedTexture &pt : prepared) {
		if (pt.item.job->cancelled.load(std::memory_order_acquire))
			continue;

		EnqueuePreparedRequestsLocked(pt);
		std::vector<ComPtr<ID3D11Texture2D>> one_d11{pt.d11};
		std::vector<ComPtr<ID3D12Resource>> one_d12{pt.d12};
		UINT64 one_fence = 0;
		HRESULT one_hr = SubmitBatchLocked(one_d11, one_d12, one_fence);
		if (SUCCEEDED(one_hr)) {
			pt.item.job->resource = pt.d11;
			pt.item.job->fence_value = one_fence;
			pt.item.job->byte_size = pt.resident_bytes;
			pt.item.job->hr = S_OK;
			pt.item.job->state.store(AsyncJobState::READY, std::memory_order_release);
			++ok_count;
		} else {
			FinishJobFromError(pt.item.job, one_hr);
		}
	}
	if (ok_count > 0) {
		char msg[160];
		std::snprintf(msg, sizeof(msg), "Async fallback isolated %zu/%zu texture(s)", ok_count, prepared.size());
		LogMsg(msg);
	}
}

void AsyncWorkerLoop()
{
	// Keep background NVMe/D3D12 prep below render thread priority on hybrid P/E-core CPUs (i5-12500H).
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

	for (;;) {
		std::vector<AsyncWorkItem> batch;
		{
			std::unique_lock<std::mutex> lock(g_queue_mutex);
			g_queue_cv.wait(lock, []() { return !g_async_queue.empty(); });

			bool only_preload_so_far = true;
			auto pop_available = [&]() {
				while (!g_async_queue.empty() && batch.size() < kMaxAsyncBatchSize) {
					AsyncWorkItem item = std::move(g_async_queue.front());
					g_async_queue.pop_front();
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
			};

			pop_available();
			// Brief 2ms coalescing window for speculative preloads so textures from the same frame/tick pack into one NVMe batch.
			if (!batch.empty() && only_preload_so_far && batch.size() < kMaxAsyncBatchSize) {
				g_queue_cv.wait_for(lock, std::chrono::milliseconds(2), [&]() {
					return g_async_queue.size() + batch.size() >= kMaxAsyncBatchSize;
				});
				pop_available();
			}
		}

		if (!batch.empty())
			ProcessBatch(batch);
	}
}

void EnsureWorkerStartedLocked()
{
	if (!g_worker_started) {
		g_worker_started = true;
		std::thread(AsyncWorkerLoop).detach();
	}
}

} // namespace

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

	if (misc_flags != 0)
		return E_NOTIMPL;

	AsyncWorkItem item;
	item.device = device;
	item.filename = filename;
	item.bind_flags = bind_flags;
	item.misc_flags = misc_flags;
	item.color_space_override = color_space_override;

	std::lock_guard<std::mutex> lock(g_mutex);
	if (!EnsureInitializedLocked(device))
		return E_FAIL;

	PreparedTexture pt;
	HRESULT hr = PrepareGddsLocked(item, pt);
	if (FAILED(hr))
		return hr;

	EnqueuePreparedRequestsLocked(pt);
	std::vector<ComPtr<ID3D11Texture2D>> d11s{pt.d11};
	std::vector<ComPtr<ID3D12Resource>> d12s{pt.d12};
	UINT64 fence_val = 0;
	hr = SubmitBatchLocked(d11s, d12s, fence_val);
	if (FAILED(hr))
		return hr;

	WaitFenceOnImmediateContext(device, fence_val);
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

	if (misc_flags != 0)
		return E_NOTIMPL;

	AsyncWorkItem item;
	item.device = device;
	item.filename = filename;
	item.bind_flags = bind_flags;
	item.misc_flags = misc_flags;
	item.color_space_override = color_space_override;

	std::lock_guard<std::mutex> lock(g_mutex);
	if (!EnsureInitializedLocked(device))
		return E_FAIL;

	PreparedTexture pt;
	HRESULT hr = PrepareDdsLocked(item, pt);
	if (FAILED(hr))
		return hr;

	EnqueuePreparedRequestsLocked(pt);
	std::vector<ComPtr<ID3D11Texture2D>> d11s{pt.d11};
	std::vector<ComPtr<ID3D12Resource>> d12s{pt.d12};
	UINT64 fence_val = 0;
	hr = SubmitBatchLocked(d11s, d12s, fence_val);
	if (FAILED(hr))
		return hr;

	WaitFenceOnImmediateContext(device, fence_val);
	*out_resource = pt.d11.Detach();
	return S_OK;
}

void WarmupAsync(ID3D11Device *device)
{
	if (!device || g_initialized.load(std::memory_order_acquire) || g_init_failed.load(std::memory_order_acquire))
		return;

	AsyncWorkItem item;
	item.is_warmup = true;
	item.device = device;

	{
		std::lock_guard<std::mutex> lock(g_queue_mutex);
		EnsureWorkerStartedLocked();
		g_async_queue.push_front(std::move(item));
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
	if (misc_flags != 0 || g_init_failed.load(std::memory_order_acquire)) {
		job->hr = E_NOTIMPL;
		job->state.store(AsyncJobState::FALLBACK_SYNC, std::memory_order_release);
		return job;
	}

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
		if (tier == AsyncPreloadTier::ON_DEMAND)
			g_async_queue.push_front(std::move(item));
		else
			g_async_queue.push_back(std::move(item));
	}
	g_queue_cv.notify_one();
	return job;
}

bool QueryLocalVramUsage(UINT64 *out_usage_bytes, UINT64 *out_budget_bytes)
{
	std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
	if (!lock.owns_lock() || !g_initialized.load(std::memory_order_acquire))
		return false;
	return QueryLocalVramLocked(out_usage_bytes, out_budget_bytes);
}

void WaitFenceOnImmediateContext(ID3D11Device *device, UINT64 fence_value)
{
	if (!device || fence_value == 0)
		return;
	if (g_shared_fence && g_shared_fence->GetCompletedValue() >= fence_value)
		return;

	ComPtr<ID3D11DeviceContext> imm_ctx;
	ComPtr<ID3D11DeviceContext4> ctx4;
	device->GetImmediateContext(&imm_ctx);
	if (imm_ctx && SUCCEEDED(imm_ctx.As(&ctx4)) && g_shared_fence11)
		ctx4->Wait(g_shared_fence11.Get(), fence_value);
}

void Shutdown()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_signal_queue.Reset();
	g_shared_fence11.Reset();
	g_shared_fence.Reset();
	g_ds_queue.Reset();
	g_ds_factory.Reset();
	g_d12dev.Reset();
	g_adapter3.Reset();
	g_game_device = nullptr;
	g_initialized.store(false, std::memory_order_release);
}

} // namespace DirectStorageLoader
