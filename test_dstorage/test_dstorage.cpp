// SPDX-License-Identifier: GPL-3.0-or-later
#define NOMINMAX
#include <Windows.h>
#include <d3d11_1.h>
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
#include <filesystem>
#include <string>
#include <vector>

#include "../DirectX11/DirectStorageLoader.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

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
	sdesc.Usage = D3D11_USAGE_STAGING;
	sdesc.BindFlags = 0;
	sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	sdesc.MiscFlags = 0;

	ComPtr<ID3D11Texture2D> staging;
	if (FAILED(dev->CreateTexture2D(&sdesc, nullptr, &staging)))
		return false;

	ctx->CopySubresourceRegion(staging.Get(), mip, 0, 0, 0, tex, mip, nullptr);
	ctx->Flush();

	D3D11_MAPPED_SUBRESOURCE mapped = {};
	if (FAILED(ctx->Map(staging.Get(), mip, D3D11_MAP_READ, 0, &mapped)))
		return false;

	const UINT mip_w = (std::max)(1u, desc.Width >> mip);
	const UINT mip_h = (std::max)(1u, desc.Height >> mip);
	const bool bc = IsBlockCompressedFmt(desc.Format);
	const uint32_t eb = FormatElemBytes(desc.Format);
	const uint32_t row_blocks = bc ? ((mip_w + 3u) / 4u) : mip_w;
	out_num_rows = bc ? ((mip_h + 3u) / 4u) : mip_h;
	out_row_bytes = row_blocks * eb;

	out_tight_bytes.resize(static_cast<size_t>(out_row_bytes) * out_num_rows);
	const uint8_t *src = static_cast<const uint8_t *>(mapped.pData);
	for (uint32_t r = 0; r < out_num_rows; ++r) {
		std::memcpy(
			out_tight_bytes.data() + static_cast<size_t>(r) * out_row_bytes,
			src + static_cast<size_t>(r) * mapped.RowPitch,
			out_row_bytes);
	}
	ctx->Unmap(staging.Get(), mip);
	return true;
}

static bool CompareTexturesCrossDevice(
	ID3D11Device *dev1,
	ID3D11DeviceContext *ctx1,
	ID3D11Resource *res1,
	ID3D11Device *dev2,
	ID3D11DeviceContext *ctx2,
	ID3D11Resource *res2,
	const char *label)
{
	ComPtr<ID3D11Texture2D> tex1, tex2;
	res1->QueryInterface(IID_PPV_ARGS(&tex1));
	res2->QueryInterface(IID_PPV_ARGS(&tex2));
	if (!tex1 || !tex2) {
		std::printf("FAIL (%s): QueryInterface ID3D11Texture2D failed\n", label);
		return false;
	}

	D3D11_TEXTURE2D_DESC d1 = {}, d2 = {};
	tex1->GetDesc(&d1);
	tex2->GetDesc(&d2);

	if (d1.Width != d2.Width || d1.Height != d2.Height ||
	    d1.MipLevels != d2.MipLevels || d1.Format != d2.Format) {
		std::printf("FAIL (%s): Descriptor mismatch! a=(%ux%u m=%u fmt=%u) b=(%ux%u m=%u fmt=%u)\n",
		            label,
		            d1.Width, d1.Height, d1.MipLevels, static_cast<unsigned>(d1.Format),
		            d2.Width, d2.Height, d2.MipLevels, static_cast<unsigned>(d2.Format));
		return false;
	}

	for (UINT m = 0; m < d1.MipLevels; ++m) {
		std::vector<uint8_t> b1, b2;
		uint32_t rb1 = 0, nr1 = 0, rb2 = 0, nr2 = 0;
		if (!ReadTextureMip(dev1, ctx1, tex1.Get(), m, b1, rb1, nr1) ||
		    !ReadTextureMip(dev2, ctx2, tex2.Get(), m, b2, rb2, nr2)) {
			std::printf("FAIL (%s): Staging readback failed on mip %u\n", label, m);
			return false;
		}
		if (b1 != b2) {
			size_t first_diff = 0;
			while (first_diff < b1.size() && first_diff < b2.size() && b1[first_diff] == b2[first_diff])
				++first_diff;
			std::printf("FAIL (%s): Mip %u byte mismatch at offset %zu / %zu (a=0x%02X b=0x%02X)\n",
			            label, m, first_diff, b1.size(),
			            first_diff < b1.size() ? b1[first_diff] : 0,
			            first_diff < b2.size() ? b2[first_diff] : 0);
			return false;
		}
	}
	return true;
}

static bool CompareResourceVsDirectXTK(
	ID3D11Device *dev,
	ID3D11DeviceContext *ctx,
	ID3D11Resource *res_ds,
	ID3D11Resource *res_tk,
	const char *label)
{
	return CompareTexturesCrossDevice(dev, ctx, res_ds, dev, ctx, res_tk, label);
}

static bool CompareTextures(ID3D11Device *dev, ID3D11DeviceContext *ctx, const wchar_t *dds_path, bool require_ds = false)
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
	if (hr_ds == E_NOTIMPL && !require_ds) {
		std::printf("PASS: DirectStorage cleanly returned E_NOTIMPL (fallback to DirectXTK %.2f ms)\n",
		            std::chrono::duration<double, std::milli>(t1 - t0).count());
		return true;
	}
	if (FAILED(hr_ds)) {
		std::printf("FAIL: DirectStorage DDS failed: 0x%08X\n", static_cast<unsigned>(hr_ds));
		return false;
	}

	const double ms_tk = std::chrono::duration<double, std::milli>(t1 - t0).count();
	const double ms_ds = std::chrono::duration<double, std::milli>(t3 - t2).count();

	ComPtr<ID3D11Texture2D> tex_tk;
	res_tk.As(&tex_tk);
	D3D11_TEXTURE2D_DESC d_tk = {};
	tex_tk->GetDesc(&d_tk);

	std::printf("Desc: %ux%u mips=%u fmt=%u | DirectXTK=%.2f ms, DirectStorage=%.2f ms\n",
	            d_tk.Width, d_tk.Height, d_tk.MipLevels, static_cast<unsigned>(d_tk.Format), ms_tk, ms_ds);

	if (!CompareResourceVsDirectXTK(dev, ctx, res_ds.Get(), res_tk.Get(), "DDS"))
		return false;

	std::printf("PASS: All %u mips 100%% byte-identical!\n", d_tk.MipLevels);
	return true;
}

