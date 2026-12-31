/*
 * The part of D3D9 that librw and its users need, implemented with D3D11.
 *
 * This is included instead of d3d9.h when RW_D3D11 is defined (in addition to RW_D3D9),
 * so everything that was written for the d3d9 platform draws with D3D11.
 * What's different:
 *  - Shaders are vs_4_0 and ps_4_0, see shaders/make_d3d11.py
 *  - There is no fixed function pipeline
 *  - The frame buffer is a texture. Present copies it to a flip model swap chain,
 *    so it can be multisampled and keeps its contents.
 *  - Exclusive full screen is a window that covers a monitor whose mode was changed. Windows
 *    can then show our buffers directly ("Hardware: Independent Flip").
 */

#ifndef RWD3D11_H
#define RWD3D11_H

#ifdef _D3D9_H_
#error "please don't include d3d9.h for the d3d11 platform"
#endif
#define _D3D9_H_

#ifndef DIRECT3D_VERSION
#define DIRECT3D_VERSION 0x0900
#endif
#include <windows.h>
#include <unknwn.h>
// just types
#include <d3d9types.h>
#include <d3d9caps.h>

#ifndef D3D_SDK_VERSION
#define D3D_SDK_VERSION 32
#endif
#ifndef D3DCREATE_HARDWARE_VERTEXPROCESSING
#define D3DCREATE_SOFTWARE_VERTEXPROCESSING 0x20L
#define D3DCREATE_HARDWARE_VERTEXPROCESSING 0x40L
#endif
#ifndef D3D_OK
#define D3D_OK S_OK
#endif
#ifndef D3DERR_DEVICELOST
#define D3DERR_DEVICELOST	MAKE_HRESULT(1, 0x876, 2152)
#define D3DERR_DEVICENOTRESET	MAKE_HRESULT(1, 0x876, 2153)
#define D3DERR_NOTAVAILABLE	MAKE_HRESULT(1, 0x876, 2154)
#define D3DERR_INVALIDCALL	MAKE_HRESULT(1, 0x876, 2156)
#endif

// Everything below the emulation of D3D9 goes through these. With D3D12 they're our own,
// and have the part of the D3D11 ones that is used here, see d3d12gpu.h
#ifdef RW_D3D12
struct GpuDevice;
struct GpuBuffer;
struct GpuResource;
struct GpuTexture;
struct GpuPixelShader;
struct GpuVertexShader;
struct GpuInputLayout;
struct GpuBlendState;
struct GpuSampler;
struct GpuRasterizerState;
struct GpuTextureView;
struct GpuTargetView;
struct GpuDepthView;
struct GpuDepthState;
typedef GpuDevice GpuContext;
#else
struct ID3D11Device;
struct ID3D11Buffer;
struct ID3D11Resource;
struct ID3D11Texture2D;
struct ID3D11PixelShader;
struct ID3D11VertexShader;
struct ID3D11InputLayout;
struct ID3D11BlendState;
struct ID3D11SamplerState;
struct ID3D11RasterizerState;
struct ID3D11ShaderResourceView;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct ID3D11DepthStencilState;
struct ID3D11DeviceContext;
typedef ID3D11Device GpuDevice;
typedef ID3D11Buffer GpuBuffer;
typedef ID3D11Resource GpuResource;
typedef ID3D11Texture2D GpuTexture;
typedef ID3D11PixelShader GpuPixelShader;
typedef ID3D11VertexShader GpuVertexShader;
typedef ID3D11InputLayout GpuInputLayout;
typedef ID3D11BlendState GpuBlendState;
typedef ID3D11SamplerState GpuSampler;
typedef ID3D11RasterizerState GpuRasterizerState;
typedef ID3D11ShaderResourceView GpuTextureView;
typedef ID3D11RenderTargetView GpuTargetView;
typedef ID3D11DepthStencilView GpuDepthView;
typedef ID3D11DepthStencilState GpuDepthState;
typedef ID3D11DeviceContext GpuContext;
#endif
struct IDXGIFactory2;
struct IDXGIFactory1;
struct IDXGISwapChain1;

struct IDirect3DDevice9;
struct IDirect3DTexture9;

struct D3D11Object : public IUnknown
{
	ULONG refs;
	ULONG uses;	// by the device, this isn't visible to the application

