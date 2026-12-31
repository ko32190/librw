/*
 * What d3d11device.cpp needs from D3D11, implemented with D3D12.
 *
 * The names and arguments are those of D3D11, and so is the order in which things happen.
 * What D3D11 does by itself and D3D12 doesn't is in here: memory, uploads, resource states,
 * pipelines, descriptors, and waiting for the graphics card before something is destroyed.
 */

#ifndef D3D12GPU_H
#define D3D12GPU_H

#include <d3d12.h>

template<typename T> struct GpuArray
{
	T *data;
	UINT num, size;

	GpuArray(void) : data(NULL), num(0), size(0) {}
	~GpuArray(void) { free(data); }
	T &operator[](UINT i) { return data[i]; }
	void insert(UINT i, const T &t) {
		T copy = t;
		if(num >= size){
			size = size ? size*2 : 16;
			T *d = (T*)realloc((void*)data, size*sizeof(T));
			if(d == NULL)
				abort();
			data = d;
		}
		memmove((void*)(data+i+1), (void*)(data+i), (num-i)*sizeof(T));
		data[i] = copy;
		num++;
	}
	void add(const T &t) { insert(num, t); }
	void remove(UINT i, UINT n = 1) {
		memmove((void*)(data+i), (void*)(data+i+n), (num-i-n)*sizeof(T));
		num -= n;
	}
};

struct GpuObject
{
	ULONG refs;
	UINT id;	// never used again, unlike the address

	GpuObject(void) : refs(1) { static UINT last; id = ++last; }
	virtual ~GpuObject(void) {}
	ULONG AddRef(void) { return ++refs; }
	ULONG Release(void) { ULONG r = --refs; if(r == 0) delete this; return r; }
};

// Large pieces of memory that are shared by many buffers or textures.
// Every resource by itself would take at least 64kb
struct GpuPage
{
	struct Range { UINT64 offset, size; };
	ID3D12Heap *heap;		// for textures
	ID3D12Resource *buffer;		// for buffers
	UINT64 size;
	UINT64 used;
	GpuArray<Range> free;		// sorted
	GpuPage *next;
};

struct GpuMemory
{
	GpuPage *page;	// NULL if it has its own
	UINT64 offset, size;
};

// Memory the CPU writes
struct GpuUpload
{
	ID3D12Resource *buffer;
	BYTE *data;
	D3D12_GPU_VIRTUAL_ADDRESS address;
	UINT64 size;
	UINT64 used;
	UINT64 serial;	// last submission that uses it
};

// Descriptors only the CPU sees. They're copied when they're used, so they can be freed at any time
struct GpuDescriptors
{
	enum { PAGESIZE = 256 };
	D3D12_DESCRIPTOR_HEAP_TYPE type;
	UINT increment;
	GpuArray<ID3D12DescriptorHeap*> heaps;
	GpuArray<D3D12_CPU_DESCRIPTOR_HANDLE> free;
};

struct GpuResource : public GpuObject
{
	GpuDevice *device;
	ID3D12Resource *resource;
	GpuMemory memory;
	UINT64 serial;		// last submission that uses it
	bool isBuffer;

	virtual ~GpuResource(void);
};

struct GpuBuffer : public GpuResource
{
	D3D11_BUFFER_DESC desc;
	D3D12_GPU_VIRTUAL_ADDRESS address;
	GpuArray<GpuUpload> uploads;	// for dynamic vertex and index buffers. Always the last one is used
	BYTE *shadow;			// for constant buffers
	UINT used;			// bytes of it that shaders need

	virtual ~GpuBuffer(void);
};

struct GpuTexture : public GpuResource
{
	D3D11_TEXTURE2D_DESC desc;
	D3D12_RESOURCE_STATES state;
	UINT pitch;		// staging textures are buffers

	virtual ~GpuTexture(void) {}
	void GetDesc(D3D11_TEXTURE2D_DESC *d) { *d = desc; }
};