static bool BuildGddsFromDds(
	ID3D11Device *dev,
	ID3D11DeviceContext *ctx,
	const wchar_t *dds_path,
	const wchar_t *gdds_path,
	UINT *out_mips = nullptr,
	UINT *out_streams = nullptr)
{
	ComPtr<ID3D11Resource> res_tk;
	if (FAILED(DirectX::CreateDDSTextureFromFileEx(
			dev, dds_path, 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
			DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr))) {
		std::printf("FAIL: Could not load source DDS for GDDS build\n");
		return false;
	}

	ComPtr<ID3D11Texture2D> tex_tk;
	res_tk.As(&tex_tk);
	D3D11_TEXTURE2D_DESC desc = {};
	tex_tk->GetDesc(&desc);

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

	struct StreamChunk
	{
		uint64_t offset;
		uint32_t compressed;
		uint32_t uncompressed;
		std::vector<uint8_t> payload;
	};
	std::vector<StreamChunk> streams;
	const uint32_t max_stream_bytes = 8u * 1024u * 1024u;

	for (UINT m = 0; m < desc.MipLevels; ++m) {
		std::vector<uint8_t> mip_bytes;
		uint32_t row_bytes = 0, num_rows = 0;
		if (!ReadTextureMip(dev, ctx, tex_tk.Get(), m, mip_bytes, row_bytes, num_rows)) {
			std::printf("FAIL: ReadTextureMip failed on mip %u\n", m);
			return false;
		}

		const uint32_t rows_per_stream = (std::max)(1u, max_stream_bytes / (row_bytes ? row_bytes : 1u));
		for (uint32_t r = 0; r < num_rows; r += rows_per_stream) {
			const uint32_t chunk_rows = (std::min)(rows_per_stream, num_rows - r);
			const uint32_t uncomp_size = chunk_rows * row_bytes;
			const uint8_t *src_ptr = mip_bytes.data() + static_cast<size_t>(r) * row_bytes;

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
	}

	const uint32_t stream_count = static_cast<uint32_t>(streams.size());
	uint64_t cur_off = 148ull + static_cast<uint64_t>(stream_count) * 16ull;
	for (auto &s : streams) {
		s.offset = cur_off;
		cur_off += s.compressed;
	}

	std::vector<uint8_t> header(148, 0);
	std::memcpy(header.data(), "GDDS", 4);
	uint32_t dds_size = 124, dds_flags = 0x1007u | (desc.MipLevels > 1 ? 0x20000u : 0u);
	uint32_t h = desc.Height, w = desc.Width, mips = desc.MipLevels;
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
		std::printf("FAIL: Could not create GDDS file\n");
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

	if (out_mips) *out_mips = desc.MipLevels;
	if (out_streams) *out_streams = stream_count;
	return true;
}

static bool TestGddsRoundtrip(ID3D11Device *dev, ID3D11DeviceContext *ctx, const wchar_t *dds_path, const wchar_t *gdds_path)
{
	std::printf("\n--- Testing GDDS Roundtrip: %ls ---\n", dds_path);

	UINT mips = 0, stream_count = 0;
	if (!BuildGddsFromDds(dev, ctx, dds_path, gdds_path, &mips, &stream_count))
		return false;

	ComPtr<ID3D11Resource> res_tk;
	DirectX::CreateDDSTextureFromFileEx(
		dev, dds_path, 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
		DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr);

	ComPtr<ID3D11Resource> res_gdds;
	auto t0 = std::chrono::high_resolution_clock::now();
	HRESULT hr = DirectStorageLoader::CreateGddsTextureFromFileEx(
		dev, gdds_path, D3D11_BIND_SHADER_RESOURCE, 0, 0, &res_gdds);
	auto t1 = std::chrono::high_resolution_clock::now();

	if (FAILED(hr)) {
		std::printf("FAIL: CreateGddsTextureFromFileEx failed: 0x%08X\n", static_cast<unsigned>(hr));
		return false;
	}

	const double ms_gdds = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (!CompareResourceVsDirectXTK(dev, ctx, res_gdds.Get(), res_tk.Get(), "GDDS"))
		return false;

	ComPtr<ID3D11Texture2D> tex_gdds;
	res_gdds.As(&tex_gdds);
	D3D11_TEXTURE2D_DESC desc = {};
	tex_gdds->GetDesc(&desc);

	std::printf("PASS: GDDS %ux%u mips=%u (%u streams, %.2f ms) 100%% byte-identical across all mips!\n",
	            desc.Width, desc.Height, desc.MipLevels, stream_count, ms_gdds);
	return true;
}

static bool TestShadowGddsAutoResolution(ID3D11Device *dev, ID3D11DeviceContext *ctx, const wchar_t *dds_path, const wchar_t *sibling_gdds_path)
{
	std::printf("\n--- Testing Zero-INI Shadow GDDS Auto-Resolution ---\n");

	if (!BuildGddsFromDds(dev, ctx, dds_path, sibling_gdds_path))
		return false;

	const uint64_t hits_before = DirectStorageLoader::GetStats().shadow_gdds_hits;

	ComPtr<ID3D11Resource> res_ds;
	HRESULT hr = DirectStorageLoader::CreateDdsTextureFromFileEx(
		dev, dds_path, D3D11_BIND_SHADER_RESOURCE, 0, 0, &res_ds);
	if (FAILED(hr)) {
		std::printf("FAIL: CreateDdsTextureFromFileEx with shadow GDDS failed: 0x%08X\n", static_cast<unsigned>(hr));
		return false;
	}

	const uint64_t hits_after = DirectStorageLoader::GetStats().shadow_gdds_hits;
	if (hits_after <= hits_before) {
		std::printf("FAIL: shadow_gdds_hits did not increment (%llu -> %llu)\n",
		            static_cast<unsigned long long>(hits_before),
		            static_cast<unsigned long long>(hits_after));
		return false;
	}

	ComPtr<ID3D11Resource> res_tk;
	DirectX::CreateDDSTextureFromFileEx(
		dev, dds_path, 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
		DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr);

	if (!CompareResourceVsDirectXTK(dev, ctx, res_ds.Get(), res_tk.Get(), "ShadowGDDS"))
		return false;

	std::printf("PASS: Shadow .gdds auto-resolved from .dds path (shadow_gdds_hits=%llu)!\n",
	            static_cast<unsigned long long>(hits_after));
	return true;
}

static bool TestMaxTextureSizeSkip(ID3D11Device *dev, ID3D11DeviceContext *ctx, const wchar_t *gdds_path, const wchar_t *ref_dds_path)
{
	std::printf("\n--- Testing max_texture_size=128 Mip-Skipping on 256x256 .gdds ---\n");

	ComPtr<ID3D11Resource> res_tk;
	if (FAILED(DirectX::CreateDDSTextureFromFileEx(
			dev, ref_dds_path, 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
			DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr))) {
		std::printf("FAIL: DirectXTK reference load failed\n");
		return false;
	}
	ComPtr<ID3D11Texture2D> tex_tk;
	res_tk.As(&tex_tk);
	D3D11_TEXTURE2D_DESC d_tk = {};
	tex_tk->GetDesc(&d_tk);

	auto cfg = DirectStorageLoader::GetConfig();
	cfg.max_texture_size = 128;
	DirectStorageLoader::SetConfig(cfg);

	ComPtr<ID3D11Resource> res_ds;
	HRESULT hr = DirectStorageLoader::CreateGddsTextureFromFileEx(
		dev, gdds_path, D3D11_BIND_SHADER_RESOURCE, 0, 0, &res_ds);

	cfg.max_texture_size = 0;
	DirectStorageLoader::SetConfig(cfg);

	if (FAILED(hr) || !res_ds) {
		std::printf("FAIL: CreateGddsTextureFromFileEx(max_texture_size=128) failed: 0x%08X\n", static_cast<unsigned>(hr));
		return false;
	}

	ComPtr<ID3D11Texture2D> tex_ds;
	res_ds.As(&tex_ds);
	D3D11_TEXTURE2D_DESC d_ds = {};
	tex_ds->GetDesc(&d_ds);

	if (d_ds.Width != d_tk.Width / 2 || d_ds.Height != d_tk.Height / 2 ||
	    d_ds.MipLevels != d_tk.MipLevels - 1 || d_ds.Format != d_tk.Format) {
		std::printf("FAIL: Skipped desc mismatch! expected=(%ux%u m=%u) got=(%ux%u m=%u)\n",
		            d_tk.Width / 2, d_tk.Height / 2, d_tk.MipLevels - 1,
		            d_ds.Width, d_ds.Height, d_ds.MipLevels);
		return false;
	}

	for (UINT m = 0; m < d_ds.MipLevels; ++m) {
		std::vector<uint8_t> b_tk, b_ds;
		uint32_t rb1 = 0, nr1 = 0, rb2 = 0, nr2 = 0;
		if (!ReadTextureMip(dev, ctx, tex_tk.Get(), m + 1, b_tk, rb1, nr1) ||
		    !ReadTextureMip(dev, ctx, tex_ds.Get(), m, b_ds, rb2, nr2) ||
		    b_tk != b_ds) {
			std::printf("FAIL: Mip %u mismatch against reference mip %u\n", m, m + 1);
			return false;
		}
	}

	std::printf("PASS: max_texture_size=128 produced %ux%u mips=%u (100%% byte-identical to ref mips 1..%u)!\n",
	            d_ds.Width, d_ds.Height, d_ds.MipLevels, d_tk.MipLevels - 1);
	return true;
}

static bool TestPipelinedStress(ID3D11Device *dev, int total_jobs, int unique_count, const wchar_t *const *paths)
{
	std::printf("\n--- Testing In-Flight Pipelined Async Stress (%d jobs) ---\n", total_jobs);
	const uint64_t batches_before = DirectStorageLoader::GetStats().batches_submitted;

	auto t0 = std::chrono::high_resolution_clock::now();
	std::vector<std::shared_ptr<DirectStorageLoader::AsyncTextureJob>> jobs;
	jobs.reserve(total_jobs);
	for (int i = 0; i < total_jobs; ++i) {
		const auto tier = (i % 3 == 0)
		                      ? DirectStorageLoader::AsyncPreloadTier::ON_DEMAND
		                      : ((i % 3 == 1)
		                             ? DirectStorageLoader::AsyncPreloadTier::PRIORITY_PRELOAD
		                             : DirectStorageLoader::AsyncPreloadTier::SCENE_PRELOAD);
		jobs.push_back(DirectStorageLoader::EnqueueAsync(
			dev, paths[i % unique_count], D3D11_BIND_SHADER_RESOURCE, 0, 0, tier));
	}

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
			std::printf("FAIL: Pipelined stress timed out!\n");
			return false;
		}
		Sleep(2);
	}
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t0).count();

	for (int i = 0; i < total_jobs; ++i) {
		if (jobs[i]->state.load(std::memory_order_acquire) != DirectStorageLoader::AsyncJobState::READY) {
			std::printf("FAIL: stress job[%d] state=%d hr=0x%08X\n",
			            i, static_cast<int>(jobs[i]->state.load()), static_cast<unsigned>(jobs[i]->hr));
			return false;
		}
		ComPtr<ID3D11Resource> res;
		res.Attach(jobs[i]->MaterializeOrTakeResource(dev));
		DirectStorageLoader::WaitFenceOnImmediateContext(dev, jobs[i]->fence_value);
	}

	const uint64_t batches_used = DirectStorageLoader::GetStats().batches_submitted - batches_before;
	std::printf("PASS: %d jobs completed in %.2f ms across %llu pipelined batch(es)!\n",
	            total_jobs, ms, static_cast<unsigned long long>(batches_used));
	return batches_used >= 2;
}

