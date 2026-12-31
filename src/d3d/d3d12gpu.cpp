#ifdef RW_D3D12

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <float.h>

#include "rwd3d11.h"
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include "d3d12gpu.h"

#define ALIGN(x, a) (((x) + (a)-1) & ~((UINT64)(a)-1))
#define SHADERTEXTURE D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE

namespace {
namespace fill {
#include "shaders/d3d11/fill_VS.h"
}
namespace mip {
#include "shaders/d3d11/mip_PS.h"
}
}

template<typename T> static void
safeRelease(T *&p)
{
	if(p)
		p->Release();
	p = NULL;
}

// returns whether it's another one
template<typename T> static bool
assign(T *&slot, T *p)
{
	if(slot == p)
		return false;
	if(p)
		p->AddRef();
	if(slot)
		slot->Release();
	slot = p;
	return true;
}

static const GpuMemory noMemory = { NULL, 0, 0 };

static void
fillBufferDesc(D3D12_RESOURCE_DESC *desc, UINT64 size)
{
	memset(desc, 0, sizeof(*desc));
	desc->Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc->Width = size;
	desc->Height = desc->DepthOrArraySize = desc->MipLevels = 1;
	desc->SampleDesc.Count = 1;
	desc->Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
}

static void
fillHeapProperties(D3D12_HEAP_PROPERTIES *props, D3D12_HEAP_TYPE type)
{
	memset(props, 0, sizeof(*props));
	props->Type = type;
	props->CreationNodeMask = props->VisibleNodeMask = 1;
}

// bytes per pixel, or per block of 4x4 pixels
static UINT
getFormatSize(DXGI_FORMAT format, bool *blocks)
{
	*blocks = false;
	switch(format){
	case DXGI_FORMAT_BC1_UNORM:
		*blocks = true;
		return 8;
	case DXGI_FORMAT_BC2_UNORM:
	case DXGI_FORMAT_BC3_UNORM:
		*blocks = true;
		return 16;
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		return 8;
	default:
		return 4;
	}
}

static UINT
levelSize(UINT size, UINT level)
{
	return size>>level ? size>>level : 1;
}

//
// Objects
//

GpuResource::~GpuResource(void)
{
	device->destroyLater(resource, memory);
	device->Release();
}

GpuBuffer::~GpuBuffer(void)
{
	for(UINT i = 0; i < uploads.num; i++)
		device->destroyLater(uploads[i].buffer, noMemory);
	::free(shadow);
}

GpuView::~GpuView(void)
{
	heap->free.add(handle);
	safeRelease(texture);
}

//
// Start and end
//

typedef HRESULT (WINAPI *SerializeRootSignature)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);

static const GUID debugGUID = { 0x344488b7, 0x6846, 0x474b, { 0xb9, 0x89, 0xf0, 0x27, 0x44, 0x82, 0x45, 0xe0 } };

HRESULT
GpuDevice::create(IDXGIAdapter1 *adapter, bool debug, GpuDevice **out)
{
	GpuDevice *dev = new GpuDevice;
	// Everything after the reference count. The arrays are empty, and that's all 0
	memset((void*)&dev->d3d, 0, sizeof(*dev) - ((BYTE*)&dev->d3d - (BYTE*)dev));
	HRESULT hr = dev->init(adapter, debug);
	if(FAILED(hr)){
		dev->Release();
		dev = NULL;
	}
	*out = dev;
	return hr;
}

HRESULT
GpuDevice::init(IDXGIAdapter1 *adapter, bool debug)
{
	HRESULT hr;

	// The program starts without it this way, and can say what's missing
	HMODULE dll = LoadLibraryA("d3d12.dll");
	if(dll == NULL)
		return E_NOTIMPL;
	PFN_D3D12_CREATE_DEVICE createDevice = (PFN_D3D12_CREATE_DEVICE)GetProcAddress(dll, "D3D12CreateDevice");
	SerializeRootSignature serialize = (SerializeRootSignature)GetProcAddress(dll, "D3D12SerializeRootSignature");
	PFN_D3D12_GET_DEBUG_INTERFACE getDebug = (PFN_D3D12_GET_DEBUG_INTERFACE)GetProcAddress(dll, "D3D12GetDebugInterface");
	if(createDevice == NULL || serialize == NULL)
		return E_NOTIMPL;

	if(debug && getDebug){
		// only there if the graphics tools of Windows are installed
		ID3D12Debug *d;
		if(SUCCEEDED(getDebug(debugGUID, (void**)&d))){
			d->EnableDebugLayer();
			d->Release();
		}
	}
	hr = createDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&d3d);
	if(FAILED(hr)){
		d3d = NULL;
		return hr;
	}

	D3D12_COMMAND_QUEUE_DESC queueDesc;
	memset(&queueDesc, 0, sizeof(queueDesc));
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	hr = d3d->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue), (void**)&queue);
	if(FAILED(hr))
		return hr;
	hr = d3d->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&fence);
	if(FAILED(hr))
		return hr;
	event = CreateEventA(NULL, FALSE, FALSE, NULL);
	if(event == NULL)
		return E_FAIL;
	serial = 1;

	// Constants, and tables with all textures and samplers
	D3D12_ROOT_PARAMETER params[NUMROOTPARAMETERS];
	D3D12_DESCRIPTOR_RANGE ranges[2];
	D3D12_ROOT_SIGNATURE_DESC rootDesc;
	ID3DBlob *blob = NULL, *errors = NULL;
	memset(params, 0, sizeof(params));
	memset(ranges, 0, sizeof(ranges));
	memset(&rootDesc, 0, sizeof(rootDesc));
	for(int i = 0; i < NUMCONSTANTBUFFERS; i++){
		params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[i].Descriptor.ShaderRegister = i == VSINTCONSTANTS || i == PSALPHATEST;
		params[i].ShaderVisibility = i <= VSINTCONSTANTS ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
	}
	for(int i = 0; i < 2; i++){
		ranges[i].RangeType = i == 0 ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
		ranges[i].NumDescriptors = NUMTEXTURES;
		params[TEXTURETABLE+i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[TEXTURETABLE+i].DescriptorTable.NumDescriptorRanges = 1;
		params[TEXTURETABLE+i].DescriptorTable.pDescriptorRanges = &ranges[i];
		params[TEXTURETABLE+i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	}
	rootDesc.NumParameters = NUMROOTPARAMETERS;
	rootDesc.pParameters = params;
	rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
		D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
		D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
		D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
	hr = serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
	if(errors)
		errors->Release();
	if(FAILED(hr))
		return hr;
	hr = d3d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&rootSignature);
	blob->Release();
	if(FAILED(hr))
		return hr;

	if(!initDescriptors(&textureViews, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ||
	   !initDescriptors(&targetViews, D3D12_DESCRIPTOR_HEAP_TYPE_RTV) ||
	   !initDescriptors(&depthViews, D3D12_DESCRIPTOR_HEAP_TYPE_DSV) ||
	   !initDescriptors(&samplers, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER))
		return E_FAIL;
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc;
	memset(&heapDesc, 0, sizeof(heapDesc));
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = NUMTABLES*NUMTEXTURES;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	hr = d3d->CreateDescriptorHeap(&heapDesc, __uuidof(ID3D12DescriptorHeap), (void**)&tableHeap);
	if(FAILED(hr))
		return hr;
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
	heapDesc.NumDescriptors = NUMSAMPLERTABLES*NUMTEXTURES;
	hr = d3d->CreateDescriptorHeap(&heapDesc, __uuidof(ID3D12DescriptorHeap), (void**)&samplerHeap);
	if(FAILED(hr))
		return hr;

	ID3D12CommandAllocator *allocator = getAllocator();
	if(allocator == NULL)
		return E_FAIL;
	hr = d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, __uuidof(ID3D12GraphicsCommandList), (void**)&list);
	if(FAILED(hr))
		return hr;
	hr = d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator = getAllocator(), NULL, __uuidof(ID3D12GraphicsCommandList), (void**)&uploadList);
	if(FAILED(hr))
		return hr;
	list->Close();
	uploadList->Close();
	beginList();

	D3D11_BUFFER_DESC zero;
	memset(&zero, 0, sizeof(zero));
	zero.ByteWidth = 256*16;
	zero.Usage = D3D11_USAGE_DYNAMIC;
	zero.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	hr = CreateBuffer(&zero, NULL, &zeroConstants);
	if(FAILED(hr))
		return hr;
	Release();	// it's ours

	// Reads 0
	D3D12_SHADER_RESOURCE_VIEW_DESC viewDesc;
	noTexture = new GpuTextureView;
	noTexture->texture = NULL;
	noTexture->heap = &textureViews;
	if(!allocDescriptor(&textureViews, noTexture)){
		::operator delete(noTexture);
		noTexture = NULL;
		return E_OUTOFMEMORY;
	}
	memset(&viewDesc, 0, sizeof(viewDesc));
	viewDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	viewDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	viewDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	viewDesc.Texture2D.MipLevels = 1;
	d3d->CreateShaderResourceView(NULL, &viewDesc, noTexture->handle);
	return initMips();
}