	D3D11Object(void) : refs(1), uses(0) {}
	virtual ~D3D11Object(void) {}
	STDMETHOD(QueryInterface)(REFIID, void **obj) { *obj = NULL; return E_NOINTERFACE; }
	STDMETHOD_(ULONG, AddRef)(void) { return ++refs; }
	STDMETHOD_(ULONG, Release)(void) { ULONG r = --refs; if(r == 0 && uses == 0) delete this; return r; }
	virtual void use(void) { uses++; }
	virtual void unuse(void) { if(--uses == 0 && refs == 0) delete this; }
};

struct IDirect3DVertexBuffer9 : public D3D11Object
{
	IDirect3DDevice9 *device;
	GpuBuffer *buffer;
	BYTE *data;		// what's in the buffer. Not for dynamic vertex buffers
	UINT length;
	bool dynamic;
	bool index;
	bool mapped;
	UINT lockOffset, lockSize;
	UINT dirtyStart, dirtyEnd;	// not in the buffer yet
	UINT base, end;		// part of a dynamic buffer that was locked last

	virtual ~IDirect3DVertexBuffer9(void);
	HRESULT Lock(UINT offset, UINT size, void **data, DWORD flags);
	HRESULT Unlock(void);
	bool prepare(void);
};
struct IDirect3DIndexBuffer9 : public IDirect3DVertexBuffer9
{
};

struct IDirect3DVertexShader9 : public D3D11Object
{
	enum { MAXINPUTS = 16 };
	GpuVertexShader *shader;
	void *code;
	UINT codeSize;
	UINT numConstants;
	UINT numInputs;
	struct {
		BYTE usage, usageIndex, type;
	} inputs[MAXINPUTS];

	virtual ~IDirect3DVertexShader9(void);
};

struct IDirect3DPixelShader9 : public D3D11Object
{
	GpuPixelShader *shader;
	GpuPixelShader *alphaTestShader;
	UINT numConstants;

	virtual ~IDirect3DPixelShader9(void);
};

struct IDirect3DVertexDeclaration9 : public D3D11Object
{
	enum { MAXELEMENTS = 16 };
	struct Layout
	{
		IDirect3DVertexShader9 *shader;
		GpuInputLayout *layout;
		Layout *next;
	};
	IDirect3DDevice9 *device;
	D3DVERTEXELEMENT9 elements[MAXELEMENTS+1];
	UINT numElements;	// with the end
	Layout *layouts;
	IDirect3DVertexDeclaration9 *next;

	virtual ~IDirect3DVertexDeclaration9(void);
	HRESULT GetDeclaration(D3DVERTEXELEMENT9 *elements, UINT *num);
	GpuInputLayout *getLayout(IDirect3DVertexShader9 *shader);
};

struct IDirect3DSurface9 : public D3D11Object
{
	IDirect3DDevice9 *device;
	IDirect3DTexture9 *texture;	// this is a level of it
	UINT level;
	D3DSURFACE_DESC desc;
	GpuTexture *resource;	// only render targets and depth buffers
	UINT format;		// of the resource, DXGI_FORMAT
	GpuTextureView *srv;	// only without a texture and with HDR
	GpuTargetView *rtv;
	GpuDepthView *dsv;
	BYTE *data;	// not for render targets and depth buffers
	UINT pitch;
	UINT rows;
	bool dirty;
	bool lockedReadOnly;

	virtual ~IDirect3DSurface9(void);
	// levels live and die with their texture
	STDMETHOD_(ULONG, AddRef)(void);
	STDMETHOD_(ULONG, Release)(void);
	virtual void use(void);
	virtual void unuse(void);
	HRESULT GetDesc(D3DSURFACE_DESC *desc);
	HRESULT LockRect(D3DLOCKED_RECT *lr, const RECT *rect, DWORD flags);
	HRESULT UnlockRect(void);
};

struct IDirect3DTexture9 : public D3D11Object
{
	IDirect3DDevice9 *device;
	GpuTexture *resource;
	GpuTextureView *srv;
	IDirect3DSurface9 *surfaces;
	DWORD numLevels;
	DWORD usage;
	D3DFORMAT format;
	bool dirty;
	bool mipsDirty;

	virtual ~IDirect3DTexture9(void);
	DWORD GetLevelCount(void) { return numLevels; }
	HRESULT GetLevelDesc(UINT level, D3DSURFACE_DESC *desc);
	HRESULT GetSurfaceLevel(UINT level, IDirect3DSurface9 **surf);
	GpuTextureView *prepare(void);
};

