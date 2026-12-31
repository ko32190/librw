#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#define WITH_D3D
#include "../rwbase.h"
#include "../rwerror.h"
#include "../rwplg.h"
#include "../rwrender.h"
#include "../rwpipeline.h"
#include "../rwobjects.h"
#include "../rwengine.h"
#include "rwd3d.h"
#include "rwd3d9.h"
#include "rwd3dimpl.h"

#ifdef RW_D3D12
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include "d3d12gpu.h"
#endif

// Lets other libraries use the command list, see rwd3d.h

namespace rw {
namespace d3d {

#ifdef RW_D3D12

static bool32 commandsBegun;

void*
getD3D12Device(void)
{
	return d3ddevice ? d3ddevice->device->d3d : nil;
}

void*
beginD3D12Commands(void)
{
	assert(!commandsBegun);
	commandsBegun = 1;
	return d3ddevice->device->list;
}

void*
useD3D12Texture(void *texture, bool32 write)
{
	IDirect3DTexture9 *tex = (IDirect3DTexture9*)texture;
	assert(commandsBegun);
	if(tex == nil || tex->resource == nil || !d3ddevice->device->useOutside(tex->resource, !!write))
		return nil;
	return tex->resource->resource;
}

void
endD3D12Commands(void)
{
	assert(commandsBegun);
	commandsBegun = 0;
	d3ddevice->device->resetListState();
}

void
waitForD3D12(void)
{
	if(d3ddevice){
		d3ddevice->device->waitIdle();
		// Other libraries can crash if they go on then
		d3ddevice->checkRemoved();
	}
}

bool32
makeShaderWritable(Raster *raster, bool32 oneChannel)
{
	D3dRaster *natras = GETD3DRASTEREXT(raster);
	IDirect3DTexture9 *tex;
	assert(raster->type == Raster::CAMERATEXTURE);
	if(FAILED(d3ddevice->CreateTexture(raster->width, raster->height, 1, D3DUSAGE_SHADERWRITE,
			oneChannel ? D3DFMT_L8 : (D3DFORMAT)natras->format, D3DPOOL_DEFAULT, &tex, nil)))
		return 0;
	if(natras->texture)
		((IDirect3DTexture9*)natras->texture)->Release();
	natras->texture = tex;
	return 1;
}

#endif

}
}