struct GpuView : public GpuObject
{
	GpuTexture *texture;
	D3D12_CPU_DESCRIPTOR_HANDLE handle;
	GpuDescriptors *heap;
	DXGI_FORMAT format;

	virtual ~GpuView(void);
};
struct GpuTextureView : public GpuView {};
struct GpuTargetView : public GpuView {};
struct GpuDepthView : public GpuView {};

struct GpuShader : public GpuObject
{
	void *code;
	UINT size;

	virtual ~GpuShader(void) { free(code); }
};
struct GpuVertexShader : public GpuShader {};
struct GpuPixelShader : public GpuShader {};

struct GpuInputLayout : public GpuObject
{
	enum { MAXELEMENTS = 16 };
	D3D12_INPUT_ELEMENT_DESC elements[MAXELEMENTS];	// names have to be constants
	UINT num;
};
struct GpuBlendState : public GpuObject { D3D11_BLEND_DESC desc; };
struct GpuDepthState : public GpuObject { D3D11_DEPTH_STENCIL_DESC desc; };
struct GpuRasterizerState : public GpuObject { D3D11_RASTERIZER_DESC desc; };
struct GpuSampler : public GpuView {};	// without a texture

// device and context in one
struct GpuDevice : public GpuObject
{
	enum {
		NUMTEXTURES = 8,
		NUMVERTEXBUFFERS = 4,
		MAXFRAMES = 2,			// that wait for the graphics card
		NUMTABLES = 32768,		// of textures
		NUMSAMPLERTABLES = 256,
		UPLOADPAGE = 4*1024*1024,
		BUFFERPAGE = 8*1024*1024,
		TEXTUREPAGE = 32*1024*1024,
		MAXUPLOADS = 64*1024*1024	// before we don't wait for the end of the frame anymore
	};
	enum { VSCONSTANTS, VSINTCONSTANTS, PSCONSTANTS, PSALPHATEST, NUMCONSTANTBUFFERS,
		TEXTURETABLE = NUMCONSTANTBUFFERS, SAMPLERTABLE, NUMROOTPARAMETERS };

	ID3D12Device *d3d;
	ID3D12CommandQueue *queue;
	ID3D12Fence *fence;
	HANDLE event;
	UINT64 serial;			// the submission that's being recorded
	UINT64 frames[MAXFRAMES];

	// Uploads have their own list, which is executed before the other one
	ID3D12GraphicsCommandList *list, *uploadList;
	bool uploading;
	struct Allocator { ID3D12CommandAllocator *allocator; UINT64 serial; };
	GpuArray<Allocator> allocators;

	GpuArray<GpuUpload> uploadPages;	// last one is the current one
	UINT64 uploaded;			// bytes since the last submission

	GpuPage *bufferPages, *texturePages;
	GpuDescriptors textureViews, targetViews, depthViews, samplers;

	// What can be destroyed when the graphics card is done with it
	struct Dead { ID3D12Object *object; GpuMemory memory; UINT64 serial; };
	GpuArray<Dead> dead;

	// Descriptors shaders can use
	ID3D12DescriptorHeap *tableHeap, *samplerHeap;
	UINT tableIncrement;
	UINT64 tableHead, tableTail;
	struct TableUse { UINT64 head, serial; };
	GpuArray<TableUse> tableUses;
	struct SamplerTable { UINT ids[NUMTEXTURES]; };
	GpuArray<SamplerTable> samplerTables;

	ID3D12RootSignature *rootSignature;
	struct PipelineKey { UINT vs, ps, layout, blend, depth, rasterizer, topology, format, depthFormat, samples; };
	struct Pipeline { PipelineKey key; ID3D12PipelineState *state; bool used; };
	Pipeline *pipelines;	// hash table
	UINT numPipelines, maxPipelines;

	GpuBuffer *zeroConstants;
	GpuTextureView *noTexture;
	GpuVertexShader *mipVS;
	GpuPixelShader *mipPS;
	GpuBlendState *mipBlend;
	GpuDepthState *mipDepth;
	GpuRasterizerState *mipRasterizer;

