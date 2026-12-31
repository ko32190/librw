#ifdef RW_D3D11

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <float.h>
#include <math.h>
#include <assert.h>

#include "rwd3d11.h"
#include <d3d11_1.h>
#include <dxgi1_6.h>
#ifdef RW_D3D12
#include "d3d12gpu.h"
#define APINAME "Direct3D 12"
#else
#define APINAME "Direct3D 11"
#endif

#define NUMFANTRIANGLES 10000
#define NUMSMALLCONSTANTS 48
#define NUMLARGECONSTANTS 256

template<typename T> static void
safeRelease(T *&p)
{
	if(p)
		p->Release();
	p = NULL;
}

// for what the device holds on to
template<typename T> static void
assign(T *&slot, T *p)
{
	T *old = slot;
	if(p)
		p->use();
	slot = p;
	if(old)
		old->unuse();
}

static void
checkDevice(GpuDevice *device, HRESULT hr)
{
	char msg[200];
	if(hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET &&
	   hr != DXGI_ERROR_DEVICE_HUNG && hr != DXGI_ERROR_DRIVER_INTERNAL_ERROR)
		return;
	// Everything on the graphics card is gone. Stopping is better than a frozen picture
	ChangeDisplaySettingsA(NULL, 0);
	sprintf(msg, "The graphics card or its driver has stopped working (0x%08lX, reason 0x%08lX).\nPlease start the game again.",
		(unsigned long)hr, (unsigned long)device->GetDeviceRemovedReason());
	fprintf(stderr, "%s\n", msg);
	MessageBoxA(NULL, msg, APINAME, MB_OK | MB_ICONERROR | MB_TOPMOST);
	ExitProcess(1);
}

//
// Formats
//

static bool
isDepthFormat(D3DFORMAT format)
{
	switch((int)format){
	case D3DFMT_D16_LOCKABLE:
	case D3DFMT_D32:
	case D3DFMT_D15S1:
	case D3DFMT_D24S8:
	case D3DFMT_D24X8:
	case D3DFMT_D24X4S4:
	case D3DFMT_D16:
		return true;
	}
	return false;
}

static DXGI_FORMAT
getDepthFormat(D3DFORMAT format)
{
	return format == D3DFMT_D16 || format == D3DFMT_D16_LOCKABLE ?
		DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_D24_UNORM_S8_UINT;
}

// bytes per block of 4x4 pixels, or 0
static UINT
getBlockSize(D3DFORMAT format)
{
	switch((int)format){
	case D3DFMT_DXT1:
		return 8;
	case D3DFMT_DXT2:
	case D3DFMT_DXT3:
	case D3DFMT_DXT4:
	case D3DFMT_DXT5:
		return 16;
	}
	return 0;
}

// bytes per pixel, 0 if we can't use it as a texture
static UINT
getPixelSize(D3DFORMAT format)
{
	switch((int)format){
	case D3DFMT_A8R8G8B8:
	case D3DFMT_X8R8G8B8:
	case D3DFMT_G16R16F:	// only render targets
		return 4;
	case D3DFMT_R5G6B5:
	case D3DFMT_X1R5G5B5:
	case D3DFMT_A1R5G5B5:
	case D3DFMT_A4R4G4B4:
	case D3DFMT_A8L8:
		return 2;
	case D3DFMT_L8:
	case D3DFMT_A8:
		return 1;
	}
	return 0;
}

// All uncompressed textures are B8G8R8A8. The others can't be used everywhere or are missing,
// and something without an alpha channel couldn't be copied from the frame buffer.
static DXGI_FORMAT
getTextureFormat(D3DFORMAT format)
{
	switch((int)format){
	case D3DFMT_A16B16G16R16F:
		return DXGI_FORMAT_R16G16B16A16_FLOAT;
	case D3DFMT_INTZ:
		return DXGI_FORMAT_R24G8_TYPELESS;
	case D3DFMT_DXT1:
		return DXGI_FORMAT_BC1_UNORM;
	case D3DFMT_DXT2:
	case D3DFMT_DXT3:
		return DXGI_FORMAT_BC2_UNORM;
	case D3DFMT_DXT4:
	case D3DFMT_DXT5:
		return DXGI_FORMAT_BC3_UNORM;
	}
	return DXGI_FORMAT_B8G8R8A8_UNORM;
}

// D3D11 only has 16 bit floats in the textures
static BYTE
halfToByte(WORD half)
{
	int exponent = half>>10 & 0x1F;
	if(half & 0x8000 || exponent == 0)	// negative, or smaller than we can show
		return 0;
	if(exponent >= 15)
		return 255;
	return (BYTE)(ldexpf(1024 + (half & 0x3FF), exponent - 25)*255.0f + 0.5f);
}

static UINT expand4(UINT c) { return c*17; }
static UINT expand5(UINT c) { return (c*255 + 15)/31; }
static UINT expand6(UINT c) { return (c*255 + 31)/63; }

static UINT
convertPixel(D3DFORMAT format, const BYTE *p)
{
#define ARGB(a, r, g, b) ((UINT)(a)<<24 | (UINT)(r)<<16 | (UINT)(g)<<8 | (UINT)(b))
	UINT c = p[0];
	if(format != D3DFMT_L8 && format != D3DFMT_A8)
		c |= p[1]<<8;
	switch((int)format){
	case D3DFMT_X8R8G8B8:
		return c | p[2]<<16 | 0xFF000000;
	case D3DFMT_R5G6B5:
		return ARGB(255, expand5(c>>11), expand6(c>>5 & 0x3F), expand5(c & 0x1F));
	case D3DFMT_X1R5G5B5:
		return ARGB(255, expand5(c>>10 & 0x1F), expand5(c>>5 & 0x1F), expand5(c & 0x1F));
	case D3DFMT_A1R5G5B5:
		return ARGB(c>>15 ? 255 : 0, expand5(c>>10 & 0x1F), expand5(c>>5 & 0x1F), expand5(c & 0x1F));
	case D3DFMT_A4R4G4B4:
		return ARGB(expand4(c>>12), expand4(c>>8 & 0xF), expand4(c>>4 & 0xF), expand4(c & 0xF));
	case D3DFMT_A8L8:
		return ARGB(c>>8, c & 0xFF, c & 0xFF, c & 0xFF);
	case D3DFMT_L8:
		return ARGB(255, c, c, c);
	case D3DFMT_A8:
		return ARGB(c, 0, 0, 0);
	}
	return 0;
#undef ARGB
}

//
// Markers for debuggers like RenderDoc
//

#ifdef RW_D3D12
static GpuContext *annotation;
#else
static ID3DUserDefinedAnnotation *annotation;
#endif

int WINAPI
D3DPERF_BeginEvent(D3DCOLOR, LPCWSTR name)
{
	return annotation ? annotation->BeginEvent(name) : -1;
}

int WINAPI
D3DPERF_EndEvent(void)
{
	return annotation ? annotation->EndEvent() : -1;
}

//
// Buffers
//

IDirect3DVertexBuffer9::~IDirect3DVertexBuffer9(void)
{
	safeRelease(buffer);
	free(data);
}

HRESULT
IDirect3DVertexBuffer9::Lock(UINT offset, UINT size, void **ptr, DWORD flags)
{
	*ptr = NULL;
	if(mapped || offset >= length)
		return D3DERR_INVALIDCALL;
	if(size == 0 || size > length - offset)
		size = length - offset;
	lockOffset = offset;
	lockSize = flags & D3DLOCK_READONLY ? 0 : size;

	if(dynamic){
		// Everybody writes them from the start with D3DLOCK_DISCARD.
		// We only discard when it's full, which is a lot faster for small primitives
		assert(offset == 0);
		D3D11_MAPPED_SUBRESOURCE map;
		D3D11_MAP type = D3D11_MAP_WRITE_NO_OVERWRITE;
		base = (end + 15) & ~15;
		if(base > length || size > length - base){
			type = D3D11_MAP_WRITE_DISCARD;
			base = 0;
		}
		HRESULT hr = device->context->Map(buffer, 0, type, 0, &map);
		if(FAILED(hr)){
			checkDevice(device->device, hr);
			return hr;
		}
		end = base + size;
		BYTE *dst = (BYTE*)map.pData + base;
		if(index){
			device->indicesDirty = true;
			// triangle fans have to read them, so they're copied in Unlock
			mapped = false;
			device->context->Unmap(buffer, 0);
			*ptr = data;
		}else{
			device->buffersDirty = true;
			*ptr = dst;
		}
	}else
		*ptr = data + offset;
	mapped = true;
	return D3D_OK;
}

HRESULT
IDirect3DVertexBuffer9::Unlock(void)
{
	if(!mapped)
		return D3DERR_INVALIDCALL;
	mapped = false;
	if(dynamic){
		if(index){
			D3D11_MAPPED_SUBRESOURCE map;
			HRESULT hr = device->context->Map(buffer, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &map);
			if(FAILED(hr)){
				checkDevice(device->device, hr);
				return hr;
			}
			memcpy((BYTE*)map.pData + base, data, lockSize);
		}
		device->context->Unmap(buffer, 0);
	}else if(lockSize){
		if(dirtyEnd <= dirtyStart){
			dirtyStart = lockOffset;
			dirtyEnd = lockOffset + lockSize;
		}else{
			if(lockOffset < dirtyStart) dirtyStart = lockOffset;
			if(lockOffset + lockSize > dirtyEnd) dirtyEnd = lockOffset + lockSize;
		}
		// may be bound already
		if(index)
			device->indicesDirty = true;
		else
			device->buffersDirty = true;
	}
	return D3D_OK;
}

// Get everything to the graphics card
bool
IDirect3DVertexBuffer9::prepare(void)
{
	if(dynamic)
		return true;
	if(buffer == NULL){
		D3D11_BUFFER_DESC desc;
		D3D11_SUBRESOURCE_DATA init;
		memset(&desc, 0, sizeof(desc));
		memset(&init, 0, sizeof(init));
		desc.ByteWidth = length;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = index ? D3D11_BIND_INDEX_BUFFER : D3D11_BIND_VERTEX_BUFFER;
		init.pSysMem = data;
		HRESULT hr = device->device->CreateBuffer(&desc, &init, &buffer);
		if(FAILED(hr)){
			checkDevice(device->device, hr);
			buffer = NULL;
			return false;
		}
	}else if(dirtyEnd > dirtyStart){
		D3D11_BOX box = { dirtyStart, 0, 0, dirtyEnd, 1, 1 };
		device->context->UpdateSubresource(buffer, 0, &box, data + dirtyStart, 0, 0);
	}
	dirtyStart = dirtyEnd = 0;
	return true;
}

//
// Surfaces and textures
//

void
IDirect3DDevice9::checkRemoved(void)
{
	checkDevice(device, device->GetDeviceRemovedReason());
}

UINT
IDirect3DDevice9::getTargetFormat(D3DFORMAT format)
{
	if(format == D3DFMT_G16R16F)
		return DXGI_FORMAT_R16G16_FLOAT;
	return hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
}

IDirect3DSurface9::~IDirect3DSurface9(void)
{
	safeRelease(srv);
	safeRelease(rtv);
	safeRelease(dsv);
	safeRelease(resource);
	free(data);
}

ULONG
IDirect3DSurface9::AddRef(void)
{
	return texture ? texture->AddRef() : D3D11Object::AddRef();
}

ULONG
IDirect3DSurface9::Release(void)
{
	return texture ? texture->Release() : D3D11Object::Release();
}

void
IDirect3DSurface9::use(void)
{
	if(texture)
		texture->use();
	else
		D3D11Object::use();
}

void
IDirect3DSurface9::unuse(void)
{
	if(texture)
		texture->unuse();
	else
		D3D11Object::unuse();
}

HRESULT
IDirect3DSurface9::GetDesc(D3DSURFACE_DESC *d)
{
	*d = desc;
	return D3D_OK;
}

HRESULT
IDirect3DSurface9::LockRect(D3DLOCKED_RECT *lr, const RECT *rect, DWORD flags)
{
	lr->pBits = NULL;
	lr->Pitch = 0;
	if(data == NULL || rect)
		return D3DERR_INVALIDCALL;
	lr->pBits = data;
	lr->Pitch = pitch;
	lockedReadOnly = !!(flags & D3DLOCK_READONLY);
	return D3D_OK;
}

HRESULT
IDirect3DSurface9::UnlockRect(void)
{
	if(!lockedReadOnly && texture){
		dirty = true;
		texture->dirty = true;
		// may be bound already
		device->texturesDirty = true;
	}
	return D3D_OK;
}

static void
initSurface(IDirect3DSurface9 *s, IDirect3DDevice9 *device, UINT level)
{
	s->device = device;
	s->texture = NULL;
	s->level = level;
	memset(&s->desc, 0, sizeof(s->desc));
	s->desc.Type = D3DRTYPE_SURFACE;
	s->resource = NULL;
	s->format = DXGI_FORMAT_UNKNOWN;
	s->srv = NULL;
	s->rtv = NULL;
	s->dsv = NULL;
	s->data = NULL;
	s->pitch = 0;
	s->rows = 0;
	s->dirty = false;
	s->lockedReadOnly = false;
}

// The levels of a texture, which deletes all of them
static IDirect3DSurface9*
newSurfaces(IDirect3DDevice9 *device, UINT num)
{
	IDirect3DSurface9 *surfs = new IDirect3DSurface9[num];
	for(UINT i = 0; i < num; i++)
		initSurface(&surfs[i], device, i);
	return surfs;
}

// This one deletes itself, so it can't be an array of one
static IDirect3DSurface9*
newSurface(IDirect3DDevice9 *device)
{
	IDirect3DSurface9 *s = new IDirect3DSurface9;
	initSurface(s, device, 0);
	return s;
}

static bool
allocateSurface(IDirect3DSurface9 *s)
{
	UINT blockSize = getBlockSize(s->desc.Format);
	if(blockSize){
		s->pitch = (s->desc.Width + 3)/4*blockSize;
		s->rows = (s->desc.Height + 3)/4;
	}else{
		s->pitch = (s->desc.Width*getPixelSize(s->desc.Format) + 3) & ~3;
		s->rows = s->desc.Height;
	}
	s->data = (BYTE*)calloc(s->rows, s->pitch);
	return s->data != NULL;
}