static bool TestAsyncBatch(ID3D11Device *dev, ID3D11DeviceContext *ctx, int count, const wchar_t *const *paths)
{
	std::printf("\n--- Testing Multi-Tier Async Batch (%d files) ---\n", count);

	auto t_enq0 = std::chrono::high_resolution_clock::now();
	std::vector<std::shared_ptr<DirectStorageLoader::AsyncTextureJob>> jobs;
	jobs.reserve(count);
	for (int i = 0; i < count; ++i) {
		const auto tier = (i % 3 == 0)
		                      ? DirectStorageLoader::AsyncPreloadTier::ON_DEMAND
		                      : ((i % 3 == 1)
		                             ? DirectStorageLoader::AsyncPreloadTier::PRIORITY_PRELOAD
		                             : DirectStorageLoader::AsyncPreloadTier::SCENE_PRELOAD);
		jobs.push_back(DirectStorageLoader::EnqueueAsync(
			dev, paths[i], D3D11_BIND_SHADER_RESOURCE, 0, 0, tier));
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
		if (st != DirectStorageLoader::AsyncJobState::READY) {
			std::printf("FAIL: [%d] job state=%d hr=0x%08X: %ls\n",
			            i, static_cast<int>(st), static_cast<unsigned>(jobs[i]->hr), paths[i]);
			return false;
		}
		ComPtr<ID3D11Resource> res_ds;
		res_ds.Attach(jobs[i]->MaterializeOrTakeResource(dev));
		DirectStorageLoader::WaitFenceOnImmediateContext(dev, jobs[i]->fence_value);

		ComPtr<ID3D11Resource> res_tk;
		if (FAILED(DirectX::CreateDDSTextureFromFileEx(
				dev, paths[i], 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
				DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr))) {
			std::printf("FAIL: DirectXTK load failed on [%d]\n", i);
			return false;
		}

		if (!CompareResourceVsDirectXTK(dev, ctx, res_ds.Get(), res_tk.Get(), "Async"))
			return false;

		if (jobs[i]->byte_size == 0) {
			std::printf("FAIL: [%d] byte_size was 0!\n", i);
			return false;
		}
		std::printf("  [%d] PASS async READY (%.2f KB) 100%% byte-identical across all mips\n",
		            i, static_cast<double>(jobs[i]->byte_size) / 1024.0);
	}
	UINT64 vram_usage = 0, vram_budget = 0;
	if (DirectStorageLoader::QueryLocalVramUsage(&vram_usage, &vram_budget)) {
		std::printf("VRAM after async batch: %llu MB / %llu MB budget (UMA=%s, softCap=%llu MB)\n",
		            static_cast<unsigned long long>(vram_usage / (1024ull * 1024ull)),
		            static_cast<unsigned long long>(vram_budget / (1024ull * 1024ull)),
		            DirectStorageLoader::IsUmaAdapter() ? "true" : "false",
		            static_cast<unsigned long long>(DirectStorageLoader::GetEffectiveSoftCapBytes() / (1024ull * 1024ull)));
	}
	return true;
}

