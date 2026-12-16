// SPDX-License-Identifier: GPL-3.0-or-later
#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <dstorage.h>
#include <DDSTextureLoader.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../DirectX11/DirectStorageLoader.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;

static bool IsBlockCompressedFmt(DXGI_FORMAT fmt)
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

static uint32_t FormatElemBytes(DXGI_FORMAT fmt)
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
	case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		return 4;
	default:
		return 0;
	}
}

static bool ReadTextureMip(
	ID3D11Device *dev,
	ID3D11DeviceContext *ctx,
	ID3D11Texture2D *tex,
	UINT mip,
	std::vector<uint8_t> &out_tight_bytes,
	uint32_t &out_row_bytes,
	uint32_t &out_num_rows)
{
	D3D11_TEXTURE2D_DESC desc = {};
	tex->GetDesc(&desc);

	D3D11_TEXTURE2D_DESC sdesc = desc;
	sdesc.MipLevels = 1;
	sdesc.ArraySize = 1;
	sdesc.Width = (std::max)(1u, desc.Width >> mip);
	sdesc.Height = (std::max)(1u, desc.Height >> mip);
	sdesc.Usage = D3D11_USAGE_STAGING;
	sdesc.BindFlags = 0;
	sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	sdesc.MiscFlags = 0;

	ComPtr<ID3D11Texture2D> staging;
	if (FAILED(dev->CreateTexture2D(&sdesc, nullptr, &staging)))
		return false;

	ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex, mip, nullptr);
	ctx->Flush();

	D3D11_MAPPED_SUBRESOURCE mapped = {};
	if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
		return false;

	const bool bc = IsBlockCompressedFmt(desc.Format);
	const uint32_t eb = FormatElemBytes(desc.Format);
	const uint32_t row_blocks = bc ? ((sdesc.Width + 3u) / 4u) : sdesc.Width;
	out_num_rows = bc ? ((sdesc.Height + 3u) / 4u) : sdesc.Height;
	out_row_bytes = row_blocks * eb;

	out_tight_bytes.resize(static_cast<size_t>(out_row_bytes) * out_num_rows);
	const uint8_t *src = static_cast<const uint8_t *>(mapped.pData);
	for (uint32_t r = 0; r < out_num_rows; ++r) {
		std::memcpy(
			out_tight_bytes.data() + static_cast<size_t>(r) * out_row_bytes,
			src + static_cast<size_t>(r) * mapped.RowPitch,
			out_row_bytes);
	}
	ctx->Unmap(staging.Get(), 0);
	return true;
}