HRESULT
GpuDevice::initMips(void)
{
	D3D11_BLEND_DESC blendDesc;
	D3D11_DEPTH_STENCIL_DESC depthDesc;
	D3D11_RASTERIZER_DESC rasterizerDesc;
	UINT size;

	memcpy(&size, mip::g_ps20_main + 24, 4);
	if(FAILED(CreateVertexShader(fill::g_vs20_main, sizeof(fill::g_vs20_main), NULL, &mipVS)) ||
	   FAILED(CreatePixelShader(mip::g_ps20_main, size, NULL, &mipPS)))
		return E_OUTOFMEMORY;
	memset(&blendDesc, 0, sizeof(blendDesc));
	blendDesc.RenderTarget[0].SrcBlend = blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlend = blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
	blendDesc.RenderTarget[0].BlendOp = blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = 0xF;
	CreateBlendState(&blendDesc, &mipBlend);
	memset(&depthDesc, 0, sizeof(depthDesc));
	depthDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
	depthDesc.FrontFace.StencilFailOp = depthDesc.FrontFace.StencilDepthFailOp =
		depthDesc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
	depthDesc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
	depthDesc.BackFace = depthDesc.FrontFace;
	CreateDepthStencilState(&depthDesc, &mipDepth);
	memset(&rasterizerDesc, 0, sizeof(rasterizerDesc));
	rasterizerDesc.FillMode = D3D11_FILL_SOLID;
	rasterizerDesc.CullMode = D3D11_CULL_NONE;
	rasterizerDesc.DepthClipEnable = TRUE;
	CreateRasterizerState(&rasterizerDesc, &mipRasterizer);

	// If this doesn't work nothing will, so it's better to know now
	PipelineKey key;
	memset(&key, 0, sizeof(key));
	key.topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	key.format = DXGI_FORMAT_B8G8R8A8_UNORM;
	key.samples = 1;
	assign(vs, mipVS);
	assign(ps, mipPS);
	assign(blend, mipBlend);
	assign(depth, mipDepth);
	assign(rasterizer, mipRasterizer);
	ID3D12PipelineState *test = NULL;
	HRESULT hr = createPipeline(key, &test);
	safeRelease(test);
	ClearState();
	return hr;
}

static void
freePages(GpuPage *page)
{
	GpuPage *next;
	for(; page; page = next){
		next = page->next;
		safeRelease(page->heap);
		safeRelease(page->buffer);
		delete page;
	}
}

GpuDevice::~GpuDevice(void)
{
	UINT i;
	refs = 1000;	// for what is released here
	if(list){
		ClearState();
		waitIdle();
	}
	safeRelease(zeroConstants);
	safeRelease(noTexture);
	safeRelease(mipVS);
	safeRelease(mipPS);
	safeRelease(mipBlend);
	safeRelease(mipDepth);
	safeRelease(mipRasterizer);
	for(i = 0; i < dead.num; i++)
		if(dead[i].object)
			dead[i].object->Release();
	for(i = 0; i < maxPipelines; i++)
		safeRelease(pipelines[i].state);
	::free(pipelines);
	for(i = 0; i < uploadPages.num; i++)
		uploadPages[i].buffer->Release();
	freePages(bufferPages);
	freePages(texturePages);
	freeDescriptors(&textureViews);
	freeDescriptors(&targetViews);
	freeDescriptors(&depthViews);
	freeDescriptors(&samplers);
	safeRelease(tableHeap);
	safeRelease(samplerHeap);
	safeRelease(rootSignature);
	safeRelease(list);
	safeRelease(uploadList);
	for(i = 0; i < allocators.num; i++)
		allocators[i].allocator->Release();
	safeRelease(fence);
	safeRelease(queue);
	safeRelease(d3d);
	if(event)
		CloseHandle(event);
}

//
// Submissions
//

void
GpuDevice::wait(UINT64 s)
{
	if(isDone(s))	// always true when the graphics card has stopped working
		return;
	if(SUCCEEDED(fence->SetEventOnCompletion(s, event)))
		WaitForSingleObject(event, INFINITE);
}

ID3D12CommandAllocator*
GpuDevice::getAllocator(void)
{
	Allocator a;
	for(UINT i = 0; i < allocators.num; i++)
		if(isDone(allocators[i].serial)){
			if(FAILED(allocators[i].allocator->Reset()))
				continue;
			allocators[i].serial = serial;
			return allocators[i].allocator;
		}
	if(FAILED(d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a.allocator)))
		// The device is lost, Present will tell
		return allocators.num ? allocators[0].allocator : NULL;
	a.serial = serial;
	allocators.add(a);
	return a.allocator;
}

// Needed after a list was started, and after something else has put commands into it
void
GpuDevice::resetListState(void)
{
	static const D3D12_RECT scissor = { 0, 0, 16384, 16384 };
	ID3D12DescriptorHeap *heaps[2] = { tableHeap, samplerHeap };

	list->SetDescriptorHeaps(2, heaps);
	list->SetGraphicsRootSignature(rootSignature);
	list->RSSetScissorRects(1, &scissor);

	targetsDirty = texturesDirty = samplersDirty = vertexDirty = indexDirty = viewportDirty = pipelineDirty = true;
	stencilDirty = topologyDirty = true;
	memset(constantsSent, 0, sizeof(constantsSent));
	pipelineSent = NULL;
}

void
GpuDevice::beginList(void)
{
	list->Reset(getAllocator(), NULL);
	resetListState();
}

// Give everything to the graphics card. The state stays the same
void
GpuDevice::submit(void)
{
	ID3D12CommandList *lists[1];
	if(uploading){
		// By itself, so everything goes back to its usual state after it
		uploadList->Close();
		lists[0] = uploadList;
		queue->ExecuteCommandLists(1, lists);
		uploading = false;
	}
	if(FAILED(list->Close()))
		fprintf(stderr, "D3D12: a command list couldn't be closed\n");
	else{
		lists[0] = list;
		queue->ExecuteCommandLists(1, lists);
	}
	queue->Signal(fence, serial);
	TableUse use = { tableHead, serial };
	tableUses.add(use);
	serial++;
	uploaded = 0;
	collect();
	beginList();
}

ID3D12GraphicsCommandList*
GpuDevice::getUploadList(void)
{
	if(!uploading){
		uploadList->Reset(getAllocator(), NULL);
		uploading = true;
	}
	return uploadList;
}

void
GpuDevice::waitIdle(void)
{
	submit();
	wait(serial-1);
	collect();
}

void
GpuDevice::waitForFrames(void)
{
	UINT64 last = frames[0];
	for(int i = 1; i < MAXFRAMES; i++)
		frames[i-1] = frames[i];
	frames[MAXFRAMES-1] = serial-1;
	wait(last);
}

//
// Memory
//

void
GpuDevice::destroyLater(ID3D12Object *object, const GpuMemory &memory)
{
	Dead d = { object, memory, serial };
	if(object || memory.page)
		dead.add(d);
}

// Everything the graphics card is done with
void
GpuDevice::collect(void)
{
	UINT i;
	UINT64 done = fence->GetCompletedValue();

	for(i = 0; i < dead.num && dead[i].serial <= done; i++){
		if(dead[i].object)
			dead[i].object->Release();
		free(dead[i].memory);
	}
	dead.remove(0, i);

	for(i = 0; i < tableUses.num && tableUses[i].serial <= done; i++)
		tableTail = tableUses[i].head;
	tableUses.remove(0, i);

	// large ones aren't used again
	for(i = 0; i+1 < uploadPages.num; i++)
		if(uploadPages[i].size > UPLOADPAGE && uploadPages[i].serial <= done){
			uploadPages[i].buffer->Release();
			uploadPages.remove(i--);
		}
}

