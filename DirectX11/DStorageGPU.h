#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <vector>
#include <cstdint>

namespace DStorageGPU {
	// Initialize D3D12 device + DirectStorage factory/queue for GPU decompression.
	// Called once on first GDDS load when G->gdeflate indicates GPU mode.
	// Returns S_OK or failure HRESULT. On failure, caller falls back to CPU decode.
	HRESULT Initialize(ID3D11Device *d3d11_device);

	// Decode a GDDS file via DirectStorage GPU decompression.
	// S_OK: either *texture_out is a texture owned by the game's device (GPU, no
	//       readback) or, when the shared-texture path cannot serve this asset,
	//       *texture_out is null and *dds_out holds the decoded DDS for the existing
	//       DirectXTK loader (GPU decode + CPU readback).
	// S_FALSE: this texture cannot use the GPU path (multi-mip, > 32 MB, format);
	//          decode it on the CPU and keep GPU mode enabled.
	// FAILED: GPU mode is broken; caller latches to CPU for the session.
	// file_data: raw GDDS file bytes (validated header + segments).
	// segments/total_uncompressed: taken from the caller's validation, so this does
	//          not re-parse the segment table.
	// bind_flags/misc_flags: what the caller would pass to the DDS loader; misc flags
	//          that cannot be expressed on a shared texture force the readback path.
	// force_srgb: the shared texture would keep the header's color space, so a
	//          requested sRGB override forces the readback path instead.
	// force_readback: forces GPU decode followed by CPU readback to allow
	//          TextureOverride substitution and custom processing.
	HRESULT DecodeTexture(
		const std::vector<uint8_t> &file_data,
		size_t segments,
		size_t total_uncompressed,
		uint32_t width,
		uint32_t height,
		uint32_t format,
		uint32_t mips,
		D3D11_BIND_FLAG bind_flags,
		D3D11_RESOURCE_MISC_FLAG misc_flags,
		bool force_srgb,
		std::vector<uint8_t> *dds_out,
		ID3D11Texture2D **texture_out,
		bool force_readback = false
	);

	// Release all D3D12/DirectStorage resources. Called when switching back to CPU mode
	// or on DLL unload.
	void Shutdown();

	// Drop the GPU references without Release/Close, for process exit where the
	// CRT would otherwise run D3D12 destructors under the loader lock.
	void Abandon();

	// Returns true if GPU path is currently active.
	bool IsActive();
}