// Returns the pixels of a level in the format of the real texture
static const void*
getPixels(IDirect3DSurface9 *s, UINT *pitch)
{
	static UINT *scratch;
	static UINT scratchSize;
	UINT x, y;

	if(s->desc.Format == D3DFMT_A8R8G8B8 || getBlockSize(s->desc.Format)){
		*pitch = s->pitch;
		return s->data;
	}
	UINT size = s->desc.Width*s->desc.Height;
	if(size > scratchSize){
		free(scratch);
		scratch = (UINT*)malloc(size*4);
		scratchSize = scratch ? size : 0;
		if(scratch == NULL)
			return NULL;
	}
	UINT pixelSize = getPixelSize(s->desc.Format);
	UINT *dst = scratch;
	for(y = 0; y < s->desc.Height; y++){
		const BYTE *src = s->data + y*s->pitch;
		for(x = 0; x < s->desc.Width; x++){
			*dst++ = convertPixel(s->desc.Format, src);
			src += pixelSize;
		}
	}
	*pitch = s->desc.Width*4;
	return scratch;
}

IDirect3DTexture9::~IDirect3DTexture9(void)
{
	safeRelease(srv);
	safeRelease(resource);
	delete[] surfaces;
}

HRESULT
IDirect3DTexture9::GetLevelDesc(UINT level, D3DSURFACE_DESC *desc)
{
	if(level >= numLevels)
		return D3DERR_INVALIDCALL;
	return surfaces[level].GetDesc(desc);
}

HRESULT
IDirect3DTexture9::GetSurfaceLevel(UINT level, IDirect3DSurface9 **surf)
{
	*surf = NULL;
	if(level >= numLevels)
		return D3DERR_INVALIDCALL;
	*surf = &surfaces[level];
	AddRef();
	return D3D_OK;
}

static HRESULT
createTexture(IDirect3DTexture9 *tex)
{
	D3D11_TEXTURE2D_DESC desc;
	HRESULT hr;
	bool autogen = !!(tex->usage & D3DUSAGE_AUTOGENMIPMAP);
	memset(&desc, 0, sizeof(desc));
	desc.Width = tex->surfaces[0].desc.Width;
	desc.Height = tex->surfaces[0].desc.Height;
	desc.MipLevels = autogen ? 0 : tex->numLevels;
	desc.ArraySize = 1;
	desc.Format = tex->usage & D3DUSAGE_RENDERTARGET ? (DXGI_FORMAT)tex->device->getTargetFormat(tex->format) : getTextureFormat(tex->format);
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if(autogen || tex->usage & D3DUSAGE_RENDERTARGET)
		desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
	if(tex->usage & D3DUSAGE_SHADERWRITE){
		// B8G8R8A8 can't be written by all graphics cards
		desc.Format = tex->format == D3DFMT_L8 ? DXGI_FORMAT_R8_UNORM :
			tex->device->hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
	}
	if(tex->format == D3DFMT_INTZ)
		desc.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
	if(autogen)
		desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
	hr = tex->device->device->CreateTexture2D(&desc, NULL, &tex->resource);
	if(SUCCEEDED(hr))
	{
		D3D11_SHADER_RESOURCE_VIEW_DESC view;
		memset(&view, 0, sizeof(view));
		view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels = 1;
		hr = tex->device->device->CreateShaderResourceView(tex->resource, tex->format == D3DFMT_INTZ ? &view : NULL, &tex->srv);
	}
	if(FAILED(hr)){
		checkDevice(tex->device->device, hr);
		tex->srv = NULL;
		safeRelease(tex->resource);
	}
	return hr;
}

// Get everything to the graphics card
GpuTextureView*
IDirect3DTexture9::prepare(void)
{
	UINT i;
	if(resource == NULL){
		if(FAILED(createTexture(this)))
			return NULL;
		for(i = 0; i < numLevels; i++)
			surfaces[i].dirty = true;
		dirty = true;
	}
	if(dirty){
		for(i = 0; i < numLevels; i++){
			UINT pitch;
			if(!surfaces[i].dirty || surfaces[i].data == NULL)
				continue;
			const void *pixels = getPixels(&surfaces[i], &pitch);
			if(pixels)
				device->context->UpdateSubresource(resource, i, NULL, pixels, pitch, 0);
			surfaces[i].dirty = false;
		}
		dirty = false;
		mipsDirty = true;
	}
	if(mipsDirty && usage & D3DUSAGE_AUTOGENMIPMAP)
		device->context->GenerateMips(srv);
	mipsDirty = false;
	return srv;
}

//
// Shaders
//

static UINT readU32(const BYTE *p) { UINT v; memcpy(&v, p, 4); return v; }

static const BYTE*
findChunk(const BYTE *code, const char *name)
{
	UINT num = readU32(code+28);
	for(UINT i = 0; i < num; i++){
		const BYTE *chunk = code + readU32(code + 32 + i*4);
		if(memcmp(chunk, name, 4) == 0)
			return chunk + 8;
	}
	return NULL;
}

// Number of registers a shader needs in the constant buffer with the constants
static UINT
findNumConstants(const BYTE *code)
{
	const BYTE *p = findChunk(code, "SHDR");
	if(p == NULL)
		p = findChunk(code, "SHEX");
	if(p == NULL)
		return 0;
	const BYTE *end = p + readU32(p+4)*4;
	p += 8;
	while(p < end){
		UINT token = readU32(p);
		UINT op = token & 0x7FF;
		UINT len = token>>24 & 0x7F;
		if(op == 53)	// custom data
			len = readU32(p+4);
		if(op == 89 && readU32(p+8) == 0)	// dcl_constantbuffer cb0
			return readU32(p+12);
		if(len == 0)
			break;
		p += len*4;
	}
	return 0;
}

static bool
isShader(const void *code)
{
	return code && memcmp(code, "DXBC", 4) == 0;
}

IDirect3DVertexShader9::~IDirect3DVertexShader9(void)
{
	safeRelease(shader);
	free(code);
}

IDirect3DPixelShader9::~IDirect3DPixelShader9(void)
{
	safeRelease(shader);
	safeRelease(alphaTestShader);
}

HRESULT
IDirect3DDevice9::CreateVertexShader(const DWORD *code, IDirect3DVertexShader9 **shader)
{
	static const struct { const char *name; BYTE usage; } semantics[] = {
		{ "SV_Position", D3DDECLUSAGE_POSITION },
		{ "BLENDWEIGHT", D3DDECLUSAGE_BLENDWEIGHT },
		{ "BLENDINDICES", D3DDECLUSAGE_BLENDINDICES },
		{ "NORMAL", D3DDECLUSAGE_NORMAL },
		{ "TEXCOORD", D3DDECLUSAGE_TEXCOORD },
		{ "TANGENT", D3DDECLUSAGE_TANGENT },
		{ "BINORMAL", D3DDECLUSAGE_BINORMAL },
		{ "COLOR", D3DDECLUSAGE_COLOR }
	};
	UINT i, j;
	*shader = NULL;
	if(!isShader(code))
		return D3DERR_INVALIDCALL;

	IDirect3DVertexShader9 *vs = new IDirect3DVertexShader9;
	vs->shader = NULL;
	vs->codeSize = readU32((const BYTE*)code + 24);
	vs->code = malloc(vs->codeSize);
	memcpy(vs->code, code, vs->codeSize);
	vs->numConstants = findNumConstants((BYTE*)vs->code);
	vs->numInputs = 0;
	const BYTE *sig = findChunk((BYTE*)vs->code, "ISGN");
	UINT num = sig ? readU32(sig) : 0;
	bool ok = num <= IDirect3DVertexShader9::MAXINPUTS && vs->numConstants <= NUMVSCONSTANTS;
	for(i = 0; ok && i < num; i++){
		const BYTE *e = sig + 8 + i*24;
		const char *name = (const char*)sig + readU32(e);
		for(j = 0; j < ARRAYSIZE(semantics); j++)
			if(strcmp(name, semantics[j].name) == 0)
				break;
		if(readU32(e+8) == 6)
			;	// SV_VertexID, doesn't come from a buffer
		else if(j == ARRAYSIZE(semantics))
			ok = false;
		else{
			vs->inputs[vs->numInputs].usage = semantics[j].usage;
			vs->inputs[vs->numInputs].usageIndex = readU32(e+4);
			vs->inputs[vs->numInputs].type = readU32(e+12);
			vs->numInputs++;
		}
	}
	if(!ok || FAILED(device->CreateVertexShader(vs->code, vs->codeSize, NULL, &vs->shader))){
		vs->shader = NULL;
		vs->Release();
		return D3DERR_INVALIDCALL;
	}
	*shader = vs;
	return D3D_OK;
}

// The code has to be two shaders: without and with alpha test
HRESULT
IDirect3DDevice9::CreatePixelShader(const DWORD *code, IDirect3DPixelShader9 **shader)
{
	*shader = NULL;
	if(!isShader(code))
		return D3DERR_INVALIDCALL;
	UINT size = readU32((const BYTE*)code + 24);
	const BYTE *code2 = (const BYTE*)code + size;
	if(!isShader(code2))
		return D3DERR_INVALIDCALL;

	IDirect3DPixelShader9 *ps = new IDirect3DPixelShader9;
	ps->shader = NULL;
	ps->alphaTestShader = NULL;
	ps->numConstants = findNumConstants((const BYTE*)code);
	UINT num2 = findNumConstants(code2);
	if(num2 > ps->numConstants)
		ps->numConstants = num2;
	if(ps->numConstants > NUMPSCONSTANTS ||
	   FAILED(device->CreatePixelShader(code, size, NULL, &ps->shader)) ||
	   FAILED(device->CreatePixelShader(code2, readU32(code2 + 24), NULL, &ps->alphaTestShader))){
		ps->Release();
		return D3DERR_INVALIDCALL;
	}
	*shader = ps;
	return D3D_OK;
}

//
// Vertex declarations
//

static bool
isDeclEnd(const D3DVERTEXELEMENT9 *e)
{
	return e->Stream == 0xFF;
}

IDirect3DVertexDeclaration9::~IDirect3DVertexDeclaration9(void)
{
	Layout *l, *next;
	for(l = layouts; l; l = next){
		next = l->next;
		safeRelease(l->layout);
		l->shader->unuse();
		delete l;
	}
}