struct IDirect3D9 : public D3D11Object
{
	enum { MAXADAPTERS = 16 };
	struct Adapter
	{
		UINT dxgiAdapter;
		char description[128];
		char display[32];	// name of the monitor for GDI
		DEVMODEA *modes;
		UINT numModes;
	} adapters[MAXADAPTERS];
	UINT numAdapters;

	// made when somebody asks what it can do
	GpuDevice *device;
	GpuContext *context;
	IDXGIFactory2 *factory;
	UINT deviceAdapter;
	int featureLevel;

	virtual ~IDirect3D9(void);
	UINT GetAdapterCount(void) { return numAdapters; }
	HRESULT GetAdapterIdentifier(UINT adapter, DWORD flags, D3DADAPTER_IDENTIFIER9 *id);
	UINT GetAdapterModeCount(UINT adapter, D3DFORMAT format);
	HRESULT EnumAdapterModes(UINT adapter, D3DFORMAT format, UINT i, D3DDISPLAYMODE *mode);
	HRESULT GetAdapterDisplayMode(UINT adapter, D3DDISPLAYMODE *mode);
	HMONITOR GetAdapterMonitor(UINT adapter);
	HRESULT GetDeviceCaps(UINT adapter, D3DDEVTYPE type, D3DCAPS9 *caps);
	HRESULT CheckDeviceType(UINT adapter, D3DDEVTYPE type, D3DFORMAT display, D3DFORMAT backbuffer, BOOL windowed);
	HRESULT CheckDeviceMultiSampleType(UINT adapter, D3DDEVTYPE type, D3DFORMAT format, BOOL windowed, D3DMULTISAMPLE_TYPE ms, DWORD *quality);
	HRESULT CreateDevice(UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **dev);

	bool openAdapter(UINT adapter);
	void closeAdapter(void);
};

struct IDirect3DDevice9 : public D3D11Object
{
	enum {
		NUMSTATES = 256,
		NUMSTAGES = 8,
		NUMSTAGESTATES = 33,
		NUMSAMPLERSTATES = 14,
		NUMSTREAMS = 3,
		NUMVSCONSTANTS = 512,
		NUMPSCONSTANTS = 32
	};

	IDirect3D9 *d3d;
	GpuDevice *device;
	GpuContext *context;
	UINT adapter;
	HWND window;
	D3DPRESENT_PARAMETERS present;

	IDXGISwapChain1 *swapChain;
	UINT swapEffect;
	bool allowTearing;
	bool swapHDR;		// swap chain has the format of HDR10

	bool hdr;		// frame buffer and camera textures can be above 1.0
	float hdrWhite;		// brightness of 1.0 in nits
	// Monitor the window is on, see updateMonitorInfo
	IDXGIFactory1 *infoFactory;
	HMONITOR infoMonitor;
	bool monitorHDR;
	float monitorPeak;	// in nits, or 0
	bool lost;		// another program was activated in full screen mode
	bool wasActive;
	bool modeChanged;
	char modeDisplay[32];	// monitor whose mode was changed

	IDirect3DSurface9 *backBuffer;
	IDirect3DSurface9 *autoDepth;
	IDirect3DSurface9 *scratchDepth;	// see getMatchingDepth
	IDirect3DSurface9 *resolved;		// see StretchRect
	IDirect3DVertexDeclaration9 *declarations;

	// the state
	IDirect3DSurface9 *renderTarget;
	IDirect3DSurface9 *depthSurface;
	D3DVIEWPORT9 viewport;
	IDirect3DTexture9 *textures[NUMSTAGES];
	IDirect3DVertexShader9 *vertexShader;
	IDirect3DPixelShader9 *pixelShader;
	IDirect3DVertexDeclaration9 *declaration;
	IDirect3DIndexBuffer9 *indices;
	struct {
		IDirect3DVertexBuffer9 *buffer;
		UINT offset, stride;
	} streams[NUMSTREAMS];
	DWORD states[NUMSTATES];
	DWORD stageStates[NUMSTAGES][NUMSTAGESTATES];
	DWORD samplerStates[NUMSTAGES][NUMSAMPLERSTATES];
	float vsConstants[NUMVSCONSTANTS][4];
	float psConstants[NUMPSCONSTANTS][4];
	int vsIntConstants[3][4];

