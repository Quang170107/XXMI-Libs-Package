// SPDX-License-Identifier: GPL-3.0-or-later
#include "DirectStorageLoader.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dstorage.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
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
constexpr DWORD kDStorageTimeoutMs = 30000u;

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
typedef HRESULT(WINAPI *D3D12CreateDeviceFn)(IUnknown *pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void **ppDevice);

DStorageGetFactoryFn g_pfn_get_factory = nullptr;
D3D12CreateDeviceFn g_pfn_d3d12_create = nullptr;
HMODULE g_h_dstorage_core = nullptr;
HMODULE g_h_dstorage = nullptr;
HMODULE g_h_d3d12 = nullptr;

std::mutex g_mutex;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_init_failed{false};

ID3D11Device *g_game_device = nullptr;
ComPtr<ID3D12Device> g_d12dev;
ComPtr<IDStorageFactory> g_ds_factory;
ComPtr<IDStorageQueue> g_ds_queue;
ComPtr<ID3D12Fence> g_shared_fence;
ComPtr<ID3D11Fence> g_shared_fence11;
ComPtr<ID3D12CommandQueue> g_signal_queue;
UINT64 g_fence_value = 0;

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

	hr = g_pfn_d3d12_create(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_d12dev));
	if (FAILED(hr)) {
		LogMsg("D3D12CreateDevice failed", hr);
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

	hr = g_pfn_get_factory(IID_PPV_ARGS(&g_ds_factory));
	if (FAILED(hr)) {
		LogMsg("DStorageGetFactory failed", hr);
		g_d12dev.Reset();
		g_init_failed.store(true, std::memory_order_release);
		return false;
	}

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

	g_game_device = device;
	g_initialized.store(true, std::memory_order_release);
	LogMsg("Initialized D3D11/D3D12 DirectStorage GPU loader");
	return true;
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
	// Returns bytes per 4x4 block for BC formats, or bytes per pixel for uncompressed formats.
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
	if (override_cs == 1) { // FORCE_SRGB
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
	if (override_cs == 2) { // IGNORE_SRGB (Linear)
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

HRESULT SubmitAndSynchronizeLocked(
	ID3D11Device *device,
	const ComPtr<ID3D11Texture2D> &d11,
	const ComPtr<ID3D12Resource> &d12)
{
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
		KeepAliveOnTimeout(d11, d12);
		LogMsg("DirectStorage queue wait timed out (resource kept alive)", HRESULT_FROM_WIN32(WAIT_TIMEOUT));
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
		if (g_shared_fence->GetCompletedValue() < fence_val) {
			ComPtr<ID3D11DeviceContext> imm_ctx;
			ComPtr<ID3D11DeviceContext4> ctx4;
			device->GetImmediateContext(&imm_ctx);
			if (imm_ctx && SUCCEEDED(imm_ctx.As(&ctx4)) && g_shared_fence11)
				ctx4->Wait(g_shared_fence11.Get(), fence_val);
		}
	}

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

	// Reject cubemaps and 3D volume textures; let DirectXTK handle those.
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
			case 113: out.format = DXGI_FORMAT_R16G16B16A16_FLOAT; break; // D3DFMT_A16B16G16R16F
			case 116: out.format = DXGI_FORMAT_R32G32B32A32_FLOAT; break; // D3DFMT_A32B32G32R32F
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

	std::vector<uint8_t> header_buf;
	uint64_t file_size = 0;
	if (!ReadFilePrefix(filename, 4096, header_buf, file_size))
		return HRESULT_FROM_WIN32(GetLastError());

	GddsHeaderInfo info;
	if (!ParseGddsHeader(header_buf, file_size, info))
		return E_FAIL;

	if (info.mips != 1 || info.array_size != 1)
		return E_NOTIMPL;

	const DXGI_FORMAT final_format = ApplyColorSpaceOverride(info.format, color_space_override);

	std::lock_guard<std::mutex> lock(g_mutex);
	if (!EnsureInitializedLocked(device))
		return E_FAIL;

	ComPtr<ID3D11Texture2D> d11;
	ComPtr<ID3D12Resource> d12;
	HRESULT hr = S_OK;
	if (!CreateSharedTexturePair(device, info.width, info.height, 1, 1, final_format, bind_flags, d11, d12, &hr)) {
		LogMsg("CreateSharedTexturePair failed for GDDS", hr);
		return hr;
	}

	ComPtr<IDStorageFile> ds_file;
	hr = g_ds_factory->OpenFile(filename, IID_PPV_ARGS(&ds_file));
	if (FAILED(hr)) {
		LogMsg("IDStorageFactory::OpenFile failed for GDDS", hr);
		return hr;
	}

	D3D12_RESOURCE_DESC texdesc = d12->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
	UINT64 total_bytes = 0;
	g_d12dev->GetCopyableFootprints(&texdesc, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);

	if (info.total_uncompressed != total_bytes) {
		char msg[256];
		std::snprintf(msg, sizeof(msg), "GDDS stream sum (%llu) != footprint (%llu)",
		              static_cast<unsigned long long>(info.total_uncompressed),
		              static_cast<unsigned long long>(total_bytes));
		LogMsg(msg, E_FAIL);
		return E_FAIL;
	}

	const UINT64 row_pitch = fp.Footprint.RowPitch;
	const UINT block_h = IsBlockCompressed(final_format) ? 4u : 1u;
	if (row_pitch == 0 || (info.total_uncompressed % row_pitch) != 0) {
		LogMsg("GDDS row pitch mismatch", E_FAIL);
		return E_FAIL;
	}

	uint64_t acc = 0;
	for (const GddsStream &s : info.streams) {
		const UINT top_px = static_cast<UINT>((acc / row_pitch) * block_h);
		const UINT bot_px = static_cast<UINT>(((acc + s.uncompressed) / row_pitch) * block_h);

		DSTORAGE_REQUEST req = {};
		req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
		req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
		req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
		req.Source.File.Source = ds_file.Get();
		req.Source.File.Offset = s.offset;
		req.Source.File.Size = s.compressed;
		req.Destination.Texture.Resource = d12.Get();
		req.Destination.Texture.SubresourceIndex = 0;
		req.Destination.Texture.Region = {0, top_px, 0, info.width, bot_px, 1};
		req.UncompressedSize = s.uncompressed;

		g_ds_queue->EnqueueRequest(&req);
		acc += s.uncompressed;
	}

	hr = SubmitAndSynchronizeLocked(device, d11, d12);
	if (FAILED(hr))
		return hr;

	*out_resource = d11.Detach();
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

	std::vector<uint8_t> header_buf;
	uint64_t file_size = 0;
	if (!ReadFilePrefix(filename, 512, header_buf, file_size))
		return HRESULT_FROM_WIN32(GetLastError());

	DdsParsedInfo info;
	if (!ParseStandard2dDds(header_buf, info))
		return E_NOTIMPL;

	// D3D11_RESOURCE_MISC_SHARED_NTHANDLE only supports single-mip textures;
	// return E_NOTIMPL cleanly so the caller falls back to DirectXTK.
	if (info.mips != 1)
		return E_NOTIMPL;

	const DXGI_FORMAT final_format = ApplyColorSpaceOverride(info.format, color_space_override);
	const bool is_bc = IsBlockCompressed(final_format);
	const uint32_t elem_bytes = FormatElementBytes(final_format);
	const uint32_t block_h = is_bc ? 4u : 1u;

	// Precompute per-mip file offsets and verify file size before touching GPU resources.
	struct MipSlice
	{
		UINT subresource = 0;
		UINT width = 0;
		UINT height = 0;
		uint32_t row_bytes = 0;
		uint32_t num_rows = 0;
		uint64_t file_offset = 0;
		uint64_t byte_size = 0;
	};
	std::vector<MipSlice> mips;
	mips.reserve(info.mips);

	uint64_t cur_offset = info.data_offset;
	for (UINT m = 0; m < info.mips; ++m) {
		const UINT w = (std::max)(1u, info.width >> m);
		const UINT h = (std::max)(1u, info.height >> m);
		const uint32_t row_blocks = is_bc ? ((w + 3u) / 4u) : w;
		const uint32_t num_rows = is_bc ? ((h + 3u) / 4u) : h;
		const uint32_t row_bytes = row_blocks * elem_bytes;
		const uint64_t bytes = static_cast<uint64_t>(row_bytes) * num_rows;

		if (cur_offset + bytes > file_size)
			return E_FAIL;

		mips.push_back({m, w, h, row_bytes, num_rows, cur_offset, bytes});
		cur_offset += bytes;
	}

	std::lock_guard<std::mutex> lock(g_mutex);
	if (!EnsureInitializedLocked(device))
		return E_FAIL;

	ComPtr<ID3D11Texture2D> d11;
	ComPtr<ID3D12Resource> d12;
	HRESULT hr = S_OK;
	if (!CreateSharedTexturePair(device, info.width, info.height, info.mips, 1, final_format, bind_flags, d11, d12, &hr)) {
		LogMsg("CreateSharedTexturePair failed for DDS", hr);
		return hr;
	}

	ComPtr<IDStorageFile> ds_file;
	hr = g_ds_factory->OpenFile(filename, IID_PPV_ARGS(&ds_file));
	if (FAILED(hr)) {
		LogMsg("IDStorageFactory::OpenFile failed for DDS", hr);
		return hr;
	}

	for (const MipSlice &ms : mips) {
		uint32_t rows_per_chunk = kMaxDStorageChunkBytes / (ms.row_bytes ? ms.row_bytes : 1u);
		if (rows_per_chunk == 0)
			rows_per_chunk = 1;

		uint32_t row_idx = 0;
		while (row_idx < ms.num_rows) {
			const uint32_t chunk_rows = (std::min)(rows_per_chunk, ms.num_rows - row_idx);
			const uint64_t chunk_offset = ms.file_offset + static_cast<uint64_t>(row_idx) * ms.row_bytes;
			const uint32_t chunk_bytes = chunk_rows * ms.row_bytes;

			// For block-compressed textures at sub-block mips (1x1, 2x2), region bottom equals mip height.
			const UINT top_px = row_idx * block_h;
			const UINT bot_px = (std::min)(ms.height, (row_idx + chunk_rows) * block_h);
			const UINT right_px = ms.width;

			DSTORAGE_REQUEST req = {};
			req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
			req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
			req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
			req.Source.File.Source = ds_file.Get();
			req.Source.File.Offset = chunk_offset;
			req.Source.File.Size = chunk_bytes;
			req.Destination.Texture.Resource = d12.Get();
			req.Destination.Texture.SubresourceIndex = ms.subresource;
			req.Destination.Texture.Region = {0, top_px, 0, right_px, bot_px, 1};
			req.UncompressedSize = chunk_bytes;

			g_ds_queue->EnqueueRequest(&req);
			row_idx += chunk_rows;
		}
	}

	hr = SubmitAndSynchronizeLocked(device, d11, d12);
	if (FAILED(hr))
		return hr;

	*out_resource = d11.Detach();
	return S_OK;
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
	g_game_device = nullptr;
	g_initialized.store(false, std::memory_order_release);
}

} // namespace DirectStorageLoader
