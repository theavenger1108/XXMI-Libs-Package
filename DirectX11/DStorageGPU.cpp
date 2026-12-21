// DirectStorage GPU decode: D3D12 device + DirectStorage queue for GDDS decompression.
// Follows design.md §4.5: bypass-IO off (SATA), 32 MB staging, serialized queue.
//
// Segments decode into the staging buffer. On success the bytes are copied into a
// shared texture owned by the game's D3D11 device: D3D11 creates the texture, D3D12
// opens its NT handle and writes through it, so the result is directly bindable.
// Per-texture limitations (multi-mip, pitch mismatch, sharing refused) fall back to a
// CPU readback without disabling GPU mode.

#include "DStorageGPU.h"
#include "dstorage.h"
#include "globals.h"
#include "log.h"
#include "Overlay.h"

#include <dxgi1_4.h>
#include <wrl/client.h>
#include <mutex>
#include <cstring>
#include <chrono>

using Microsoft::WRL::ComPtr;

namespace {

// d3d11.dll exports a ReShade proxy named D3D12CreateDevice, so calling the
// imported symbol lands in our own DLL and dies when D3D12 hooks are not
// registered. Resolve the operating system's d3d12.dll directly instead.
typedef HRESULT(WINAPI *PFN_D3D12CreateDevice)(IUnknown *pAdapter,
		D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void **ppDevice);

PFN_D3D12CreateDevice ResolveD3D12CreateDevice()
{
	static PFN_D3D12CreateDevice fn = nullptr;
	if (!fn) {
		HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
		if (d3d12)
			fn = (PFN_D3D12CreateDevice)GetProcAddress(d3d12, "D3D12CreateDevice");
	}
	return fn;
}

const UINT32 kHeaderSize = 0x94;
const UINT32 kStagingBufferSize = 32 * 1024 * 1024; // 32 MB

ComPtr<ID3D12Device> g_d3d12_device;
ComPtr<ID3D12CommandQueue> g_command_queue;
ComPtr<ID3D12CommandAllocator> g_command_allocator;
ComPtr<ID3D12GraphicsCommandList> g_command_list;
ComPtr<ID3D12Fence> g_fence;
UINT64 g_fence_value = 0;
HANDLE g_fence_event = nullptr;

IDStorageFactory *g_ds_factory = nullptr;
IDStorageQueue *g_ds_queue = nullptr;

ComPtr<ID3D12Resource> g_staging_buffer;

// The game's device: it creates the shared texture and is the one that later binds it.
ComPtr<ID3D11Device> g_d3d11_device;
bool g_shared_unavailable = false;

// Per-texture limits are logged once each; a mod with 200 such textures must not
// produce 200 identical warnings.
bool g_logged_pitch, g_logged_format, g_logged_shared, g_logged_size;

// Decode cost, so a stutter can be attributed to texture loads or ruled out.
double g_decode_ms_sum, g_decode_ms_max;
unsigned g_decode_count;

// Phase breakdown of the last decode.
double g_ms_ds, g_ms_create, g_ms_copy, g_ms_acquire;

double NowMs()
{
	return std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

void RecordDecode(UINT width, UINT height, double ms)
{
	g_decode_ms_sum += ms;
	if (ms > g_decode_ms_max)
		g_decode_ms_max = ms;
	g_decode_count++;
	if (ms >= 5.0)
		LogInfo("DStorageGPU: %ux%u took %.1f ms (ds %.1f, create %.1f, copy %.1f, acquire %.1f)\n",
			width, height, ms, g_ms_ds, g_ms_create, g_ms_copy, g_ms_acquire);
}

std::mutex g_gpu_lock;
bool g_initialized = false;

// The runtime DLLs sit next to this one, which is not on the default search path.
HMODULE LoadRuntimeDll(const wchar_t *name)
{
	HMODULE mod = GetModuleHandleW(name);
	if (mod)
		return mod;

	wchar_t dir[MAX_PATH];
	if (!GetModuleFileNameW(migoto_handle, dir, MAX_PATH))
		return nullptr;
	wchar_t *slash = wcsrchr(dir, L'\\');
	if (!slash)
		return nullptr;
	slash[1] = 0;

	wchar_t path[2 * MAX_PATH];
	if (swprintf_s(path, L"%s%s", dir, name) < 0)
		return nullptr;
	return LoadLibraryW(path);
}

// Bytes per 4x4 block, or 0 for formats this path does not handle (the pack is BC1/BC3).
UINT BytesPerBlock(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
		return 8;
	case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
	case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
	case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
	case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
		return 16;
	default:
		return 0;
	}
}

void Cleanup()
{
	if (g_ds_queue) {
		g_ds_queue->Close();
		g_ds_queue->Release();
		g_ds_queue = nullptr;
	}
	if (g_ds_factory) {
		g_ds_factory->Release();
		g_ds_factory = nullptr;
	}
	if (g_fence_event) {
		CloseHandle(g_fence_event);
		g_fence_event = nullptr;
	}
	g_d3d11_device.Reset();
	g_staging_buffer.Reset();
	g_fence.Reset();
	g_command_list.Reset();
	g_command_allocator.Reset();
	g_command_queue.Reset();
	g_d3d12_device.Reset();
	g_initialized = false;
	g_shared_unavailable = false;
}

HRESULT BeginList()
{
	HRESULT hr = g_command_allocator->Reset();
	if (FAILED(hr))
		return hr;
	return g_command_list->Reset(g_command_allocator.Get(), nullptr);
}

HRESULT EndListAndWait()
{
	g_command_list->Close();

	ID3D12CommandList *lists[] = { g_command_list.Get() };
	g_command_queue->ExecuteCommandLists(1, lists);

	g_fence_value++;
	g_command_queue->Signal(g_fence.Get(), g_fence_value);
	HRESULT hr = g_fence->SetEventOnCompletion(g_fence_value, g_fence_event);
	if (FAILED(hr))
		return hr;
	if (WaitForSingleObject(g_fence_event, 30000) != WAIT_OBJECT_0)
		return E_FAIL;
	return S_OK;
}

// Enqueues one request per segment into the staging buffer and waits for the queue.
HRESULT QueueDecode(const uint8_t *h, const std::vector<uint8_t> &file_data, size_t segments)
{
	size_t buffer_offset = 0;
	for (size_t i = 0; i < segments; i++) {
		const uint8_t *entry = h + kHeaderSize + i * 16;
		uint32_t file_offset = *(const uint32_t *)(entry);
		uint32_t compressed = *(const uint32_t *)(entry + 8);
		uint32_t uncompressed = *(const uint32_t *)(entry + 12);

		DSTORAGE_REQUEST request = {};
		request.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
		request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
		request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_BUFFER;

		request.Source.Memory.Source = file_data.data() + file_offset;
		request.Source.Memory.Size = compressed;

		request.Destination.Buffer.Resource = g_staging_buffer.Get();
		request.Destination.Buffer.Offset = buffer_offset;
		request.Destination.Buffer.Size = uncompressed;

		request.UncompressedSize = uncompressed;

		g_ds_queue->EnqueueRequest(&request);
		buffer_offset += uncompressed;
	}

	g_fence_value++;
	g_ds_queue->EnqueueSignal(g_fence.Get(), g_fence_value);
	g_ds_queue->Submit();

	HRESULT hr = g_fence->SetEventOnCompletion(g_fence_value, g_fence_event);
	if (FAILED(hr))
		return hr;
	if (WaitForSingleObject(g_fence_event, 30000) != WAIT_OBJECT_0) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: queue wait timed out\n");
		return E_FAIL;
	}