	// what the context doesn't know yet
	bool targetsDirty, viewportDirty, texturesDirty, samplersDirty;
	bool blendDirty, depthDirty, rasterizerDirty, alphaTestDirty;
	bool buffersDirty, indicesDirty, layoutDirty, shadersDirty;
	bool vsConstantsDirty, psConstantsDirty, vsIntConstantsDirty;
	UINT vsConstantsSent, psConstantsSent;
	int topology;

	// D3D11 has objects for combinations of states
	template<typename T> struct StateCache
	{
		struct Entry { UINT key[4]; T *state; };
		Entry *entries;
		int num, max;
		int last;
	};
	StateCache<GpuBlendState> blendStates;
	StateCache<GpuDepthState> depthStates;
	StateCache<GpuRasterizerState> rasterizerStates;
	StateCache<GpuSampler> samplers;

	GpuBuffer *vsConstantBuffers[3];	// small, large and very large
	GpuBuffer *vsIntConstantBuffer;
	GpuBuffer *psConstantBuffer;
	GpuBuffer *alphaTestBuffer;
	GpuBuffer *zeroBuffer;		// for inputs that a declaration doesn't have
	GpuBuffer *fanIndexBuffer;
	IDirect3DIndexBuffer9 *fanBuffer;	// for converted indices
	GpuTextureView *blackTexture;
	GpuVertexShader *fillVS;
	GpuPixelShader *fillPS;
	GpuPixelShader *presentPS;
	GpuBuffer *fillVSConstants, *fillPSConstants;

	virtual ~IDirect3DDevice9(void);

	HRESULT Reset(D3DPRESENT_PARAMETERS *pp);
	HRESULT Present(const RECT *src, const RECT *dst, HWND window, const RGNDATA *dirty);
	HRESULT TestCooperativeLevel(void);
	HRESULT GetDeviceCaps(D3DCAPS9 *caps);
	HRESULT BeginScene(void) { return D3D_OK; }
	HRESULT EndScene(void) { return D3D_OK; }

	HRESULT CreateTexture(UINT width, UINT height, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DTexture9 **tex, HANDLE*);
	HRESULT CreateVertexBuffer(UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9 **buf, HANDLE*);
	HRESULT CreateIndexBuffer(UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DIndexBuffer9 **buf, HANDLE*);
	HRESULT CreateRenderTarget(UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE ms, DWORD quality, BOOL lockable, IDirect3DSurface9 **surf, HANDLE*);
	HRESULT CreateDepthStencilSurface(UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE ms, DWORD quality, BOOL discard, IDirect3DSurface9 **surf, HANDLE*);
	HRESULT CreateOffscreenPlainSurface(UINT width, UINT height, D3DFORMAT format, D3DPOOL pool, IDirect3DSurface9 **surf, HANDLE*);
	HRESULT CreateVertexDeclaration(const D3DVERTEXELEMENT9 *elements, IDirect3DVertexDeclaration9 **decl);
	HRESULT CreateVertexShader(const DWORD *code, IDirect3DVertexShader9 **shader);
	HRESULT CreatePixelShader(const DWORD *code, IDirect3DPixelShader9 **shader);

	// These only work for rectangles of the same size
	HRESULT StretchRect(IDirect3DSurface9 *src, const RECT *srcRect, IDirect3DSurface9 *dst, const RECT *dstRect, D3DTEXTUREFILTERTYPE filter);
	HRESULT GetRenderTargetData(IDirect3DSurface9 *src, IDirect3DSurface9 *dst);

	HRESULT SetRenderTarget(DWORD n, IDirect3DSurface9 *surf);
	HRESULT GetRenderTarget(DWORD n, IDirect3DSurface9 **surf);
	HRESULT SetDepthStencilSurface(IDirect3DSurface9 *surf);
	HRESULT GetDepthStencilSurface(IDirect3DSurface9 **surf);
	HRESULT SetViewport(const D3DVIEWPORT9 *vp);
	HRESULT Clear(DWORD numRects, const D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil);