static bool CompareTextures(ID3D11Device *dev, ID3D11DeviceContext *ctx, const wchar_t *dds_path)
{
	std::printf("\n--- Testing DDS: %ls ---\n", dds_path);

	ComPtr<ID3D11Resource> res_tk;
	auto t0 = std::chrono::high_resolution_clock::now();
	HRESULT hr_tk = DirectX::CreateDDSTextureFromFileEx(
		dev, dds_path, 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
		DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr);
	auto t1 = std::chrono::high_resolution_clock::now();
	if (FAILED(hr_tk)) {
		std::printf("DirectXTK failed: 0x%08X\n", static_cast<unsigned>(hr_tk));
		return false;
	}

	ComPtr<ID3D11Resource> res_ds;
	auto t2 = std::chrono::high_resolution_clock::now();
	HRESULT hr_ds = DirectStorageLoader::CreateDdsTextureFromFileEx(
		dev, dds_path, D3D11_BIND_SHADER_RESOURCE, 0, 0, &res_ds);
	auto t3 = std::chrono::high_resolution_clock::now();
	if (hr_ds == E_NOTIMPL) {
		std::printf("PASS: DirectStorage cleanly returned E_NOTIMPL (fallback to DirectXTK %.2f ms)\n",
		            std::chrono::duration<double, std::milli>(t1 - t0).count());
		return true;
	}
	if (FAILED(hr_ds)) {
		std::printf("DirectStorage DDS failed: 0x%08X\n", static_cast<unsigned>(hr_ds));
		return false;
	}

	const double ms_tk = std::chrono::duration<double, std::milli>(t1 - t0).count();
	const double ms_ds = std::chrono::duration<double, std::milli>(t3 - t2).count();

	ComPtr<ID3D11Texture2D> tex_tk, tex_ds;
	res_tk.As(&tex_tk);
	res_ds.As(&tex_ds);

	D3D11_TEXTURE2D_DESC d_tk = {}, d_ds = {};
	tex_tk->GetDesc(&d_tk);
	tex_ds->GetDesc(&d_ds);

	std::printf("Desc: %ux%u mips=%u fmt=%u | DirectXTK=%.2f ms, DirectStorage=%.2f ms\n",
	            d_tk.Width, d_tk.Height, d_tk.MipLevels, static_cast<unsigned>(d_tk.Format), ms_tk, ms_ds);

	if (d_tk.Width != d_ds.Width || d_tk.Height != d_ds.Height ||
	    d_tk.MipLevels != d_ds.MipLevels || d_tk.Format != d_ds.Format) {
		std::printf("FAIL: Descriptor mismatch!\n");
		return false;
	}

	for (UINT m = 0; m < d_tk.MipLevels; ++m) {
		std::vector<uint8_t> b_tk, b_ds;
		uint32_t rb1 = 0, nr1 = 0, rb2 = 0, nr2 = 0;
		if (!ReadTextureMip(dev, ctx, tex_tk.Get(), m, b_tk, rb1, nr1) ||
		    !ReadTextureMip(dev, ctx, tex_ds.Get(), m, b_ds, rb2, nr2)) {
			std::printf("FAIL: Staging readback failed on mip %u\n", m);
			return false;
		}
		if (b_tk != b_ds) {
			size_t first_diff = 0;
			while (first_diff < b_tk.size() && b_tk[first_diff] == b_ds[first_diff])
				++first_diff;
			std::printf("FAIL: Mip %u byte mismatch at offset %zu / %zu (tk=0x%02X ds=0x%02X)\n",
			            m, first_diff, b_tk.size(), b_tk[first_diff], b_ds[first_diff]);
			return false;
		}
	}

	std::printf("PASS: All %u mips 100%% byte-identical!\n", d_tk.MipLevels);
	return true;
}