static bool WriteSyntheticDds(
	const wchar_t *path,
	uint32_t width,
	uint32_t height,
	uint32_t mips,
	DXGI_FORMAT dxgi_fmt,
	bool use_dx10,
	uint32_t legacy_fourcc,
	uint32_t seed)
{
	const bool is_bc = IsBlockCompressedFmt(dxgi_fmt);
	const uint32_t eb = FormatElemBytes(dxgi_fmt);
	if (eb == 0)
		return false;

	std::vector<uint8_t> hdr(use_dx10 ? 148 : 128, 0);
	std::memcpy(hdr.data(), "DDS ", 4);
	const uint32_t dds_size = 124;
	const uint32_t dds_flags = 0x1007u | (mips > 1 ? 0x20000u : 0u);
	const uint32_t pf_size = 32;
	const uint32_t caps = 0x1000u | (mips > 1 ? 0x400008u : 0u);
	std::memcpy(hdr.data() + 4, &dds_size, 4);
	std::memcpy(hdr.data() + 8, &dds_flags, 4);
	std::memcpy(hdr.data() + 12, &height, 4);
	std::memcpy(hdr.data() + 16, &width, 4);
	std::memcpy(hdr.data() + 28, &mips, 4);
	std::memcpy(hdr.data() + 76, &pf_size, 4);
	std::memcpy(hdr.data() + 108, &caps, 4);

	if (use_dx10) {
		const uint32_t pf_flags = 4; // DDPF_FOURCC
		const uint32_t fourcc = 0x30315844; // DX10
		const uint32_t fmt = static_cast<uint32_t>(dxgi_fmt);
		const uint32_t dim = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
		const uint32_t arr = 1;
		std::memcpy(hdr.data() + 80, &pf_flags, 4);
		std::memcpy(hdr.data() + 84, &fourcc, 4);
		std::memcpy(hdr.data() + 128, &fmt, 4);
		std::memcpy(hdr.data() + 132, &dim, 4);
		std::memcpy(hdr.data() + 140, &arr, 4);
	} else if (legacy_fourcc != 0) {
		const uint32_t pf_flags = 4;
		std::memcpy(hdr.data() + 80, &pf_flags, 4);
		std::memcpy(hdr.data() + 84, &legacy_fourcc, 4);
	} else {
		// RGBA8 uncompressed
		const uint32_t pf_flags = 0x41u; // RGB + ALPHAPIXELS
		const uint32_t bpp = 32;
		const uint32_t rm = 0x000000FFu, gm = 0x0000FF00u, bm = 0x00FF0000u, am = 0xFF000000u;
		std::memcpy(hdr.data() + 80, &pf_flags, 4);
		std::memcpy(hdr.data() + 88, &bpp, 4);
		std::memcpy(hdr.data() + 92, &rm, 4);
		std::memcpy(hdr.data() + 96, &gm, 4);
		std::memcpy(hdr.data() + 100, &bm, 4);
		std::memcpy(hdr.data() + 104, &am, 4);
	}

	std::vector<uint8_t> payload;
	uint32_t x = seed ? seed : 0x12345678u;
	for (uint32_t m = 0; m < mips; ++m) {
		const uint32_t mw = (std::max)(1u, width >> m);
		const uint32_t mh = (std::max)(1u, height >> m);
		const uint32_t rb = is_bc ? ((mw + 3u) / 4u) * eb : mw * eb;
		const uint32_t nr = is_bc ? ((mh + 3u) / 4u) : mh;
		const size_t sz = static_cast<size_t>(rb) * nr;
		const size_t old = payload.size();
		payload.resize(old + sz);
		for (size_t i = 0; i < sz; ++i) {
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			payload[old + i] = static_cast<uint8_t>(x & 0xFFu);
		}
	}

	FILE *f = nullptr;
	if (_wfopen_s(&f, path, L"wb") != 0 || !f)
		return false;
	std::fwrite(hdr.data(), 1, hdr.size(), f);
	std::fwrite(payload.data(), 1, payload.size(), f);
	std::fclose(f);
	return true;
}