bool
GpuDevice::allocate(bool buffer, UINT64 size, UINT64 align, GpuMemory *memory)
{
	GpuPage *&pages = buffer ? bufferPages : texturePages;
	UINT64 pageSize = buffer ? BUFFERPAGE : TEXTUREPAGE;
	GpuPage *page;

	size = ALIGN(size, align);
	for(;;){
		for(page = pages; page; page = page->next){
			if(page->size - page->used < size)
				continue;
			for(UINT i = 0; i < page->free.num; i++){
				GpuPage::Range r = page->free[i];
				UINT64 start = ALIGN(r.offset, align);
				UINT64 end = r.offset + r.size;
				if(start + size > end)
					continue;
				page->free.remove(i);
				GpuPage::Range before = { r.offset, start - r.offset };
				GpuPage::Range after = { start + size, end - (start + size) };
				if(after.size)
					page->free.insert(i, after);
				if(before.size)
					page->free.insert(i, before);
				page->used += size;
				memory->page = page;
				memory->offset = start;
				memory->size = size;
				return true;
			}
		}

		HRESULT hr;
		page = new GpuPage;
		page->heap = NULL;
		page->buffer = NULL;
		page->size = pageSize;
		page->used = 0;
		if(buffer){
			D3D12_HEAP_PROPERTIES props;
			D3D12_RESOURCE_DESC desc;
			fillHeapProperties(&props, D3D12_HEAP_TYPE_DEFAULT);
			fillBufferDesc(&desc, pageSize);
			hr = d3d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, NULL,
				__uuidof(ID3D12Resource), (void**)&page->buffer);
		}else{
			D3D12_HEAP_DESC desc;
			memset(&desc, 0, sizeof(desc));
			desc.SizeInBytes = pageSize;
			fillHeapProperties(&desc.Properties, D3D12_HEAP_TYPE_DEFAULT);
			desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
			hr = d3d->CreateHeap(&desc, __uuidof(ID3D12Heap), (void**)&page->heap);
		}
		if(FAILED(hr)){
			delete page;
			return false;
		}
		GpuPage::Range all = { 0, pageSize };
		page->free.add(all);
		page->next = pages;
		pages = page;
	}
}

void
GpuDevice::free(const GpuMemory &memory)
{
	GpuPage *page = memory.page;
	if(page == NULL)
		return;
	page->used -= memory.size;

	UINT lo = 0, hi = page->free.num;
	while(lo < hi){
		UINT mid = (lo + hi)/2;
		if(page->free[mid].offset < memory.offset)
			lo = mid+1;
		else
			hi = mid;
	}
	GpuPage::Range range = { memory.offset, memory.size };
	if(lo < page->free.num && page->free[lo].offset == range.offset + range.size){
		range.size += page->free[lo].size;
		page->free.remove(lo);
	}
	if(lo > 0 && page->free[lo-1].offset + page->free[lo-1].size == range.offset)
		page->free[lo-1].size += range.size;
	else
		page->free.insert(lo, range);

	// Keep one for the next time
	if(page->used == 0){
		GpuPage **pp = page->heap ? &texturePages : &bufferPages;
		if((*pp)->next == NULL)
			return;
		for(; *pp != page; pp = &(*pp)->next);
		*pp = page->next;
		safeRelease(page->heap);
		safeRelease(page->buffer);
		delete page;
	}
}

HRESULT
GpuDevice::createUpload(UINT64 size, D3D12_HEAP_TYPE type, GpuUpload *up)
{
	D3D12_HEAP_PROPERTIES props;
	D3D12_RESOURCE_DESC desc;
	D3D12_RANGE none = { 0, 0 };
	memset(up, 0, sizeof(*up));
	fillHeapProperties(&props, type);
	fillBufferDesc(&desc, size);
	HRESULT hr = d3d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
		type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
		__uuidof(ID3D12Resource), (void**)&up->buffer);
	if(FAILED(hr))
		return hr;
	if(type == D3D12_HEAP_TYPE_UPLOAD){
		hr = up->buffer->Map(0, &none, (void**)&up->data);
		if(FAILED(hr)){
			safeRelease(up->buffer);
			return hr;
		}
	}
	up->address = up->buffer->GetGPUVirtualAddress();
	up->size = size;
	return hr;
}

// Memory for something that's only used in this submission
bool
GpuDevice::upload(UINT64 size, UINT align, GpuUpload **page, UINT64 *offset)
{
	GpuUpload up;
	UINT i, last = uploadPages.num-1;
	bool large = size > UPLOADPAGE;
	bool found = false;

	if(uploadPages.num && ALIGN(uploadPages[last].used, align) + size <= uploadPages[last].size)
		found = true;
	else{
		UINT64 done = fence->GetCompletedValue();
		for(i = 0; !large && i < uploadPages.num; i++)
			if(uploadPages[i].serial <= done && uploadPages[i].size == UPLOADPAGE){
				up = uploadPages[i];
				up.used = 0;
				uploadPages.remove(i);
				uploadPages.add(up);
				found = true;
				break;
			}
		if(!found){
			if(FAILED(createUpload(large ? size : (UINT64)UPLOADPAGE, D3D12_HEAP_TYPE_UPLOAD, &up)))
				return false;
			uploadPages.add(up);
		}
		last = uploadPages.num-1;
	}
	GpuUpload *u = &uploadPages[last];
	*offset = ALIGN(u->used, align);
	u->used = *offset + size;
	u->serial = serial;
	*page = u;
	return true;
}

//
// Descriptors
//

bool
GpuDevice::initDescriptors(GpuDescriptors *d, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
	d->type = type;
	d->increment = d3d->GetDescriptorHandleIncrementSize(type);
	if(type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
		tableIncrement = d->increment;
	return true;
}

bool
GpuDevice::allocDescriptor(GpuDescriptors *d, GpuView *view)
{
	if(d->free.num == 0){
		D3D12_DESCRIPTOR_HEAP_DESC desc;
		ID3D12DescriptorHeap *heap;
		memset(&desc, 0, sizeof(desc));
		desc.Type = d->type;
		desc.NumDescriptors = GpuDescriptors::PAGESIZE;
		if(FAILED(d3d->CreateDescriptorHeap(&desc, __uuidof(ID3D12DescriptorHeap), (void**)&heap)))
			return false;
		d->heaps.add(heap);
		D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += (SIZE_T)d->increment*GpuDescriptors::PAGESIZE;
		for(int i = 0; i < GpuDescriptors::PAGESIZE; i++){
			handle.ptr -= d->increment;
			d->free.add(handle);
		}
	}
	view->heap = d;
	view->handle = d->free[d->free.num-1];
	d->free.num--;
	return true;
}

void
GpuDevice::freeDescriptors(GpuDescriptors *d)
{
	for(UINT i = 0; i < d->heaps.num; i++)
		d->heaps[i]->Release();
}

//
// Creating things
//

HRESULT
GpuDevice::CreateBuffer(const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, GpuBuffer **out)
{
	*out = NULL;
	GpuBuffer *b = new GpuBuffer;
	b->device = this;
	AddRef();
	b->resource = NULL;
	b->memory = noMemory;
	b->serial = 0;
	b->isBuffer = true;
	b->desc = *desc;
	b->address = 0;
	b->shadow = NULL;
	b->used = desc->ByteWidth;

	if(desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER){
		b->shadow = (BYTE*)calloc(1, desc->ByteWidth);
		if(b->shadow == NULL){
			b->Release();
			return E_OUTOFMEMORY;
		}
		if(init)
			memcpy(b->shadow, init->pSysMem, desc->ByteWidth);
	}else if(desc->Usage == D3D11_USAGE_DYNAMIC){
		GpuUpload up;
		HRESULT hr = createUpload(desc->ByteWidth, D3D12_HEAP_TYPE_UPLOAD, &up);
		if(FAILED(hr)){
			b->Release();
			return hr;
		}
		b->uploads.add(up);
		b->address = up.address;
	}else{
		if(desc->ByteWidth <= BUFFERPAGE/4){
			if(!allocate(true, desc->ByteWidth, 256, &b->memory)){
				b->Release();
				return E_OUTOFMEMORY;
			}
			b->address = b->memory.page->buffer->GetGPUVirtualAddress() + b->memory.offset;
		}else{
			D3D12_HEAP_PROPERTIES props;
			D3D12_RESOURCE_DESC desc12;
			fillHeapProperties(&props, D3D12_HEAP_TYPE_DEFAULT);
			fillBufferDesc(&desc12, desc->ByteWidth);
			HRESULT hr = d3d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc12, D3D12_RESOURCE_STATE_COMMON, NULL,
				__uuidof(ID3D12Resource), (void**)&b->resource);
			if(FAILED(hr)){
				b->resource = NULL;
				b->Release();
				return hr;
			}
			b->address = b->resource->GetGPUVirtualAddress();
		}
		if(init)
			UpdateSubresource(b, 0, NULL, init->pSysMem, 0, 0);
	}
	*out = b;
	return S_OK;
}