HRESULT
IDirect3DVertexDeclaration9::GetDeclaration(D3DVERTEXELEMENT9 *e, UINT *num)
{
	if(e)
		memcpy(e, elements, numElements*sizeof(D3DVERTEXELEMENT9));
	*num = numElements;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::CreateVertexDeclaration(const D3DVERTEXELEMENT9 *elements, IDirect3DVertexDeclaration9 **decl)
{
	UINT num;
	IDirect3DVertexDeclaration9 *d;
	*decl = NULL;
	for(num = 0; !isDeclEnd(&elements[num]); num++)
		if(num >= IDirect3DVertexDeclaration9::MAXELEMENTS || elements[num].Stream >= NUMSTREAMS)
			return D3DERR_INVALIDCALL;
	num++;

	// Every geometry makes one but there are only few different ones.
	// They stay until the device is destroyed because layouts are expensive to make
	for(d = declarations; d; d = d->next)
		if(d->numElements == num && memcmp(d->elements, elements, (num-1)*sizeof(D3DVERTEXELEMENT9)) == 0){
			d->AddRef();
			*decl = d;
			return D3D_OK;
		}

	d = new IDirect3DVertexDeclaration9;
	d->device = this;
	memcpy(d->elements, elements, num*sizeof(D3DVERTEXELEMENT9));
	d->numElements = num;
	d->layouts = NULL;
	d->next = declarations;
	declarations = d;
	d->use();
	*decl = d;
	return D3D_OK;
}

GpuInputLayout*
IDirect3DVertexDeclaration9::getLayout(IDirect3DVertexShader9 *shader)
{
	static const DXGI_FORMAT formats[] = {
		DXGI_FORMAT_R32_FLOAT,
		DXGI_FORMAT_R32G32_FLOAT,
		DXGI_FORMAT_R32G32B32_FLOAT,
		DXGI_FORMAT_R32G32B32A32_FLOAT,
		DXGI_FORMAT_B8G8R8A8_UNORM,	// D3DCOLOR
		DXGI_FORMAT_R8G8B8A8_UINT,
		DXGI_FORMAT_R16G16_SINT,
		DXGI_FORMAT_R16G16B16A16_SINT,
		DXGI_FORMAT_R8G8B8A8_UNORM,
		DXGI_FORMAT_R16G16_SNORM,
		DXGI_FORMAT_R16G16B16A16_SNORM,
		DXGI_FORMAT_R16G16_UNORM,
		DXGI_FORMAT_R16G16B16A16_UNORM,
		DXGI_FORMAT_UNKNOWN,	// UDEC3
		DXGI_FORMAT_UNKNOWN,	// DEC3N
		DXGI_FORMAT_R16G16_FLOAT,
		DXGI_FORMAT_R16G16B16A16_FLOAT
	};
	static const char *names[] = {
		"SV_Position", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
		"BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR"
	};
	D3D11_INPUT_ELEMENT_DESC desc[IDirect3DVertexShader9::MAXINPUTS];
	Layout *l;
	UINT i, j;

	for(l = layouts; l; l = l->next)
		if(l->shader == shader)
			return l->layout;

	memset(desc, 0, sizeof(desc));
	for(i = 0; i < shader->numInputs; i++){
		desc[i].SemanticName = names[shader->inputs[i].usage];
		desc[i].SemanticIndex = shader->inputs[i].usageIndex;
		desc[i].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
		// Every input has to come from somewhere
		desc[i].InputSlot = IDirect3DDevice9::NUMSTREAMS;
		desc[i].Format = shader->inputs[i].type == 3 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32G32B32A32_UINT;
		for(j = 0; j < numElements-1; j++)
			if(elements[j].Usage == shader->inputs[i].usage &&
			   elements[j].UsageIndex == shader->inputs[i].usageIndex &&
			   elements[j].Type < ARRAYSIZE(formats) && formats[elements[j].Type] != DXGI_FORMAT_UNKNOWN){
				desc[i].InputSlot = elements[j].Stream;
				desc[i].AlignedByteOffset = elements[j].Offset;
				desc[i].Format = formats[elements[j].Type];
				break;
			}
	}

	l = new Layout;
	l->shader = shader;
	shader->use();
	l->layout = NULL;
	if(FAILED(device->device->CreateInputLayout(desc, shader->numInputs, shader->code, shader->codeSize, &l->layout))){
		fprintf(stderr, APINAME ": CreateInputLayout failed\n");
		l->layout = NULL;
	}
	l->next = layouts;
	layouts = l;
	return l->layout;
}

//
// IDirect3D9
//

static void
complain(HRESULT hr)
{
	static bool done;
	char msg[200];
	if(done)
		return;
	done = true;
#ifdef RW_D3D12
	sprintf(msg, "Couldn't start Direct3D 12 (0x%08lX).\n"
		"It needs Windows 10 or newer, and a graphics card and driver for Direct3D 12.\n"
		"The Direct3D 11 or Direct3D 9 version may work.", (unsigned long)hr);
#else
	sprintf(msg, "Couldn't start Direct3D 11 (0x%08lX).\n"
		"It needs Windows 8 or newer, and a graphics card and driver for Direct3D 10 or 11.", (unsigned long)hr);
#endif
	fprintf(stderr, "%s\n", msg);
	MessageBoxA(NULL, msg, APINAME, MB_OK | MB_ICONERROR);
}

IDirect3D9*
Direct3DCreate9(UINT)
{
	UINT i, j, n;
	IDXGIFactory1 *factory;
	IDXGIAdapter1 *adapter;
	IDXGIOutput *output;

	HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory);
	if(FAILED(hr)){
		complain(hr);
		return NULL;
	}

	IDirect3D9 *d3d = new IDirect3D9;
	memset(d3d->adapters, 0, sizeof(d3d->adapters));
	d3d->device = NULL;
	d3d->context = NULL;
	d3d->factory = NULL;
	d3d->deviceAdapter = 0;
	d3d->featureLevel = 0;

	// Like in D3D9 an adapter is a monitor
	n = 0;
	for(i = 0; n < IDirect3D9::MAXADAPTERS && factory->EnumAdapters1(i, &adapter) == S_OK; i++){
		DXGI_ADAPTER_DESC1 desc;
		adapter->GetDesc1(&desc);
		for(j = 0; n < IDirect3D9::MAXADAPTERS && adapter->EnumOutputs(j, &output) == S_OK; j++){
			DXGI_OUTPUT_DESC odesc;
			MONITORINFO info;
			output->GetDesc(&odesc);
			output->Release();
			if(!odesc.AttachedToDesktop)
				continue;
			IDirect3D9::Adapter *a = &d3d->adapters[n++];
			a->dxgiAdapter = i;
			WideCharToMultiByte(CP_ACP, 0, desc.Description, -1, a->description, sizeof(a->description)-1, NULL, NULL);
			WideCharToMultiByte(CP_ACP, 0, odesc.DeviceName, -1, a->display, sizeof(a->display)-1, NULL, NULL);
			// The primary monitor is always the first one
			info.cbSize = sizeof(info);
			if(GetMonitorInfoA(odesc.Monitor, &info) && info.dwFlags & MONITORINFOF_PRIMARY && n > 1){
				IDirect3D9::Adapter tmp = *a;
				memmove(&d3d->adapters[1], &d3d->adapters[0], (n-1)*sizeof(tmp));
				d3d->adapters[0] = tmp;
			}
		}
		adapter->Release();
	}
	if(n == 0){
		// e.g. some remote desktops. An empty name is the primary monitor
		strcpy(d3d->adapters[0].description, APINAME);
		n = 1;
	}
	d3d->numAdapters = n;
	factory->Release();
	return d3d;
}

IDirect3D9::~IDirect3D9(void)
{
	closeAdapter();
	for(UINT i = 0; i < numAdapters; i++)
		free(adapters[i].modes);
}

void
IDirect3D9::closeAdapter(void)
{
	safeRelease(context);
	safeRelease(device);
	safeRelease(factory);
}

bool
IDirect3D9::openAdapter(UINT adapter)
{
#ifndef RW_D3D12
	static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
#endif
	IDXGIFactory1 *factory1;
	IDXGIAdapter1 *dxgiAdapter;
	D3D_FEATURE_LEVEL level;
	HRESULT hr;

	if(adapter >= numAdapters)
		return false;
	if(device && adapters[adapter].dxgiAdapter == adapters[deviceAdapter].dxgiAdapter){
		deviceAdapter = adapter;
		return true;
	}
	closeAdapter();

	if(FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory1)))
		return false;
	hr = factory1->QueryInterface(__uuidof(IDXGIFactory2), (void**)&factory);
	if(SUCCEEDED(hr))
		hr = factory1->EnumAdapters1(adapters[adapter].dxgiAdapter, &dxgiAdapter);
	else
		factory = NULL;	// Windows 7 without platform update
	factory1->Release();
	if(FAILED(hr)){
		complain(hr);
		closeAdapter();
		return false;
	}

#ifdef RW_D3D12
#ifdef DEBUG
	hr = GpuDevice::create(dxgiAdapter, true, &device);
#else
	hr = GpuDevice::create(dxgiAdapter, false, &device);
#endif
	if(SUCCEEDED(hr)){
		context = device;	// it's both
		context->AddRef();
		level = device->GetFeatureLevel();
	}
#else
	UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef DEBUG
	// only there if the graphics tools of Windows are installed
	hr = D3D11CreateDevice(dxgiAdapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, flags | D3D11_CREATE_DEVICE_DEBUG,
		levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, &level, &context);
	if(FAILED(hr))
#endif
	hr = D3D11CreateDevice(dxgiAdapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, flags,
		levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, &level, &context);
#endif
	dxgiAdapter->Release();
	if(FAILED(hr)){
		complain(hr);
		device = NULL;
		context = NULL;
		closeAdapter();
		return false;
	}
	deviceAdapter = adapter;
	featureLevel = level;
	return true;
}

HRESULT
IDirect3D9::GetAdapterIdentifier(UINT adapter, DWORD, D3DADAPTER_IDENTIFIER9 *id)
{
	if(adapter >= numAdapters)
		return D3DERR_INVALIDCALL;
	memset(id, 0, sizeof(*id));
	strncpy(id->Description, adapters[adapter].description, sizeof(id->Description)-1);
	strncpy(id->DeviceName, adapters[adapter].display, sizeof(id->DeviceName)-1);
	return D3D_OK;
}

static const char*
displayName(const char *name)
{
	return name[0] ? name : NULL;
}

static void
convertMode(const DEVMODEA *dm, D3DDISPLAYMODE *mode)
{
	mode->Width = dm->dmPelsWidth;
	mode->Height = dm->dmPelsHeight;
	mode->RefreshRate = dm->dmDisplayFrequency;
	mode->Format = D3DFMT_X8R8G8B8;
}

// The modes come from GDI because that's what changes them
UINT
IDirect3D9::GetAdapterModeCount(UINT adapter, D3DFORMAT format)
{
	DEVMODEA dm;
	UINT i, j;

	if(adapter >= numAdapters || format != D3DFMT_X8R8G8B8)
		return 0;
	Adapter *a = &adapters[adapter];
	if(a->modes)
		return a->numModes;

	UINT max = 0;
	memset(&dm, 0, sizeof(dm));
	dm.dmSize = sizeof(dm);
	for(i = 0; EnumDisplaySettingsExA(displayName(a->display), i, &dm, 0); i++){
		if(dm.dmBitsPerPel != 32 || dm.dmDisplayFlags & DM_INTERLACED)
			continue;
		// can be there more than once with different scaling
		for(j = 0; j < a->numModes; j++)
			if(a->modes[j].dmPelsWidth == dm.dmPelsWidth &&
			   a->modes[j].dmPelsHeight == dm.dmPelsHeight &&
			   a->modes[j].dmDisplayFrequency == dm.dmDisplayFrequency)
				break;
		if(j < a->numModes)
			continue;
		if(a->numModes >= max){
			max += 64;
			DEVMODEA *modes = (DEVMODEA*)realloc(a->modes, max*sizeof(DEVMODEA));
			if(modes == NULL)
				break;
			a->modes = modes;
		}
		a->modes[a->numModes++] = dm;
	}
	return a->numModes;
}

HRESULT
IDirect3D9::EnumAdapterModes(UINT adapter, D3DFORMAT format, UINT i, D3DDISPLAYMODE *mode)
{
	if(i >= GetAdapterModeCount(adapter, format))
		return D3DERR_INVALIDCALL;
	convertMode(&adapters[adapter].modes[i], mode);
	return D3D_OK;
}

HRESULT
IDirect3D9::GetAdapterDisplayMode(UINT adapter, D3DDISPLAYMODE *mode)
{
	DEVMODEA dm;
	if(adapter >= numAdapters)
		return D3DERR_INVALIDCALL;
	memset(&dm, 0, sizeof(dm));
	dm.dmSize = sizeof(dm);
	if(!EnumDisplaySettingsExA(displayName(adapters[adapter].display), ENUM_CURRENT_SETTINGS, &dm, 0))
		return D3DERR_NOTAVAILABLE;
	convertMode(&dm, mode);
	return D3D_OK;
}

struct FindMonitor
{
	const char *name;
	HMONITOR monitor;
};

static BOOL CALLBACK
findMonitorCB(HMONITOR monitor, HDC, LPRECT, LPARAM data)
{
	FindMonitor *find = (FindMonitor*)data;
	MONITORINFOEXA info;
	info.cbSize = sizeof(info);
	if(GetMonitorInfoA(monitor, (MONITORINFO*)&info) && strcmp(info.szDevice, find->name) == 0){
		find->monitor = monitor;
		return FALSE;
	}
	return TRUE;
}

HMONITOR
IDirect3D9::GetAdapterMonitor(UINT adapter)
{
	FindMonitor find;
	POINT origin = { 0, 0 };
	if(adapter >= numAdapters)
		return NULL;
	find.name = adapters[adapter].display;
	find.monitor = NULL;
	EnumDisplayMonitors(NULL, NULL, findMonitorCB, (LPARAM)&find);
	return find.monitor ? find.monitor : MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
}

static void
getCaps(int featureLevel, D3DCAPS9 *caps)
{
	memset(caps, 0, sizeof(*caps));
	caps->DeviceType = D3DDEVTYPE_HAL;
	caps->DevCaps = D3DDEVCAPS_HWTRANSFORMANDLIGHT;
	caps->PresentationIntervals = D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_TWO;
	caps->MaxTextureWidth = featureLevel >= D3D_FEATURE_LEVEL_11_0 ? 16384 : 8192;
	caps->MaxTextureHeight = caps->MaxTextureWidth;
	caps->MaxAnisotropy = 16;
	caps->MaxStreams = IDirect3DDevice9::NUMSTREAMS;
	caps->MaxVertexShaderConst = NUMLARGECONSTANTS;
	caps->VertexShaderVersion = D3DVS_VERSION(4, 0);
	caps->PixelShaderVersion = D3DPS_VERSION(4, 0);
	caps->NumSimultaneousRTs = 1;
}

HRESULT
IDirect3D9::GetDeviceCaps(UINT adapter, D3DDEVTYPE, D3DCAPS9 *caps)
{
	if(!openAdapter(adapter))
		return D3DERR_NOTAVAILABLE;
	getCaps(featureLevel, caps);
	return D3D_OK;
}

HRESULT
IDirect3D9::CheckDeviceType(UINT adapter, D3DDEVTYPE, D3DFORMAT display, D3DFORMAT backbuffer, BOOL)
{
	if(adapter < numAdapters && display == D3DFMT_X8R8G8B8 &&
	   (backbuffer == D3DFMT_X8R8G8B8 || backbuffer == D3DFMT_A8R8G8B8))
		return D3D_OK;
	return D3DERR_NOTAVAILABLE;
}

HRESULT
IDirect3D9::CheckDeviceMultiSampleType(UINT adapter, D3DDEVTYPE, D3DFORMAT format, BOOL, D3DMULTISAMPLE_TYPE ms, DWORD *quality)
{
	UINT levels = 0;
	if(ms == D3DMULTISAMPLE_NONE)
		levels = 1;
	else if(openAdapter(adapter))
		device->CheckMultisampleQualityLevels(isDepthFormat(format) ? getDepthFormat(format) : getTextureFormat(format), ms, &levels);
	if(quality)
		*quality = levels;
	return levels > 0 ? D3D_OK : D3DERR_NOTAVAILABLE;
}

HRESULT
IDirect3D9::CreateDevice(UINT adapter, D3DDEVTYPE, HWND focus, DWORD, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out)
{
	*out = NULL;
	if(!openAdapter(adapter))
		return D3DERR_NOTAVAILABLE;
	IDirect3DDevice9 *dev = new IDirect3DDevice9;
	// everything after the reference counts
	memset((void*)&dev->d3d, 0, sizeof(*dev) - ((BYTE*)&dev->d3d - (BYTE*)dev));
	dev->d3d = this;
	dev->device = device;
	dev->device->AddRef();
	dev->context = context;
	dev->context->AddRef();
	dev->adapter = adapter;
	dev->window = pp->hDeviceWindow ? pp->hDeviceWindow : focus;
	dev->hdrWhite = 200.0f;
	if(!dev->init() || FAILED(dev->Reset(pp))){
		dev->Release();
		return D3DERR_NOTAVAILABLE;
	}
	safeRelease(annotation);
#ifdef RW_D3D12
	annotation = context;
	annotation->AddRef();
#else
	if(FAILED(context->QueryInterface(__uuidof(ID3DUserDefinedAnnotation), (void**)&annotation)))
		annotation = NULL;	// Windows 7
#endif
	*out = dev;
	return D3D_OK;
}

//
// Device
//

namespace {
namespace fill {
#include "shaders/d3d11/fill_VS.h"
#include "shaders/d3d11/fill_PS.h"
}
namespace present {
#include "shaders/d3d11/present_PS.h"
}
}