static bool LoadSingleAsyncTexture(
	ID3D11Device *dev,
	const wchar_t *path,
	int cpu_direct,
	int gpu_decomp,
	uint32_t max_tex_size,
	ComPtr<ID3D11Resource> &out_res,
	double &out_worker_ms,
	double &out_materialize_ms,
	bool expect_deferred_cpu = false)
{
	DirectStorageLoader::Shutdown();
	auto cfg = DirectStorageLoader::GetConfig();
	cfg.enabled = true;
	cfg.async_loading = true;
	cfg.gdds_only = true;
	cfg.cpu_direct_upload = cpu_direct;
	cfg.gpu_decompression = gpu_decomp;
	cfg.cpu_decompression_threads = 8;
	cfg.max_texture_size = max_tex_size;
	cfg.staging_buffer_mb = 64;
	DirectStorageLoader::SetConfig(cfg);
	DirectStorageLoader::WarmupAsync(dev);
	Sleep(20);

	const auto t0 = std::chrono::high_resolution_clock::now();
	auto job = DirectStorageLoader::EnqueueAsync(
		dev, path, D3D11_BIND_SHADER_RESOURCE, 0, 0,
		DirectStorageLoader::AsyncPreloadTier::ON_DEMAND);

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	for (;;) {
		const auto st = job->state.load(std::memory_order_acquire);
		if (st != DirectStorageLoader::AsyncJobState::PENDING &&
		    st != DirectStorageLoader::AsyncJobState::LOADING)
			break;
		if (std::chrono::steady_clock::now() > deadline) {
			std::printf("FAIL: LoadSingleAsyncTexture timed out\n");
			return false;
		}
		Sleep(1);
	}
	const auto t_ready = std::chrono::high_resolution_clock::now();
	out_worker_ms = std::chrono::duration<double, std::milli>(t_ready - t0).count();

	if (job->state.load(std::memory_order_acquire) != DirectStorageLoader::AsyncJobState::READY) {
		std::printf("FAIL: Async job failed state=%d hr=0x%08X\n",
		            static_cast<int>(job->state.load()), static_cast<unsigned>(job->hr));
		return false;
	}
	if (expect_deferred_cpu && (!job->cpu_tex || job->resource)) {
		std::printf("FAIL: Expected deferred CpuDecodedTexture on single-threaded D3D11 device\n");
		return false;
	}

	const auto t_mat0 = std::chrono::high_resolution_clock::now();
	out_res.Attach(job->MaterializeOrTakeResource(dev));
	DirectStorageLoader::WaitFenceOnImmediateContext(dev, job->fence_value);
	out_materialize_ms = std::chrono::duration<double, std::milli>(
		std::chrono::high_resolution_clock::now() - t_mat0).count();

	if (!out_res || job->cpu_tex) {
		std::printf("FAIL: MaterializeOrTakeResource failed (hr=0x%08X)\n", static_cast<unsigned>(job->hr));
		return false;
	}
	return true;
}

static bool TestSingleThreadedCpuDirect(const wchar_t *gdds_path, const wchar_t *ref_dds_path)
{
	std::printf("\n--- Testing Single-Threaded D3D11 CPU-Direct (render-thread CreateTexture2D) ---\n");
	ComPtr<ID3D11Device> st_dev;
	ComPtr<ID3D11DeviceContext> st_ctx;
	D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
	const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	HRESULT hr = D3D11CreateDevice(
		nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
		D3D11_CREATE_DEVICE_SINGLETHREADED,
		fls, 2, D3D11_SDK_VERSION, &st_dev, &fl, &st_ctx);
	if (FAILED(hr)) {
		std::printf("FAIL: D3D11CreateDevice(SINGLETHREADED) failed: 0x%08X\n", static_cast<unsigned>(hr));
		return false;
	}

	ComPtr<ID3D11Resource> res_tk;
	if (FAILED(DirectX::CreateDDSTextureFromFileEx(
			st_dev.Get(), ref_dds_path, 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
			DirectX::DDS_LOADER_DEFAULT, &res_tk, nullptr, nullptr))) {
		std::printf("FAIL: DirectXTK reference load failed\n");
		return false;
	}

	ComPtr<ID3D11Resource> res_full;
	double w_ms = 0.0, m_ms = 0.0;
	if (!LoadSingleAsyncTexture(st_dev.Get(), gdds_path, 1, 0, 0, res_full, w_ms, m_ms, true))
		return false;
	if (!CompareResourceVsDirectXTK(st_dev.Get(), st_ctx.Get(), res_full.Get(), res_tk.Get(), "ST_CPU_Direct_Full"))
		return false;
	std::printf("PASS: ST CPU-Direct full-res (worker=%.2f ms, mainThread=%.2f ms) 100%% byte-identical!\n", w_ms, m_ms);

	ComPtr<ID3D11Resource> res_skip;
	if (!LoadSingleAsyncTexture(st_dev.Get(), gdds_path, 1, 0, 128, res_skip, w_ms, m_ms, true))
		return false;
	ComPtr<ID3D11Texture2D> t_tk, t_skip;
	res_tk.As(&t_tk);
	res_skip.As(&t_skip);
	D3D11_TEXTURE2D_DESC d_tk = {}, d_skip = {};
	t_tk->GetDesc(&d_tk);
	t_skip->GetDesc(&d_skip);
	if (d_skip.Width != d_tk.Width / 2 || d_skip.Height != d_tk.Height / 2 || d_skip.MipLevels != d_tk.MipLevels - 1) {
		std::printf("FAIL: ST CPU-Direct maxTex=128 descriptor mismatch\n");
		return false;
	}
	for (UINT m = 0; m < d_skip.MipLevels; ++m) {
		std::vector<uint8_t> b_tk, b_skip;
		uint32_t rb1 = 0, nr1 = 0, rb2 = 0, nr2 = 0;
		if (!ReadTextureMip(st_dev.Get(), st_ctx.Get(), t_tk.Get(), m + 1, b_tk, rb1, nr1) ||
		    !ReadTextureMip(st_dev.Get(), st_ctx.Get(), t_skip.Get(), m, b_skip, rb2, nr2) ||
		    b_tk != b_skip) {
			std::printf("FAIL: ST CPU-Direct maxTex=128 mip %u mismatch\n", m);
			return false;
		}
	}
	std::printf("PASS: ST CPU-Direct maxTex=128 (worker=%.2f ms, mainThread=%.2f ms) 100%% byte-identical!\n", w_ms, m_ms);

	auto cfg = DirectStorageLoader::GetConfig();
	cfg.cpu_direct_upload = -1;
	cfg.gpu_decompression = -1;
	cfg.max_texture_size = 0;
	cfg.gdds_only = false;
	DirectStorageLoader::SetConfig(cfg);
	DirectStorageLoader::Shutdown();
	return true;
}