HRESULT
GpuDevice::CreateTexture2D(const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, GpuTexture **out)
{
	HRESULT hr;
	bool blocks;
	UINT i;

	*out = NULL;
	GpuTexture *t = new GpuTexture;
	t->device = this;
	AddRef();
	t->resource = NULL;
	t->memory = noMemory;
	t->serial = 0;
	t->isBuffer = false;
	t->desc = *desc;
	if(t->desc.MipLevels == 0)
		for(; desc->Width>>t->desc.MipLevels || desc->Height>>t->desc.MipLevels; t->desc.MipLevels++);
	t->state = D3D12_RESOURCE_STATE_COPY_DEST;
	t->pitch = 0;

	if(desc->Usage == D3D11_USAGE_STAGING){
		GpuUpload up;
		t->pitch = ALIGN(desc->Width*getFormatSize(desc->Format, &blocks), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
		hr = createUpload((UINT64)t->pitch*desc->Height, D3D12_HEAP_TYPE_READBACK, &up);
		t->resource = SUCCEEDED(hr) ? up.buffer : NULL;
	}else{
		D3D12_RESOURCE_DESC desc12;
		D3D12_HEAP_PROPERTIES props;
		D3D12_CLEAR_VALUE clear;
		bool target = !!(desc->BindFlags & D3D11_BIND_RENDER_TARGET);
		bool depth = !!(desc->BindFlags & D3D11_BIND_DEPTH_STENCIL);
		memset(&desc12, 0, sizeof(desc12));
		desc12.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc12.Width = desc->Width;
		desc12.Height = desc->Height;
		desc12.DepthOrArraySize = 1;
		desc12.MipLevels = t->desc.MipLevels;
		desc12.Format = desc->Format;
		desc12.SampleDesc.Count = desc->SampleDesc.Count;
		if(target)
			desc12.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		if(depth){
			desc12.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
			t->state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
			memset(&clear, 0, sizeof(clear));
			clear.Format = desc->Format;
			clear.DepthStencil.Depth = 1.0f;
		}

		hr = E_FAIL;
		if(desc->BindFlags & D3D11_BIND_UNORDERED_ACCESS)
			desc12.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		else if(!target && !depth){
			// Small textures can be put closer together
			desc12.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
			D3D12_RESOURCE_ALLOCATION_INFO info;
			info.Alignment = 0;
			if((UINT64)desc->Width*desc->Height <= 256*256)
				info = d3d->GetResourceAllocationInfo(0, 1, &desc12);
			if(info.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT){
				desc12.Alignment = 0;
				info = d3d->GetResourceAllocationInfo(0, 1, &desc12);
			}
			if(info.SizeInBytes <= TEXTUREPAGE/4 && info.Alignment <= TEXTUREPAGE/4 &&
			   allocate(false, info.SizeInBytes, info.Alignment, &t->memory)){
				hr = d3d->CreatePlacedResource(t->memory.page->heap, t->memory.offset, &desc12, t->state, NULL,
					__uuidof(ID3D12Resource), (void**)&t->resource);
				if(SUCCEEDED(hr)){
					// Something else was there before
					D3D12_RESOURCE_BARRIER b;
					memset(&b, 0, sizeof(b));
					b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
					b.Aliasing.pResourceAfter = t->resource;
					getUploadList()->ResourceBarrier(1, &b);
				}else{
					t->resource = NULL;
					free(t->memory);
					t->memory = noMemory;
				}
			}
			desc12.Alignment = 0;
		}
		if(FAILED(hr)){
			fillHeapProperties(&props, D3D12_HEAP_TYPE_DEFAULT);
			hr = d3d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc12, t->state, depth && desc->Format != DXGI_FORMAT_R24G8_TYPELESS ? &clear : NULL,
				__uuidof(ID3D12Resource), (void**)&t->resource);
			if(FAILED(hr))
				t->resource = NULL;
		}
	}
	if(FAILED(hr)){
		t->Release();
		return hr;
	}
	if(init)
		for(i = 0; i < t->desc.MipLevels; i++)
			UpdateSubresource(t, i, NULL, init[i].pSysMem, init[i].SysMemPitch, 0);
	*out = t;
	return S_OK;
}

template<typename T> static T*
newView(GpuDevice *device, GpuDescriptors *heap, GpuTexture *texture, DXGI_FORMAT format)
{
	T *view = new T;
	if(!device->allocDescriptor(heap, view)){
		// there's nothing to give back
		static GpuDescriptors none;
		view->heap = &none;
		view->texture = NULL;
		view->Release();
		return NULL;
	}
	view->texture = texture;
	if(texture)
		texture->AddRef();
	view->format = format;
	return view;
}

HRESULT
GpuDevice::CreateShaderResourceView(GpuTexture *texture, const D3D11_SHADER_RESOURCE_VIEW_DESC *d, GpuTextureView **out)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC desc;
	GpuTextureView *view = newView<GpuTextureView>(this, &textureViews, texture, d ? d->Format : texture->desc.Format);
	*out = view;
	if(view == NULL)
		return E_OUTOFMEMORY;
	memset(&desc, 0, sizeof(desc));
	desc.Format = view->format;
	desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	desc.Texture2D.MipLevels = texture->desc.MipLevels;
	d3d->CreateShaderResourceView(texture->resource, &desc, view->handle);
	return S_OK;
}

HRESULT
GpuDevice::CreateRenderTargetView(GpuTexture *texture, const D3D11_RENDER_TARGET_VIEW_DESC *d, GpuTargetView **out)
{
	D3D12_RENDER_TARGET_VIEW_DESC desc;
	GpuTargetView *view = newView<GpuTargetView>(this, &targetViews, texture, texture->desc.Format);
	*out = view;
	if(view == NULL)
		return E_OUTOFMEMORY;
	memset(&desc, 0, sizeof(desc));
	desc.Format = view->format;
	desc.ViewDimension = texture->desc.SampleDesc.Count > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
	if(texture->desc.SampleDesc.Count <= 1 && d)
		desc.Texture2D.MipSlice = d->Texture2D.MipSlice;
	d3d->CreateRenderTargetView(texture->resource, &desc, view->handle);
	return S_OK;
}

HRESULT
GpuDevice::CreateDepthStencilView(GpuTexture *texture, const void*, GpuDepthView **out)
{
	D3D12_DEPTH_STENCIL_VIEW_DESC desc;
	GpuDepthView *view = newView<GpuDepthView>(this, &depthViews, texture, texture->desc.Format);
	*out = view;
	if(view == NULL)
		return E_OUTOFMEMORY;
	memset(&desc, 0, sizeof(desc));
	desc.Format = view->format;
	desc.ViewDimension = texture->desc.SampleDesc.Count > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
	d3d->CreateDepthStencilView(texture->resource, &desc, view->handle);
	return S_OK;
}

HRESULT
GpuDevice::CreateSamplerState(const D3D11_SAMPLER_DESC *d, GpuSampler **out)
{
	D3D12_SAMPLER_DESC desc;
	GpuSampler *s = newView<GpuSampler>(this, &samplers, NULL, DXGI_FORMAT_UNKNOWN);
	*out = s;
	if(s == NULL)
		return E_OUTOFMEMORY;
	// The numbers are the same
	memset(&desc, 0, sizeof(desc));
	desc.Filter = (D3D12_FILTER)d->Filter;
	desc.AddressU = (D3D12_TEXTURE_ADDRESS_MODE)d->AddressU;
	desc.AddressV = (D3D12_TEXTURE_ADDRESS_MODE)d->AddressV;
	desc.AddressW = (D3D12_TEXTURE_ADDRESS_MODE)d->AddressW;
	desc.MipLODBias = d->MipLODBias;
	desc.MaxAnisotropy = d->MaxAnisotropy;
	desc.ComparisonFunc = (D3D12_COMPARISON_FUNC)d->ComparisonFunc;
	memcpy(desc.BorderColor, d->BorderColor, sizeof(desc.BorderColor));
	desc.MinLOD = d->MinLOD;
	desc.MaxLOD = d->MaxLOD;
	d3d->CreateSampler(&desc, s->handle);
	return S_OK;
}

template<typename T> static HRESULT
createShader(const void *code, SIZE_T size, T **out)
{
	T *s = new T;
	s->code = malloc(size);
	s->size = size;
	if(s->code == NULL){
		s->Release();
		*out = NULL;
		return E_OUTOFMEMORY;
	}
	memcpy(s->code, code, size);
	*out = s;
	return S_OK;
}

HRESULT
GpuDevice::CreateVertexShader(const void *code, SIZE_T size, const void*, GpuVertexShader **shader)
{
	return createShader(code, size, shader);
}

HRESULT
GpuDevice::CreatePixelShader(const void *code, SIZE_T size, const void*, GpuPixelShader **shader)
{
	return createShader(code, size, shader);
}

