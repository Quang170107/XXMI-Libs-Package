// SPDX-License-Identifier: GPL-3.0-or-later
// Companion CLI tool to pack 2D .dds textures (single-mip or multi-mip) into GDeflate .gdds files
// compatible with XXMI-Libs-DirectStorage (including zero-INI shadow .gdds resolution).

#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <DirectXTex.h>
#include <dstorage.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace
{

constexpr uint32_t kMaxStreamUncompressedBytes = 8u * 1024u * 1024u;
constexpr uint32_t kMaxMipLevels = 16u;
constexpr uint32_t kMaxGddsStreams = 512u;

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

struct DdsParsed
{
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t mips = 1;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	uint64_t data_offset = 0;
};

bool ParseDds(const std::vector<uint8_t> &buf, DdsParsed &out)
{
	if (buf.size() < 4 + sizeof(DdsHeader))
		return false;

	uint32_t magic = 0;
	std::memcpy(&magic, buf.data(), 4);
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

bool ReadWholeFile(const fs::path &p, std::vector<uint8_t> &out)
{
	FILE *f = nullptr;
	if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || !f)
		return false;
	_fseeki64(f, 0, SEEK_END);
	const long long sz = _ftelli64(f);
	_fseeki64(f, 0, SEEK_SET);
	if (sz <= 0) {
		std::fclose(f);
		return false;
	}
	out.resize(static_cast<size_t>(sz));
	const size_t got = std::fread(out.data(), 1, out.size(), f);
	std::fclose(f);
	return got == out.size();
}

std::wstring GetExeDir()
{
	wchar_t path[MAX_PATH] = {};
	DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
	if (len == 0 || len >= MAX_PATH)
		return L"";
	wchar_t *slash = wcsrchr(path, L'\\');
	if (!slash)
		return L"";
	*slash = L'\0';
	return std::wstring(path);
}

typedef HRESULT(WINAPI *CreateCodecFn)(DSTORAGE_COMPRESSION_FORMAT, UINT32, REFIID, void **);

CreateCodecFn LoadGDeflateCodecFactory()
{
	std::wstring dir = GetExeDir();
	HMODULE h_core = nullptr;
	if (!dir.empty())
		h_core = LoadLibraryW((dir + L"\\dstoragecore.dll").c_str());
	if (!h_core)
		h_core = LoadLibraryW(L"dstoragecore.dll");

	HMODULE h_ds = nullptr;
	if (!dir.empty())
		h_ds = LoadLibraryW((dir + L"\\dstorage.dll").c_str());
	if (!h_ds)
		h_ds = LoadLibraryW(L"dstorage.dll");
	if (!h_ds)
		return nullptr;

	return reinterpret_cast<CreateCodecFn>(
		reinterpret_cast<void *>(GetProcAddress(h_ds, "DStorageCreateCompressionCodec")));
}

enum class ConvertResult
{
	Converted,
	SkippedUpToDate,
	SkippedUnsupported,
	Failed,
};

struct StreamChunk
{
	uint64_t offset = 0;
	uint32_t compressed = 0;
	uint32_t uncompressed = 0;
	std::vector<uint8_t> payload;
};

struct GpuCompressContext
{
	ComPtr<ID3D11Device> device;
	std::mutex mutex;
};

bool IsBc6OrBc7(DXGI_FORMAT fmt)
{
	switch (fmt) {
	case DXGI_FORMAT_BC6H_TYPELESS:
	case DXGI_FORMAT_BC6H_UF16:
	case DXGI_FORMAT_BC6H_SF16:
	case DXGI_FORMAT_BC7_TYPELESS:
	case DXGI_FORMAT_BC7_UNORM:
	case DXGI_FORMAT_BC7_UNORM_SRGB:
		return true;
	default:
		return false;
	}
}

uint32_t ComputeFullMipCount(uint32_t width, uint32_t height)
{
	uint32_t mips = 1;
	uint32_t w = width;
	uint32_t h = height;
	while ((w > 1u || h > 1u) && mips < kMaxMipLevels) {
		w = (std::max)(1u, w >> 1);
		h = (std::max)(1u, h >> 1);
		++mips;
	}
	return mips;
}

bool AppendGdeflateStreamsForTightMip(
	IDStorageCompressionCodec *codec,
	DSTORAGE_COMPRESSION comp_setting,
	const uint8_t *mip_data,
	uint32_t row_bytes,
	uint32_t num_rows,
	std::vector<StreamChunk> &streams)
{
	const uint32_t rows_per_stream = (std::max)(1u, kMaxStreamUncompressedBytes / (row_bytes ? row_bytes : 1u));
	for (uint32_t r = 0; r < num_rows; r += rows_per_stream) {
		const uint32_t chunk_rows = (std::min)(rows_per_stream, num_rows - r);
		const uint32_t uncomp_size = chunk_rows * row_bytes;
		const uint8_t *src_ptr = mip_data + static_cast<uint64_t>(r) * row_bytes;

		std::vector<uint8_t> comp_buf(codec->CompressBufferBound(uncomp_size));
		size_t comp_size = 0;
		HRESULT hr = codec->CompressBuffer(
			src_ptr, uncomp_size, comp_setting,
			comp_buf.data(), comp_buf.size(), &comp_size);
		if (FAILED(hr))
			return false;
		comp_buf.resize(comp_size);
		streams.push_back({0, static_cast<uint32_t>(comp_size), uncomp_size, std::move(comp_buf)});
	}
	return true;
}

bool AppendGeneratedTailMips(
	IDStorageCompressionCodec *codec,
	DSTORAGE_COMPRESSION comp_setting,
	GpuCompressContext *gpu_ctx,
	DXGI_FORMAT format,
	uint32_t width,
	uint32_t height,
	const uint8_t *mip0_tight,
	uint32_t mip0_row_bytes,
	uint32_t mip0_num_rows,
	std::vector<StreamChunk> &streams,
	uint32_t &out_total_mips)
{
	const uint32_t full_mips = ComputeFullMipCount(width, height);
	out_total_mips = 1;
	if (full_mips <= 1u)
		return true;

	const bool is_bc = IsBlockCompressed(format);
	const uint32_t elem_bytes = FormatElementBytes(format);
	if (elem_bytes == 0)
		return false;

	DirectX::Image src_img = {};
	src_img.width = width;
	src_img.height = height;
	src_img.format = format;
	src_img.rowPitch = mip0_row_bytes;
	src_img.slicePitch = static_cast<size_t>(mip0_row_bytes) * mip0_num_rows;
	src_img.pixels = const_cast<uint8_t *>(mip0_tight);

	DirectX::ScratchImage decomp_scratch;
	const DirectX::Image *base_img = &src_img;
	if (DirectX::IsCompressed(format)) {
		if (FAILED(DirectX::Decompress(src_img, DXGI_FORMAT_UNKNOWN, decomp_scratch)))
			return false;
		base_img = decomp_scratch.GetImage(0, 0, 0);
		if (!base_img)
			return false;
	}

	DirectX::ScratchImage mip_chain;
	if (FAILED(DirectX::GenerateMipMaps(
			*base_img,
			DirectX::TEX_FILTER_DEFAULT | DirectX::TEX_FILTER_FORCE_NON_WIC,
			full_mips,
			mip_chain))) {
		return false;
	}

	const bool compressed_out = DirectX::IsCompressed(format);
	const bool use_gpu_bc = compressed_out && IsBc6OrBc7(format) && gpu_ctx && gpu_ctx->device;

	for (uint32_t m = 1; m < full_mips; ++m) {
		const DirectX::Image *mip_img = mip_chain.GetImage(m, 0, 0);
		if (!mip_img)
			return false;

		DirectX::ScratchImage comp_scratch;
		const DirectX::Image *packed_img = mip_img;
		if (compressed_out) {
			HRESULT chr = E_FAIL;
			if (use_gpu_bc && mip_img->width >= 4 && mip_img->height >= 4) {
				std::lock_guard<std::mutex> lk(gpu_ctx->mutex);
				chr = DirectX::Compress(
					gpu_ctx->device.Get(),
					*mip_img,
					format,
					DirectX::TEX_COMPRESS_DEFAULT,
					1.0f,
					comp_scratch);
			}
			if (FAILED(chr)) {
				chr = DirectX::Compress(
					*mip_img,
					format,
					DirectX::TEX_COMPRESS_DEFAULT,
					DirectX::TEX_THRESHOLD_DEFAULT,
					comp_scratch);
			}
			if (FAILED(chr))
				return false;
			packed_img = comp_scratch.GetImage(0, 0, 0);
			if (!packed_img)
				return false;
		}

		const uint32_t mw = static_cast<uint32_t>(mip_img->width);
		const uint32_t mh = static_cast<uint32_t>(mip_img->height);
		const uint32_t row_blocks = is_bc ? ((mw + 3u) / 4u) : mw;
		const uint32_t num_rows = is_bc ? ((mh + 3u) / 4u) : mh;
		const uint32_t tight_row_bytes = row_blocks * elem_bytes;

		std::vector<uint8_t> tight_mip(static_cast<size_t>(tight_row_bytes) * num_rows);
		for (uint32_t r = 0; r < num_rows; ++r) {
			std::memcpy(
				tight_mip.data() + static_cast<size_t>(r) * tight_row_bytes,
				packed_img->pixels + static_cast<size_t>(r) * packed_img->rowPitch,
				tight_row_bytes);
		}

		if (!AppendGdeflateStreamsForTightMip(codec, comp_setting, tight_mip.data(), tight_row_bytes, num_rows, streams))
			return false;
	}

	out_total_mips = full_mips;
	return true;
}

bool WriteGddsFile(
	const fs::path &dst_path,
	uint32_t width,
	uint32_t height,
	uint32_t mips,
	DXGI_FORMAT format,
	std::vector<StreamChunk> &streams,
	uint64_t &out_bytes)
{
	if (streams.empty() || streams.size() > kMaxGddsStreams)
		return false;

	const uint32_t stream_count = static_cast<uint32_t>(streams.size());
	uint64_t file_off = 148ull + static_cast<uint64_t>(stream_count) * 16ull;
	for (auto &s : streams) {
		s.offset = file_off;
		file_off += s.compressed;
	}

	std::vector<uint8_t> header(148, 0);
	std::memcpy(header.data(), "GDDS", 4);
	const uint32_t dds_size = 124;
	const uint32_t dds_flags = 0x1007u | (mips > 1 ? 0x20000u : 0u);
	const uint32_t pf_size = 32;
	const uint32_t pf_flags = 4;
	const uint32_t fourcc = MakeFourCC('D', 'X', '1', '0');
	const uint32_t fmt = static_cast<uint32_t>(format);
	const uint32_t dim = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
	const uint32_t arr = 1;
	std::memcpy(header.data() + 4, &dds_size, 4);
	std::memcpy(header.data() + 8, &dds_flags, 4);
	std::memcpy(header.data() + 12, &height, 4);
	std::memcpy(header.data() + 16, &width, 4);
	std::memcpy(header.data() + 28, &mips, 4);
	std::memcpy(header.data() + 76, &pf_size, 4);
	std::memcpy(header.data() + 80, &pf_flags, 4);
	std::memcpy(header.data() + 84, &fourcc, 4);
	std::memcpy(header.data() + 124, &stream_count, 4);
	std::memcpy(header.data() + 128, &fmt, 4);
	std::memcpy(header.data() + 132, &dim, 4);
	std::memcpy(header.data() + 140, &arr, 4);

	fs::path tmp_path = dst_path;
	tmp_path += L".tmp";

	FILE *f = nullptr;
	if (_wfopen_s(&f, tmp_path.c_str(), L"wb") != 0 || !f)
		return false;

	bool write_ok = std::fwrite(header.data(), 1, header.size(), f) == header.size();
	for (const auto &s : streams) {
		if (!write_ok)
			break;
		uint8_t rec[16] = {};
		std::memcpy(rec + 0, &s.offset, 8);
		std::memcpy(rec + 8, &s.compressed, 4);
		std::memcpy(rec + 12, &s.uncompressed, 4);
		write_ok = (std::fwrite(rec, 1, 16, f) == 16);
	}
	for (const auto &s : streams) {
		if (!write_ok)
			break;
		write_ok = (std::fwrite(s.payload.data(), 1, s.payload.size(), f) == s.payload.size());
	}
	std::fclose(f);

	if (!write_ok || !MoveFileExW(tmp_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileW(tmp_path.c_str());
		return false;
	}

	out_bytes = file_off;
	return true;
}

ConvertResult ConvertFile(
	IDStorageCompressionCodec *codec,
	GpuCompressContext *gpu_ctx,
	DSTORAGE_COMPRESSION comp_setting,
	const fs::path &src_path,
	const fs::path &dst_path,
	bool force,
	bool generate_mipmaps,
	uint64_t &out_in_bytes,
	uint64_t &out_out_bytes)
{
	out_in_bytes = 0;
	out_out_bytes = 0;

	std::error_code ec;
	if (!force && fs::exists(dst_path, ec)) {
		const auto src_t = fs::last_write_time(src_path, ec);
		const auto dst_t = fs::last_write_time(dst_path, ec);
		if (!ec && dst_t >= src_t)
			return ConvertResult::SkippedUpToDate;
	}

	std::vector<uint8_t> raw;
	if (!ReadWholeFile(src_path, raw))
		return ConvertResult::Failed;

	DdsParsed info;
	if (!ParseDds(raw, info))
		return ConvertResult::SkippedUnsupported;

	const bool is_bc = IsBlockCompressed(info.format);
	const uint32_t elem_bytes = FormatElementBytes(info.format);
	uint64_t cur_off = info.data_offset;

	std::vector<StreamChunk> streams;
	uint32_t mip0_row_bytes = 0;
	uint32_t mip0_num_rows = 0;
	uint64_t mip0_bytes = 0;
	for (uint32_t m = 0; m < info.mips; ++m) {
		const uint32_t mw = (std::max)(1u, info.width >> m);
		const uint32_t mh = (std::max)(1u, info.height >> m);
		const uint32_t row_blocks = is_bc ? ((mw + 3u) / 4u) : mw;
		const uint32_t num_rows = is_bc ? ((mh + 3u) / 4u) : mh;
		const uint32_t row_bytes = row_blocks * elem_bytes;
		const uint64_t mip_bytes = static_cast<uint64_t>(row_bytes) * num_rows;

		if (cur_off + mip_bytes > raw.size())
			return ConvertResult::SkippedUnsupported;

		if (m == 0) {
			mip0_row_bytes = row_bytes;
			mip0_num_rows = num_rows;
			mip0_bytes = mip_bytes;
		}

		if (!AppendGdeflateStreamsForTightMip(codec, comp_setting, raw.data() + cur_off, row_bytes, num_rows, streams))
			return ConvertResult::Failed;

		cur_off += mip_bytes;
	}

	uint32_t final_mips = info.mips;
	if (generate_mipmaps && info.mips == 1 && (info.width > 1u || info.height > 1u)) {
		uint32_t gen_mips = 1;
		if (AppendGeneratedTailMips(
				codec, comp_setting, gpu_ctx, info.format, info.width, info.height,
				raw.data() + info.data_offset, mip0_row_bytes, mip0_num_rows,
				streams, gen_mips)) {
			final_mips = gen_mips;
		}
	}

	if (streams.size() > kMaxGddsStreams)
		return ConvertResult::SkippedUnsupported;

	if (!WriteGddsFile(dst_path, info.width, info.height, final_mips, info.format, streams, out_out_bytes))
		return ConvertResult::Failed;

	out_in_bytes = raw.size();
	return ConvertResult::Converted;
}

bool ReadGddsMipsPrefix(const fs::path &p, uint32_t &out_mips)
{
	FILE *f = nullptr;
	if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || !f)
		return false;
	uint8_t hdr[148] = {};
	const size_t got = std::fread(hdr, 1, sizeof(hdr), f);
	std::fclose(f);
	if (got < sizeof(hdr) || std::memcmp(hdr, "GDDS", 4) != 0)
		return false;
	std::memcpy(&out_mips, hdr + 28, 4);
	return true;
}

ConvertResult UpgradeGddsFile(
	IDStorageCompressionCodec *codec,
	GpuCompressContext *gpu_ctx,
	DSTORAGE_COMPRESSION comp_setting,
	const fs::path &src_path,
	const fs::path &dst_path,
	bool force,
	uint64_t &out_in_bytes,
	uint64_t &out_out_bytes)
{
	out_in_bytes = 0;
	out_out_bytes = 0;

	if (!force && src_path == dst_path) {
		uint32_t existing_mips = 0;
		if (ReadGddsMipsPrefix(src_path, existing_mips) && existing_mips > 1u)
			return ConvertResult::SkippedUpToDate;
	}

	std::vector<uint8_t> raw;
	if (!ReadWholeFile(src_path, raw))
		return ConvertResult::Failed;
	if (raw.size() < 164 || std::memcmp(raw.data(), "GDDS", 4) != 0)
		return ConvertResult::SkippedUnsupported;

	uint32_t height = 0, width = 0, mips = 1, stream_count = 0, fmt_raw = 0, array_size = 1;
	std::memcpy(&height, raw.data() + 12, 4);
	std::memcpy(&width, raw.data() + 16, 4);
	std::memcpy(&mips, raw.data() + 28, 4);
	std::memcpy(&stream_count, raw.data() + 124, 4);
	std::memcpy(&fmt_raw, raw.data() + 128, 4);
	std::memcpy(&array_size, raw.data() + 140, 4);
	if (mips == 0) mips = 1;
	if (array_size == 0) array_size = 1;

	if (array_size != 1 || width == 0 || height == 0 || stream_count == 0 || stream_count > kMaxGddsStreams)
		return ConvertResult::SkippedUnsupported;
	if (mips > 1u && !force)
		return ConvertResult::SkippedUpToDate;
	if (mips > 1u)
		return ConvertResult::SkippedUpToDate;
	if (ComputeFullMipCount(width, height) <= 1u)
		return ConvertResult::SkippedUpToDate;

	const DXGI_FORMAT format = static_cast<DXGI_FORMAT>(fmt_raw);
	const uint32_t elem_bytes = FormatElementBytes(format);
	if (elem_bytes == 0)
		return ConvertResult::SkippedUnsupported;
	const bool is_bc = IsBlockCompressed(format);
	const uint32_t row_blocks0 = is_bc ? ((width + 3u) / 4u) : width;
	const uint32_t num_rows0 = is_bc ? ((height + 3u) / 4u) : height;
	const uint32_t row_bytes0 = row_blocks0 * elem_bytes;
	const uint64_t expected_mip0_bytes = static_cast<uint64_t>(row_bytes0) * num_rows0;

	const size_t records_end = 148 + static_cast<size_t>(stream_count) * 16;
	if (raw.size() < records_end)
		return ConvertResult::SkippedUnsupported;

	std::vector<StreamChunk> streams;
	streams.reserve(stream_count + 16);
	uint64_t total_uncomp = 0;
	for (uint32_t i = 0; i < stream_count; ++i) {
		const uint8_t *rec = raw.data() + 148 + static_cast<size_t>(i) * 16;
		StreamChunk sc;
		std::memcpy(&sc.offset, rec + 0, 8);
		std::memcpy(&sc.compressed, rec + 8, 4);
		std::memcpy(&sc.uncompressed, rec + 12, 4);
		if (sc.offset < records_end || sc.compressed == 0 || sc.uncompressed == 0 || sc.offset + sc.compressed > raw.size())
			return ConvertResult::SkippedUnsupported;
		// Preserve Mip 0 GDeflate payload verbatim (zero re-compression loss).
		sc.payload.assign(raw.data() + sc.offset, raw.data() + sc.offset + sc.compressed);
		total_uncomp += sc.uncompressed;
		streams.push_back(std::move(sc));
	}
	if (total_uncomp != expected_mip0_bytes)
		return ConvertResult::SkippedUnsupported;

	std::vector<uint8_t> mip0_raw(static_cast<size_t>(expected_mip0_bytes));
	uint64_t dst_off = 0;
	for (const StreamChunk &sc : streams) {
		size_t decomp_got = 0;
		HRESULT hr = codec->DecompressBuffer(
			sc.payload.data(), sc.compressed,
			mip0_raw.data() + dst_off, sc.uncompressed, &decomp_got);
		if (FAILED(hr) || decomp_got != sc.uncompressed)
			return ConvertResult::Failed;
		dst_off += sc.uncompressed;
	}

	uint32_t final_mips = 1;
	if (!AppendGeneratedTailMips(
			codec, comp_setting, gpu_ctx, format, width, height,
			mip0_raw.data(), row_bytes0, num_rows0,
			streams, final_mips) ||
	    final_mips <= 1u) {
		return ConvertResult::Failed;
	}

	if (streams.size() > kMaxGddsStreams)
		return ConvertResult::SkippedUnsupported;

	if (!WriteGddsFile(dst_path, width, height, final_mips, format, streams, out_out_bytes))
		return ConvertResult::Failed;

	out_in_bytes = raw.size();
	return ConvertResult::Converted;
}

void PrintUsage()
{
	std::printf(
		"dds2gdds - Pack 2D .dds textures into GDeflate .gdds for XXMI-Libs-DirectStorage\n"
		"Usage:\n"
		"  dds2gdds.exe <input.dds | directory> [output.gdds] [options]\n"
		"  dds2gdds.exe <input.gdds | directory> [output.gdds] --upgrade-gdds [options]\n\n"
		"Options:\n"
		"  --threads N | -j N             Worker thread count (default auto)\n"
		"  --force | -f                   Overwrite existing up-to-date outputs\n"
		"  --mipmaps | -m                 Generate full mipmap chain for 1-mip inputs\n"
		"  --upgrade-gdds                 Add mipmaps in-place to existing 1-mip .gdds (lossless Mip 0)\n"
		"  --compression fastest|default|best  GDeflate compression level (default: best)\n\n"
		"Notes:\n"
		"  - When given a directory, recursively processes files in place / as siblings.\n"
		"  - XXMI-Libs-DirectStorage auto-loads sibling .gdds files with zero INI edits.\n"
		"  - Requires dstorage.dll and dstoragecore.dll next to dds2gdds.exe or in PATH.\n");
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
	if (argc < 2) {
		PrintUsage();
		return 1;
	}

	HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

	bool force = false;
	bool generate_mipmaps = false;
	bool upgrade_gdds = false;
	DSTORAGE_COMPRESSION comp_setting = DSTORAGE_COMPRESSION_BEST_RATIO;
	uint32_t requested_threads = 0;
	std::vector<std::wstring> pos_args;
	for (int i = 1; i < argc; ++i) {
		if (!_wcsicmp(argv[i], L"--help") || !_wcsicmp(argv[i], L"-h") || !_wcsicmp(argv[i], L"/?")) {
			PrintUsage();
			if (SUCCEEDED(hr_com)) CoUninitialize();
			return 0;
		}
		if (!_wcsicmp(argv[i], L"--force") || !_wcsicmp(argv[i], L"-f")) {
			force = true;
			continue;
		}
		if (!_wcsicmp(argv[i], L"--mipmaps") || !_wcsicmp(argv[i], L"-m")) {
			generate_mipmaps = true;
			continue;
		}
		if (!_wcsicmp(argv[i], L"--upgrade-gdds")) {
			upgrade_gdds = true;
			generate_mipmaps = true;
			continue;
		}
		if ((!_wcsicmp(argv[i], L"--compression") || !_wcsicmp(argv[i], L"-c")) && i + 1 < argc) {
			const wchar_t *lvl = argv[++i];
			if (!_wcsicmp(lvl, L"fastest"))
				comp_setting = DSTORAGE_COMPRESSION_FASTEST;
			else if (!_wcsicmp(lvl, L"default"))
				comp_setting = DSTORAGE_COMPRESSION_DEFAULT;
			else
				comp_setting = DSTORAGE_COMPRESSION_BEST_RATIO;
			continue;
		}
		if ((!_wcsicmp(argv[i], L"--threads") || !_wcsicmp(argv[i], L"-j")) && i + 1 < argc) {
			const long val = std::wcstol(argv[++i], nullptr, 10);
			if (val > 0)
				requested_threads = static_cast<uint32_t>(val);
			continue;
		}
		pos_args.emplace_back(argv[i]);
	}

	if (pos_args.empty()) {
		PrintUsage();
		if (SUCCEEDED(hr_com)) CoUninitialize();
		return 1;
	}

	CreateCodecFn pfn_codec = LoadGDeflateCodecFactory();
	if (!pfn_codec) {
		std::fprintf(stderr, "ERROR: Failed to initialize GDeflate codec from dstorage.dll\n");
		if (SUCCEEDED(hr_com)) CoUninitialize();
		return 1;
	}

	const fs::path input(pos_args[0]);
	std::error_code ec;
	if (!fs::exists(input, ec)) {
		std::fwprintf(stderr, L"ERROR: Input path does not exist: %ls\n", input.c_str());
		if (SUCCEEDED(hr_com)) CoUninitialize();
		return 1;
	}

	const wchar_t *target_ext = upgrade_gdds ? L".gdds" : L".dds";
	std::vector<std::pair<fs::path, fs::path>> jobs;
	if (fs::is_directory(input, ec)) {
		for (auto it = fs::recursive_directory_iterator(input, fs::directory_options::skip_permission_denied, ec);
		     it != fs::recursive_directory_iterator();
		     it.increment(ec)) {
			if (ec || !it->is_regular_file(ec))
				continue;
			const fs::path p = it->path();
			if (_wcsicmp(p.extension().c_str(), target_ext) == 0) {
				fs::path out = p;
				out.replace_extension(L".gdds");
				jobs.emplace_back(p, std::move(out));
			}
		}
	} else {
		fs::path out = (pos_args.size() >= 2) ? fs::path(pos_args[1]) : input;
		if (pos_args.size() < 2)
			out.replace_extension(L".gdds");
		jobs.emplace_back(input, std::move(out));
	}

	uint32_t hw_threads = std::thread::hardware_concurrency();
	if (hw_threads == 0)
		hw_threads = 4;
	uint32_t num_threads = requested_threads > 0
	                           ? (std::clamp)(requested_threads, 1u, 32u)
	                           : (std::clamp)(hw_threads, 1u, 16u);
	if (jobs.size() <= 1)
		num_threads = 1;
	else
		num_threads = (std::min)(num_threads, static_cast<uint32_t>(jobs.size()));

	GpuCompressContext gpu_ctx;
	if (generate_mipmaps) {
		// Load System32's d3d11.dll explicitly so running next to XXMI's wrapper d3d11.dll never hijacks us.
		if (HMODULE h_d3d11 = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
			typedef HRESULT(WINAPI *D3D11CreateDeviceFn)(
				IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT,
				ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
			auto pfn_d3d11_create = reinterpret_cast<D3D11CreateDeviceFn>(
				reinterpret_cast<void *>(GetProcAddress(h_d3d11, "D3D11CreateDevice")));
			if (pfn_d3d11_create) {
				const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_0};
				D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
				pfn_d3d11_create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 1, D3D11_SDK_VERSION, &gpu_ctx.device, &fl, nullptr);
			}
		}
	}

	const UINT32 codec_threads = (num_threads > 1) ? 1u : 0u;
	std::vector<ComPtr<IDStorageCompressionCodec>> codecs(num_threads);
	for (uint32_t t = 0; t < num_threads; ++t) {
		if (FAILED(pfn_codec(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, codec_threads, IID_PPV_ARGS(&codecs[t]))) || !codecs[t]) {
			if (t == 0) {
				std::fprintf(stderr, "ERROR: DStorageCreateCompressionCodec failed\n");
				if (SUCCEEDED(hr_com)) CoUninitialize();
				return 1;
			}
			num_threads = t;
			codecs.resize(num_threads);
			break;
		}
	}

	const auto t0 = std::chrono::steady_clock::now();
	std::atomic<size_t> next_idx{0};
	std::atomic<uint64_t> converted{0}, skipped_cur{0}, skipped_unsup{0}, failed{0};
	std::atomic<uint64_t> total_in{0}, total_out{0};
	std::mutex print_mx;

	auto worker_fn = [&](uint32_t tid) {
		IDStorageCompressionCodec *codec = codecs[tid].Get();
		for (;;) {
			const size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
			if (idx >= jobs.size())
				break;
			const auto &job = jobs[idx];
			uint64_t in_b = 0, out_b = 0;
			const ConvertResult res = upgrade_gdds
			                              ? UpgradeGddsFile(codec, &gpu_ctx, comp_setting, job.first, job.second, force, in_b, out_b)
			                              : ConvertFile(codec, &gpu_ctx, comp_setting, job.first, job.second, force, generate_mipmaps, in_b, out_b);
			switch (res) {
			case ConvertResult::Converted:
				converted.fetch_add(1, std::memory_order_relaxed);
				total_in.fetch_add(in_b, std::memory_order_relaxed);
				total_out.fetch_add(out_b, std::memory_order_relaxed);
				{
					std::lock_guard<std::mutex> lk(print_mx);
					std::printf("[OK] %ls -> %ls (%.2f MB -> %.2f MB, %.1f%%)\n",
					            job.first.filename().c_str(),
					            job.second.filename().c_str(),
					            static_cast<double>(in_b) / (1024.0 * 1024.0),
					            static_cast<double>(out_b) / (1024.0 * 1024.0),
					            in_b ? (100.0 * static_cast<double>(out_b) / static_cast<double>(in_b)) : 0.0);
				}
				break;
			case ConvertResult::SkippedUpToDate:
				skipped_cur.fetch_add(1, std::memory_order_relaxed);
				break;
			case ConvertResult::SkippedUnsupported:
				skipped_unsup.fetch_add(1, std::memory_order_relaxed);
				break;
			case ConvertResult::Failed:
				failed.fetch_add(1, std::memory_order_relaxed);
				{
					std::lock_guard<std::mutex> lk(print_mx);
					std::fwprintf(stderr, L"[FAIL] %ls\n", job.first.c_str());
				}
				break;
			}
		}
	};

	if (num_threads == 1) {
		worker_fn(0);
	} else {
		std::vector<std::thread> workers;
		workers.reserve(num_threads);
		for (uint32_t t = 0; t < num_threads; ++t)
			workers.emplace_back(worker_fn, t);
		for (auto &w : workers)
			w.join();
	}

	const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	const uint64_t c_cnt = converted.load();
	const uint64_t f_cnt = failed.load();
	std::printf("\nSummary (%u thread%s): converted=%llu, upToDate=%llu, unsupported=%llu, failed=%llu, %.2f MB -> %.2f MB (%.2fs)\n",
	            num_threads,
	            num_threads == 1 ? "" : "s",
	            static_cast<unsigned long long>(c_cnt),
	            static_cast<unsigned long long>(skipped_cur.load()),
	            static_cast<unsigned long long>(skipped_unsup.load()),
	            static_cast<unsigned long long>(f_cnt),
	            static_cast<double>(total_in.load()) / (1024.0 * 1024.0),
	            static_cast<double>(total_out.load()) / (1024.0 * 1024.0),
	            sec);

	if (SUCCEEDED(hr_com)) CoUninitialize();
	return f_cnt > 0 ? 1 : 0;
}