static bool TestGddsRoundtrip(ID3D11Device *dev, ID3D11DeviceContext *ctx, const wchar_t *dds_path, const wchar_t *gdds_path)
{
	std::printf("\n--- Testing GDDS (GDeflate GPU Decompression) Roundtrip ---\n");

	ComPtr<ID3D11Resource> res_tk;
	if (FAILED(DirectX::CreateDDSTextureFromFileEx(
			dev, dds_path, 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
			DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr))) {
		std::printf("FAIL: Could not load source DDS for GDDS test\n");
		return false;
	}

	ComPtr<ID3D11Texture2D> tex_tk;
	res_tk.As(&tex_tk);
	D3D11_TEXTURE2D_DESC desc = {};
	tex_tk->GetDesc(&desc);

	std::vector<uint8_t> mip0;
	uint32_t row_bytes = 0, num_rows = 0;
	if (!ReadTextureMip(dev, ctx, tex_tk.Get(), 0, mip0, row_bytes, num_rows)) {
		std::printf("FAIL: ReadTextureMip failed\n");
		return false;
	}

	const uint32_t d3d12_row_pitch = (row_bytes + 255u) & ~255u;
	std::vector<uint8_t> pitched(static_cast<size_t>(d3d12_row_pitch) * num_rows, 0);
	for (uint32_t r = 0; r < num_rows; ++r) {
		std::memcpy(pitched.data() + static_cast<size_t>(r) * d3d12_row_pitch,
		            mip0.data() + static_cast<size_t>(r) * row_bytes,
		            row_bytes);
	}

	HMODULE h_ds = LoadLibraryW(L"dstorage.dll");
	if (!h_ds) {
		std::printf("FAIL: LoadLibrary dstorage.dll failed\n");
		return false;
	}
	typedef HRESULT(WINAPI *CreateCodecFn)(DSTORAGE_COMPRESSION_FORMAT, UINT32, REFIID, void **);
	auto pfn_codec = reinterpret_cast<CreateCodecFn>(
		reinterpret_cast<void *>(GetProcAddress(h_ds, "DStorageCreateCompressionCodec")));
	if (!pfn_codec) {
		std::printf("FAIL: DStorageCreateCompressionCodec not found\n");
		return false;
	}

	ComPtr<IDStorageCompressionCodec> codec;
	HRESULT hr = pfn_codec(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, 0, IID_PPV_ARGS(&codec));
	if (FAILED(hr)) {
		std::printf("FAIL: DStorageCreateCompressionCodec failed: 0x%08X\n", static_cast<unsigned>(hr));
		return false;
	}

	const uint32_t max_stream_bytes = 8u * 1024u * 1024u;
	const uint32_t rows_per_stream = (std::max)(1u, max_stream_bytes / d3d12_row_pitch);

	struct StreamChunk
	{
		uint64_t offset;
		uint32_t compressed;
		uint32_t uncompressed;
		std::vector<uint8_t> payload;
	};
	std::vector<StreamChunk> streams;
	for (uint32_t r = 0; r < num_rows; r += rows_per_stream) {
		const uint32_t chunk_rows = (std::min)(rows_per_stream, num_rows - r);
		const uint32_t uncomp_size = chunk_rows * d3d12_row_pitch;
		const uint8_t *src_ptr = pitched.data() + static_cast<size_t>(r) * d3d12_row_pitch;

		std::vector<uint8_t> comp_buf(codec->CompressBufferBound(uncomp_size));
		size_t comp_size = 0;
		hr = codec->CompressBuffer(
			src_ptr, uncomp_size, DSTORAGE_COMPRESSION_BEST_RATIO,
			comp_buf.data(), comp_buf.size(), &comp_size);
		if (FAILED(hr)) {
			std::printf("FAIL: CompressBuffer failed: 0x%08X\n", static_cast<unsigned>(hr));
			return false;
		}
		comp_buf.resize(comp_size);
		streams.push_back({0, static_cast<uint32_t>(comp_size), uncomp_size, std::move(comp_buf)});
	}

	const uint32_t stream_count = static_cast<uint32_t>(streams.size());
	uint64_t cur_off = 148ull + static_cast<uint64_t>(stream_count) * 16ull;
	for (auto &s : streams) {
		s.offset = cur_off;
		cur_off += s.compressed;
	}

	std::vector<uint8_t> header(148, 0);
	std::memcpy(header.data(), "GDDS", 4);
	uint32_t dds_size = 124, dds_flags = 0x1007;
	uint32_t h = desc.Height, w = desc.Width, mips = 1;
	uint32_t pf_size = 32, pf_flags = 4, fourcc = 0x30315844; // DX10
	uint32_t fmt = static_cast<uint32_t>(desc.Format), dim = 3, arr = 1;
	std::memcpy(header.data() + 4, &dds_size, 4);
	std::memcpy(header.data() + 8, &dds_flags, 4);
	std::memcpy(header.data() + 12, &h, 4);
	std::memcpy(header.data() + 16, &w, 4);
	std::memcpy(header.data() + 28, &mips, 4);
	std::memcpy(header.data() + 76, &pf_size, 4);
	std::memcpy(header.data() + 80, &pf_flags, 4);
	std::memcpy(header.data() + 84, &fourcc, 4);
	std::memcpy(header.data() + 124, &stream_count, 4);
	std::memcpy(header.data() + 128, &fmt, 4);
	std::memcpy(header.data() + 132, &dim, 4);
	std::memcpy(header.data() + 140, &arr, 4);

	FILE *f = nullptr;
	if (_wfopen_s(&f, gdds_path, L"wb") != 0 || !f) {
		std::printf("FAIL: Could not create temp GDDS file\n");
		return false;
	}
	std::fwrite(header.data(), 1, header.size(), f);
	for (const auto &s : streams) {
		uint8_t rec[16] = {};
		std::memcpy(rec + 0, &s.offset, 8);
		std::memcpy(rec + 8, &s.compressed, 4);
		std::memcpy(rec + 12, &s.uncompressed, 4);
		std::fwrite(rec, 1, 16, f);
	}
	for (const auto &s : streams) {
		std::fwrite(s.payload.data(), 1, s.payload.size(), f);
	}
	std::fclose(f);

	ComPtr<ID3D11Resource> res_gdds;
	auto t0 = std::chrono::high_resolution_clock::now();
	hr = DirectStorageLoader::CreateGddsTextureFromFileEx(
		dev, gdds_path, D3D11_BIND_SHADER_RESOURCE, 0, 0, &res_gdds);
	auto t1 = std::chrono::high_resolution_clock::now();
	DeleteFileW(gdds_path);

	if (FAILED(hr)) {
		std::printf("FAIL: CreateGddsTextureFromFileEx failed: 0x%08X\n", static_cast<unsigned>(hr));
		return false;
	}

	const double ms_gdds = std::chrono::duration<double, std::milli>(t1 - t0).count();
	ComPtr<ID3D11Texture2D> tex_gdds;
	res_gdds.As(&tex_gdds);

	std::vector<uint8_t> gdds_mip0;
	uint32_t rb2 = 0, nr2 = 0;
	if (!ReadTextureMip(dev, ctx, tex_gdds.Get(), 0, gdds_mip0, rb2, nr2)) {
		std::printf("FAIL: Readback of GDDS texture failed\n");
		return false;
	}

	if (mip0 != gdds_mip0) {
		std::printf("FAIL: GDDS decompressed pixel mismatch!\n");
		return false;
	}

	std::printf("PASS: GDDS %ux%u (%u streams, %.2f ms) 100%% byte-identical to original mip0!\n",
	            desc.Width, desc.Height, stream_count, ms_gdds);
	return true;
}