HRESULT
GpuDevice::CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *desc, UINT num, const void*, SIZE_T, GpuInputLayout **out)
{
	*out = NULL;
	if(num > GpuInputLayout::MAXELEMENTS)
		return E_INVALIDARG;
	GpuInputLayout *l = new GpuInputLayout;
	memset(l->elements, 0, sizeof(l->elements));
	l->num = num;
	for(UINT i = 0; i < num; i++){
		l->elements[i].SemanticName = desc[i].SemanticName;
		l->elements[i].SemanticIndex = desc[i].SemanticIndex;
		l->elements[i].Format = desc[i].Format;
		l->elements[i].InputSlot = desc[i].InputSlot;
		l->elements[i].AlignedByteOffset = desc[i].AlignedByteOffset;
		l->elements[i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
	}
	*out = l;
	return S_OK;
}

template<typename T, typename D> static HRESULT
createState(const D *desc, T **out)
{
	T *s = new T;
	s->desc = *desc;
	*out = s;
	return S_OK;
}

HRESULT GpuDevice::CreateBlendState(const D3D11_BLEND_DESC *desc, GpuBlendState **state) { return createState(desc, state); }
HRESULT GpuDevice::CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *desc, GpuDepthState **state) { return createState(desc, state); }
HRESULT GpuDevice::CreateRasterizerState(const D3D11_RASTERIZER_DESC *desc, GpuRasterizerState **state) { return createState(desc, state); }

HRESULT
GpuDevice::CheckMultisampleQualityLevels(DXGI_FORMAT format, UINT samples, UINT *levels)
{
	D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS data;
	memset(&data, 0, sizeof(data));
	data.Format = format;
	data.SampleCount = samples;
	HRESULT hr = d3d->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &data, sizeof(data));
	*levels = SUCCEEDED(hr) ? data.NumQualityLevels : 0;
	return hr;
}

//
// Copying
//

void
GpuDevice::barrier(ID3D12GraphicsCommandList *l, ID3D12Resource *resource, UINT level, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER b;
	memset(&b, 0, sizeof(b));
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = resource;
	b.Transition.Subresource = level;
	b.Transition.StateBefore = before;
	b.Transition.StateAfter = after;
	l->ResourceBarrier(1, &b);
}

// Has to be called for everything that is used, also because of the serial
void
GpuDevice::transition(GpuTexture *t, D3D12_RESOURCE_STATES state)
{
	t->serial = serial;
	if(t->state == state || t->desc.Usage == D3D11_USAGE_STAGING)
		return;
	barrier(list, t->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, t->state, state);
	t->state = state;
}

bool
GpuDevice::useOutside(GpuTexture *t, bool write)
{
	if(write && !(t->desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS))
		return false;
	transition(t, write ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	return true;
}

HRESULT
GpuDevice::Map(GpuResource *resource, UINT, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE *map)
{
	memset(map, 0, sizeof(*map));
	if(!resource->isBuffer){
		GpuTexture *t = (GpuTexture*)resource;
		if(t->desc.Usage != D3D11_USAGE_STAGING || type != D3D11_MAP_READ)
			return E_INVALIDARG;
		if(t->serial == serial)
			submit();
		wait(t->serial);
		map->RowPitch = t->pitch;
		return t->resource->Map(0, NULL, &map->pData);
	}

	GpuBuffer *b = (GpuBuffer*)resource;
	if(b->shadow){
		map->pData = b->shadow;
		return S_OK;
	}
	if(b->uploads.num == 0)
		return E_INVALIDARG;
	if(type == D3D11_MAP_WRITE_DISCARD && !isDone(b->uploads[b->uploads.num-1].serial)){
		GpuUpload up;
		UINT i;
		for(i = 0; i < b->uploads.num && !isDone(b->uploads[i].serial); i++);
		if(i < b->uploads.num){
			up = b->uploads[i];
			b->uploads.remove(i);
		}else{
			HRESULT hr = createUpload(b->desc.ByteWidth, D3D12_HEAP_TYPE_UPLOAD, &up);
			if(FAILED(hr))
				return hr;
		}
		b->uploads.add(up);
		b->address = up.address;
		vertexDirty = indexDirty = true;
	}
	map->pData = b->uploads[b->uploads.num-1].data;
	return S_OK;
}

void
GpuDevice::Unmap(GpuResource *resource, UINT)
{
	if(resource->isBuffer){
		GpuBuffer *b = (GpuBuffer*)resource;
		if(b->shadow)
			b->serial = 0;	// has to be sent again
	}else{
		D3D12_RANGE none = { 0, 0 };
		resource->resource->Unmap(0, &none);
	}
}

void
GpuDevice::UpdateSubresource(GpuResource *resource, UINT level, const D3D11_BOX *box, const void *data, UINT pitch, UINT)
{
	GpuUpload *page;
	UINT64 offset;

	// What was drawn already needs the old contents, and uploads come before that
	if(resource->serial == serial)
		submit();

	if(resource->isBuffer){
		GpuBuffer *b = (GpuBuffer*)resource;
		UINT start = box ? box->left : 0;
		UINT size = (box ? box->right : b->desc.ByteWidth) - start;
		if(!upload(size, 16, &page, &offset))
			return;
		memcpy(page->data + offset, data, size);
		ID3D12Resource *dst = b->memory.page ? b->memory.page->buffer : b->resource;
		// These always go back to the common state, which can become all others by itself
		getUploadList()->CopyBufferRegion(dst, b->memory.offset + start, page->buffer, offset, size);
		uploaded += size;
	}else{
		GpuTexture *t = (GpuTexture*)resource;
		bool blocks;
		UINT size = getFormatSize(t->desc.Format, &blocks);
		UINT width = levelSize(t->desc.Width, level);
		UINT height = levelSize(t->desc.Height, level);
		UINT rows = height;
		UINT rowSize = width*size;
		if(blocks){
			width = ALIGN(width, 4);
			height = ALIGN(height, 4);
			rows = height/4;
			rowSize = width/4*size;
		}
		UINT rowPitch = ALIGN(rowSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
		if(!upload((UINT64)rowPitch*rows, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &page, &offset))
			return;
		for(UINT y = 0; y < rows; y++)
			memcpy(page->data + offset + y*rowPitch, (const BYTE*)data + y*pitch, rowSize);

		D3D12_TEXTURE_COPY_LOCATION dst, src;
		memset(&dst, 0, sizeof(dst));
		memset(&src, 0, sizeof(src));
		dst.pResource = t->resource;
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst.SubresourceIndex = level;
		src.pResource = page->buffer;
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = offset;
		src.PlacedFootprint.Footprint.Format = t->desc.Format;
		src.PlacedFootprint.Footprint.Width = width;
		src.PlacedFootprint.Footprint.Height = height;
		src.PlacedFootprint.Footprint.Depth = 1;
		src.PlacedFootprint.Footprint.RowPitch = rowPitch;
		ID3D12GraphicsCommandList *l = getUploadList();
		if(t->state != D3D12_RESOURCE_STATE_COPY_DEST)
			barrier(l, t->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, t->state, D3D12_RESOURCE_STATE_COPY_DEST);
		t->state = D3D12_RESOURCE_STATE_COPY_DEST;	// the first draw changes it, there can be more levels
		l->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
		uploaded += (UINT64)rowPitch*rows;
	}
	if(uploaded > MAXUPLOADS)
		submit();	// loading, don't use too much memory
}

void
GpuDevice::copy(GpuTexture *dst, UINT dstLevel, UINT x, UINT y, GpuTexture *src, UINT srcLevel, const D3D11_BOX *box)
{
	D3D12_TEXTURE_COPY_LOCATION d, s;
	D3D12_BOX box12;
	memset(&d, 0, sizeof(d));
	memset(&s, 0, sizeof(s));
	transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE);
	transition(dst, D3D12_RESOURCE_STATE_COPY_DEST);
	s.pResource = src->resource;
	s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	s.SubresourceIndex = srcLevel;
	d.pResource = dst->resource;
	if(dst->desc.Usage == D3D11_USAGE_STAGING){
		d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		d.PlacedFootprint.Footprint.Format = dst->desc.Format;
		d.PlacedFootprint.Footprint.Width = dst->desc.Width;
		d.PlacedFootprint.Footprint.Height = dst->desc.Height;
		d.PlacedFootprint.Footprint.Depth = 1;
		d.PlacedFootprint.Footprint.RowPitch = dst->pitch;
	}else{
		d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		d.SubresourceIndex = dstLevel;
	}
	if(box){
		box12.left = box->left;
		box12.top = box->top;
		box12.front = 0;
		box12.right = box->right;
		box12.bottom = box->bottom;
		box12.back = 1;
	}
	list->CopyTextureRegion(&d, x, y, 0, &s, box ? &box12 : NULL);
}

void
GpuDevice::CopyResource(GpuTexture *dst, GpuTexture *src)
{
	if(dst->desc.Usage == D3D11_USAGE_STAGING){
		copy(dst, 0, 0, 0, src, 0, NULL);
		return;
	}
	transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE);
	transition(dst, D3D12_RESOURCE_STATE_COPY_DEST);
	list->CopyResource(dst->resource, src->resource);
}

