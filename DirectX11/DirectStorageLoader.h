// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <Windows.h>
#include <d3d11.h>

namespace DirectStorageLoader
{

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

void Shutdown();

} // namespace DirectStorageLoader
