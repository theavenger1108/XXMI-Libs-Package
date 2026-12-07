// GDDS container support. Layout (validated against every file in the Texture++
// 4K pack, see spec/design.md §3):
//
//   0x00  'GDDS' + DDS_HEADER(124) + DDS_HEADER_DXT10(20)
//   0x94  n x { u32 fileOffset, u32 reserved, u32 compressedSize, u32 uncompressedSize }
//         followed by n contiguous GDeflate streams, the last one ending exactly at EOF.
//         The stream sizes are bounded by the DDS header (pitch/height/mips), not by a
//         fixed 8 MiB limit, so larger or multi-mip packs need no code change.

#include "Gdeflate.h"
#include "DStorageGPU.h"

#include "Overlay.h"
#include "log.h"

#include <cstring>
#include <chrono>
#include <mutex>
#include <new>
#include <stdexcept>
#include <unordered_map>
#include <string>
#include <thread>

namespace {

typedef HRESULT(WINAPI *PFN_CreateCodec)(UINT32 format, UINT32 numThreads, const GUID *riid, void **ppv);
typedef HRESULT(STDMETHODCALLTYPE *PFN_DecompressBuffer)(void *self, const void *src, size_t srcSize,
		void *dst, size_t dstSize, size_t *written);
typedef HRESULT(WINAPI *PFN_CreateFactory)(REFIID riid, void **ppv);

// DSTORAGE_COMPRESSION_FORMAT_GDEFLATE
const UINT32 kGDeflateFormat = 1;

const GUID IID_IDStorageCompressionCodec =
	{ 0x84ef5121, 0x9b43, 0x4d03, { 0xb5, 0xc1, 0xcc, 0x34, 0x60, 0x6b, 0x26, 0x2d } };

// IDStorageFactory for queue-based operations
const GUID IID_IDStorageFactory =
	{ 0x0c3a9b65, 0xe16d, 0x44e8, { 0xaa, 0x6f, 0xda, 0xf2, 0xfe, 0x3f, 0x9c, 0xd8 } };

const size_t kHeaderSize = 0x94;
const uint32_t kDdsHeaderSize = 124;
const uint32_t kPixelFormatSize = 32;
const uint32_t kDdpfFourCC = 0x4;
const uint32_t kDdsdPitch = 0x8;
const uint32_t kDdsdLinearSize = 0x80000;
const uint32_t kResourceDimensionTexture2D = 3;
const uint32_t kD3d11MaxTextureDimension = 16384;
const uint32_t kMaxMips = 32;

PFN_DecompressBuffer g_decompress;
void *g_codec;
bool g_unavailable;
bool g_gpu_failed = false;
std::mutex g_codec_lock;

// Cache decoded GDDS → DDS to avoid re-decoding same file on every frame
std::unordered_map<std::wstring, std::vector<uint8_t>> g_decode_cache;
std::mutex g_cache_lock;

inline uint32_t rd32(const uint8_t *p)
{
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}

// dstoragecore.dll is not thread safe, so one codec is created once and every
// decode call is serialised. For GPU mode, create DirectStorage factory instead.
// The DLLs sit next to this one, which is not on the default search path, so load by full path.
bool CreateCodec()
{
	if (g_decompress)
		return true;
	if (g_unavailable)
		return false;

	HMODULE self = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
			GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&CreateCodec, &self))
		return false;

	wchar_t dir[MAX_PATH];
	if (!GetModuleFileNameW(self, dir, MAX_PATH))
		return false;
	wchar_t *slash = wcsrchr(dir, L'\\');
	if (!slash)
		return false;
	slash[1] = 0;

	// CPU codec path (dstoragecore.dll or dstorage.dll codec API).
	// Created even in GPU mode so a failed GPU decode can fall back.
	const struct {
		const wchar_t *dll;
		const char *fn;
	} candidates[] = {
		{ L"dstoragecore.dll", "DStorageCreateCompressionCodecCore" },
		{ L"dstorage.dll", "DStorageCreateCompressionCodec" },
	};

	for (size_t i = 0; i < sizeof(candidates)/sizeof(candidates[0]); ++i) {
		const auto &candidate = candidates[i];
		wchar_t path[2 * MAX_PATH];
		if (swprintf_s(path, L"%s%s", dir, candidate.dll) < 0)
			continue;

		HMODULE mod = LoadLibraryW(path);
		if (!mod)
			continue;

		PFN_CreateCodec create = (PFN_CreateCodec)GetProcAddress(mod, candidate.fn);
		void *codec = nullptr;
		if (create && SUCCEEDED(create(kGDeflateFormat, std::thread::hardware_concurrency(), &IID_IDStorageCompressionCodec, &codec)) && codec) {
			g_codec = codec;
			g_decompress = (PFN_DecompressBuffer)(*(void ***)codec)[4];
			return true;
		}
		FreeLibrary(mod);
	}

	LogOverlayW(LOG_WARNING, L"GDDS support disabled: could not create the GDeflate codec from "
			L"dstorage.dll / dstoragecore.dll next to d3d11.dll\n");
	g_unavailable = true;
	return false;
}