	DSTORAGE_ERROR_RECORD record = {};
	g_ds_queue->RetrieveErrorRecord(&record);
	if (record.FailureCount) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: request failed: hr=0x%x cmd=%d\n",
			record.FirstFailure.HResult, (int)record.FirstFailure.CommandType);
		return FAILED(record.FirstFailure.HResult) ? record.FirstFailure.HResult : E_FAIL;
	}
	return S_OK;
}

// Copies the decoded staging buffer into a shared D3D12 texture and opens it on the
// game's device. S_OK = *texture_out set; S_FALSE = use the readback path instead.
HRESULT OpenAsTexture(UINT width, UINT height, DXGI_FORMAT format, UINT dds_pitch,
		D3D11_BIND_FLAG bind_flags, ID3D11Texture2D **texture_out)
{
	if (!g_d3d11_device) {
		if (!g_logged_shared) {
			g_logged_shared = true;
			LogOverlayW(LOG_WARNING, L"DStorageGPU: no D3D11 device, using readback\n");
		}
		return S_FALSE;
	}
	if (g_shared_unavailable)
		return S_FALSE;

	double t0 = NowMs();

	// The texture the game binds is created on its own device; D3D12 only writes
	// into it. This driver rejects SHARED_NTHANDLE without SHARED_KEYEDMUTEX, and
	// the AcquireSync below is what makes the D3D12 writes visible to D3D11 --
	// without it the game reads zeros.
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = width;
	td.Height = height;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = format;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = bind_flags;
	td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

	ComPtr<ID3D11Texture2D> texture;
	HRESULT hr = g_d3d11_device->CreateTexture2D(&td, nullptr, &texture);
	if (FAILED(hr)) {
		if (!g_logged_format) {
			g_logged_format = true;
			LogOverlayW(LOG_WARNING, L"DStorageGPU: shared texture create failed: 0x%x (using readback)\n", hr);
		}
		return S_FALSE;
	}

	ComPtr<IDXGIResource1> resource;
	hr = texture.As(&resource);
	if (FAILED(hr))
		return S_FALSE;

	HANDLE handle = nullptr;
	hr = resource->CreateSharedHandle(nullptr,
			DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
	if (FAILED(hr)) {
		g_shared_unavailable = true;
		if (!g_logged_shared) {
			g_logged_shared = true;
			LogOverlayW(LOG_WARNING, L"DStorageGPU: CreateSharedHandle failed: 0x%x, using readback\n", hr);
		}
		return S_FALSE;
	}

	ComPtr<ID3D12Resource> shared;
	hr = g_d3d12_device->OpenSharedHandle(handle, IID_PPV_ARGS(&shared));
	CloseHandle(handle);
	if (FAILED(hr) || !shared) {
		g_shared_unavailable = true;
		if (!g_logged_shared) {
			g_logged_shared = true;
			LogOverlayW(LOG_WARNING, L"DStorageGPU: OpenSharedHandle failed: 0x%x, using readback\n", hr);
		}
		return S_FALSE;
	}

	double t_create = NowMs();
	g_ms_create = t_create - t0;

	D3D12_RESOURCE_DESC desc = shared->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
	UINT rows = 0;
	UINT64 row_bytes = 0, total_bytes = 0;
	g_d3d12_device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row_bytes, &total_bytes);

	// Buffer sources need a 256-aligned row pitch; the DDS payload is tightly packed.
	// shortcut: pitch mismatch falls back to readback, upgrade with a padded-row copy
	// when a real asset hits it.
	if (footprint.Footprint.RowPitch != dds_pitch) {
		if (!g_logged_pitch) {
			g_logged_pitch = true;
			LogOverlayW(LOG_WARNING, L"DStorageGPU: row pitch %u != %u, using readback\n",
				footprint.Footprint.RowPitch, dds_pitch);
		}
		return S_FALSE;
	}

	hr = BeginList();
	if (FAILED(hr))
		return hr;

	D3D12_RESOURCE_BARRIER barriers[2] = {};
	for (int i = 0; i < 2; i++)
		barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barriers[0].Transition.pResource = g_staging_buffer.Get();
	barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
	barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
	barriers[1].Transition.pResource = shared.Get();
	barriers[1].Transition.Subresource = 0;
	barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
	barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
	g_command_list->ResourceBarrier(2, barriers);

	D3D12_TEXTURE_COPY_LOCATION dst = {};
	dst.pResource = shared.Get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dst.SubresourceIndex = 0;

	D3D12_TEXTURE_COPY_LOCATION src = {};
	src.pResource = g_staging_buffer.Get();
	src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src.PlacedFootprint = footprint;

	g_command_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

	barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
	barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
	barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
	g_command_list->ResourceBarrier(2, barriers);

	hr = EndListAndWait();
	if (FAILED(hr))
		return hr;
	g_ms_copy = NowMs() - t_create;

	// Take the key so the D3D12 writes are visible on the game's device.
	double t_acquire = NowMs();
	ComPtr<IDXGIKeyedMutex> mutex;
	hr = texture.As(&mutex);
	if (SUCCEEDED(hr))
		hr = mutex->AcquireSync(0, 5000);
	if (FAILED(hr)) {
		if (!g_logged_shared) {
			g_logged_shared = true;
			LogOverlayW(LOG_WARNING, L"DStorageGPU: AcquireSync failed: 0x%x, using readback\n", hr);
		}
		return S_FALSE;
	}
	g_ms_acquire = NowMs() - t_acquire;

	*texture_out = texture.Detach();
	return S_OK;
}