	// state, everything here is referenced
	GpuVertexShader *vs;
	GpuPixelShader *ps;
	GpuInputLayout *layout;
	GpuBlendState *blend;
	GpuDepthState *depth;
	GpuRasterizerState *rasterizer;
	GpuTargetView *target;
	GpuDepthView *depthTarget;
	GpuTextureView *textures[NUMTEXTURES];
	GpuSampler *samplerStates[NUMTEXTURES];
	GpuBuffer *constants[NUMCONSTANTBUFFERS];
	GpuBuffer *vertexBuffers[NUMVERTEXBUFFERS];
	UINT vertexStrides[NUMVERTEXBUFFERS], vertexOffsets[NUMVERTEXBUFFERS];
	GpuBuffer *indexBuffer;
	UINT indexOffset;
	UINT stencilRef;
	UINT topology;
	D3D12_VIEWPORT viewport;

	// what the command list doesn't know yet
	bool targetsDirty, texturesDirty, samplersDirty, vertexDirty, indexDirty, viewportDirty, pipelineDirty;
	bool stencilDirty, topologyDirty;
	D3D12_GPU_VIRTUAL_ADDRESS constantsSent[NUMCONSTANTBUFFERS];
	ID3D12PipelineState *pipelineSent;

	virtual ~GpuDevice(void);
	static HRESULT create(IDXGIAdapter1 *adapter, bool debug, GpuDevice **device);
	HRESULT init(IDXGIAdapter1 *adapter, bool debug);
	HRESULT initMips(void);