static bool TestAsyncBatch(ID3D11Device *dev, ID3D11DeviceContext *ctx, int count, wchar_t **paths)
{
	std::printf("\n--- Testing Async Preload Batch (%d files) ---\n", count);

	auto t_enq0 = std::chrono::high_resolution_clock::now();
	std::vector<std::shared_ptr<DirectStorageLoader::AsyncTextureJob>> jobs;
	jobs.reserve(count);
	for (int i = 0; i < count; ++i) {
		jobs.push_back(DirectStorageLoader::EnqueueAsync(
			dev, paths[i], D3D11_BIND_SHADER_RESOURCE, 0, 0,
			DirectStorageLoader::AsyncPreloadTier::PRIORITY_PRELOAD));
	}
	auto t_enq1 = std::chrono::high_resolution_clock::now();
	const double enq_ms = std::chrono::duration<double, std::milli>(t_enq1 - t_enq0).count();
	std::printf("Enqueue %d jobs took %.3f ms (non-blocking)\n", count, enq_ms);

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	for (;;) {
		bool all_done = true;
		for (const auto &j : jobs) {
			const auto st = j->state.load(std::memory_order_acquire);
			if (st == DirectStorageLoader::AsyncJobState::PENDING ||
			    st == DirectStorageLoader::AsyncJobState::LOADING) {
				all_done = false;
				break;
			}
		}
		if (all_done)
			break;
		if (std::chrono::steady_clock::now() > deadline) {
			std::printf("FAIL: Async batch timed out!\n");
			return false;
		}
		Sleep(2);
	}
	const double total_ms = std::chrono::duration<double, std::milli>(
		std::chrono::high_resolution_clock::now() - t_enq0).count();
	std::printf("All %d async jobs completed in %.2f ms total\n", count, total_ms);

	for (int i = 0; i < count; ++i) {
		const auto st = jobs[i]->state.load(std::memory_order_acquire);
		if (st == DirectStorageLoader::AsyncJobState::FALLBACK_SYNC) {
			std::printf("  [%d] FALLBACK_SYNC (expected for multi-mip/unsupported): %ls\n", i, paths[i]);
			continue;
		}
		if (st != DirectStorageLoader::AsyncJobState::READY) {
			std::printf("FAIL: [%d] job failed with hr=0x%08X: %ls\n",
			            i, static_cast<unsigned>(jobs[i]->hr), paths[i]);
			return false;
		}
		ComPtr<ID3D11Resource> res_ds;
		res_ds.Attach(jobs[i]->TakeResource());
		DirectStorageLoader::WaitFenceOnImmediateContext(dev, jobs[i]->fence_value);

		ComPtr<ID3D11Resource> res_tk;
		if (FAILED(DirectX::CreateDDSTextureFromFileEx(
				dev, paths[i], 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
				DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr))) {
			std::printf("FAIL: DirectXTK load failed on [%d]\n", i);
			return false;
		}

		ComPtr<ID3D11Texture2D> t_ds, t_tk;
		res_ds.As(&t_ds);
		res_tk.As(&t_tk);
		std::vector<uint8_t> b_ds, b_tk;
		uint32_t rb1 = 0, nr1 = 0, rb2 = 0, nr2 = 0;
		if (!ReadTextureMip(dev, ctx, t_ds.Get(), 0, b_ds, rb1, nr1) ||
		    !ReadTextureMip(dev, ctx, t_tk.Get(), 0, b_tk, rb2, nr2) ||
		    b_ds != b_tk) {
			std::printf("FAIL: [%d] async pixel mismatch vs DirectXTK\n", i);
			return false;
		}
		if (jobs[i]->byte_size == 0) {
			std::printf("FAIL: [%d] byte_size was 0!\n", i);
			return false;
		}
		std::printf("  [%d] PASS async READY (%.1f MB) 100%% byte-identical: %ls\n",
		            i, static_cast<double>(jobs[i]->byte_size) / (1024.0 * 1024.0), paths[i]);
	}
	UINT64 vram_usage = 0, vram_budget = 0;
	if (DirectStorageLoader::QueryLocalVramUsage(&vram_usage, &vram_budget)) {
		std::printf("VRAM after async batch: %llu MB / %llu MB budget\n",
		            static_cast<unsigned long long>(vram_usage / (1024ull * 1024ull)),
		            static_cast<unsigned long long>(vram_budget / (1024ull * 1024ull)));
	}
	return true;
}