static GpuBuffer*
createConstantBuffer(GpuDevice *device, UINT registers)
{
	D3D11_BUFFER_DESC desc;
	GpuBuffer *buffer = NULL;
	memset(&desc, 0, sizeof(desc));
	desc.ByteWidth = registers*16;
	desc.Usage = D3D11_USAGE_DYNAMIC;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if(FAILED(device->CreateBuffer(&desc, NULL, &buffer)))
		return NULL;
	return buffer;
}

static GpuBuffer*
createStaticBuffer(GpuDevice *device, const void *data, UINT size, UINT bind)
{
	D3D11_BUFFER_DESC desc;
	D3D11_SUBRESOURCE_DATA init;
	GpuBuffer *buffer = NULL;
	memset(&desc, 0, sizeof(desc));
	memset(&init, 0, sizeof(init));
	desc.ByteWidth = size;
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = bind;
	init.pSysMem = data;
	if(FAILED(device->CreateBuffer(&desc, &init, &buffer)))
		return NULL;
	return buffer;
}

// Things that survive a reset
bool
IDirect3DDevice9::init(void)
{
	int i;
	vsConstantBuffers[0] = createConstantBuffer(device, NUMSMALLCONSTANTS);
	vsConstantBuffers[1] = createConstantBuffer(device, NUMLARGECONSTANTS);
	vsConstantBuffers[2] = createConstantBuffer(device, NUMVSCONSTANTS);
	vsIntConstantBuffer = createConstantBuffer(device, 3);
	psConstantBuffer = createConstantBuffer(device, NUMPSCONSTANTS);
	alphaTestBuffer = createConstantBuffer(device, 1);
	fillVSConstants = createConstantBuffer(device, 1);
	fillPSConstants = createConstantBuffer(device, 1);

	static const float zeros[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	zeroBuffer = createStaticBuffer(device, zeros, sizeof(zeros), D3D11_BIND_VERTEX_BUFFER);

	WORD *fan = (WORD*)malloc(NUMFANTRIANGLES*3*sizeof(WORD));
	for(i = 0; i < NUMFANTRIANGLES; i++){
		fan[i*3+0] = 0;
		fan[i*3+1] = i+1;
		fan[i*3+2] = i+2;
	}
	fanIndexBuffer = createStaticBuffer(device, fan, NUMFANTRIANGLES*3*sizeof(WORD), D3D11_BIND_INDEX_BUFFER);
	free(fan);
	CreateIndexBuffer(NUMFANTRIANGLES*3*sizeof(WORD), D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &fanBuffer, NULL);

	// What shaders get when there's no texture
	D3D11_TEXTURE2D_DESC desc;
	D3D11_SUBRESOURCE_DATA init;
	GpuTexture *tex;
	static const UINT black = 0xFF000000;
	memset(&desc, 0, sizeof(desc));
	memset(&init, 0, sizeof(init));
	desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	init.pSysMem = &black;
	init.SysMemPitch = 4;
	if(SUCCEEDED(device->CreateTexture2D(&desc, &init, &tex))){
		if(FAILED(device->CreateShaderResourceView(tex, NULL, &blackTexture)))
			blackTexture = NULL;
		tex->Release();
	}

	if(FAILED(device->CreateVertexShader(fill::g_vs20_main, sizeof(fill::g_vs20_main), NULL, &fillVS)))
		fillVS = NULL;
	// the first of the two is the one without alpha test
	if(FAILED(device->CreatePixelShader(fill::g_ps20_main, readU32(fill::g_ps20_main + 24), NULL, &fillPS)))
		fillPS = NULL;
	if(FAILED(device->CreatePixelShader(present::g_ps20_main, readU32(present::g_ps20_main + 24), NULL, &presentPS)))
		presentPS = NULL;

	return vsConstantBuffers[0] && vsConstantBuffers[1] && vsConstantBuffers[2] && vsIntConstantBuffer && psConstantBuffer &&
		alphaTestBuffer && fillVSConstants && fillPSConstants && zeroBuffer &&
		fanIndexBuffer && fanBuffer && blackTexture && fillVS && fillPS && presentPS;
}

template<typename C> static void
freeStates(C &cache)
{
	for(int i = 0; i < cache.num; i++)
		cache.entries[i].state->Release();
	free(cache.entries);
	cache.entries = NULL;
	cache.num = cache.max = cache.last = 0;
}

IDirect3DDevice9::~IDirect3DDevice9(void)
{
	safeRelease(annotation);
	unbindAll();
	safeRelease(backBuffer);
	safeRelease(autoDepth);
	safeRelease(scratchDepth);
	safeRelease(resolved);

	IDirect3DVertexDeclaration9 *d, *next;
	for(d = declarations; d; d = next){
		next = d->next;
		d->unuse();
	}
	freeStates(blendStates);
	freeStates(depthStates);
	freeStates(rasterizerStates);
	freeStates(samplers);
	safeRelease(vsConstantBuffers[0]);
	safeRelease(vsConstantBuffers[1]);
	safeRelease(vsConstantBuffers[2]);
	safeRelease(vsIntConstantBuffer);
	safeRelease(psConstantBuffer);
	safeRelease(alphaTestBuffer);
	safeRelease(zeroBuffer);
	safeRelease(fanIndexBuffer);
	safeRelease(fanBuffer);
	safeRelease(blackTexture);
	safeRelease(fillVS);
	safeRelease(fillPS);
	safeRelease(presentPS);
	safeRelease(fillVSConstants);
	safeRelease(fillPSConstants);

	destroySwapChain();
	restoreDisplayMode();
	safeRelease(infoFactory);
	safeRelease(context);
	safeRelease(device);
}

HRESULT
IDirect3DDevice9::GetDeviceCaps(D3DCAPS9 *caps)
{
	getCaps(device->GetFeatureLevel(), caps);
	return D3D_OK;
}

//
// Monitor and window
//

void
IDirect3DDevice9::restoreDisplayMode(void)
{
	if(modeChanged)
		ChangeDisplaySettingsExA(displayName(modeDisplay), NULL, NULL, 0, NULL);
	modeChanged = false;
}

void
IDirect3DDevice9::setDisplayMode(const D3DPRESENT_PARAMETERS *pp)
{
	DEVMODEA current, wanted, dm;
	MONITORINFO info;

	const char *display = d3d->adapters[adapter].display;
	if(pp->Windowed || modeChanged && strcmp(display, modeDisplay) != 0)
		restoreDisplayMode();
	if(pp->Windowed)
		return;

	memset(&current, 0, sizeof(current));
	current.dmSize = sizeof(current);
	EnumDisplaySettingsExA(displayName(display), ENUM_CURRENT_SETTINGS, &current, 0);

	// Without a refresh rate keep the one of the desktop if possible, otherwise use the highest one
	DWORD rate = pp->FullScreen_RefreshRateInHz;
	bool found = false;
	memset(&wanted, 0, sizeof(wanted));
	UINT num = d3d->GetAdapterModeCount(adapter, D3DFMT_X8R8G8B8);
	for(UINT i = 0; i < num; i++){
		dm = d3d->adapters[adapter].modes[i];
		if(dm.dmPelsWidth != pp->BackBufferWidth || dm.dmPelsHeight != pp->BackBufferHeight)
			continue;
		DWORD want = rate ? rate : current.dmDisplayFrequency;
		if(!found || dm.dmDisplayFrequency == want ||
		   wanted.dmDisplayFrequency != want && dm.dmDisplayFrequency > wanted.dmDisplayFrequency)
			wanted = dm;
		found = true;
	}
	if(found && (wanted.dmPelsWidth != current.dmPelsWidth || wanted.dmPelsHeight != current.dmPelsHeight ||
	   wanted.dmDisplayFrequency != current.dmDisplayFrequency)){
		wanted.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
		if(ChangeDisplaySettingsExA(displayName(display), &wanted, NULL, CDS_FULLSCREEN, NULL) == DISP_CHANGE_SUCCESSFUL){
			strcpy(modeDisplay, display);
			modeChanged = true;
		}
		// If not the window still covers the monitor, and librw will use its size
	}

	info.cbSize = sizeof(info);
	if(GetMonitorInfoA(d3d->GetAdapterMonitor(adapter), &info)){
		if(IsIconic(window))
			ShowWindow(window, SW_RESTORE);
		SetWindowPos(window, HWND_TOPMOST, info.rcMonitor.left, info.rcMonitor.top,
			info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top,
			SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOCOPYBITS);
	}
}

static bool
isOurWindow(HWND win)
{
	DWORD process = 0;
	GetWindowThreadProcessId(win, &process);
	return process == GetCurrentProcessId();
}

HRESULT
IDirect3DDevice9::TestCooperativeLevel(void)
{
	if(!lost)
		return D3D_OK;
	HWND win = GetForegroundWindow();
	return IsIconic(window) || win == NULL || !isOurWindow(win) ? D3DERR_DEVICELOST : D3DERR_DEVICENOTRESET;
}

//
// Swap chain
//

// Flip model is what allows Windows to show our buffers without copying them.
static bool
setHDRColorSpace(IDXGISwapChain1 *swapChain)
{
	IDXGISwapChain3 *swapChain3;
	UINT support = 0;
	if(FAILED(swapChain->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&swapChain3)))
		return false;
	bool ok = SUCCEEDED(swapChain3->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support)) &&
		support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT &&
		SUCCEEDED(swapChain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
	swapChain3->Release();
	return ok;
}

// Whether Windows shows HDR on the monitor the window is on. Can change at any time.
void
IDirect3DDevice9::updateMonitorInfo(void)
{
	IDXGIAdapter1 *a;
	IDXGIOutput *output;
	IDXGIOutput6 *output6;
	DXGI_OUTPUT_DESC1 desc;

	HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
	if(infoFactory && monitor == infoMonitor && infoFactory->IsCurrent())
		return;

	// Old ones only know how it was when they were made
	safeRelease(infoFactory);
	infoMonitor = monitor;
	monitorHDR = false;
	monitorPeak = 0.0f;
	if(FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&infoFactory))){
		infoFactory = NULL;
		return;
	}
	for(UINT i = 0; SUCCEEDED(infoFactory->EnumAdapters1(i, &a)); i++){
		for(UINT j = 0; SUCCEEDED(a->EnumOutputs(j, &output)); j++){
			if(SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), (void**)&output6))){
				if(SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == monitor){
					monitorHDR = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
					monitorPeak = desc.MaxLuminance;
				}
				output6->Release();
			}
			output->Release();
		}
		a->Release();
	}
}

// Only made for the first Present because nothing else can draw to the window after that,
// and the movies in the beginning do.
bool
IDirect3DDevice9::createSwapChain(void)
{
	static const UINT effects[] = { DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, DXGI_SWAP_EFFECT_DISCARD };
	DXGI_SWAP_CHAIN_DESC1 desc;
	IDXGIFactory2 *factory = NULL;
	IDXGIFactory5 *factory5;
	HRESULT hr = E_FAIL;

#ifdef RW_D3D12
	if(FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void**)&factory)))
		factory = NULL;
#else
	IDXGIDevice *dxgiDevice;
	IDXGIAdapter *dxgiAdapter;
	if(SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice))){
		if(SUCCEEDED(dxgiDevice->GetAdapter(&dxgiAdapter))){
			if(FAILED(dxgiAdapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory)))
				factory = NULL;
			dxgiAdapter->Release();
		}
		dxgiDevice->Release();
	}
#endif
	if(factory == NULL)
		return false;

	BOOL tearing = FALSE;
	if(SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), (void**)&factory5))){
		if(FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
			tearing = FALSE;
		factory5->Release();
	}

	for(UINT i = 0; i < ARRAYSIZE(effects); i++){
		bool flip = effects[i] != DXGI_SWAP_EFFECT_DISCARD;
#ifdef RW_D3D12
		IUnknown *owner = device->queue;
		if(!flip)
			break;	// not possible with D3D12
#else
		IUnknown *owner = device;
#endif
		memset(&desc, 0, sizeof(desc));
		desc.Width = present.BackBufferWidth;
		desc.Height = present.BackBufferHeight;
		desc.Format = swapHDR ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.BufferCount = flip ? 3 : 1;
		desc.Scaling = DXGI_SCALING_STRETCH;
		desc.SwapEffect = (DXGI_SWAP_EFFECT)effects[i];
		desc.AlphaMode = flip ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_UNSPECIFIED;
		allowTearing = flip && tearing;
		desc.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
		hr = factory->CreateSwapChainForHwnd(owner, window, &desc, NULL, NULL, &swapChain);
		if(SUCCEEDED(hr) && swapHDR && !setHDRColorSpace(swapChain)){
			// Windows would show it as an ordinary picture
			destroySwapChain();
			hr = E_FAIL;
		}
		if(SUCCEEDED(hr)){
			swapEffect = effects[i];
			break;
		}
		swapChain = NULL;
	}
	if(swapChain)
		// Changing modes is our job
		factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
	else{
		checkDevice(device, hr);
		fprintf(stderr, APINAME ": couldn't create a swap chain (0x%08lX)\n", (unsigned long)hr);
	}
	factory->Release();
	return swapChain != NULL;
}

void
IDirect3DDevice9::destroySwapChain(void)
{
#ifdef RW_D3D12
	context->waitIdle();
#endif
	safeRelease(swapChain);
	// A window can only have one, and this one isn't gone before that
	context->ClearState();
	context->Flush();
}

HRESULT
IDirect3DDevice9::Present(const RECT*, const RECT*, HWND, const RGNDATA*)
{
	GpuTexture *buffer;
	HRESULT hr;

	if(!present.Windowed && !lost){
		// Same as D3D9 does: get out of the way when another program is activated
		HWND win = GetForegroundWindow();
		if(win && isOurWindow(win))
			wasActive = true;
		else if(win && wasActive){
			lost = true;
			restoreDisplayMode();
			ShowWindow(window, SW_MINIMIZE);
		}
	}
	if(lost){
		Sleep(10);
		return D3DERR_DEVICELOST;
	}

	bool wantHDR = false;
	if(hdr){
		updateMonitorInfo();
		wantHDR = monitorHDR;
	}
	if(swapChain && swapHDR != wantHDR){
		destroySwapChain();
		dirtyAll();
	}
	if(swapChain == NULL){
		swapHDR = wantHDR;
		if(!createSwapChain() && swapHDR){
			swapHDR = monitorHDR = false;	// until something changes
			createSwapChain();
		}
		dirtyAll();
		if(swapChain == NULL)
			return D3DERR_NOTAVAILABLE;
	}

#ifdef RW_D3D12
	hr = context->getSwapChainBuffer(swapChain, &buffer);
#else
	hr = swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&buffer);