	// Device
	HRESULT CreateBuffer(const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, GpuBuffer **buffer);
	HRESULT CreateTexture2D(const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, GpuTexture **texture);
	HRESULT CreateShaderResourceView(GpuTexture *texture, const D3D11_SHADER_RESOURCE_VIEW_DESC *desc, GpuTextureView **view);
	HRESULT CreateRenderTargetView(GpuTexture *texture, const D3D11_RENDER_TARGET_VIEW_DESC *desc, GpuTargetView **view);
	HRESULT CreateDepthStencilView(GpuTexture *texture, const void*, GpuDepthView **view);
	HRESULT CreateVertexShader(const void *code, SIZE_T size, const void*, GpuVertexShader **shader);
	HRESULT CreatePixelShader(const void *code, SIZE_T size, const void*, GpuPixelShader **shader);
	HRESULT CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *desc, UINT num, const void *code, SIZE_T size, GpuInputLayout **layout);
	HRESULT CreateBlendState(const D3D11_BLEND_DESC *desc, GpuBlendState **state);
	HRESULT CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *desc, GpuDepthState **state);
	HRESULT CreateRasterizerState(const D3D11_RASTERIZER_DESC *desc, GpuRasterizerState **state);
	HRESULT CreateSamplerState(const D3D11_SAMPLER_DESC *desc, GpuSampler **state);
	HRESULT CheckMultisampleQualityLevels(DXGI_FORMAT format, UINT samples, UINT *levels);
	D3D_FEATURE_LEVEL GetFeatureLevel(void) { return D3D_FEATURE_LEVEL_11_0; }
	HRESULT GetDeviceRemovedReason(void) { return d3d->GetDeviceRemovedReason(); }

	// Context
	HRESULT Map(GpuResource *resource, UINT level, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE *map);
	void Unmap(GpuResource *resource, UINT level);
	void UpdateSubresource(GpuResource *resource, UINT level, const D3D11_BOX *box, const void *data, UINT pitch, UINT);
	void GenerateMips(GpuTextureView *view);
	void CopyResource(GpuTexture *dst, GpuTexture *src);
	void CopySubresourceRegion(GpuResource *dst, UINT dstLevel, UINT x, UINT y, UINT z, GpuResource *src, UINT srcLevel, const D3D11_BOX *box);
	void ResolveSubresource(GpuTexture *dst, UINT dstLevel, GpuTexture *src, UINT srcLevel, DXGI_FORMAT format);
	void ClearRenderTargetView(GpuTargetView *view, const float *color);
	void ClearDepthStencilView(GpuDepthView *view, UINT flags, float depth, UINT8 stencil);
	void OMSetRenderTargets(UINT num, GpuTargetView *const *views, GpuDepthView *depth);
	void OMSetBlendState(GpuBlendState *state, const float*, UINT);
	void OMSetDepthStencilState(GpuDepthState *state, UINT ref);
	void RSSetState(GpuRasterizerState *state);
	void RSSetViewports(UINT num, const D3D11_VIEWPORT *vp);
	void IASetInputLayout(GpuInputLayout *layout);
	void IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY topology);
	void IASetVertexBuffers(UINT start, UINT num, GpuBuffer *const *buffers, const UINT *strides, const UINT *offsets);
	void IASetIndexBuffer(GpuBuffer *buffer, DXGI_FORMAT format, UINT offset);
	void VSSetShader(GpuVertexShader *shader, const void*, UINT);
	void PSSetShader(GpuPixelShader *shader, const void*, UINT);
	void VSSetConstantBuffers(UINT start, UINT num, GpuBuffer *const *buffers);
	void PSSetConstantBuffers(UINT start, UINT num, GpuBuffer *const *buffers);
	void PSSetShaderResources(UINT start, UINT num, GpuTextureView *const *views);
	void PSSetSamplers(UINT start, UINT num, GpuSampler *const *states);
	void Draw(UINT num, UINT start);
	void DrawIndexed(UINT num, UINT start, INT base);
	void ClearState(void);
	void Flush(void) { submit(); }
	int BeginEvent(LPCWSTR name);
	int EndEvent(void);

	// For the swap chain
	HRESULT getSwapChainBuffer(IDXGISwapChain1 *swapChain, GpuTexture **texture);
	void finishFrame(GpuTexture *buffer);	// before Present
	void waitForFrames(void);		// after Present
	void waitIdle(void);

	bool isDone(UINT64 s) { return fence->GetCompletedValue() >= s; }
	void wait(UINT64 s);
	void submit(void);
	void resetListState(void);
	bool useOutside(GpuTexture *texture, bool write);	// for commands that aren't ours
	ID3D12CommandAllocator *getAllocator(void);
	void beginList(void);
	ID3D12GraphicsCommandList *getUploadList(void);
	void collect(void);
	void destroyLater(ID3D12Object *object, const GpuMemory &memory);
	HRESULT createUpload(UINT64 size, D3D12_HEAP_TYPE type, GpuUpload *upload);
	bool upload(UINT64 size, UINT align, GpuUpload **page, UINT64 *offset);
	bool allocate(bool buffer, UINT64 size, UINT64 align, GpuMemory *memory);
	void free(const GpuMemory &memory);
	bool initDescriptors(GpuDescriptors *d, D3D12_DESCRIPTOR_HEAP_TYPE type);
	bool allocDescriptor(GpuDescriptors *d, GpuView *view);
	void freeDescriptors(GpuDescriptors *d);
	void transition(GpuTexture *texture, D3D12_RESOURCE_STATES state);
	void barrier(ID3D12GraphicsCommandList *l, ID3D12Resource *resource, UINT level, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
	void copy(GpuTexture *dst, UINT dstLevel, UINT x, UINT y, GpuTexture *src, UINT srcLevel, const D3D11_BOX *box);
	D3D12_GPU_DESCRIPTOR_HANDLE getTextureTable(const D3D12_CPU_DESCRIPTOR_HANDLE *handles);
	bool getSamplerTable(D3D12_GPU_DESCRIPTOR_HANDLE *table);
	ID3D12PipelineState *getPipeline(void);
	HRESULT createPipeline(const PipelineKey &key, ID3D12PipelineState **state);
	bool prepare(void);
};

#endif