// GPU decode followed by a CPU readback, producing a DDS blob for the existing loader.
HRESULT ReadbackToDds(const uint8_t *h, size_t total, std::vector<uint8_t> *dds_out)
{
	D3D12_HEAP_PROPERTIES readback_heap = {};
	readback_heap.Type = D3D12_HEAP_TYPE_READBACK;

	D3D12_RESOURCE_DESC readback_desc = {};
	readback_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	readback_desc.Width = total;
	readback_desc.Height = 1;
	readback_desc.DepthOrArraySize = 1;
	readback_desc.MipLevels = 1;
	readback_desc.Format = DXGI_FORMAT_UNKNOWN;
	readback_desc.SampleDesc.Count = 1;
	readback_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	ComPtr<ID3D12Resource> readback_buffer;
	// Readback heaps only accept COMMON at creation; COPY_DEST returns E_INVALIDARG.
	HRESULT hr = g_d3d12_device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE,
			&readback_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
			IID_PPV_ARGS(&readback_buffer));
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: readback buffer creation failed: 0x%x\n", hr);
		return hr;
	}

	hr = BeginList();
	if (FAILED(hr))
		return hr;

	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = g_staging_buffer.Get();
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
	g_command_list->ResourceBarrier(1, &barrier);

	g_command_list->CopyBufferRegion(readback_buffer.Get(), 0, g_staging_buffer.Get(), 0, total);

	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
	g_command_list->ResourceBarrier(1, &barrier);

	hr = EndListAndWait();
	if (FAILED(hr))
		return hr;

	void *mapped = nullptr;
	D3D12_RANGE range = { 0, total };
	hr = readback_buffer->Map(0, &range, &mapped);
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: readback map failed: 0x%x\n", hr);
		return hr;
	}

	dds_out->resize(kHeaderSize + total);
	memcpy(dds_out->data(), h, kHeaderSize);
	memcpy(dds_out->data(), "DDS ", 4);
	memcpy(dds_out->data() + kHeaderSize, mapped, total);
	readback_buffer->Unmap(0, nullptr);
	return S_OK;
}

} // namespace