int wmain(int argc, wchar_t **argv)
{
	if (argc < 2) {
		std::printf("Usage: test_dstorage.exe <path-to-dds-1> [path-to-dds-2 ...]\n");
		return 1;
	}

	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
		std::printf("CoInitializeEx failed: 0x%08X\n", static_cast<unsigned>(hr));
		return 1;
	}

	ComPtr<ID3D11Device> dev;
	ComPtr<ID3D11DeviceContext> ctx;
	D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
	const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	hr = D3D11CreateDevice(
		nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2,
		D3D11_SDK_VERSION, &dev, &fl, &ctx);
	if (FAILED(hr)) {
		std::printf("D3D11CreateDevice failed: 0x%08X\n", static_cast<unsigned>(hr));
		return 1;
	}

	ComPtr<IDXGIDevice> dxgi_dev;
	ComPtr<IDXGIAdapter> adapter;
	DXGI_ADAPTER_DESC adesc = {};
	if (SUCCEEDED(dev.As(&dxgi_dev)) && SUCCEEDED(dxgi_dev->GetAdapter(&adapter))) {
		adapter->GetDesc(&adesc);
		std::printf("GPU: %ls (VendorId=0x%04X)\n", adesc.Description, adesc.VendorId);
	}

	DirectStorageLoader::WarmupAsync(dev.Get());

	bool ok = true;
	for (int i = 1; i < argc; ++i) {
		if (!CompareTextures(dev.Get(), ctx.Get(), argv[i]))
			ok = false;
	}

	if (!TestGddsRoundtrip(dev.Get(), ctx.Get(), argv[1], L"test_roundtrip.gdds"))
		ok = false;

	if (!TestAsyncBatch(dev.Get(), ctx.Get(), argc - 1, argv + 1))
		ok = false;

	DirectStorageLoader::Shutdown();
	CoUninitialize();
	return ok ? 0 : 1;
}