void
GpuDevice::CopySubresourceRegion(GpuResource *dst, UINT dstLevel, UINT x, UINT y, UINT, GpuResource *src, UINT srcLevel, const D3D11_BOX *box)
{
	copy((GpuTexture*)dst, dstLevel, x, y, (GpuTexture*)src, srcLevel, box);
}

void
GpuDevice::ResolveSubresource(GpuTexture *dst, UINT dstLevel, GpuTexture *src, UINT srcLevel, DXGI_FORMAT format)
{
	transition(src, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
	transition(dst, D3D12_RESOURCE_STATE_RESOLVE_DEST);
	list->ResolveSubresource(dst->resource, dstLevel, src->resource, srcLevel, format);
}

void
GpuDevice::ClearRenderTargetView(GpuTargetView *view, const float *color)
{
	transition(view->texture, D3D12_RESOURCE_STATE_RENDER_TARGET);
	list->ClearRenderTargetView(view->handle, color, 0, NULL);
}

void
GpuDevice::ClearDepthStencilView(GpuDepthView *view, UINT flags, float z, UINT8 stencil)
{
	transition(view->texture, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	// The numbers are the same
	list->ClearDepthStencilView(view->handle, (D3D12_CLEAR_FLAGS)flags, z, stencil, 0, NULL);
}

//
// State
//

void
GpuDevice::OMSetRenderTargets(UINT num, GpuTargetView *const *views, GpuDepthView *d)
{
	if(assign(target, num ? views[0] : (GpuTargetView*)NULL))
		targetsDirty = pipelineDirty = texturesDirty = true;
	if(assign(depthTarget, d))
		targetsDirty = pipelineDirty = true;
}

void
GpuDevice::OMSetBlendState(GpuBlendState *state, const float*, UINT)
{
	if(assign(blend, state))
		pipelineDirty = true;
}

void
GpuDevice::OMSetDepthStencilState(GpuDepthState *state, UINT ref)
{
	if(assign(depth, state))
		pipelineDirty = true;
	if(stencilRef != ref)
		stencilDirty = true;
	stencilRef = ref;
}

void
GpuDevice::RSSetState(GpuRasterizerState *state)
{
	if(assign(rasterizer, state))
		pipelineDirty = true;
}

void
GpuDevice::RSSetViewports(UINT, const D3D11_VIEWPORT *vp)
{
	viewport.TopLeftX = vp->TopLeftX;
	viewport.TopLeftY = vp->TopLeftY;
	viewport.Width = vp->Width;
	viewport.Height = vp->Height;
	viewport.MinDepth = vp->MinDepth;
	viewport.MaxDepth = vp->MaxDepth;
	viewportDirty = true;
}

void
GpuDevice::IASetInputLayout(GpuInputLayout *l)
{
	if(assign(layout, l))
		pipelineDirty = true;
}

void
GpuDevice::IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY t)
{
	if(topology != (UINT)t)
		topologyDirty = pipelineDirty = true;
	topology = t;
}

void
GpuDevice::IASetVertexBuffers(UINT start, UINT num, GpuBuffer *const *buffers, const UINT *strides, const UINT *offsets)
{
	for(UINT i = 0; i < num && start+i < NUMVERTEXBUFFERS; i++){
		assign(vertexBuffers[start+i], buffers[i]);
		vertexStrides[start+i] = strides[i];
		vertexOffsets[start+i] = offsets[i];
	}
	vertexDirty = true;
}

void
GpuDevice::IASetIndexBuffer(GpuBuffer *buffer, DXGI_FORMAT, UINT offset)
{
	assign(indexBuffer, buffer);
	indexOffset = offset;
	indexDirty = true;
}

void
GpuDevice::VSSetShader(GpuVertexShader *shader, const void*, UINT)
{
	if(assign(vs, shader))
		pipelineDirty = true;
}

void
GpuDevice::PSSetShader(GpuPixelShader *shader, const void*, UINT)
{
	if(assign(ps, shader))
		pipelineDirty = true;
}

void
GpuDevice::VSSetConstantBuffers(UINT start, UINT num, GpuBuffer *const *buffers)
{
	for(UINT i = 0; i < num && start+i < 2; i++)
		assign(constants[VSCONSTANTS+start+i], buffers[i]);
}

void
GpuDevice::PSSetConstantBuffers(UINT start, UINT num, GpuBuffer *const *buffers)
{
	for(UINT i = 0; i < num && start+i < 2; i++)
		assign(constants[PSCONSTANTS+start+i], buffers[i]);
}

void
GpuDevice::PSSetShaderResources(UINT start, UINT num, GpuTextureView *const *views)
{
	for(UINT i = 0; i < num && start+i < NUMTEXTURES; i++)
		if(assign(textures[start+i], views[i]))
			texturesDirty = true;
}

void
GpuDevice::PSSetSamplers(UINT start, UINT num, GpuSampler *const *states)
{
	for(UINT i = 0; i < num && start+i < NUMTEXTURES; i++)
		if(assign(samplerStates[start+i], states[i]))
			samplersDirty = true;
}

void
GpuDevice::ClearState(void)
{
	int i;
	safeRelease(vs);
	safeRelease(ps);
	safeRelease(layout);
	safeRelease(blend);
	safeRelease(depth);
	safeRelease(rasterizer);
	safeRelease(target);
	safeRelease(depthTarget);
	for(i = 0; i < NUMTEXTURES; i++){
		safeRelease(textures[i]);
		safeRelease(samplerStates[i]);
	}
	for(i = 0; i < NUMCONSTANTBUFFERS; i++)
		safeRelease(constants[i]);
	for(i = 0; i < NUMVERTEXBUFFERS; i++)
		safeRelease(vertexBuffers[i]);
	safeRelease(indexBuffer);
	targetsDirty = texturesDirty = samplersDirty = vertexDirty = indexDirty = viewportDirty = pipelineDirty = true;
}

//
// Pipelines
//

static UINT
hashPipeline(const GpuDevice::PipelineKey &key)
{
	const UINT *p = (const UINT*)&key;
	UINT hash = 2166136261u;
	for(UINT i = 0; i < sizeof(key)/sizeof(UINT); i++)
		hash = (hash ^ p[i])*16777619u;
	return hash ^ hash>>15;
}

ID3D12PipelineState*
GpuDevice::getPipeline(void)
{
	PipelineKey key;
	UINT i;
	key.vs = vs->id;
	key.ps = ps->id;
	key.layout = layout ? layout->id : 0;
	key.blend = blend->id;
	key.depth = depth->id;
	key.rasterizer = rasterizer->id;
	key.topology = topology == D3D11_PRIMITIVE_TOPOLOGY_POINTLIST ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT :
		topology <= D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE :
		D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	key.format = target->format;
	key.depthFormat = depthTarget ? depthTarget->format : DXGI_FORMAT_UNKNOWN;
	key.samples = target->texture->desc.SampleDesc.Count;

	if(numPipelines*2 >= maxPipelines){
		Pipeline *old = pipelines;
		UINT oldMax = maxPipelines;
		maxPipelines = oldMax ? oldMax*2 : 1024;
		pipelines = (Pipeline*)calloc(maxPipelines, sizeof(Pipeline));
		if(pipelines == NULL)
			abort();
		for(i = 0; i < oldMax; i++)
			if(old[i].used){
				UINT n = hashPipeline(old[i].key) & (maxPipelines-1);
				while(pipelines[n].used)
					n = (n+1) & (maxPipelines-1);
				pipelines[n] = old[i];
			}
		::free(old);
	}
	i = hashPipeline(key) & (maxPipelines-1);
	for(; pipelines[i].used; i = (i+1) & (maxPipelines-1))
		if(memcmp(&pipelines[i].key, &key, sizeof(key)) == 0)
			return pipelines[i].state;
	pipelines[i].key = key;
	createPipeline(key, &pipelines[i].state);
	pipelines[i].used = true;	// also if it didn't work, it won't the next time either
	numPipelines++;
	return pipelines[i].state;
}

HRESULT
GpuDevice::createPipeline(const PipelineKey &key, ID3D12PipelineState **state)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
	memset(&desc, 0, sizeof(desc));
	desc.pRootSignature = rootSignature;
	desc.VS.pShaderBytecode = vs->code;
	desc.VS.BytecodeLength = vs->size;
	desc.PS.pShaderBytecode = ps->code;
	desc.PS.BytecodeLength = ps->size;

	// Everything has the same numbers as in D3D11, just not the same order
	const D3D11_RENDER_TARGET_BLEND_DESC &b = blend->desc.RenderTarget[0];
	D3D12_RENDER_TARGET_BLEND_DESC &b12 = desc.BlendState.RenderTarget[0];
	b12.BlendEnable = b.BlendEnable;
	b12.SrcBlend = (D3D12_BLEND)b.SrcBlend;
	b12.DestBlend = (D3D12_BLEND)b.DestBlend;
	b12.BlendOp = (D3D12_BLEND_OP)b.BlendOp;
	b12.SrcBlendAlpha = (D3D12_BLEND)b.SrcBlendAlpha;
	b12.DestBlendAlpha = (D3D12_BLEND)b.DestBlendAlpha;
	b12.BlendOpAlpha = (D3D12_BLEND_OP)b.BlendOpAlpha;
	b12.LogicOp = D3D12_LOGIC_OP_NOOP;
	b12.RenderTargetWriteMask = b.RenderTargetWriteMask;
	desc.SampleMask = 0xFFFFFFFF;

	const D3D11_RASTERIZER_DESC &r = rasterizer->desc;
	desc.RasterizerState.FillMode = (D3D12_FILL_MODE)r.FillMode;
	desc.RasterizerState.CullMode = (D3D12_CULL_MODE)r.CullMode;
	desc.RasterizerState.FrontCounterClockwise = r.FrontCounterClockwise;
	desc.RasterizerState.DepthClipEnable = r.DepthClipEnable;
	desc.RasterizerState.MultisampleEnable = r.MultisampleEnable;

	const D3D11_DEPTH_STENCIL_DESC &d = depth->desc;
	D3D12_DEPTH_STENCIL_DESC &d12 = desc.DepthStencilState;
	d12.DepthEnable = d.DepthEnable && depthTarget;
	d12.DepthWriteMask = (D3D12_DEPTH_WRITE_MASK)d.DepthWriteMask;
	d12.DepthFunc = (D3D12_COMPARISON_FUNC)d.DepthFunc;
	d12.StencilEnable = d.StencilEnable && depthTarget;
	d12.StencilReadMask = d.StencilReadMask;
	d12.StencilWriteMask = d.StencilWriteMask;
	d12.FrontFace.StencilFailOp = (D3D12_STENCIL_OP)d.FrontFace.StencilFailOp;
	d12.FrontFace.StencilDepthFailOp = (D3D12_STENCIL_OP)d.FrontFace.StencilDepthFailOp;
	d12.FrontFace.StencilPassOp = (D3D12_STENCIL_OP)d.FrontFace.StencilPassOp;
	d12.FrontFace.StencilFunc = (D3D12_COMPARISON_FUNC)d.FrontFace.StencilFunc;
	d12.BackFace.StencilFailOp = (D3D12_STENCIL_OP)d.BackFace.StencilFailOp;
	d12.BackFace.StencilDepthFailOp = (D3D12_STENCIL_OP)d.BackFace.StencilDepthFailOp;
	d12.BackFace.StencilPassOp = (D3D12_STENCIL_OP)d.BackFace.StencilPassOp;
	d12.BackFace.StencilFunc = (D3D12_COMPARISON_FUNC)d.BackFace.StencilFunc;

	if(layout){
		desc.InputLayout.pInputElementDescs = layout->elements;
		desc.InputLayout.NumElements = layout->num;
	}
	desc.PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)key.topology;
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = (DXGI_FORMAT)key.format;
	desc.DSVFormat = (DXGI_FORMAT)key.depthFormat;
	desc.SampleDesc.Count = key.samples;
	HRESULT hr = d3d->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState), (void**)state);
	if(FAILED(hr)){
		*state = NULL;
		fprintf(stderr, "D3D12: CreateGraphicsPipelineState failed (0x%08lX)\n", (unsigned long)hr);
	}
	return hr;
}