HRESULT ReadWholeFile(const wchar_t *path, std::vector<uint8_t> *data)
{
	HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());

	LARGE_INTEGER size;
	HRESULT hr = S_OK;
	if (!GetFileSizeEx(file, &size) || size.QuadPart > UINT32_MAX) {
		hr = E_FAIL;
	} else {
		data->resize((size_t)size.QuadPart);
		DWORD read = 0;
		if (data->empty() ||
		    !ReadFile(file, data->data(), (DWORD)data->size(), &read, nullptr) ||
		    read != data->size())
			hr = E_FAIL;
	}

	CloseHandle(file);
	return hr;
}

} // namespace

namespace Gdeflate {

HRESULT DecodeFile(const wchar_t *path, ID3D11Device *device,
		D3D11_BIND_FLAG bind_flags, D3D11_RESOURCE_MISC_FLAG misc_flags,
		bool force_readback, std::vector<uint8_t> *dds,
		ID3D11Texture2D **texture_out)
{
	*texture_out = nullptr;

	// Check cache first
	{
		std::lock_guard<std::mutex> lock(g_cache_lock);
		auto it = g_decode_cache.find(path);
		if (it != g_decode_cache.end()) {
			*dds = it->second;
			return S_OK;
		}
	}

	std::vector<uint8_t> file;
	HRESULT hr = ReadWholeFile(path, &file);
	if (FAILED(hr))
		return hr;

	// Everything below comes straight from the file, so validate as we go.
	const uint8_t *h = file.data();
	if (file.size() < kHeaderSize || memcmp(h, "GDDS", 4) != 0 ||
	    rd32(h + 0x04) != kDdsHeaderSize ||
	    rd32(h + 0x4c) != kPixelFormatSize ||
	    !(rd32(h + 0x50) & kDdpfFourCC) ||
	    memcmp(h + 0x54, "DX10", 4) != 0 ||
	    rd32(h + 0x84) != kResourceDimensionTexture2D) {
		LogInfoW(L"Ignoring %s: not a GDDS/DXT10 texture\n", path);
		return E_FAIL;
	}

	// Bound the payload from the DDS header. The pack sets DDSD_LINEARSIZE with
	// dwPitchOrLinearSize == the whole base image, but DDSD_PITCH (row pitch) and
	// mip chains are accepted too.
	uint32_t flags = rd32(h + 0x08);
	uint32_t height = rd32(h + 0x0c);
	uint32_t width = rd32(h + 0x10);
	uint32_t pitch = rd32(h + 0x14);
	uint32_t mips = rd32(h + 0x1c);
	bool linear = (flags & kDdsdLinearSize) != 0;
	bool pitched = (flags & kDdsdPitch) != 0;
	if (!width || !height ||
	    width > kD3d11MaxTextureDimension || height > kD3d11MaxTextureDimension ||
	    mips > kMaxMips || linear == pitched ||
	    (linear && pitch > ((width + 3) / 4) * ((height + 3) / 4) * 16) ||
	    (pitched && pitch > width * 16)) {
		LogInfoW(L"Ignoring %s: bad GDDS texture header\n", path);
		return E_FAIL;
	}

	// One uncompressed image; mips multiply it. A geometric chain is smaller, so
	// this is an upper bound for any pack.
	uint64_t image_size = linear ? pitch : (uint64_t)pitch * height;
	uint64_t payload_limit = image_size * (mips > 1 ? mips : 1);

	uint32_t data_offset = rd32(h + 0x94);
	if (data_offset < kHeaderSize || data_offset > file.size() ||
	    (data_offset - kHeaderSize) % 16) {
		LogInfoW(L"Ignoring %s: bad GDDS segment table offset\n", path);
		return E_FAIL;
	}

	// shortcut: max 32 segments validated; upgrade if pack exceeds
	size_t segments = (data_offset - kHeaderSize) / 16;
	size_t next = data_offset;
	uint64_t total = 0;
	for (size_t i = 0; i < segments; i++) {
		const uint8_t *entry = h + kHeaderSize + i * 16;
		uint32_t offset = rd32(entry);
		uint32_t reserved = rd32(entry + 4);
		uint32_t compressed = rd32(entry + 8);
		uint32_t uncompressed = rd32(entry + 12);

		if (reserved || !compressed || !uncompressed ||
		    offset != next || (uint64_t)offset + compressed > file.size() ||
		    uncompressed > payload_limit) {
			LogInfoW(L"Ignoring %s: bad GDDS segment %zu\n", path, i);
			return E_FAIL;
		}
		next = (size_t)offset + compressed;
		total += uncompressed;
	}

	// The last stream ends at EOF and the sum matches the header. Keep total
	// inside size_t so kHeaderSize + total cannot wrap the DDS allocation.
	if (!segments || next != file.size() || total > payload_limit ||
	    total > (uint64_t)SIZE_MAX - kHeaderSize ||
	    (mips <= 1 && total != image_size)) {
		LogInfoW(L"Ignoring %s: GDDS size mismatch\n", path);
		return E_FAIL;
	}

	// Route to GPU or CPU based on mode
	if (G->gdeflate == 2 && !g_gpu_failed) {
		// GPU decode via DirectStorage
		std::lock_guard<std::mutex> lock(g_codec_lock);
		
		// DStorageGPU needs the game's D3D11 device to pick the matching adapter.
		if (!device) {
			LogOverlayW(LOG_WARNING, L"DStorageGPU: No D3D11 device available, falling back to CPU\n");
			g_gpu_failed = true; // Disable for rest of session
		} else {
			HRESULT init_hr = DStorageGPU::Initialize(device);
			if (FAILED(init_hr)) {
				LogOverlayW(LOG_WARNING, L"DStorageGPU: Initialize failed 0x%x, falling back to CPU\n", init_hr);
				g_gpu_failed = true;
			} else {
				// Attempt GPU decode. Segments and total come from the validation
				// above, so the GPU path does not re-parse with weaker checks.
				uint32_t format = rd32(h + 0x80);
				ID3D11Texture2D *gpu_texture = nullptr;

				// A forced readback must land in DDS memory: that is where the
				// colour-space override and TextureOverride replacement happen.
				hr = DStorageGPU::DecodeTexture(file, segments, (size_t)total,
						width, height, format, mips,
						bind_flags, misc_flags, dds, &gpu_texture,
						force_readback);
				if (hr == S_OK) {
					if (gpu_texture) {
						// Ownership moves to the caller; nothing to cache.
						*texture_out = gpu_texture;
						LogInfo("  GDDS: GPU decode + shared texture\n");
						return S_OK;
					}

					LogInfo("  GDDS: GPU decode succeeded (readback)\n");

					// Cache result
					if (!force_readback) {
						std::lock_guard<std::mutex> cache_lock(g_cache_lock);
						g_decode_cache[path] = *dds;
					}
					return S_OK;
				}

				if (hr == S_FALSE) {
					// Per-texture limitation (mips, size, format, pitch): CPU path for
					// this file only, GPU mode stays enabled.
					LogInfoW(L"  GDDS: %s not usable on the GPU path, decoding on CPU\n", path);
				} else {
					LogOverlayW(LOG_WARNING, L"DStorageGPU: DecodeTexture failed 0x%x, falling back to CPU\n", hr);
					g_gpu_failed = true;
				}
			}
		}
		// Fall through to CPU on any GPU failure
	}

	// CPU decode path
	{
		std::lock_guard<std::mutex> lock(g_codec_lock);
		auto t0 = std::chrono::steady_clock::now();
		if (!CreateCodec())
			return E_NOTIMPL;

		// total comes from the file. The bound above makes a huge one unlikely,
		// but the allocation is the last trust boundary, so do not let it throw.
		try {
			dds->resize(kHeaderSize + (size_t)total);
			memcpy(dds->data(), h, kHeaderSize);
			memcpy(dds->data(), "DDS ", 4);

			size_t produced = 0;
			for (size_t i = 0; i < segments; i++) {
				const uint8_t *entry = h + kHeaderSize + i * 16;
				uint32_t offset = rd32(entry);
				uint32_t compressed = rd32(entry + 8);
				uint32_t uncompressed = rd32(entry + 12);
				size_t written = 0;

				hr = g_decompress(g_codec, file.data() + offset, compressed,
						dds->data() + kHeaderSize + produced, uncompressed, &written);
				if (FAILED(hr) || written != uncompressed) {
					if (SUCCEEDED(hr))
						hr = E_FAIL;
					LogOverlayW(LOG_WARNING, L"Failed to decompress GDDS segment %zu of %ls: 0x%x\n",
							i, path, hr);
					return hr;
				}
				produced += uncompressed;
			}
		} catch (const std::bad_alloc &) {
			return E_OUTOFMEMORY;
		} catch (const std::length_error &) {
			return E_OUTOFMEMORY;
		}

		double ms = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - t0).count();
		if (ms >= 5.0)
			LogInfo("GDDS: CPU %ux%u took %.1f ms\n",
				rd32(h + 0x10), rd32(h + 0x0c), ms);
	}

	LogInfo("  GDDS: %zu segments, %zu bytes decompressed\n", segments, (size_t)total);
	
	// Cache decoded result
	// shortcut: an override texture used by two resources is decoded twice;
	// upgrade to a byte-capped cache if real packs hit it.
	if (!force_readback) {
		std::lock_guard<std::mutex> lock(g_cache_lock);
		g_decode_cache[path] = *dds;
	}
	
	return S_OK;
}

void ResetForReload()
{
	// Called before resources are re-parsed, so cached bytes and a latched GPU
	// failure from the previous config must not survive.
	std::lock_guard<std::mutex> lock(g_cache_lock);
	g_decode_cache.clear();
	g_gpu_failed = false;
}

} // namespace Gdeflate