	HRESULT SetRenderState(D3DRENDERSTATETYPE state, DWORD value);
	HRESULT GetRenderState(D3DRENDERSTATETYPE state, DWORD *value);
	HRESULT SetSamplerState(DWORD stage, D3DSAMPLERSTATETYPE state, DWORD value);
	HRESULT GetSamplerState(DWORD stage, D3DSAMPLERSTATETYPE state, DWORD *value);
	HRESULT SetTexture(DWORD stage, IDirect3DTexture9 *tex);
	HRESULT SetVertexShader(IDirect3DVertexShader9 *shader);
	HRESULT SetPixelShader(IDirect3DPixelShader9 *shader);
	HRESULT SetVertexDeclaration(IDirect3DVertexDeclaration9 *decl);
	HRESULT SetIndices(IDirect3DIndexBuffer9 *buf);
	HRESULT SetStreamSource(UINT n, IDirect3DVertexBuffer9 *buf, UINT offset, UINT stride);
	HRESULT SetVertexShaderConstantF(UINT reg, const float *data, UINT num);
	HRESULT SetVertexShaderConstantI(UINT reg, const int *data, UINT num);
	HRESULT SetPixelShaderConstantF(UINT reg, const float *data, UINT num);

	HRESULT DrawPrimitive(D3DPRIMITIVETYPE type, UINT start, UINT num);
	HRESULT DrawIndexedPrimitive(D3DPRIMITIVETYPE type, INT base, UINT min, UINT numVertices, UINT start, UINT num);

	// Fixed function, does nothing
	HRESULT SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE state, DWORD value);
	HRESULT GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE state, DWORD *value);
	HRESULT SetMaterial(const D3DMATERIAL9*) { return D3D_OK; }
	HRESULT SetLight(DWORD, const D3DLIGHT9*) { return D3D_OK; }
	HRESULT LightEnable(DWORD, BOOL) { return D3D_OK; }
	HRESULT SetTransform(D3DTRANSFORMSTATETYPE, const D3DMATRIX*) { return D3D_OK; }
	HRESULT SetFVF(DWORD) { return D3D_OK; }

	// Not in D3D9
	void setPresentInterval(UINT interval) { present.PresentationInterval = interval; }
	// Moves the window and changes the mode of the monitor. Reset does this too,
	// but then the application hears about it in the middle of that
	void setDisplayMode(const D3DPRESENT_PARAMETERS *pp);
	void updateMonitorInfo(void);
	// Copies a depth buffer without multisampling to a texture with the format D3DFMT_INTZ
	HRESULT copyDepth(IDirect3DSurface9 *src, IDirect3DTexture9 *dst);

	bool init(void);
	bool createFrameBuffer(void);
	bool createSwapChain(void);
	void destroySwapChain(void);
	UINT getTargetFormat(D3DFORMAT format);
	void checkRemoved(void);	// doesn't return if the graphics card has stopped working
	bool drawToSwapChain(GpuTexture *buffer);
	bool getResolved(IDirect3DSurface9 *src);
	void restoreDisplayMode(void);
	void resetState(void);
	void unbindAll(void);
	void dirtyAll(void);
	IDirect3DSurface9 *getMatchingDepth(void);
	void flushTargets(void);
	UINT getWriteMask(void);
	bool flush(D3DPRIMITIVETYPE type);
	void fill(IDirect3DSurface9 *target, IDirect3DSurface9 *depth, const D3DVIEWPORT9 *vp, DWORD flags, UINT writeMask, const float *color, float z, DWORD stencil);
	void updateBuffer(GpuBuffer *buffer, const void *data, UINT size);
	GpuBlendState *getBlendState(bool enable, UINT writeMask);
	GpuDepthState *getDepthState(const UINT *key);
	GpuRasterizerState *getRasterizerState(DWORD cull, DWORD fill);
	GpuSampler *getSampler(int stage);
};

// Depth that can be read by shaders. This is what the drivers for D3D9 called it
// Not in D3D9. Textures compute shaders can write to, they're never seen by the CPU.
// D3DFMT_L8 has one channel then, everything else is like a render target
#define D3DUSAGE_SHADERWRITE 0x02000000L
#define D3DFMT_INTZ ((D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z'))

// For the Flags of D3DPRESENT_PARAMETERS
#define D3DPRESENTFLAG_HDR 0x40000000

typedef IDirect3D9 *LPDIRECT3D9;
typedef IDirect3DDevice9 *LPDIRECT3DDEVICE9;

IDirect3D9 *Direct3DCreate9(UINT version);
int WINAPI D3DPERF_BeginEvent(D3DCOLOR, LPCWSTR name);
int WINAPI D3DPERF_EndEvent(void);

#endif