#endif
	if(FAILED(hr)){
		checkDevice(device, hr);
		return hr;
	}
	if(hdr){
		if(!drawToSwapChain(buffer)){
			buffer->Release();
			return D3DERR_NOTAVAILABLE;
		}
	}else if(present.MultiSampleType == D3DMULTISAMPLE_NONE)
		context->CopyResource(buffer, backBuffer->resource);
	else
		context->ResolveSubresource(buffer, 0, backBuffer->resource, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
#ifdef RW_D3D12
	context->finishFrame(buffer);
#endif
	buffer->Release();

	UINT interval = 0;
	if(present.PresentationInterval == D3DPRESENT_INTERVAL_TWO)
		interval = 2;
	else if(present.PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE)
		interval = 1;
	hr = swapChain->Present(interval, interval == 0 && allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
#ifdef RW_D3D12
	context->waitForFrames();
#endif
	if(FAILED(hr))
		checkDevice(device, hr);
	else if(hr == DXGI_STATUS_OCCLUDED)
		Sleep(10);	// it didn't wait for the screen
	return FAILED(hr) ? hr : D3D_OK;
}

// The frame buffer has another format than the screen with HDR, so it can't be copied
bool
IDirect3DDevice9::drawToSwapChain(GpuTexture *buffer)
{
	GpuTargetView *rtv;
	IDirect3DSurface9 *src = backBuffer;
	if(present.MultiSampleType != D3DMULTISAMPLE_NONE){
		if(!getResolved(backBuffer))
			return false;
		context->ResolveSubresource(resolved->resource, 0, backBuffer->resource, 0, (DXGI_FORMAT)backBuffer->format);
		src = resolved;
	}
	HRESULT hr = device->CreateRenderTargetView(buffer, NULL, &rtv);
	if(FAILED(hr)){
		checkDevice(device, hr);
		return false;
	}

	float vsdata[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float psdata[4] = { swapHDR ? hdrWhite : 0.0f, 0.0f, 0.0f, 0.0f };
	UINT key[4] = { D3D11_COMPARISON_ALWAYS<<4, 0, 0, 0 };
	D3D11_VIEWPORT viewport11 = { 0.0f, 0.0f, (float)present.BackBufferWidth, (float)present.BackBufferHeight, 0.0f, 1.0f };
	updateBuffer(fillVSConstants, vsdata, sizeof(vsdata));
	updateBuffer(fillPSConstants, psdata, sizeof(psdata));
	context->OMSetRenderTargets(1, &rtv, NULL);
	context->RSSetViewports(1, &viewport11);
	context->RSSetState(getRasterizerState(D3DCULL_NONE, D3DFILL_SOLID));
	context->OMSetBlendState(getBlendState(false, D3D11_COLOR_WRITE_ENABLE_ALL), NULL, 0xFFFFFFFF);
	context->OMSetDepthStencilState(getDepthState(key), 0);
	context->IASetInputLayout(NULL);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(fillVS, NULL, 0);
	context->PSSetShader(presentPS, NULL, 0);
	context->VSSetConstantBuffers(0, 1, &fillVSConstants);
	context->PSSetConstantBuffers(0, 1, &fillPSConstants);
	context->PSSetShaderResources(0, 1, &src->srv);
	context->Draw(3, 0);

	GpuTextureView *none = NULL;
	context->PSSetShaderResources(0, 1, &none);
	context->OMSetRenderTargets(0, NULL, NULL);
	rtv->Release();
	dirtyAll();
	return true;
}

bool
IDirect3DDevice9::createFrameBuffer(void)
{
	return SUCCEEDED(CreateRenderTarget(present.BackBufferWidth, present.BackBufferHeight, present.BackBufferFormat,
			present.MultiSampleType, present.MultiSampleQuality, FALSE, &backBuffer, NULL)) &&
	       SUCCEEDED(CreateDepthStencilSurface(present.BackBufferWidth, present.BackBufferHeight, present.AutoDepthStencilFormat,
			present.MultiSampleType, present.MultiSampleQuality, FALSE, &autoDepth, NULL));
}

HRESULT
IDirect3DDevice9::Reset(D3DPRESENT_PARAMETERS *pp)
{
	RECT rect;
	static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

	setDisplayMode(pp);
	if(pp->BackBufferWidth == 0 || pp->BackBufferHeight == 0){
		GetClientRect(window, &rect);
		if(pp->BackBufferWidth == 0)
			pp->BackBufferWidth = rect.right > 0 ? rect.right : 1;
		if(pp->BackBufferHeight == 0)
			pp->BackBufferHeight = rect.bottom > 0 ? rect.bottom : 1;
	}

	unbindAll();
	safeRelease(backBuffer);
	safeRelease(autoDepth);
	safeRelease(scratchDepth);
	safeRelease(resolved);
	present = *pp;
	hdr = !!(present.Flags & D3DPRESENTFLAG_HDR);
	lost = false;
	wasActive = false;

	if(!createFrameBuffer()){
		safeRelease(backBuffer);
		safeRelease(autoDepth);
		return D3DERR_NOTAVAILABLE;
	}

	if(swapChain){
		DXGI_SWAP_CHAIN_DESC1 desc;
		swapChain->GetDesc1(&desc);
		if(desc.Width != present.BackBufferWidth || desc.Height != present.BackBufferHeight){
#ifdef RW_D3D12
			context->waitIdle();
#endif
			HRESULT hr = swapChain->ResizeBuffers(0, present.BackBufferWidth, present.BackBufferHeight, DXGI_FORMAT_UNKNOWN, desc.Flags);
			if(FAILED(hr)){
				checkDevice(device, hr);
				destroySwapChain();	// Present makes a new one
			}
		}
	}

	resetState();
	context->ClearRenderTargetView(backBuffer->rtv, black);
	context->ClearDepthStencilView(autoDepth->dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
	SetRenderTarget(0, backBuffer);
	SetDepthStencilSurface(autoDepth);
	return D3D_OK;
}

//
// Resources
//

HRESULT
IDirect3DDevice9::CreateTexture(UINT width, UINT height, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL, IDirect3DTexture9 **out, HANDLE*)
{
	UINT i, max;
	UINT blockSize = getBlockSize(format);
	bool target = !!(usage & D3DUSAGE_RENDERTARGET);
	bool depth = format == D3DFMT_INTZ;
	bool write = !!(usage & D3DUSAGE_SHADERWRITE);
	*out = NULL;
	if(width == 0 || height == 0 || blockSize == 0 && getPixelSize(format) == 0 && !depth ||
	   depth != !!(usage & D3DUSAGE_DEPTHSTENCIL) || (depth || write) && levels != 1 ||
	   write && (target || depth || blockSize) ||
	   format == D3DFMT_G16R16F && !target ||
	   blockSize && (width & 3 || height & 3) ||
	   target && getPixelSize(format) != 4)
		return D3DERR_INVALIDCALL;

	for(max = 1; width>>max || height>>max; max++);
	if(blockSize)
		usage &= ~D3DUSAGE_AUTOGENMIPMAP;
	if(usage & D3DUSAGE_AUTOGENMIPMAP)
		levels = 1;	// only the first one is visible
	else if(levels == 0 || levels > max)
		levels = max;

	IDirect3DTexture9 *tex = new IDirect3DTexture9;
	tex->device = this;
	tex->resource = NULL;
	tex->srv = NULL;
	tex->numLevels = levels;
	tex->usage = usage;
	tex->format = format;
	tex->dirty = false;
	tex->mipsDirty = false;
	tex->surfaces = newSurfaces(this, levels);
	for(i = 0; i < levels; i++){
		IDirect3DSurface9 *s = &tex->surfaces[i];
		s->texture = tex;
		s->desc.Format = format;
		s->desc.Usage = usage;
		s->desc.Pool = target ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED;
		s->desc.Width = width>>i ? width>>i : 1;
		s->desc.Height = height>>i ? height>>i : 1;
		if(!target && !depth && !write && !allocateSurface(s)){
			tex->Release();
			return E_OUTOFMEMORY;
		}
	}
	// The other ones are made when they're used for the first time
	if(depth || write){
		HRESULT hr = createTexture(tex);
		if(FAILED(hr)){
			tex->Release();
			return hr;
		}
	}
	if(target){
		HRESULT hr = createTexture(tex);
		for(i = 0; SUCCEEDED(hr) && i < levels; i++){
			D3D11_RENDER_TARGET_VIEW_DESC desc;
			memset(&desc, 0, sizeof(desc));
			desc.Format = (DXGI_FORMAT)getTargetFormat(format);
			desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MipSlice = i;
			tex->surfaces[i].format = desc.Format;
			tex->surfaces[i].resource = tex->resource;
			tex->resource->AddRef();
			hr = device->CreateRenderTargetView(tex->resource, &desc, &tex->surfaces[i].rtv);
		}
		if(FAILED(hr)){
			tex->Release();
			return hr;
		}
		// alpha is only ever written here if there is none, see getWriteMask
		static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		for(i = 0; i < levels; i++)
			context->ClearRenderTargetView(tex->surfaces[i].rtv, black);
	}
	*out = tex;
	return D3D_OK;
}

static HRESULT
createBuffer(IDirect3DDevice9 *device, IDirect3DVertexBuffer9 *buf, UINT length, DWORD usage, bool index)
{
	buf->device = device;
	buf->buffer = NULL;
	buf->data = NULL;
	buf->length = length;
	buf->dynamic = !!(usage & D3DUSAGE_DYNAMIC);
	buf->index = index;
	buf->mapped = false;
	buf->lockOffset = buf->lockSize = 0;
	buf->dirtyStart = buf->dirtyEnd = 0;
	buf->base = 0;
	buf->end = length;	// first lock has to discard
	if(length == 0)
		return D3DERR_INVALIDCALL;
	if(!buf->dynamic || index){
		buf->data = (BYTE*)calloc(1, length);
		if(buf->data == NULL)
			return E_OUTOFMEMORY;
	}
	if(buf->dynamic){
		D3D11_BUFFER_DESC desc;
		memset(&desc, 0, sizeof(desc));
		desc.ByteWidth = length;
		desc.Usage = D3D11_USAGE_DYNAMIC;
		desc.BindFlags = index ? D3D11_BIND_INDEX_BUFFER : D3D11_BIND_VERTEX_BUFFER;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		HRESULT hr = device->device->CreateBuffer(&desc, NULL, &buf->buffer);
		if(FAILED(hr)){
			buf->buffer = NULL;
			return hr;
		}
	}
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::CreateVertexBuffer(UINT length, DWORD usage, DWORD, D3DPOOL, IDirect3DVertexBuffer9 **out, HANDLE*)
{
	IDirect3DVertexBuffer9 *buf = new IDirect3DVertexBuffer9;
	HRESULT hr = createBuffer(this, buf, length, usage, false);
	if(FAILED(hr)){
		buf->Release();
		buf = NULL;
	}
	*out = buf;
	return hr;
}

HRESULT
IDirect3DDevice9::CreateIndexBuffer(UINT length, DWORD usage, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9 **out, HANDLE*)
{
	IDirect3DIndexBuffer9 *buf = new IDirect3DIndexBuffer9;
	HRESULT hr = createBuffer(this, buf, length, usage, true);
	if(FAILED(hr)){
		buf->Release();
		buf = NULL;
	}
	*out = buf;
	return hr;
}

static HRESULT
createSurface(IDirect3DDevice9 *device, UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE ms, IDirect3DSurface9 **out)
{
	D3D11_TEXTURE2D_DESC desc;
	HRESULT hr;
	bool depth = isDepthFormat(format);
	*out = NULL;
	if(!depth && getPixelSize(format) != 4)
		return D3DERR_INVALIDCALL;

	IDirect3DSurface9 *s = newSurface(device);
	s->desc.Format = format;
	s->desc.Usage = depth ? D3DUSAGE_DEPTHSTENCIL : D3DUSAGE_RENDERTARGET;
	s->desc.Pool = D3DPOOL_DEFAULT;
	s->desc.MultiSampleType = ms;
	s->desc.Width = width;
	s->desc.Height = height;

	memset(&desc, 0, sizeof(desc));
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = depth ? getDepthFormat(format) : (DXGI_FORMAT)device->getTargetFormat(format);
	s->format = desc.Format;
	desc.SampleDesc.Count = ms == D3DMULTISAMPLE_NONE ? 1 : ms;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET;
	bool readable = !depth && device->hdr && ms == D3DMULTISAMPLE_NONE;	// for Present
	if(readable)
		desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
	hr = device->device->CreateTexture2D(&desc, NULL, &s->resource);
	if(FAILED(hr))
		s->resource = NULL;
	else if(depth)
		hr = device->device->CreateDepthStencilView(s->resource, NULL, &s->dsv);
	else
		hr = device->device->CreateRenderTargetView(s->resource, NULL, &s->rtv);
	if(SUCCEEDED(hr) && readable)
		hr = device->device->CreateShaderResourceView(s->resource, NULL, &s->srv);
	if(FAILED(hr)){
		checkDevice(device->device, hr);
		s->Release();
		return hr;
	}
	*out = s;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::CreateRenderTarget(UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE ms, DWORD, BOOL, IDirect3DSurface9 **surf, HANDLE*)
{
	*surf = NULL;
	if(isDepthFormat(format))
		return D3DERR_INVALIDCALL;
	return createSurface(this, width, height, format, ms, surf);
}

HRESULT
IDirect3DDevice9::CreateDepthStencilSurface(UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE ms, DWORD, BOOL, IDirect3DSurface9 **surf, HANDLE*)
{
	*surf = NULL;
	if(!isDepthFormat(format))
		return D3DERR_INVALIDCALL;
	return createSurface(this, width, height, format, ms, surf);
}

HRESULT
IDirect3DDevice9::CreateOffscreenPlainSurface(UINT width, UINT height, D3DFORMAT format, D3DPOOL pool, IDirect3DSurface9 **surf, HANDLE*)
{
	*surf = NULL;
	if(pool != D3DPOOL_SYSTEMMEM || getPixelSize(format) == 0)
		return D3DERR_INVALIDCALL;
	IDirect3DSurface9 *s = newSurface(this);
	s->desc.Format = format;
	s->desc.Pool = pool;
	s->desc.Width = width;
	s->desc.Height = height;
	if(!allocateSurface(s)){
		s->Release();
		return E_OUTOFMEMORY;
	}
	*surf = s;
	return D3D_OK;
}

// Surface of the same size without multisampling
bool
IDirect3DDevice9::getResolved(IDirect3DSurface9 *src)
{
	if(resolved == NULL || resolved->desc.Width != src->desc.Width || resolved->desc.Height != src->desc.Height){
		safeRelease(resolved);
		if(FAILED(createSurface(this, src->desc.Width, src->desc.Height, src->desc.Format, D3DMULTISAMPLE_NONE, &resolved)))
			return false;
	}
	return true;
}

HRESULT
IDirect3DDevice9::StretchRect(IDirect3DSurface9 *src, const RECT *srcRect, IDirect3DSurface9 *dst, const RECT *dstRect, D3DTEXTUREFILTERTYPE)
{
	RECT s = { 0, 0, (LONG)src->desc.Width, (LONG)src->desc.Height };
	RECT d = { 0, 0, (LONG)dst->desc.Width, (LONG)dst->desc.Height };
	if(srcRect) s = *srcRect;
	if(dstRect) d = *dstRect;
	if(src->rtv == NULL || dst->rtv == NULL || src->format != dst->format ||
	   s.right - s.left != d.right - d.left || s.bottom - s.top != d.bottom - d.top)
		return D3DERR_INVALIDCALL;

	// Only what's in both
	LONG clip;
#define CLIP(lo, hi, size) \
	clip = -(s.lo < d.lo ? s.lo : d.lo); \
	if(clip > 0){ s.lo += clip; d.lo += clip; } \
	clip = s.hi - (LONG)src->desc.size > d.hi - (LONG)dst->desc.size ? s.hi - (LONG)src->desc.size : d.hi - (LONG)dst->desc.size; \
	if(clip > 0){ s.hi -= clip; d.hi -= clip; }
	CLIP(left, right, Width)
	CLIP(top, bottom, Height)
#undef CLIP
	if(s.right <= s.left || s.bottom <= s.top)
		return D3D_OK;

	bool whole = s.left == 0 && s.top == 0 && d.left == 0 && d.top == 0 &&
		s.right == (LONG)src->desc.Width && s.bottom == (LONG)src->desc.Height &&
		d.right == (LONG)dst->desc.Width && d.bottom == (LONG)dst->desc.Height;
	bool resolve = src->desc.MultiSampleType != D3DMULTISAMPLE_NONE && dst->desc.MultiSampleType == D3DMULTISAMPLE_NONE;
	if(!resolve && src->desc.MultiSampleType != dst->desc.MultiSampleType ||
	   !resolve && !whole && src->desc.MultiSampleType != D3DMULTISAMPLE_NONE)
		return D3DERR_INVALIDCALL;

	if(resolve && whole)
		context->ResolveSubresource(dst->resource, dst->level, src->resource, src->level, (DXGI_FORMAT)src->format);
	else{
		GpuResource *from = src->resource;
		UINT level = src->level;
		if(resolve){
			// can only be done for everything
			if(!getResolved(src))
				return D3DERR_NOTAVAILABLE;
			context->ResolveSubresource(resolved->resource, 0, src->resource, src->level, (DXGI_FORMAT)src->format);
			from = resolved->resource;
			level = 0;
		}
		D3D11_BOX box = { (UINT)s.left, (UINT)s.top, 0, (UINT)s.right, (UINT)s.bottom, 1 };
		context->CopySubresourceRegion(dst->resource, dst->level, d.left, d.top, 0, from, level, whole ? NULL : &box);
	}

	// See getTextureFormat
	if(dst->desc.Format == D3DFMT_X8R8G8B8 && src->desc.Format != D3DFMT_X8R8G8B8){
		static const float opaque[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		D3DVIEWPORT9 vp = { (DWORD)d.left, (DWORD)d.top, (DWORD)(d.right - d.left), (DWORD)(d.bottom - d.top), 0.0f, 1.0f };
		fill(dst, NULL, &vp, D3DCLEAR_TARGET, D3D11_COLOR_WRITE_ENABLE_ALPHA, opaque, 0.0f, 0);
	}
	if(dst->texture){
		dst->texture->mipsDirty = true;
		texturesDirty = true;
	}
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::copyDepth(IDirect3DSurface9 *src, IDirect3DTexture9 *dst)
{
	if(src->dsv == NULL || src->format != DXGI_FORMAT_D24_UNORM_S8_UINT || src->desc.MultiSampleType != D3DMULTISAMPLE_NONE ||
	   dst->format != D3DFMT_INTZ || src->desc.Width != dst->surfaces[0].desc.Width || src->desc.Height != dst->surfaces[0].desc.Height)
		return D3DERR_INVALIDCALL;
	context->CopyResource(dst->resource, src->resource);
	texturesDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::GetRenderTargetData(IDirect3DSurface9 *src, IDirect3DSurface9 *dst)
{
	D3D11_TEXTURE2D_DESC desc;
	D3D11_MAPPED_SUBRESOURCE map;
	GpuTexture *staging;
	HRESULT hr;

	if(src->rtv == NULL || dst->data == NULL || src->desc.MultiSampleType != D3DMULTISAMPLE_NONE ||
	   src->desc.Format != dst->desc.Format ||
	   src->desc.Width != dst->desc.Width || src->desc.Height != dst->desc.Height)
		return D3DERR_INVALIDCALL;

	memset(&desc, 0, sizeof(desc));
	desc.Width = src->desc.Width;
	desc.Height = src->desc.Height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = (DXGI_FORMAT)src->format;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = device->CreateTexture2D(&desc, NULL, &staging);
	if(FAILED(hr)){
		checkDevice(device, hr);
		return hr;
	}
	context->CopySubresourceRegion(staging, 0, 0, 0, 0, src->resource, src->level, NULL);
	hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &map);
	if(SUCCEEDED(hr)){
		for(UINT y = 0; y < desc.Height; y++){
			BYTE *to = dst->data + y*dst->pitch;
			const BYTE *from = (BYTE*)map.pData + y*map.RowPitch;
			if(desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
				for(UINT x = 0; x < desc.Width; x++, to += 4){
					const WORD *half = (const WORD*)from + x*4;
					to[0] = halfToByte(half[2]);
					to[1] = halfToByte(half[1]);
					to[2] = halfToByte(half[0]);
					to[3] = halfToByte(half[3]);
				}
			else
				memcpy(to, from, desc.Width*4);
		}
		context->Unmap(staging, 0);
	}else
		checkDevice(device, hr);
	staging->Release();
	return hr;
}

//
// State
//

void
IDirect3DDevice9::unbindAll(void)
{
	int i;
	assign(renderTarget, (IDirect3DSurface9*)NULL);
	assign(depthSurface, (IDirect3DSurface9*)NULL);
	for(i = 0; i < NUMSTAGES; i++)
		assign(textures[i], (IDirect3DTexture9*)NULL);
	for(i = 0; i < NUMSTREAMS; i++){
		assign(streams[i].buffer, (IDirect3DVertexBuffer9*)NULL);
		streams[i].offset = streams[i].stride = 0;
	}
	assign(indices, (IDirect3DIndexBuffer9*)NULL);
	assign(vertexShader, (IDirect3DVertexShader9*)NULL);
	assign(pixelShader, (IDirect3DPixelShader9*)NULL);
	assign(declaration, (IDirect3DVertexDeclaration9*)NULL);
	context->ClearState();
	dirtyAll();
}

void
IDirect3DDevice9::dirtyAll(void)
{
	targetsDirty = viewportDirty = texturesDirty = samplersDirty = true;
	blendDirty = depthDirty = rasterizerDirty = alphaTestDirty = true;
	buffersDirty = indicesDirty = layoutDirty = shadersDirty = true;
	vsConstantsDirty = psConstantsDirty = vsIntConstantsDirty = true;
	vsConstantsSent = psConstantsSent = 0;
	topology = -1;
}

// To what D3D9 starts with
void
IDirect3DDevice9::resetState(void)
{
	int i;
	memset(states, 0, sizeof(states));
	states[D3DRS_ZENABLE] = TRUE;
	states[D3DRS_FILLMODE] = D3DFILL_SOLID;
	states[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
	states[D3DRS_ZWRITEENABLE] = TRUE;
	states[D3DRS_LASTPIXEL] = TRUE;
	states[D3DRS_SRCBLEND] = D3DBLEND_ONE;
	states[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
	states[D3DRS_CULLMODE] = D3DCULL_CCW;
	states[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
	states[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
	states[D3DRS_STENCILFAIL] = D3DSTENCILOP_KEEP;
	states[D3DRS_STENCILZFAIL] = D3DSTENCILOP_KEEP;
	states[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP;
	states[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
	states[D3DRS_STENCILMASK] = 0xFFFFFFFF;
	states[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFF;
	states[D3DRS_CLIPPING] = TRUE;
	states[D3DRS_MULTISAMPLEANTIALIAS] = TRUE;
	states[D3DRS_MULTISAMPLEMASK] = 0xFFFFFFFF;
	states[D3DRS_COLORWRITEENABLE] = 0xF;
	states[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
	memset(stageStates, 0, sizeof(stageStates));
	memset(samplerStates, 0, sizeof(samplerStates));
	for(i = 0; i < NUMSTAGES; i++){
		samplerStates[i][D3DSAMP_ADDRESSU] = D3DTADDRESS_WRAP;
		samplerStates[i][D3DSAMP_ADDRESSV] = D3DTADDRESS_WRAP;
		samplerStates[i][D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
		samplerStates[i][D3DSAMP_MAGFILTER] = D3DTEXF_POINT;
		samplerStates[i][D3DSAMP_MINFILTER] = D3DTEXF_POINT;
		samplerStates[i][D3DSAMP_MIPFILTER] = D3DTEXF_NONE;
		samplerStates[i][D3DSAMP_MAXANISOTROPY] = 1;
	}
	memset(vsConstants, 0, sizeof(vsConstants));
	memset(psConstants, 0, sizeof(psConstants));
	memset(vsIntConstants, 0, sizeof(vsIntConstants));
	dirtyAll();
}

HRESULT
IDirect3DDevice9::SetRenderTarget(DWORD n, IDirect3DSurface9 *surf)
{
	if(n != 0)
		return surf ? D3DERR_INVALIDCALL : D3D_OK;
	if(surf == NULL || surf->rtv == NULL)
		return D3DERR_INVALIDCALL;
	assign(renderTarget, surf);
	targetsDirty = true;
	viewport.X = 0;
	viewport.Y = 0;
	viewport.Width = surf->desc.Width;
	viewport.Height = surf->desc.Height;
	viewport.MinZ = 0.0f;
	viewport.MaxZ = 1.0f;
	viewportDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::GetRenderTarget(DWORD n, IDirect3DSurface9 **surf)
{
	*surf = n == 0 ? renderTarget : NULL;
	if(*surf == NULL)
		return D3DERR_INVALIDCALL;
	(*surf)->AddRef();
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetDepthStencilSurface(IDirect3DSurface9 *surf)
{
	if(surf && surf->dsv == NULL)
		return D3DERR_INVALIDCALL;
	assign(depthSurface, surf);
	targetsDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::GetDepthStencilSurface(IDirect3DSurface9 **surf)
{
	*surf = depthSurface;
	if(*surf == NULL)
		return D3DERR_INVALIDCALL;
	(*surf)->AddRef();
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetViewport(const D3DVIEWPORT9 *vp)
{
	if(memcmp(&viewport, vp, sizeof(viewport)) != 0){
		viewport = *vp;
		viewportDirty = true;
	}
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetRenderState(D3DRENDERSTATETYPE state, DWORD value)
{
	if((UINT)state >= NUMSTATES)
		return D3DERR_INVALIDCALL;
	if(states[state] == value)
		return D3D_OK;
	states[state] = value;
	switch((int)state){
	case D3DRS_ALPHABLENDENABLE:
	case D3DRS_SRCBLEND:
	case D3DRS_DESTBLEND:
	case D3DRS_BLENDOP:
	case D3DRS_COLORWRITEENABLE:
		blendDirty = true;
		break;
	case D3DRS_ZENABLE:
	case D3DRS_ZWRITEENABLE:
	case D3DRS_ZFUNC:
	case D3DRS_STENCILENABLE:
	case D3DRS_STENCILFAIL:
	case D3DRS_STENCILZFAIL:
	case D3DRS_STENCILPASS:
	case D3DRS_STENCILFUNC:
	case D3DRS_STENCILREF:
	case D3DRS_STENCILMASK:
	case D3DRS_STENCILWRITEMASK:
		depthDirty = true;
		break;
	case D3DRS_CULLMODE:
	case D3DRS_FILLMODE:
		rasterizerDirty = true;
		break;
	case D3DRS_ALPHATESTENABLE:
	case D3DRS_ALPHAFUNC:
	case D3DRS_ALPHAREF:
		alphaTestDirty = true;
		shadersDirty = true;
		break;
	}
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::GetRenderState(D3DRENDERSTATETYPE state, DWORD *value)
{
	if((UINT)state >= NUMSTATES)
		return D3DERR_INVALIDCALL;
	*value = states[state];
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetSamplerState(DWORD stage, D3DSAMPLERSTATETYPE state, DWORD value)
{
	if(stage >= NUMSTAGES || (UINT)state >= NUMSAMPLERSTATES)
		return D3DERR_INVALIDCALL;
	if(samplerStates[stage][state] != value){
		samplerStates[stage][state] = value;
		samplersDirty = true;
	}
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::GetSamplerState(DWORD stage, D3DSAMPLERSTATETYPE state, DWORD *value)
{
	if(stage >= NUMSTAGES || (UINT)state >= NUMSAMPLERSTATES)
		return D3DERR_INVALIDCALL;
	*value = samplerStates[stage][state];
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE state, DWORD value)
{
	if(stage >= NUMSTAGES || (UINT)state >= NUMSTAGESTATES)
		return D3DERR_INVALIDCALL;
	stageStates[stage][state] = value;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE state, DWORD *value)
{
	if(stage >= NUMSTAGES || (UINT)state >= NUMSTAGESTATES)
		return D3DERR_INVALIDCALL;
	*value = stageStates[stage][state];
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetTexture(DWORD stage, IDirect3DTexture9 *tex)
{
	if(stage >= NUMSTAGES)
		return D3DERR_INVALIDCALL;
	assign(textures[stage], tex);
	texturesDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetVertexShader(IDirect3DVertexShader9 *shader)
{
	assign(vertexShader, shader);
	shadersDirty = true;
	layoutDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetPixelShader(IDirect3DPixelShader9 *shader)
{
	assign(pixelShader, shader);
	shadersDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetVertexDeclaration(IDirect3DVertexDeclaration9 *decl)
{
	assign(declaration, decl);
	layoutDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetIndices(IDirect3DIndexBuffer9 *buf)
{
	assign(indices, buf);
	indicesDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetStreamSource(UINT n, IDirect3DVertexBuffer9 *buf, UINT offset, UINT stride)
{
	if(n >= NUMSTREAMS)
		return D3DERR_INVALIDCALL;
	assign(streams[n].buffer, buf);
	streams[n].offset = offset;
	streams[n].stride = stride;
	buffersDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetVertexShaderConstantF(UINT reg, const float *data, UINT num)
{
	if(reg > NUMVSCONSTANTS || num > NUMVSCONSTANTS - reg)
		return D3DERR_INVALIDCALL;
	if(memcmp(vsConstants[reg], data, num*16) != 0){
		memcpy(vsConstants[reg], data, num*16);
		vsConstantsDirty = true;
	}
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetVertexShaderConstantI(UINT reg, const int *data, UINT num)
{
	if(reg > 3 || num > 3 - reg)
		return D3DERR_INVALIDCALL;
	memcpy(vsIntConstants[reg], data, num*16);
	vsIntConstantsDirty = true;
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::SetPixelShaderConstantF(UINT reg, const float *data, UINT num)
{
	if(reg > NUMPSCONSTANTS || num > NUMPSCONSTANTS - reg)
		return D3DERR_INVALIDCALL;
	if(memcmp(psConstants[reg], data, num*16) != 0){
		memcpy(psConstants[reg], data, num*16);
		psConstantsDirty = true;
	}
	return D3D_OK;
}

template<typename T> static typename IDirect3DDevice9::StateCache<T>::Entry*
findState(IDirect3DDevice9::StateCache<T> &cache, const UINT *key)
{
	int i;
	if(cache.num && memcmp(cache.entries[cache.last].key, key, sizeof(UINT)*4) == 0)
		return &cache.entries[cache.last];
	for(i = 0; i < cache.num; i++)
		if(memcmp(cache.entries[i].key, key, sizeof(UINT)*4) == 0){
			cache.last = i;
			return &cache.entries[i];
		}
	return NULL;
}

template<typename T> static void
addState(IDirect3DDevice9::StateCache<T> &cache, const UINT *key, T *state)
{
	if(cache.num >= cache.max){
		cache.max += 32;
		cache.entries = (typename IDirect3DDevice9::StateCache<T>::Entry*)realloc(cache.entries, cache.max*sizeof(cache.entries[0]));
	}
	memcpy(cache.entries[cache.num].key, key, sizeof(UINT)*4);
	cache.entries[cache.num].state = state;
	cache.last = cache.num++;
}

// Alpha can't use the factors for colours, but they mean the same there
static D3D11_BLEND
getAlphaBlend(DWORD blend)
{
	switch(blend){
	case D3DBLEND_SRCCOLOR: return D3D11_BLEND_SRC_ALPHA;
	case D3DBLEND_INVSRCCOLOR: return D3D11_BLEND_INV_SRC_ALPHA;
	case D3DBLEND_DESTCOLOR: return D3D11_BLEND_DEST_ALPHA;
	case D3DBLEND_INVDESTCOLOR: return D3D11_BLEND_INV_DEST_ALPHA;
	case D3DBLEND_SRCALPHASAT: return D3D11_BLEND_ONE;
	}
	return (D3D11_BLEND)blend;
}

GpuBlendState*
IDirect3DDevice9::getBlendState(bool enable, UINT writeMask)
{
	UINT key[4] = { writeMask | (hdr ? 0x100 : 0), 0, 0, 0 };
	if(enable){
		key[1] = states[D3DRS_SRCBLEND];
		key[2] = states[D3DRS_DESTBLEND];
		key[3] = states[D3DRS_BLENDOP];
	}
	if(StateCache<GpuBlendState>::Entry *e = findState(blendStates, key))
		return e->state;

	D3D11_BLEND_DESC desc;
	GpuBlendState *state;
	memset(&desc, 0, sizeof(desc));
	D3D11_RENDER_TARGET_BLEND_DESC *rt = &desc.RenderTarget[0];
	rt->BlendEnable = enable;
	// The numbers are the same for everything that's possible in D3D9
	rt->SrcBlend = enable ? (D3D11_BLEND)key[1] : D3D11_BLEND_ONE;
	rt->DestBlend = enable ? (D3D11_BLEND)key[2] : D3D11_BLEND_ZERO;
	rt->BlendOp = enable ? (D3D11_BLEND_OP)key[3] : D3D11_BLEND_OP_ADD;
	rt->SrcBlendAlpha = getAlphaBlend(rt->SrcBlend);
	rt->DestBlendAlpha = getAlphaBlend(rt->DestBlend);
	// Alpha still has to stay below 1.0, it's used to blend. This is the same if the old one is 0.0 or 1.0
	if(hdr && enable && rt->DestBlendAlpha == D3D11_BLEND_ONE)
		rt->SrcBlendAlpha = D3D11_BLEND_INV_DEST_ALPHA;
	rt->BlendOpAlpha = rt->BlendOp;
	rt->RenderTargetWriteMask = writeMask;
	if(FAILED(device->CreateBlendState(&desc, &state)))
		return NULL;
	addState(blendStates, key, state);
	return state;
}

// key: depth enable | write<<1 | func<<4 | stencil enable<<8, stencil ops and func, masks, 0
GpuDepthState*
IDirect3DDevice9::getDepthState(const UINT *key)
{
	if(StateCache<GpuDepthState>::Entry *e = findState(depthStates, key))
		return e->state;

	D3D11_DEPTH_STENCIL_DESC desc;
	GpuDepthState *state;
	memset(&desc, 0, sizeof(desc));
	desc.DepthEnable = key[0] & 1;
	desc.DepthWriteMask = key[0] & 2 ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
	desc.DepthFunc = (D3D11_COMPARISON_FUNC)(key[0]>>4 & 0xF);
	desc.StencilEnable = key[0]>>8 & 1;
	desc.StencilReadMask = key[2] & 0xFF;
	desc.StencilWriteMask = key[2]>>8 & 0xFF;
	desc.FrontFace.StencilFailOp = (D3D11_STENCIL_OP)(key[1] & 0xFF);
	desc.FrontFace.StencilDepthFailOp = (D3D11_STENCIL_OP)(key[1]>>8 & 0xFF);
	desc.FrontFace.StencilPassOp = (D3D11_STENCIL_OP)(key[1]>>16 & 0xFF);
	desc.FrontFace.StencilFunc = (D3D11_COMPARISON_FUNC)(key[1]>>24 & 0xFF);
	desc.BackFace = desc.FrontFace;
	if(FAILED(device->CreateDepthStencilState(&desc, &state)))
		return NULL;
	addState(depthStates, key, state);
	return state;
}

GpuRasterizerState*
IDirect3DDevice9::getRasterizerState(DWORD cull, DWORD fillMode)
{
	UINT key[4] = { (UINT)cull, (UINT)fillMode, 0, 0 };
	if(StateCache<GpuRasterizerState>::Entry *e = findState(rasterizerStates, key))
		return e->state;

	D3D11_RASTERIZER_DESC desc;
	GpuRasterizerState *state;
	memset(&desc, 0, sizeof(desc));
	desc.FillMode = fillMode == D3DFILL_WIREFRAME ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
	// clockwise is the front
	desc.CullMode = cull == D3DCULL_CW ? D3D11_CULL_FRONT : cull == D3DCULL_CCW ? D3D11_CULL_BACK : D3D11_CULL_NONE;
	desc.DepthClipEnable = TRUE;
	desc.MultisampleEnable = TRUE;
	if(FAILED(device->CreateRasterizerState(&desc, &state)))
		return NULL;
	addState(rasterizerStates, key, state);
	return state;
}

GpuSampler*
IDirect3DDevice9::getSampler(int stage)
{
	const DWORD *s = samplerStates[stage];
	bool aniso = (s[D3DSAMP_MINFILTER] == D3DTEXF_ANISOTROPIC || s[D3DSAMP_MAGFILTER] == D3DTEXF_ANISOTROPIC) &&
		s[D3DSAMP_MAXANISOTROPY] > 1;
	UINT key[4];
	key[0] = s[D3DSAMP_ADDRESSU] | s[D3DSAMP_ADDRESSV]<<4 | s[D3DSAMP_ADDRESSW]<<8 |
		s[D3DSAMP_MINFILTER]<<12 | s[D3DSAMP_MAGFILTER]<<16 | s[D3DSAMP_MIPFILTER]<<20;
	key[1] = (aniso ? s[D3DSAMP_MAXANISOTROPY] : 0) | s[D3DSAMP_MAXMIPLEVEL]<<8;
	key[2] = s[D3DSAMP_BORDERCOLOR];
	key[3] = s[D3DSAMP_MIPMAPLODBIAS];
	if(StateCache<GpuSampler>::Entry *e = findState(samplers, key))
		return e->state;

	D3D11_SAMPLER_DESC desc;
	GpuSampler *state;
	memset(&desc, 0, sizeof(desc));
	if(aniso)
		desc.Filter = D3D11_FILTER_ANISOTROPIC;
	else
		desc.Filter = (D3D11_FILTER)((s[D3DSAMP_MINFILTER] >= D3DTEXF_LINEAR ? 0x10 : 0) |
			(s[D3DSAMP_MAGFILTER] >= D3DTEXF_LINEAR ? 4 : 0) |
			(s[D3DSAMP_MIPFILTER] >= D3DTEXF_LINEAR ? 1 : 0));
	// same numbers
	desc.AddressU = (D3D11_TEXTURE_ADDRESS_MODE)s[D3DSAMP_ADDRESSU];
	desc.AddressV = (D3D11_TEXTURE_ADDRESS_MODE)s[D3DSAMP_ADDRESSV];
	desc.AddressW = (D3D11_TEXTURE_ADDRESS_MODE)s[D3DSAMP_ADDRESSW];
	memcpy(&desc.MipLODBias, &s[D3DSAMP_MIPMAPLODBIAS], 4);
	desc.MaxAnisotropy = aniso ? s[D3DSAMP_MAXANISOTROPY] : 1;
	if(desc.MaxAnisotropy > 16)
		desc.MaxAnisotropy = 16;
	desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	desc.BorderColor[0] = (s[D3DSAMP_BORDERCOLOR]>>16 & 0xFF)/255.0f;
	desc.BorderColor[1] = (s[D3DSAMP_BORDERCOLOR]>>8 & 0xFF)/255.0f;
	desc.BorderColor[2] = (s[D3DSAMP_BORDERCOLOR] & 0xFF)/255.0f;
	desc.BorderColor[3] = (s[D3DSAMP_BORDERCOLOR]>>24 & 0xFF)/255.0f;
	desc.MinLOD = (float)s[D3DSAMP_MAXMIPLEVEL];
	desc.MaxLOD = s[D3DSAMP_MIPFILTER] == D3DTEXF_NONE ? desc.MinLOD : FLT_MAX;
	if(FAILED(device->CreateSamplerState(&desc, &state)))
		return NULL;
	addState(samplers, key, state);
	return state;
}

void
IDirect3DDevice9::updateBuffer(GpuBuffer *buffer, const void *data, UINT size)
{
	D3D11_MAPPED_SUBRESOURCE map;
	HRESULT hr = context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &map);
	if(SUCCEEDED(hr)){
		memcpy(map.pData, data, size);
#ifdef RW_D3D12
		buffer->used = size;
#endif
		context->Unmap(buffer, 0);
	}else
		checkDevice(device, hr);
}

// D3D9 allows a depth buffer that is larger than the render target, D3D11 doesn't
IDirect3DSurface9*
IDirect3DDevice9::getMatchingDepth(void)
{
	if(depthSurface == NULL || renderTarget == NULL)
		return NULL;
	const D3DSURFACE_DESC &r = renderTarget->desc;
	const D3DSURFACE_DESC &d = depthSurface->desc;
	if(r.MultiSampleType != d.MultiSampleType)
		return NULL;
	if(r.Width == d.Width && r.Height == d.Height)
		return depthSurface;
	if(scratchDepth == NULL || scratchDepth->desc.Width != r.Width || scratchDepth->desc.Height != r.Height ||
	   scratchDepth->desc.MultiSampleType != r.MultiSampleType || scratchDepth->desc.Format != d.Format){
		safeRelease(scratchDepth);
		if(FAILED(createSurface(this, r.Width, r.Height, d.Format, r.MultiSampleType, &scratchDepth)))
			return NULL;
		context->ClearDepthStencilView(scratchDepth->dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
	}
	return scratchDepth;
}

void
IDirect3DDevice9::flushTargets(void)
{
	if(!targetsDirty)
		return;
	// A texture can't be read and written, D3D11 would unbind it without telling us
	GpuTextureView *none[NUMSTAGES] = { NULL };
	context->PSSetShaderResources(0, NUMSTAGES, none);
	texturesDirty = true;
	IDirect3DSurface9 *depth = getMatchingDepth();
	context->OMSetRenderTargets(1, &renderTarget->rtv, depth ? depth->dsv : NULL);
	targetsDirty = false;
	blendDirty = true;	// because of the write mask
}

// X8R8G8B8 is really B8G8R8A8, and alpha has to stay 1
UINT
IDirect3DDevice9::getWriteMask(void)
{
	UINT mask = states[D3DRS_COLORWRITEENABLE] & 0xF;
	if(renderTarget->desc.Format == D3DFMT_X8R8G8B8)
		mask &= ~D3D11_COLOR_WRITE_ENABLE_ALPHA;
	return mask;
}

// Draws to a part of a surface, regardless of all states
void
IDirect3DDevice9::fill(IDirect3DSurface9 *target, IDirect3DSurface9 *depth, const D3DVIEWPORT9 *vp, DWORD flags, UINT writeMask, const float *color, float z, DWORD stencil)
{
	float vsdata[4] = { z, 0.0f, 0.0f, 0.0f };
	UINT key[4] = { D3D11_COMPARISON_ALWAYS<<4, 0, 0xFFFF, 0 };
	if(flags & D3DCLEAR_ZBUFFER)
		key[0] |= 1 | 2;
	if(flags & D3DCLEAR_STENCIL)
		key[0] |= 1<<8;
	key[1] = D3D11_STENCIL_OP_REPLACE | D3D11_STENCIL_OP_REPLACE<<8 | D3D11_STENCIL_OP_REPLACE<<16 |
		D3D11_COMPARISON_ALWAYS<<24;
	GpuTextureView *none[NUMSTAGES] = { NULL };
	D3D11_VIEWPORT viewport11 = { (float)vp->X, (float)vp->Y, (float)vp->Width, (float)vp->Height, 0.0f, 1.0f };

	updateBuffer(fillVSConstants, vsdata, sizeof(vsdata));
	updateBuffer(fillPSConstants, color, sizeof(float)*4);
	context->PSSetShaderResources(0, NUMSTAGES, none);
	context->OMSetRenderTargets(1, &target->rtv, depth ? depth->dsv : NULL);
	context->RSSetViewports(1, &viewport11);
	context->RSSetState(getRasterizerState(D3DCULL_NONE, D3DFILL_SOLID));
	context->OMSetBlendState(getBlendState(false, flags & D3DCLEAR_TARGET ? writeMask : 0), NULL, 0xFFFFFFFF);
	context->OMSetDepthStencilState(getDepthState(key), stencil & 0xFF);
	context->IASetInputLayout(NULL);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(fillVS, NULL, 0);
	context->PSSetShader(fillPS, NULL, 0);
	context->VSSetConstantBuffers(0, 1, &fillVSConstants);
	context->PSSetConstantBuffers(0, 1, &fillPSConstants);
	context->Draw(3, 0);
	dirtyAll();
}

HRESULT
IDirect3DDevice9::Clear(DWORD, const D3DRECT*, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
	float rgba[4];
	if(renderTarget == NULL)
		return D3DERR_INVALIDCALL;
	rgba[0] = (color>>16 & 0xFF)/255.0f;
	rgba[1] = (color>>8 & 0xFF)/255.0f;
	rgba[2] = (color & 0xFF)/255.0f;
	rgba[3] = (color>>24 & 0xFF)/255.0f;
	if(renderTarget->desc.Format == D3DFMT_X8R8G8B8)
		rgba[3] = 1.0f;
	IDirect3DSurface9 *depth = flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL) ? getMatchingDepth() : NULL;
	if(depth == NULL)
		flags &= ~(D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL);

	if(renderTarget->texture && flags & D3DCLEAR_TARGET)
		renderTarget->texture->mipsDirty = true;

	// Only what the viewport covers is cleared
	if(viewport.X == 0 && viewport.Y == 0 &&
	   viewport.Width >= renderTarget->desc.Width && viewport.Height >= renderTarget->desc.Height){
		UINT dsflags = 0;
		if(flags & D3DCLEAR_ZBUFFER)
			dsflags |= D3D11_CLEAR_DEPTH;
		if(flags & D3DCLEAR_STENCIL)
			dsflags |= D3D11_CLEAR_STENCIL;
		if(flags & D3DCLEAR_TARGET)
			context->ClearRenderTargetView(renderTarget->rtv, rgba);
		if(dsflags)
			context->ClearDepthStencilView(depth->dsv, dsflags, z, (UINT8)stencil);
	}else
		fill(renderTarget, depth, &viewport, flags, D3D11_COLOR_WRITE_ENABLE_ALL, rgba, z, stencil);
	return D3D_OK;
}

//
// Drawing
//

bool
IDirect3DDevice9::flush(D3DPRIMITIVETYPE type)
{
	int i;

	if(renderTarget == NULL || vertexShader == NULL || pixelShader == NULL ||
	   declaration == NULL && vertexShader->numInputs)
		return false;

	flushTargets();
	if(renderTarget->texture)
		renderTarget->texture->mipsDirty = true;

	if(viewportDirty){
		// The centers of pixels were at whole numbers in D3D9
		D3D11_VIEWPORT vp = { viewport.X + 0.5f, viewport.Y + 0.5f, (float)viewport.Width, (float)viewport.Height, viewport.MinZ, viewport.MaxZ };
		context->RSSetViewports(1, &vp);
		viewportDirty = false;
	}

	if(texturesDirty){
		GpuTextureView *views[NUMSTAGES];
		for(i = 0; i < NUMSTAGES; i++){
			views[i] = NULL;
			if(textures[i] && textures[i] != renderTarget->texture)
				views[i] = textures[i]->prepare();
			if(views[i] == NULL)
				views[i] = blackTexture;
		}
		context->PSSetShaderResources(0, NUMSTAGES, views);
		texturesDirty = false;
	}
	if(samplersDirty){
		GpuSampler *s[NUMSTAGES];
		for(i = 0; i < NUMSTAGES; i++)
			s[i] = getSampler(i);
		context->PSSetSamplers(0, NUMSTAGES, s);
		samplersDirty = false;
	}

	if(blendDirty){
		context->OMSetBlendState(getBlendState(!!states[D3DRS_ALPHABLENDENABLE], getWriteMask()), NULL, 0xFFFFFFFF);
		blendDirty = false;
	}
	if(depthDirty){
		UINT key[4] = { 0, 0, 0, 0 };
		key[0] = D3D11_COMPARISON_ALWAYS<<4;
		if(states[D3DRS_ZENABLE])
			key[0] = 1 | (states[D3DRS_ZWRITEENABLE] ? 2 : 0) | (states[D3DRS_ZFUNC] & 0xF)<<4;
		key[1] = D3D11_STENCIL_OP_KEEP | D3D11_STENCIL_OP_KEEP<<8 | D3D11_STENCIL_OP_KEEP<<16 |
			D3D11_COMPARISON_ALWAYS<<24;
		if(states[D3DRS_STENCILENABLE]){
			key[0] |= 1<<8;
			// The numbers are the same
			key[1] = states[D3DRS_STENCILFAIL] | states[D3DRS_STENCILZFAIL]<<8 |
				states[D3DRS_STENCILPASS]<<16 | states[D3DRS_STENCILFUNC]<<24;
			key[2] = (states[D3DRS_STENCILMASK] & 0xFF) | (states[D3DRS_STENCILWRITEMASK] & 0xFF)<<8;
		}
		context->OMSetDepthStencilState(getDepthState(key), states[D3DRS_STENCILREF] & 0xFF);
		depthDirty = false;
	}
	if(rasterizerDirty){
		context->RSSetState(getRasterizerState(states[D3DRS_CULLMODE], states[D3DRS_FILLMODE]));
		rasterizerDirty = false;
	}

	if(shadersDirty){
		bool alphaTest = states[D3DRS_ALPHATESTENABLE] && states[D3DRS_ALPHAFUNC] != D3DCMP_ALWAYS;
		context->VSSetShader(vertexShader->shader, NULL, 0);
		context->PSSetShader(alphaTest ? pixelShader->alphaTestShader : pixelShader->shader, NULL, 0);
		shadersDirty = false;
	}
	if(alphaTestDirty){
		float data[4] = { (float)(states[D3DRS_ALPHAREF] & 0xFF), 1.0f, 0.0f, 0.0f };
		DWORD func = states[D3DRS_ALPHAFUNC];
		if(func == D3DCMP_LESS || func == D3DCMP_LESSEQUAL)
			data[1] = 0.0f;
		if(func == D3DCMP_GREATER || func == D3DCMP_LESSEQUAL)
			data[0] += 1.0f;
		updateBuffer(alphaTestBuffer, data, sizeof(data));
		context->PSSetConstantBuffers(1, 1, &alphaTestBuffer);
		alphaTestDirty = false;
	}

	// Only send what the shader needs, skinning needs a lot more than the others
	UINT num = vertexShader->numConstants;
	if(num && (vsConstantsDirty || num > vsConstantsSent)){
		GpuBuffer *buffer = vsConstantBuffers[num > NUMLARGECONSTANTS ? 2 : num > NUMSMALLCONSTANTS];
		updateBuffer(buffer, vsConstants, num*16);
		context->VSSetConstantBuffers(0, 1, &buffer);
		vsConstantsDirty = false;
		vsConstantsSent = num;
	}
	num = pixelShader->numConstants;
	if(num && (psConstantsDirty || num > psConstantsSent)){
		updateBuffer(psConstantBuffer, psConstants, num*16);
		context->PSSetConstantBuffers(0, 1, &psConstantBuffer);
		psConstantsDirty = false;
		psConstantsSent = num;
	}
	if(vsIntConstantsDirty){
		updateBuffer(vsIntConstantBuffer, vsIntConstants, sizeof(vsIntConstants));
		context->VSSetConstantBuffers(1, 1, &vsIntConstantBuffer);
		vsIntConstantsDirty = false;
	}

	if(layoutDirty){
		GpuInputLayout *layout = vertexShader->numInputs ? declaration->getLayout(vertexShader) : NULL;
		if(layout == NULL && vertexShader->numInputs)
			return false;
		context->IASetInputLayout(layout);
		layoutDirty = false;
	}
	if(buffersDirty){
		GpuBuffer *buffers[NUMSTREAMS+1];
		UINT strides[NUMSTREAMS+1], offsets[NUMSTREAMS+1];
		for(i = 0; i < NUMSTREAMS; i++){
			IDirect3DVertexBuffer9 *b = streams[i].buffer;
			buffers[i] = NULL;
			strides[i] = offsets[i] = 0;
			if(b && b->prepare()){
				buffers[i] = b->buffer;
				strides[i] = streams[i].stride;
				offsets[i] = streams[i].offset + b->base;
			}
		}
		buffers[NUMSTREAMS] = zeroBuffer;
		strides[NUMSTREAMS] = offsets[NUMSTREAMS] = 0;
		context->IASetVertexBuffers(0, NUMSTREAMS+1, buffers, strides, offsets);
		buffersDirty = false;
	}
	if(topology != (int)type){
		// The numbers are the same
		context->IASetPrimitiveTopology((D3D11_PRIMITIVE_TOPOLOGY)type);
		topology = type;
	}
	return true;
}

static UINT
getNumVertices(D3DPRIMITIVETYPE type, UINT num)
{
	switch(type){
	case D3DPT_POINTLIST:		return num;
	case D3DPT_LINELIST:		return num*2;
	case D3DPT_LINESTRIP:		return num+1;
	case D3DPT_TRIANGLELIST:	return num*3;
	default:			return num+2;
	}
}

#define MAXPRIMITIVES 0xFFFFF

HRESULT
IDirect3DDevice9::DrawPrimitive(D3DPRIMITIVETYPE type, UINT start, UINT num)
{
	// can be a few less than none
	if(num == 0 || num > MAXPRIMITIVES)
		return D3DERR_INVALIDCALL;
	if(type == D3DPT_TRIANGLEFAN){
		if(num > NUMFANTRIANGLES || !flush(D3DPT_TRIANGLELIST))
			return D3DERR_INVALIDCALL;
		context->IASetIndexBuffer(fanIndexBuffer, DXGI_FORMAT_R16_UINT, 0);
		indicesDirty = true;
		context->DrawIndexed(num*3, 0, start);
	}else{
		if(!flush(type))
			return D3DERR_INVALIDCALL;
		context->Draw(getNumVertices(type, num), start);
	}
	return D3D_OK;
}

HRESULT
IDirect3DDevice9::DrawIndexedPrimitive(D3DPRIMITIVETYPE type, INT base, UINT, UINT, UINT start, UINT num)
{
	if(num == 0 || num > MAXPRIMITIVES || indices == NULL)
		return D3DERR_INVALIDCALL;
	if(type == D3DPT_TRIANGLEFAN){
		WORD *dst;
		const WORD *src = (const WORD*)indices->data + start;
		if(num > NUMFANTRIANGLES || start + num+2 > indices->length/2 ||
		   FAILED(fanBuffer->Lock(0, num*3*sizeof(WORD), (void**)&dst, D3DLOCK_DISCARD)))
			return D3DERR_INVALIDCALL;
		for(UINT i = 0; i < num; i++){
			*dst++ = src[0];
			*dst++ = src[i+1];
			*dst++ = src[i+2];
		}
		fanBuffer->Unlock();
		if(!flush(D3DPT_TRIANGLELIST))
			return D3DERR_INVALIDCALL;
		context->IASetIndexBuffer(fanBuffer->buffer, DXGI_FORMAT_R16_UINT, fanBuffer->base);
		indicesDirty = true;
		context->DrawIndexed(num*3, 0, base);
		return D3D_OK;
	}
	if(!flush(type))
		return D3DERR_INVALIDCALL;
	if(indicesDirty){
		if(!indices->prepare())
			return D3DERR_INVALIDCALL;
		context->IASetIndexBuffer(indices->buffer, DXGI_FORMAT_R16_UINT, indices->base);
		indicesDirty = false;
	}
	context->DrawIndexed(getNumVertices(type, num), start, base);
	return D3D_OK;
}

#endif
