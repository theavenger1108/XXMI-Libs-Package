#pragma once

#include <windows.h>
#include <d3d11.h>
#include <cstdint>
#include <vector>
#include "globals.h"

namespace Gdeflate {
	// Decode a GDDS file. Exactly one output is filled on success:
	//  - *texture_out: texture owned by `device`, GPU path, no CPU readback;
	//  - *dds: in-memory DDS-DX10 image (148 byte header, magic 'DDS ', payload),
	//    for the existing DirectXTK loader (CPU decode or GPU readback).
	// Ownership of *texture_out transfers to the caller.
	// Returns S_OK or a failure HRESULT; never throws.
	// Respects G->gdeflate mode: GPU uses the DirectStorage queue, CPU the serialized codec.
	// force_readback keeps the GPU path off the shared texture and goes through the readback
	// route instead, where DirectXTK applies colour-space overrides and TextureOverrides can
	// replace the resource.
	HRESULT DecodeFile(const wchar_t *path, ID3D11Device *device,
			D3D11_BIND_FLAG bind_flags, D3D11_RESOURCE_MISC_FLAG misc_flags,
			bool force_readback, std::vector<uint8_t> *dds,
			ID3D11Texture2D **texture_out);

	// Drop decoded textures and the GPU failure latch before a config reload
	// re-substantiates resources; call on the render thread, before re-parsing.
	void ResetForReload();
}