static bool VerifyGddsFile(ID3D11Device *dev, ID3D11DeviceContext *ctx, const wchar_t *gdds_path)
{
	std::printf("\n=== Verifying Real .gdds Mip Parity Across All Paths: %ls ===\n", gdds_path);

	ComPtr<ID3D11Device> st_dev;
	ComPtr<ID3D11DeviceContext> st_ctx;
	D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
	const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	HRESULT hr = D3D11CreateDevice(
		nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
		D3D11_CREATE_DEVICE_SINGLETHREADED,
		fls, 2, D3D11_SDK_VERSION, &st_dev, &fl, &st_ctx);
	if (FAILED(hr)) {
		std::printf("FAIL: D3D11CreateDevice(SINGLETHREADED) failed: 0x%08X\n", static_cast<unsigned>(hr));
		return false;
	}

	bool ok = true;
	const uint32_t caps[] = {0u, 2048u};
	for (uint32_t max_tex : caps) {
		ComPtr<ID3D11Resource> res_mt, res_st, res_d3d12;
		double w_mt = 0, m_mt = 0, w_st = 0, m_st = 0, w_12 = 0, m_12 = 0;

		if (!LoadSingleAsyncTexture(dev, gdds_path, 1, 0, max_tex, res_mt, w_mt, m_mt, false) ||
		    !LoadSingleAsyncTexture(st_dev.Get(), gdds_path, 1, 0, max_tex, res_st, w_st, m_st, true) ||
		    !LoadSingleAsyncTexture(dev, gdds_path, 0, 0, max_tex, res_d3d12, w_12, m_12, false)) {
			ok = false;
			break;
		}

		ComPtr<ID3D11Texture2D> t_mt;
		res_mt.As(&t_mt);
		D3D11_TEXTURE2D_DESC d = {};
		t_mt->GetDesc(&d);

		char lbl1[64], lbl2[64];
		std::snprintf(lbl1, sizeof(lbl1), "maxTex=%u MT_vs_ST", max_tex);
		std::snprintf(lbl2, sizeof(lbl2), "maxTex=%u MT_vs_D3D12", max_tex);
		if (!CompareTexturesCrossDevice(dev, ctx, res_mt.Get(), st_dev.Get(), st_ctx.Get(), res_st.Get(), lbl1) ||
		    !CompareTexturesCrossDevice(dev, ctx, res_mt.Get(), dev, ctx, res_d3d12.Get(), lbl2)) {
			ok = false;
			break;
		}

		std::printf("PASS maxTex=%4u (%ux%u, %u mips): 100%% byte-identical across MT CPU-Direct (%.2fms), ST CPU-Direct (worker=%.2fms, mainThread=%.2fms), D3D12 (%.2fms)\n",
		            max_tex, d.Width, d.Height, d.MipLevels, w_mt + m_mt, w_st, m_st, w_12 + m_12);
	}

	DirectStorageLoader::Shutdown();
	return ok;
}