//
// Drawing
//

D3D12_GPU_DESCRIPTOR_HANDLE
GpuDevice::getTextureTable(const D3D12_CPU_DESCRIPTOR_HANDLE *handles)
{
	UINT n = (UINT)(tableHead++ % NUMTABLES);
	SIZE_T offset = (SIZE_T)n*NUMTEXTURES*tableIncrement;
	static const UINT ones[NUMTEXTURES] = { 1, 1, 1, 1, 1, 1, 1, 1 };
	const UINT num = NUMTEXTURES;
	D3D12_CPU_DESCRIPTOR_HANDLE dst = tableHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_GPU_DESCRIPTOR_HANDLE table = tableHeap->GetGPUDescriptorHandleForHeapStart();
	dst.ptr += offset;
	table.ptr += offset;
	d3d->CopyDescriptors(1, &dst, &num, NUMTEXTURES, handles, ones, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	return table;
}

// There are only few combinations, so they stay
bool
GpuDevice::getSamplerTable(D3D12_GPU_DESCRIPTOR_HANDLE *table)
{
	SamplerTable t;
	UINT i, n;
	for(i = 0; i < NUMTEXTURES; i++){
		if(samplerStates[i] == NULL)
			return false;
		t.ids[i] = samplerStates[i]->id;
	}
	for(n = 0; n < samplerTables.num; n++)
		if(memcmp(&samplerTables[n], &t, sizeof(t)) == 0)
			break;
	if(n == samplerTables.num){
		if(n == NUMSAMPLERTABLES){
			waitIdle();
			samplerTables.num = n = 0;
		}
		samplerTables.add(t);
		D3D12_CPU_DESCRIPTOR_HANDLE dst = samplerHeap->GetCPUDescriptorHandleForHeapStart();
		dst.ptr += (SIZE_T)n*NUMTEXTURES*samplers.increment;
		for(i = 0; i < NUMTEXTURES; i++){
			d3d->CopyDescriptorsSimple(1, dst, samplerStates[i]->handle, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
			dst.ptr += samplers.increment;
		}
	}
	*table = samplerHeap->GetGPUDescriptorHandleForHeapStart();
	table->ptr += (UINT64)n*NUMTEXTURES*samplers.increment;
	return true;
}

// Tell the command list everything it doesn't know yet
bool
GpuDevice::prepare(void)
{
	D3D12_GPU_DESCRIPTOR_HANDLE samplerTable;
	int i;

	if(target == NULL || vs == NULL || ps == NULL || blend == NULL || depth == NULL || rasterizer == NULL)
		return false;

	// These can start a new command list, so they come first
	if(tableHead - tableTail >= NUMTABLES-1){
		submit();
		while(tableHead - tableTail >= NUMTABLES-1){
			wait(tableUses[0].serial);
			collect();
		}
	}
	bool haveSamplers = samplersDirty && getSamplerTable(&samplerTable);

	transition(target->texture, D3D12_RESOURCE_STATE_RENDER_TARGET);
	if(depthTarget)
		transition(depthTarget->texture, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	for(i = 0; i < NUMTEXTURES; i++)
		if(textures[i] && textures[i]->texture != target->texture)	// can't be both, D3D11 reads 0 then
			transition(textures[i]->texture, SHADERTEXTURE);

	if(pipelineDirty){
		ID3D12PipelineState *pipeline = getPipeline();
		if(pipeline == NULL)
			return false;
		if(pipelineSent != pipeline)
			list->SetPipelineState(pipeline);
		pipelineSent = pipeline;
		pipelineDirty = false;
	}
	if(targetsDirty){
		list->OMSetRenderTargets(1, &target->handle, FALSE, depthTarget ? &depthTarget->handle : NULL);
		targetsDirty = false;
	}
	if(viewportDirty){
		list->RSSetViewports(1, &viewport);
		viewportDirty = false;
	}
	if(topologyDirty){
		list->IASetPrimitiveTopology((D3D12_PRIMITIVE_TOPOLOGY)topology);
		topologyDirty = false;
	}
	if(stencilDirty){
		list->OMSetStencilRef(stencilRef);
		stencilDirty = false;
	}
	if(texturesDirty){
		D3D12_CPU_DESCRIPTOR_HANDLE handles[NUMTEXTURES];
		for(i = 0; i < NUMTEXTURES; i++)
			handles[i] = textures[i] && textures[i]->texture != target->texture ? textures[i]->handle : noTexture->handle;
		list->SetGraphicsRootDescriptorTable(TEXTURETABLE, getTextureTable(handles));
		texturesDirty = false;
	}
	if(haveSamplers){
		list->SetGraphicsRootDescriptorTable(SAMPLERTABLE, samplerTable);
		samplersDirty = false;
	}

	for(i = 0; i < NUMCONSTANTBUFFERS; i++){
		GpuBuffer *b = constants[i] ? constants[i] : zeroConstants;
		if(b->serial != serial){
			GpuUpload *page;
			UINT64 offset;
			if(!upload(b->used, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, &page, &offset))
				return false;
			memcpy(page->data + offset, b->shadow, b->used);
			b->address = page->address + offset;
			b->serial = serial;
		}
		if(constantsSent[i] != b->address){
			list->SetGraphicsRootConstantBufferView(i, b->address);
			constantsSent[i] = b->address;
		}
	}

	for(i = 0; i < NUMVERTEXBUFFERS; i++)
		if(vertexBuffers[i]){
			vertexBuffers[i]->serial = serial;
			if(vertexBuffers[i]->uploads.num)
				vertexBuffers[i]->uploads[vertexBuffers[i]->uploads.num-1].serial = serial;
		}
	if(vertexDirty){
		D3D12_VERTEX_BUFFER_VIEW views[NUMVERTEXBUFFERS];
		memset(views, 0, sizeof(views));
		for(i = 0; i < NUMVERTEXBUFFERS; i++){
			GpuBuffer *b = vertexBuffers[i];
			if(b == NULL || vertexOffsets[i] >= b->desc.ByteWidth)
				continue;
			views[i].BufferLocation = b->address + vertexOffsets[i];
			views[i].SizeInBytes = b->desc.ByteWidth - vertexOffsets[i];
			views[i].StrideInBytes = vertexStrides[i];
		}
		list->IASetVertexBuffers(0, NUMVERTEXBUFFERS, views);
		vertexDirty = false;
	}
	return true;
}

void
GpuDevice::Draw(UINT num, UINT start)
{
	if(prepare())
		list->DrawInstanced(num, 1, start, 0);
}

void
GpuDevice::DrawIndexed(UINT num, UINT start, INT base)
{
	if(indexBuffer == NULL || indexOffset >= indexBuffer->desc.ByteWidth || !prepare())
		return;
	indexBuffer->serial = serial;
	if(indexBuffer->uploads.num)
		indexBuffer->uploads[indexBuffer->uploads.num-1].serial = serial;
	if(indexDirty){
		D3D12_INDEX_BUFFER_VIEW view;
		view.BufferLocation = indexBuffer->address + indexOffset;
		view.SizeInBytes = indexBuffer->desc.ByteWidth - indexOffset;
		view.Format = DXGI_FORMAT_R16_UINT;
		list->IASetIndexBuffer(&view);
		indexDirty = false;
	}
	list->DrawIndexedInstanced(num, 1, start, base, 0);
}

void
GpuDevice::GenerateMips(GpuTextureView *view)
{
	GpuTexture *t = view->texture;
	UINT i, j;

	if(!(t->desc.BindFlags & D3D11_BIND_RENDER_TARGET))
		return;
	if(tableHead - tableTail >= NUMTABLES-20)
		waitIdle();

	transition(t, SHADERTEXTURE);
	for(i = 1; i < t->desc.MipLevels; i++){
		D3D11_RENDER_TARGET_VIEW_DESC targetDesc;
		D3D12_SHADER_RESOURCE_VIEW_DESC desc;
		D3D12_CPU_DESCRIPTOR_HANDLE handles[NUMTEXTURES];
		GpuTargetView *level;
		GpuUpload *page;
		UINT64 zeros, size;

		memset(&targetDesc, 0, sizeof(targetDesc));
		targetDesc.Texture2D.MipSlice = i;
		if(FAILED(CreateRenderTargetView(t, &targetDesc, &level)))
			break;
		GpuTextureView *source = newView<GpuTextureView>(this, &textureViews, t, t->desc.Format);
		if(source == NULL || !upload(256, 256, &page, &zeros)){
			safeRelease(source);
			level->Release();
			break;
		}
		memset(page->data + zeros, 0, 256);
		D3D12_GPU_VIRTUAL_ADDRESS zeroAddress = page->address + zeros;
		if(!upload(256, 256, &page, &size)){
			source->Release();
			level->Release();
			break;
		}
		float *data = (float*)(page->data + size);
		data[0] = levelSize(t->desc.Width, i-1);
		data[1] = levelSize(t->desc.Height, i-1);
		data[2] = data[3] = 0.0f;

		memset(&desc, 0, sizeof(desc));
		desc.Format = t->desc.Format;
		desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		desc.Texture2D.MostDetailedMip = i-1;
		desc.Texture2D.MipLevels = 1;
		d3d->CreateShaderResourceView(t->resource, &desc, source->handle);
		for(j = 0; j < NUMTEXTURES; j++)
			handles[j] = source->handle;

		// Only for the pipeline, so nothing is referenced
		GpuVertexShader *oldVS = vs;
		GpuPixelShader *oldPS = ps;
		GpuInputLayout *oldLayout = layout;
		GpuBlendState *oldBlend = blend;
		GpuDepthState *oldDepth = depth;
		GpuRasterizerState *oldRasterizer = rasterizer;
		GpuTargetView *oldTarget = target;
		GpuDepthView *oldDepthTarget = depthTarget;
		UINT oldTopology = topology;
		vs = mipVS;
		ps = mipPS;
		layout = NULL;
		blend = mipBlend;
		depth = mipDepth;
		rasterizer = mipRasterizer;
		target = level;
		depthTarget = NULL;
		topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		ID3D12PipelineState *pipeline = getPipeline();
		vs = oldVS;
		ps = oldPS;
		layout = oldLayout;
		blend = oldBlend;
		depth = oldDepth;
		rasterizer = oldRasterizer;
		target = oldTarget;
		depthTarget = oldDepthTarget;
		topology = oldTopology;

		if(pipeline){
			D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)levelSize(t->desc.Width, i), (float)levelSize(t->desc.Height, i), 0.0f, 1.0f };
			barrier(list, t->resource, i, SHADERTEXTURE, D3D12_RESOURCE_STATE_RENDER_TARGET);
			list->SetPipelineState(pipeline);
			list->OMSetRenderTargets(1, &level->handle, FALSE, NULL);
			list->RSSetViewports(1, &vp);
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			list->SetGraphicsRootDescriptorTable(TEXTURETABLE, getTextureTable(handles));
			list->SetGraphicsRootConstantBufferView(VSCONSTANTS, zeroAddress);
			list->SetGraphicsRootConstantBufferView(PSCONSTANTS, page->address + size);
			list->DrawInstanced(3, 1, 0, 0);
			barrier(list, t->resource, i, D3D12_RESOURCE_STATE_RENDER_TARGET, SHADERTEXTURE);
		}
		source->Release();
		level->Release();
	}
	targetsDirty = viewportDirty = topologyDirty = texturesDirty = pipelineDirty = true;
	pipelineSent = NULL;
	memset(constantsSent, 0, sizeof(constantsSent));
}

int
GpuDevice::BeginEvent(LPCWSTR name)
{
	list->BeginEvent(0, name, (wcslen(name)+1)*sizeof(WCHAR));
	return 0;
}

int
GpuDevice::EndEvent(void)
{
	list->EndEvent();
	return 0;
}

//
// Swap chain
//

HRESULT
GpuDevice::getSwapChainBuffer(IDXGISwapChain1 *swapChain, GpuTexture **out)
{
	IDXGISwapChain3 *swapChain3;
	ID3D12Resource *resource;
	*out = NULL;
	HRESULT hr = swapChain->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&swapChain3);
	if(FAILED(hr))
		return hr;
	hr = swapChain3->GetBuffer(swapChain3->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&resource);
	if(SUCCEEDED(hr)){
		DXGI_SWAP_CHAIN_DESC1 desc;
		swapChain3->GetDesc1(&desc);
		GpuTexture *t = new GpuTexture;
		t->device = this;
		AddRef();
		t->resource = resource;
		t->memory = noMemory;
		t->serial = 0;
		t->isBuffer = false;
		memset(&t->desc, 0, sizeof(t->desc));
		t->desc.Width = desc.Width;
		t->desc.Height = desc.Height;
		t->desc.MipLevels = t->desc.ArraySize = 1;
		t->desc.Format = desc.Format;
		t->desc.SampleDesc.Count = 1;
		t->desc.BindFlags = D3D11_BIND_RENDER_TARGET;
		t->state = D3D12_RESOURCE_STATE_PRESENT;
		t->pitch = 0;
		*out = t;
	}
	swapChain3->Release();
	return hr;
}

void
GpuDevice::finishFrame(GpuTexture *buffer)
{
	transition(buffer, D3D12_RESOURCE_STATE_PRESENT);
	submit();
}

#endif