namespace DStorageGPU {

HRESULT Initialize(ID3D11Device *d3d11_device)
{
	std::lock_guard<std::mutex> lock(g_gpu_lock);
	if (g_initialized)
		return S_OK;

	HRESULT hr;

	// Get the DXGI adapter backing the game's D3D11 device.
	ComPtr<IDXGIDevice> dxgi_device;
	hr = d3d11_device->QueryInterface(IID_PPV_ARGS(&dxgi_device));
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: Failed to get DXGI device: 0x%x\n", hr);
		return hr;
	}

	ComPtr<IDXGIAdapter> adapter;
	hr = dxgi_device->GetAdapter(&adapter);
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: Failed to get adapter: 0x%x\n", hr);
		return hr;
	}

	PFN_D3D12CreateDevice create_device = ResolveD3D12CreateDevice();
	hr = create_device ? create_device(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
			IID_PPV_ARGS(&g_d3d12_device)) : E_FAIL;
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: D3D12CreateDevice failed: 0x%x\n", hr);
		Cleanup();
		return hr;
	}

	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	hr = g_d3d12_device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&g_command_queue));
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: CreateCommandQueue failed: 0x%x\n", hr);
		Cleanup();
		return hr;
	}

	hr = g_d3d12_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_command_allocator));
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: CreateCommandAllocator failed: 0x%x\n", hr);
		Cleanup();
		return hr;
	}

	hr = g_d3d12_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
			g_command_allocator.Get(), nullptr, IID_PPV_ARGS(&g_command_list));
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: CreateCommandList failed: 0x%x\n", hr);
		Cleanup();
		return hr;
	}
	g_command_list->Close();

	hr = g_d3d12_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: CreateFence failed: 0x%x\n", hr);
		Cleanup();
		return hr;
	}

	g_fence_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	if (!g_fence_event) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: CreateEvent failed\n");
		Cleanup();
		return E_FAIL;
	}

	// Staging buffer used as the DirectStorage GPU decompression destination.
	D3D12_HEAP_PROPERTIES heap_props = {};
	heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC buffer_desc = {};
	buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer_desc.Width = kStagingBufferSize;
	buffer_desc.Height = 1;
	buffer_desc.DepthOrArraySize = 1;
	buffer_desc.MipLevels = 1;
	buffer_desc.Format = DXGI_FORMAT_UNKNOWN;
	buffer_desc.SampleDesc.Count = 1;
	buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	buffer_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	hr = g_d3d12_device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &buffer_desc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_staging_buffer));
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: CreateCommittedResource (staging) failed: 0x%x\n", hr);
		Cleanup();
		return hr;
	}

	// dstorage.dll's public exports return E_NOTIMPL in-process (the CPU codec hit the
	// same stub), so try the Core exports in dstoragecore.dll as well.
	typedef HRESULT(WINAPI *PFN_DStorageGetFactory)(REFIID, void **);
	typedef HRESULT(WINAPI *PFN_DStorageSetConfiguration)(DSTORAGE_CONFIGURATION const *);
	const struct {
		const wchar_t *dll;
		const char *get_factory;
		const char *set_config;
	} candidates[] = {
		{ L"dstorage.dll", "DStorageGetFactory", "DStorageSetConfiguration" },
		{ L"dstoragecore.dll", "DStorageGetFactoryCore", "DStorageSetConfigurationCore" },
	};

	hr = E_NOTIMPL;
	for (size_t i = 0; i < sizeof(candidates)/sizeof(candidates[0]) && !g_ds_factory; ++i) {
		HMODULE mod = LoadRuntimeDll(candidates[i].dll);
		if (!mod)
			continue;

		PFN_DStorageGetFactory get_factory =
			(PFN_DStorageGetFactory)GetProcAddress(mod, candidates[i].get_factory);
		if (!get_factory)
			continue;

		PFN_DStorageSetConfiguration set_config =
			(PFN_DStorageSetConfiguration)GetProcAddress(mod, candidates[i].set_config);
		if (set_config) {
			DSTORAGE_CONFIGURATION config = {};
			config.NumSubmitThreads = 1;
			config.DisableBypassIO = TRUE; // SATA SSD per design.md §4.5
			config.DisableTelemetry = TRUE;
			set_config(&config);
		}

		hr = get_factory(__uuidof(IDStorageFactory), (void **)&g_ds_factory);
		if (FAILED(hr)) {
			g_ds_factory = nullptr;
			if (i + 1 == sizeof(candidates)/sizeof(candidates[0]))
				LogOverlayW(LOG_WARNING, L"DStorageGPU: DStorageGetFactory failed: 0x%x\n", hr);
		}
	}

	if (!g_ds_factory) {
		Cleanup();
		return FAILED(hr) ? hr : E_FAIL;
	}

	g_ds_factory->SetStagingBufferSize(kStagingBufferSize);

	DSTORAGE_QUEUE_DESC ds_queue_desc = {};
	ds_queue_desc.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
	ds_queue_desc.Capacity = 256;
	// Memory-sourced queues accept only real-time; anything else fails CreateQueue.
	ds_queue_desc.Priority = DSTORAGE_PRIORITY_REALTIME;
	ds_queue_desc.Name = "GDDS_Decode";
	ds_queue_desc.Device = g_d3d12_device.Get();

	hr = g_ds_factory->CreateQueue(&ds_queue_desc, __uuidof(IDStorageQueue), (void **)&g_ds_queue);
	if (FAILED(hr) || !g_ds_queue) {
		LogOverlayW(LOG_WARNING, L"DStorageGPU: CreateQueue failed: 0x%x\n", hr);
		Cleanup();
		return hr;
	}

	// Kept for the shared-texture path; the readback path does not need it.
	g_d3d11_device = d3d11_device;

	g_initialized = true;
	LogInfo("DStorageGPU: Initialized (D3D12 + DirectStorage)\n");
	return S_OK;
}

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
	std::vector<uint8_t> *dds_out,
	ID3D11Texture2D **texture_out,
	bool force_readback)
{
	std::lock_guard<std::mutex> lock(g_gpu_lock);
	double t0 = NowMs();
	g_ms_ds = g_ms_create = g_ms_copy = g_ms_acquire = 0.0;
	*texture_out = nullptr;
	if (!g_initialized || !g_ds_queue)
		return E_FAIL;

	const uint8_t *h = file_data.data();

	// The caller already validated the header and segments; only the GPU's own
	// limit remains.
	if (total_uncompressed > kStagingBufferSize) {
		if (!g_logged_size) {
			g_logged_size = true;
			LogOverlayW(LOG_WARNING, L"DStorageGPU: texture exceeds the %u-byte staging buffer, CPU decode\n",
				kStagingBufferSize);
		}
		return S_FALSE;
	}

	// The texture copy handles one mip of a block-compressed texture; anything else
	// needs the per-subresource work in spec/phase2-plan.md P2-4.
	DXGI_FORMAT dxgi_format = (DXGI_FORMAT)format;
	UINT bytes_per_block = BytesPerBlock(dxgi_format);
	UINT dds_pitch = bytes_per_block ? ((width + 3) / 4) * bytes_per_block : 0;
	// A forced readback bypasses shared textures, so the DDS loader can apply
	// colour-space overrides and a TextureOverride can replace the resource.
	bool texture_ok = mips == 1 && bytes_per_block && !misc_flags &&
		!force_readback && !(bind_flags & D3D11_BIND_DEPTH_STENCIL);

	HRESULT hr = QueueDecode(h, file_data, segments);
	g_ms_ds = NowMs() - t0;
	if (FAILED(hr))
		return hr;

	if (texture_ok) {
		hr = OpenAsTexture(width, height, dxgi_format, dds_pitch, bind_flags, texture_out);
		if (hr == S_OK) {
			RecordDecode(width, height, NowMs() - t0);
			return S_OK;
		}
		if (FAILED(hr))
			return hr;
		// S_FALSE: this asset cannot use the shared texture, read it back instead.
	}

	hr = ReadbackToDds(h, total_uncompressed, dds_out);
	if (SUCCEEDED(hr)) {
		LogInfo("  DStorageGPU: %zu segments, %zu bytes decompressed via GPU\n",
			segments, total_uncompressed);
		RecordDecode(width, height, NowMs() - t0);
	}
	return hr;
}

void Shutdown()
{
	std::lock_guard<std::mutex> lock(g_gpu_lock);
	if (g_decode_count)
		LogInfo("DStorageGPU: %u textures, %.1f ms total, %.1f ms avg, %.1f ms max\n",
			g_decode_count, g_decode_ms_sum, g_decode_ms_sum / g_decode_count,
			g_decode_ms_max);
	Cleanup();
	LogInfo("DStorageGPU: Shutdown\n");
}

void Abandon()
{
	// On process detach the CRT still runs this DLL's static destructors after
	// DllMain, so drop the references here rather than let Release/Close run under
	// the loader lock.
	// shortcut: leaks these objects and the fence event until process exit;
	// upgrade if the DLL is ever unloaded without exiting the process.
	std::lock_guard<std::mutex> lock(g_gpu_lock);
	g_d3d11_device.Detach();
	g_staging_buffer.Detach();
	g_fence.Detach();
	g_command_list.Detach();
	g_command_allocator.Detach();
	g_command_queue.Detach();
	g_d3d12_device.Detach();
	g_ds_queue = nullptr;
	g_ds_factory = nullptr;
	g_initialized = false;
}

bool IsActive()
{
	return g_initialized;
}

} // namespace DStorageGPU