static bool RunSelfTest(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
	std::printf("=== Running Self-Contained DirectStorage GPU Test Suite ===\n");
	fs::path tmp = fs::temp_directory_path() / L"xxmi_ds_selftest";
	std::error_code ec;
	fs::remove_all(tmp, ec);
	fs::create_directories(tmp, ec);

	const fs::path p_rgba_1mip = tmp / L"rgba_256_1mip.dds";
	const fs::path p_bc7_9mips = tmp / L"bc7_256_9mips.dds";
	const fs::path p_bc1_8mips = tmp / L"bc1_128_8mips.dds";
	const fs::path p_bc3_rect  = tmp / L"bc3_256x128_9mips.dds";
	const fs::path p_bc1_small = tmp / L"bc1_64x64_7mips.dds";
	const fs::path p_gdds_tmp  = tmp / L"tmp_roundtrip.gdds";
	const fs::path p_shadow_dds = tmp / L"shadow_test.dds";
	const fs::path p_shadow_gdds = tmp / L"shadow_test.gdds";

	bool ok = true;
	ok = ok && WriteSyntheticDds(p_rgba_1mip.c_str(), 256, 256, 1, DXGI_FORMAT_R8G8B8A8_UNORM, false, 0, 101);
	ok = ok && WriteSyntheticDds(p_bc7_9mips.c_str(), 256, 256, 9, DXGI_FORMAT_BC7_UNORM, true, 0, 202);
	ok = ok && WriteSyntheticDds(p_bc1_8mips.c_str(), 128, 128, 8, DXGI_FORMAT_BC1_UNORM, false, 0x31545844u /*DXT1*/, 303);
	ok = ok && WriteSyntheticDds(p_bc3_rect.c_str(), 256, 128, 9, DXGI_FORMAT_BC3_UNORM, false, 0x35545844u /*DXT5*/, 404);
	ok = ok && WriteSyntheticDds(p_bc1_small.c_str(), 64, 64, 7, DXGI_FORMAT_BC1_UNORM, false, 0x31545844u /*DXT1*/, 505);
	ok = ok && WriteSyntheticDds(p_shadow_dds.c_str(), 256, 256, 9, DXGI_FORMAT_BC7_UNORM, true, 0, 606);

	if (!ok) {
		std::printf("FAIL: Failed to synthesize test DDS files\n");
		fs::remove_all(tmp, ec);
		return false;
	}

	ok = ok && CompareTextures(dev, ctx, p_rgba_1mip.c_str(), true);
	ok = ok && CompareTextures(dev, ctx, p_bc7_9mips.c_str(), true);
	ok = ok && CompareTextures(dev, ctx, p_bc1_8mips.c_str(), true);
	ok = ok && CompareTextures(dev, ctx, p_bc3_rect.c_str(), true);
	ok = ok && CompareTextures(dev, ctx, p_bc1_small.c_str(), true);

	ok = ok && TestGddsRoundtrip(dev, ctx, p_bc7_9mips.c_str(), p_gdds_tmp.c_str());
	ok = ok && TestGddsRoundtrip(dev, ctx, p_bc1_small.c_str(), p_gdds_tmp.c_str());

	ok = ok && TestShadowGddsAutoResolution(dev, ctx, p_shadow_dds.c_str(), p_shadow_gdds.c_str());

	std::printf("\n--- Testing gdds_only Mode (Standalone .gdds after deleting .dds) ---\n");
	{
		ComPtr<ID3D11Resource> ref_tk;
		if (FAILED(DirectX::CreateDDSTextureFromFileEx(
				dev, p_shadow_dds.c_str(), 0, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0,
				DirectX::DDS_LOADER_DEFAULT, &ref_tk, nullptr, nullptr))) {
			std::printf("FAIL: Could not create DirectXTK reference before deleting .dds\n");
			ok = false;
		} else {
			DeleteFileW(p_shadow_dds.c_str());
			auto cfg = DirectStorageLoader::GetConfig();
			cfg.gdds_only = true;
			DirectStorageLoader::SetConfig(cfg);

			ComPtr<ID3D11Resource> res_gdds_only;
			HRESULT hr_go = DirectStorageLoader::CreateGddsTextureFromFileEx(
				dev, p_shadow_gdds.c_str(), D3D11_BIND_SHADER_RESOURCE, 0, 0, &res_gdds_only);
			if (FAILED(hr_go) || !CompareResourceVsDirectXTK(dev, ctx, res_gdds_only.Get(), ref_tk.Get(), "GddsOnly")) {
				std::printf("FAIL: Standalone .gdds load failed under gdds_only=true (hr=0x%08X)\n", static_cast<unsigned>(hr_go));
				ok = false;
			} else {
				ComPtr<ID3D11Resource> res_raw_dds;
				HRESULT hr_raw = DirectStorageLoader::CreateDdsTextureFromFileEx(
					dev, p_bc7_9mips.c_str(), D3D11_BIND_SHADER_RESOURCE, 0, 0, &res_raw_dds);
				if (hr_raw != E_NOTIMPL) {
					std::printf("FAIL: Raw .dds without shadow .gdds returned 0x%08X instead of E_NOTIMPL under gdds_only=true\n",
					            static_cast<unsigned>(hr_raw));
					ok = false;
				} else {
					std::printf("PASS: gdds_only=true loaded standalone .gdds (100%% byte-identical) and bypassed raw .dds!\n");
				}
			}
			cfg.gdds_only = false;
			DirectStorageLoader::SetConfig(cfg);
			WriteSyntheticDds(p_shadow_dds.c_str(), 256, 256, 9, DXGI_FORMAT_BC7_UNORM, true, 0, 606);
		}
	}

	const wchar_t *batch_paths[] = {
		p_rgba_1mip.c_str(),
		p_bc7_9mips.c_str(),
		p_bc1_8mips.c_str(),
		p_bc3_rect.c_str(),
		p_bc1_small.c_str(),
		p_shadow_dds.c_str(),
	};
	ok = ok && TestMaxTextureSizeSkip(dev, ctx, p_shadow_gdds.c_str(), p_shadow_dds.c_str());
	ok = ok && TestAsyncBatch(dev, ctx, 6, batch_paths);
	ok = ok && TestPipelinedStress(dev, 36, 6, batch_paths);

	std::printf("\n--- Testing Shutdown & Re-Initialization Lifecycle ---\n");
	DirectStorageLoader::Shutdown();
	DirectStorageLoader::WarmupAsync(dev);
	const bool reinit_ok = CompareTextures(dev, ctx, p_bc7_9mips.c_str(), true);
	ok = ok && reinit_ok;
	std::printf("%s: Re-initialization after Shutdown!\n", reinit_ok ? "PASS" : "FAIL");

	std::printf("\n--- Testing D3D12 DirectStorage Fallback Path (cpu_direct_upload=0) ---\n");
	{
		DirectStorageLoader::Shutdown();
		auto cfg = DirectStorageLoader::GetConfig();
		cfg.cpu_direct_upload = 0;
		cfg.gpu_decompression = 1;
		DirectStorageLoader::SetConfig(cfg);
		const bool d3d12_gpu_ok = TestShadowGddsAutoResolution(dev, ctx, p_shadow_dds.c_str(), p_shadow_gdds.c_str());

		DirectStorageLoader::Shutdown();
		cfg.cpu_direct_upload = 0;
		cfg.gpu_decompression = 0;
		DirectStorageLoader::SetConfig(cfg);
		const bool d3d12_cpu_skip_ok = TestMaxTextureSizeSkip(dev, ctx, p_shadow_gdds.c_str(), p_shadow_dds.c_str());

		cfg.cpu_direct_upload = -1;
		cfg.gpu_decompression = -1;
		DirectStorageLoader::SetConfig(cfg);
		DirectStorageLoader::Shutdown();
		ok = ok && d3d12_gpu_ok && d3d12_cpu_skip_ok;
		std::printf("%s: D3D12 DirectStorage path regression & mip-skip check!\n", (d3d12_gpu_ok && d3d12_cpu_skip_ok) ? "PASS" : "FAIL");
	}

	ok = ok && TestSingleThreadedCpuDirect(p_shadow_gdds.c_str(), p_shadow_dds.c_str());

	const auto stats = DirectStorageLoader::GetStats();
	std::printf("\nFinal Stats: loaded=%llu gdds=%llu dds=%llu shadowHits=%llu fallbacks=%llu failures=%llu batches=%llu\n",
	            static_cast<unsigned long long>(stats.textures_loaded),
	            static_cast<unsigned long long>(stats.gdds_loaded),
	            static_cast<unsigned long long>(stats.dds_loaded),
	            static_cast<unsigned long long>(stats.shadow_gdds_hits),
	            static_cast<unsigned long long>(stats.fallbacks),
	            static_cast<unsigned long long>(stats.failures),
	            static_cast<unsigned long long>(stats.batches_submitted));

	DirectStorageLoader::Shutdown();
	fs::remove_all(tmp, ec);
	return ok;
}

static bool RunBenchCase(
	ID3D11Device *dev,
	const std::vector<std::wstring> &files,
	const char *label,
	int cpu_direct,
	int gpu_decomp,
	uint32_t cpu_threads,
	uint32_t max_tex_size,
	uint32_t staging_mb)
{
	DirectStorageLoader::Shutdown();
	auto cfg = DirectStorageLoader::GetConfig();
	cfg.enabled = true;
	cfg.async_loading = true;
	cfg.gdds_only = true;
	cfg.cpu_direct_upload = cpu_direct;
	cfg.gpu_decompression = gpu_decomp;
	cfg.cpu_decompression_threads = cpu_threads;
	cfg.max_texture_size = max_tex_size;
	cfg.staging_buffer_mb = staging_mb;
	DirectStorageLoader::SetConfig(cfg);
	DirectStorageLoader::WarmupAsync(dev);
	Sleep(50);

	const auto st0 = DirectStorageLoader::GetStats();
	const auto t0 = std::chrono::high_resolution_clock::now();
	std::vector<std::shared_ptr<DirectStorageLoader::AsyncTextureJob>> jobs;
	jobs.reserve(files.size());
	for (const auto &p : files) {
		jobs.push_back(DirectStorageLoader::EnqueueAsync(
			dev, p.c_str(), D3D11_BIND_SHADER_RESOURCE, 0, 0,
			DirectStorageLoader::AsyncPreloadTier::ON_DEMAND));
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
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
			std::printf("BENCH [%s]: TIMEOUT\n", label);
			return false;
		}
		Sleep(1);
	}

	uint64_t ok_cnt = 0, fail_cnt = 0, total_bytes = 0;
	for (const auto &j : jobs) {
		if (j->state.load(std::memory_order_acquire) == DirectStorageLoader::AsyncJobState::READY) {
			ComPtr<ID3D11Resource> res;
			res.Attach(j->MaterializeOrTakeResource(dev));
			DirectStorageLoader::WaitFenceOnImmediateContext(dev, j->fence_value);
			total_bytes += j->byte_size;
			++ok_cnt;
		} else {
			++fail_cnt;
		}
	}
	const double total_ms = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t0).count();
	const auto st1 = DirectStorageLoader::GetStats();
	const double mb = static_cast<double>(total_bytes) / (1024.0 * 1024.0);
	std::printf("BENCH %-34s | ok=%llu fail=%llu | data=%7.2f MB | wall=%7.2f ms (%.2f ms/tex, %.2f MB/s) | batches=%llu\n",
	            label,
	            static_cast<unsigned long long>(ok_cnt),
	            static_cast<unsigned long long>(fail_cnt),
	            mb,
	            total_ms,
	            ok_cnt ? (total_ms / static_cast<double>(ok_cnt)) : 0.0,
	            total_ms > 0.0 ? (mb / (total_ms / 1000.0)) : 0.0,
	            static_cast<unsigned long long>(st1.batches_submitted - st0.batches_submitted));
	return fail_cnt == 0;
}

static bool RunBenchmark(ID3D11Device *dev, const wchar_t *target)
{
	std::vector<std::wstring> files;
	std::error_code ec;
	const fs::path p(target);
	if (fs::is_directory(p, ec)) {
		for (auto it = fs::recursive_directory_iterator(p, fs::directory_options::skip_permission_denied, ec);
		     it != fs::recursive_directory_iterator() && files.size() < 48;
		     it.increment(ec)) {
			if (!ec && it->is_regular_file(ec) && _wcsicmp(it->path().extension().c_str(), L".gdds") == 0)
				files.push_back(it->path().wstring());
		}
	} else if (fs::exists(p, ec)) {
		files.push_back(p.wstring());
	}
	if (files.empty()) {
		std::printf("FAIL: No .gdds files found at %ls\n", target);
		return false;
	}
	std::printf("\n=== Benchmarking %zu .gdds file(s) from %ls ===\n", files.size(), target);
	bool ok = true;
	ok = ok && RunBenchCase(dev, files, "CPU_Direct(8w) maxTex=2048", 1, 0, 8, 2048, 0);
	ok = ok && RunBenchCase(dev, files, "CPU_Direct(8w) maxTex=0", 1, 0, 8, 0, 0);
	ok = ok && RunBenchCase(dev, files, "DS_CPU_Decomp(8t,64MB) max=2048", 0, 0, 8, 2048, 64);
	ok = ok && RunBenchCase(dev, files, "DS_GPU_Decomp(64MB) maxTex=2048", 0, 1, 0, 2048, 64);
	return ok;
}

int wmain(int argc, wchar_t **argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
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
	if (argc >= 3 && !_wcsicmp(argv[1], L"--bench")) {
		ok = RunBenchmark(dev.Get(), argv[2]);
	} else if (argc >= 3 && !_wcsicmp(argv[1], L"--verify-gdds")) {
		ok = VerifyGddsFile(dev.Get(), ctx.Get(), argv[2]);
	} else if (argc < 2 || !_wcsicmp(argv[1], L"--self-test")) {
		ok = RunSelfTest(dev.Get(), ctx.Get());
	} else {
		for (int i = 1; i < argc; ++i) {
			if (!CompareTextures(dev.Get(), ctx.Get(), argv[i]))
				ok = false;
		}
		if (!TestGddsRoundtrip(dev.Get(), ctx.Get(), argv[1], L"test_roundtrip.gdds"))
			ok = false;
		DeleteFileW(L"test_roundtrip.gdds");
		if (!TestAsyncBatch(dev.Get(), ctx.Get(), argc - 1, argv + 1))
			ok = false;
	}

	DirectStorageLoader::Shutdown();
	CoUninitialize();
	return ok ? 0 : 1;
}
