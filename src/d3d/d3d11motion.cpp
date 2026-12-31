#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>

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

// Motion vectors.
//
// While the world is drawn, the matrices of every atomic are remembered. After that there are two steps:
// first all pixels get the motion that comes from the camera, which is known from their depth.
// Then everything that moved by itself is drawn again, only to the motion vectors
// and only where it's what can be seen.
//
// This doesn't know about vertices that are changed by the CPU, and about blended things
// that aren't in the depth buffer. Those get the motion of what's behind them.

#define PLUGIN_ID ID_DRIVER

namespace rw {
namespace d3d {

#ifdef RW_D3D11

float *uploadedBones;
int32 numUploadedBones;

// Same numbers as in the shaders
enum
{
	VSLOC_prevCombined = 4,
	VSLOC_bones = 8,
	VSLOC_prevBones = 200,
	MAXBONES = 64,

	PSLOC_clipToPrevClip = 0,
	PSLOC_pixelToClip = 4,
	PSLOC_clipToPixel = 5,
	PSLOC_cameraPlanes = 6
};

// An atomic that was drawn
struct MotionRecord
{
	RawMatrix world;
	d3d9::InstanceDataHeader *header;
	int32 numBones;
	int32 firstBone;	// into bones of the frame, 12 numbers for each
	int32 next;		// record of the same atomic, it can be drawn more than once
	int32 prev;		// of the frame before, -1 if it didn't move or wasn't there
};

struct MotionFrame
{
	RawMatrix view, proj;	// without jitter
	MotionRecord *records;
	int32 numRecords, maxRecords;
	float *bones;
	int32 numBones, maxBones;
};

// Plugin of atomics
struct MotionExt
{
	uint32 frame;	// when it was drawn last
	int32 first;	// records in that frame
	int32 last;
	int32 prevFirst;	// and in the one before, or -1
};
static int32 motionOffset;
#define MOTIONEXT(o) PLUGINOFFSET(MotionExt, o, motionOffset)

static struct
{
	bool32 active;
	bool32 ignore;
	Camera *camera;
	int32 width, height;
	float jitter[2];	// in pixels
	float clipJitter[2];

	uint32 frame;
	bool32 hasPrev;		// the frame before can be used
	MotionFrame frames[2];

	bool32 finished;	// textures are from the last frame
	IDirect3DTexture9 *motionTex;
	IDirect3DTexture9 *depthTex;
	int32 texWidth, texHeight;
	// for MOTIONVIEW_ERROR
	IDirect3DTexture9 *colorTex[2];
	uint32 colorFrame;

	void *screenVS;
	void *motionVS, *motionSkinVS;
	void *motionPS, *cameraPS;
	void *viewPS[NUM_MOTIONVIEWS];
	bool32 shadersMade;
} motion;

static MotionFrame *curFrame(void) { return &motion.frames[motion.frame & 1]; }
static MotionFrame *prevFrame(void) { return &motion.frames[~motion.frame & 1]; }

static void*
createMotionExt(void *object, int32 offset, int32)
{
	PLUGINOFFSET(MotionExt, object, offset)->frame = 0;
	return object;
}

static void*
copyMotionExt(void *dst, void*, int32 offset, int32)
{
	PLUGINOFFSET(MotionExt, dst, offset)->frame = 0;
	return dst;
}

void
registerMotionPlugin(void)
{
	motionOffset = Atomic::registerPlugin(sizeof(MotionExt), PLUGIN_ID,
		createMotionExt, nil, copyMotionExt);
}

//
// While drawing
//

void
setMotionJitter(float x, float y)
{
	motion.jitter[0] = x;
	motion.jitter[1] = y;
}

void
getMotionJitter(Camera *cam, float *jitter)
{
	bool32 on = motion.active && cam == motion.camera;
	jitter[0] = on ? motion.clipJitter[0] : 0.0f;
	jitter[1] = on ? motion.clipJitter[1] : 0.0f;
}

void
resetMotionVectors(void)
{
	motion.hasPrev = 0;
}

void
ignoreMotion(bool32 ignore)
{
	motion.ignore = ignore;
}

bool32
beginMotionVectors(Camera *cam)
{
	assert(!motion.active);
	motion.finished = 0;
	if(cam->projection != Camera::PERSPECTIVE || d3d9Globals.present.MultiSampleType != D3DMULTISAMPLE_NONE){
		motion.hasPrev = 0;
		return 0;
	}
	getRenderSize(cam, &motion.width, &motion.height);
	motion.clipJitter[0] = 2.0f*motion.jitter[0]/motion.width;
	motion.clipJitter[1] = -2.0f*motion.jitter[1]/motion.height;
	motion.camera = cam;
	motion.active = 1;
	motion.ignore = 0;
	motion.frame++;
	if(motion.frame <= 1)
		motion.frame = 2;	// atomics that were never drawn have 0
	curFrame()->numRecords = 0;
	curFrame()->numBones = 0;
	return 1;
}

static float
getDistance(RawMatrix *a, RawMatrix *b)
{
	float x = a->pos.x - b->pos.x;
	float y = a->pos.y - b->pos.y;
	float z = a->pos.z - b->pos.z;
	return x*x + y*y + z*z;
}

static bool
sameMotion(MotionFrame *f1, MotionRecord *r1, MotionFrame *f2, MotionRecord *r2)
{
	return memcmp(&r1->world, &r2->world, sizeof(RawMatrix)) == 0 &&
		r1->numBones == r2->numBones &&
		memcmp(&f1->bones[r1->firstBone*12], &f2->bones[r2->firstBone*12], r1->numBones*12*sizeof(float)) == 0;
}

void
captureMotion(Atomic *atomic, rw::InstanceDataHeader *header, float *bones, int32 numBones)
{
	int32 i;
	assert(numBones <= MAXBONES);
	if(!motion.active || motion.ignore || engine->currentCamera != motion.camera)
		return;

	MotionFrame *cur = curFrame();
	MotionFrame *prev = prevFrame();
	MotionExt *ext = MOTIONEXT(atomic);

	if(cur->numRecords >= cur->maxRecords){
		cur->maxRecords += 1024;
		cur->records = rwResizeT(MotionRecord, cur->records, cur->maxRecords, MEMDUR_EVENT | ID_DRIVER);
	}
	if(cur->numBones + MAXBONES > cur->maxBones){
		cur->maxBones += 32*MAXBONES;
		cur->bones = rwResizeT(float, cur->bones, cur->maxBones*12, MEMDUR_EVENT | ID_DRIVER);
	}

	MotionRecord *r = &cur->records[cur->numRecords];
	convMatrix(&r->world, atomic->getFrame()->getLTM());
	r->header = (d3d9::InstanceDataHeader*)header;
	r->numBones = numBones;
	r->firstBone = cur->numBones;
	r->next = -1;
	r->prev = -1;
	if(r->numBones)
		memcpy(&cur->bones[r->firstBone*12], bones, r->numBones*12*sizeof(float));

	if(ext->frame != motion.frame){
		ext->prevFirst = motion.hasPrev && ext->frame == motion.frame-1 ? ext->first : -1;
		ext->frame = motion.frame;
		ext->first = cur->numRecords;
	}else{
		MotionRecord *last = &cur->records[ext->last];
		if(last->header == r->header && sameMotion(cur, last, cur, r))
			return;	// another part of the same thing
		last->next = cur->numRecords;
	}
	ext->last = cur->numRecords;
	cur->numRecords++;
	cur->numBones += r->numBones;

	// The same atomic can be used for more than one thing, find the right one
	float best = 0.0f;
	for(i = ext->prevFirst; i >= 0; i = prev->records[i].next){
		MotionRecord *p = &prev->records[i];
		float dist = getDistance(&r->world, &p->world);
		if(p->numBones == r->numBones && (r->prev < 0 || dist < best)){
			best = dist;
			r->prev = i;
		}
	}
	if(r->prev >= 0 && sameMotion(cur, r, prev, &prev->records[r->prev]))
		r->prev = -1;
}

//
// After drawing
//

// States that are changed here, and what they're changed to
static const struct { D3DRENDERSTATETYPE state; DWORD value; } motionStates[] = {
	{ D3DRS_ZENABLE, FALSE },
	{ D3DRS_ZWRITEENABLE, FALSE },
	{ D3DRS_STENCILENABLE, FALSE },
	{ D3DRS_ALPHABLENDENABLE, FALSE },
	{ D3DRS_ALPHATESTENABLE, FALSE },
	{ D3DRS_CULLMODE, D3DCULL_NONE },
	{ D3DRS_FILLMODE, D3DFILL_SOLID },
	{ D3DRS_COLORWRITEENABLE, 0xF }
};

enum { NUMTEXTURES = 4 };

// The rest of librw remembers what it has set and doesn't notice anything of this
struct SavedState
{
	IDirect3DSurface9 *target, *depth;
	D3DVIEWPORT9 viewport;
	IDirect3DTexture9 *textures[NUMTEXTURES];
	DWORD states[nelem(motionStates)];
	float vsConstants[IDirect3DDevice9::NUMVSCONSTANTS][4];
	float psConstants[IDirect3DDevice9::NUMPSCONSTANTS][4];
};
static SavedState saved;

static bool32
saveState(void)
{
	uint32 i;
	if(FAILED(d3ddevice->GetRenderTarget(0, &saved.target)))
		return 0;
	if(FAILED(d3ddevice->GetDepthStencilSurface(&saved.depth)))
		saved.depth = nil;
	saved.viewport = d3ddevice->viewport;
	for(i = 0; i < NUMTEXTURES; i++){
		saved.textures[i] = d3ddevice->textures[i];
		if(saved.textures[i])
			saved.textures[i]->AddRef();
	}
	for(i = 0; i < nelem(motionStates); i++){
		d3ddevice->GetRenderState(motionStates[i].state, &saved.states[i]);
		d3ddevice->SetRenderState(motionStates[i].state, motionStates[i].value);
	}
	memcpy(saved.vsConstants, d3ddevice->vsConstants, sizeof(saved.vsConstants));
	memcpy(saved.psConstants, d3ddevice->psConstants, sizeof(saved.psConstants));
	return 1;
}

static void
restoreState(void)
{
	uint32 i;
	d3ddevice->SetRenderTarget(0, saved.target);
	d3ddevice->SetDepthStencilSurface(saved.depth);
	d3ddevice->SetViewport(&saved.viewport);
	saved.target->Release();
	if(saved.depth)
		saved.depth->Release();
	for(i = 0; i < NUMTEXTURES; i++){
		d3ddevice->SetTexture(i, saved.textures[i]);
		if(saved.textures[i])
			saved.textures[i]->Release();
	}
	for(i = 0; i < nelem(motionStates); i++)
		d3ddevice->SetRenderState(motionStates[i].state, saved.states[i]);
	d3ddevice->SetVertexShaderConstantF(0, saved.vsConstants[0], IDirect3DDevice9::NUMVSCONSTANTS);
	d3ddevice->SetPixelShaderConstantF(0, saved.psConstants[0], IDirect3DDevice9::NUMPSCONSTANTS);
}


static void
createMotionShaders(void)
{
	motion.shadersMade = 1;
	{
		static
#include "shaders/d3d11/screen_VS.h"
		motion.screenVS = createVertexShader((void*)g_vs20_main);
	}
	{
		static
#include "shaders/d3d11/motion_VS.h"
		motion.motionVS = createVertexShader((void*)g_vs20_main);
	}
	{
		static
#include "shaders/d3d11/motionSkin_VS.h"
		motion.motionSkinVS = createVertexShader((void*)g_vs20_main);
	}
	{
		static
#include "shaders/d3d11/motion_PS.h"
		motion.motionPS = createPixelShader((void*)g_ps20_main);
	}
	{
		static
#include "shaders/d3d11/motionCamera_PS.h"
		motion.cameraPS = createPixelShader((void*)g_ps20_main);
	}
	{
		static
#include "shaders/d3d11/motionView_PS.h"
		motion.viewPS[MOTIONVIEW_VECTORS] = createPixelShader((void*)g_ps20_main);
	}
	{
		static
#include "shaders/d3d11/motionViewDepth_PS.h"
		motion.viewPS[MOTIONVIEW_DEPTH] = createPixelShader((void*)g_ps20_main);
	}
	{
		static
#include "shaders/d3d11/motionViewError_PS.h"
		motion.viewPS[MOTIONVIEW_ERROR] = createPixelShader((void*)g_ps20_main);
	}
}

static void
releaseTexture(IDirect3DTexture9 **tex)
{
	if(*tex)
		(*tex)->Release();
	*tex = nil;
}

static void
releaseTextures(void)
{
	releaseTexture(&motion.motionTex);
	releaseTexture(&motion.depthTex);
	releaseTexture(&motion.colorTex[0]);
	releaseTexture(&motion.colorTex[1]);
	motion.finished = 0;
	motion.colorFrame = 0;
}

static bool32
createTextures(void)
{
	if(motion.motionTex && motion.texWidth == motion.width && motion.texHeight == motion.height)
		return 1;
	releaseTextures();
	motion.texWidth = motion.width;
	motion.texHeight = motion.height;
	if(FAILED(d3ddevice->CreateTexture(motion.width, motion.height, 1, D3DUSAGE_RENDERTARGET,
			D3DFMT_G16R16F, D3DPOOL_DEFAULT, &motion.motionTex, nil)) ||
	   FAILED(d3ddevice->CreateTexture(motion.width, motion.height, 1, D3DUSAGE_DEPTHSTENCIL,
			D3DFMT_INTZ, D3DPOOL_DEFAULT, &motion.depthTex, nil))){
		releaseTextures();
		return 0;
	}
	return 1;
}

static void
freeFrames(void)
{
	int32 i;
	for(i = 0; i < 2; i++){
		MotionFrame *f = &motion.frames[i];
		rwFree(f->records);
		rwFree(f->bones);
		memset(f, 0, sizeof(*f));
	}
	motion.hasPrev = 0;
}

void
freeMotionVectors(void)
{
	releaseTextures();
	// The window can be resized in the middle of a frame
	if(!motion.active)
		freeFrames();
}

void
closeMotionVectors(void)
{
	int32 i;
	motion.active = 0;
	freeMotionVectors();
	if(!motion.shadersMade)
		return;
	destroyVertexShader(motion.screenVS);
	destroyVertexShader(motion.motionVS);
	destroyVertexShader(motion.motionSkinVS);
	destroyPixelShader(motion.motionPS);
	destroyPixelShader(motion.cameraPS);
	for(i = 0; i < NUM_MOTIONVIEWS; i++)
		destroyPixelShader(motion.viewPS[i]);
	motion.shadersMade = 0;
}

void
cancelMotionVectors(Camera *cam)
{
	if(!motion.active)
		return;
	assert(cam == motion.camera);
	// for what comes after the world
	cam->devProj.at.x -= motion.clipJitter[0];
	cam->devProj.at.y -= motion.clipJitter[1];
	motion.active = 0;
	motion.hasPrev = 0;
}

typedef double Matrix44[4][4];

static void
mult(Matrix44 dst, Matrix44 a, Matrix44 b)
{
	for(int32 i = 0; i < 4; i++)
		for(int32 j = 0; j < 4; j++)
			dst[i][j] = a[i][0]*b[0][j] + a[i][1]*b[1][j] + a[i][2]*b[2][j] + a[i][3]*b[3][j];
}

static void
toDouble(Matrix44 dst, const RawMatrix *src)
{
	for(int32 i = 0; i < 16; i++)
		dst[i/4][i%4] = ((const float*)src)[i];
}

// Clip space of this frame to that of the frame before.
// Floats aren't good enough for this, the camera can be thousands of units away from the origin.
static void
getClipToPrevClip(MotionFrame *cur, MotionFrame *prev, float *out)
{
	Matrix44 view, proj, invView, invProj, prevView, prevProj, tmp, tmp2;
	int32 i, j;
	toDouble(view, &cur->view);
	toDouble(proj, &cur->proj);
	toDouble(prevView, &prev->view);
	toDouble(prevProj, &prev->proj);

	// Only rotation and translation
	memset(invView, 0, sizeof(invView));
	for(i = 0; i < 3; i++)
		for(j = 0; j < 3; j++){
			invView[i][j] = view[j][i];
			invView[3][i] -= view[3][j]*view[i][j];
		}
	invView[3][3] = 1.0;

	// x = X*p00 + Z*p20 + p30, y the same, z = Z*p22 + p32, w = Z
	memset(invProj, 0, sizeof(invProj));
	invProj[0][0] = 1.0/proj[0][0];
	invProj[1][1] = 1.0/proj[1][1];
	invProj[3][2] = 1.0;
	invProj[3][0] = -proj[2][0]/proj[0][0];
	invProj[3][1] = -proj[2][1]/proj[1][1];
	invProj[2][3] = 1.0/proj[3][2];
	invProj[3][3] = -proj[2][2]/proj[3][2];
	invProj[2][0] = -proj[3][0]/proj[0][0]*invProj[2][3];
	invProj[2][1] = -proj[3][1]/proj[1][1]*invProj[2][3];
	invProj[3][0] -= proj[3][0]/proj[0][0]*invProj[3][3];
	invProj[3][1] -= proj[3][1]/proj[1][1]*invProj[3][3];

	mult(tmp, invProj, invView);
	mult(tmp2, tmp, prevView);
	mult(tmp, tmp2, prevProj);
	for(i = 0; i < 16; i++)
		out[i] = (float)tmp[i/4][i%4];
}

static void
uploadMotionConstants(MotionFrame *cur, MotionFrame *prev)
{
	float consts[7][4];
	float w = (float)motion.width;
	float h = (float)motion.height;
	if(cur != prev)
		getClipToPrevClip(cur, prev, consts[PSLOC_clipToPrevClip]);
	else{
		RawMatrix identity;
		RawMatrix::setIdentity(&identity);
		memcpy(consts[PSLOC_clipToPrevClip], &identity, sizeof(identity));
	}
	// The center of the first pixel is at the very edge like in D3D9
	consts[PSLOC_pixelToClip][0] = 2.0f/w;
	consts[PSLOC_pixelToClip][1] = -2.0f/h;
	consts[PSLOC_pixelToClip][2] = -1.0f - 1.0f/w - motion.clipJitter[0];
	consts[PSLOC_pixelToClip][3] = 1.0f + 1.0f/h - motion.clipJitter[1];
	consts[PSLOC_clipToPixel][0] = w/2.0f;
	consts[PSLOC_clipToPixel][1] = -h/2.0f;
	consts[PSLOC_clipToPixel][2] = cur->proj.at.z;
	consts[PSLOC_clipToPixel][3] = 0.0f;
	consts[PSLOC_cameraPlanes][0] = motion.camera->nearPlane;
	consts[PSLOC_cameraPlanes][1] = motion.camera->farPlane;
	consts[PSLOC_cameraPlanes][2] = 0.0f;
	consts[PSLOC_cameraPlanes][3] = 0.0f;
	d3ddevice->SetPixelShaderConstantF(0, consts[0], nelem(consts));
}

static void
drawScreen(void *shader)
{
	setVertexShader(motion.screenVS);
	setPixelShader(shader);
	d3ddevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
}

static void
drawMovingAtomics(MotionFrame *cur, MotionFrame *prev)
{
	int32 i;
	uint32 j;
	RawMatrix prevViewProj, worldView, combined;

	setPixelShader(motion.motionPS);
	for(i = 0; i < cur->numRecords; i++){
		MotionRecord *r = &cur->records[i];
		if(r->prev < 0)
			continue;
		MotionRecord *p = &prev->records[r->prev];
		d3d9::InstanceDataHeader *header = r->header;

		setStreamSource(0, header->vertexStream[0].vertexBuffer, 0, header->vertexStream[0].stride);
		setIndices(header->indexBuffer);
		setVertexDeclaration(header->vertexDeclaration);
		setVertexShader(r->numBones ? motion.motionSkinVS : motion.motionVS);

		// Has to be calculated like in uploadMatrices, or the depth is different
		RawMatrix::mult(&worldView, &r->world, &motion.camera->devView);
		RawMatrix::mult(&combined, &worldView, &motion.camera->devProj);
		d3ddevice->SetVertexShaderConstantF(VSLOC_combined, (float*)&combined, 4);
		RawMatrix::mult(&worldView, &p->world, &prev->view);
		RawMatrix::mult(&prevViewProj, &worldView, &prev->proj);
		d3ddevice->SetVertexShaderConstantF(VSLOC_prevCombined, (float*)&prevViewProj, 4);
		if(r->numBones){
			d3ddevice->SetVertexShaderConstantF(VSLOC_bones, &cur->bones[r->firstBone*12], r->numBones*3);
			d3ddevice->SetVertexShaderConstantF(VSLOC_prevBones, &prev->bones[p->firstBone*12], p->numBones*3);
		}

		d3d9::InstanceData *inst = header->inst;
		for(j = 0; j < header->numMeshes; j++, inst++)
			d3ddevice->DrawIndexedPrimitive((D3DPRIMITIVETYPE)header->primType, inst->baseIndex,
				0, inst->numVertices, inst->startIndex, inst->numPrimitives);
	}
}

bool32
endMotionVectors(Camera *cam)
{
	if(!motion.active)
		return 0;
	assert(cam == motion.camera && engine->currentCamera == cam);

	MotionFrame *cur = curFrame();
	MotionFrame *prev = prevFrame();
	bool32 ok = 0;

	cur->view = cam->devView;
	cur->proj = cam->devProj;
	cur->proj.at.x -= motion.clipJitter[0];
	cur->proj.at.y -= motion.clipJitter[1];
	if(!motion.hasPrev)
		for(int32 i = 0; i < cur->numRecords; i++)
			cur->records[i].prev = -1;	// could have been reset after they were drawn

	if(!motion.shadersMade)
		createMotionShaders();
	flushCache();
	if(motion.screenVS && motion.motionVS && motion.motionSkinVS && motion.motionPS && motion.cameraPS &&
	   createTextures() && saveState()){
		IDirect3DSurface9 *surf;
		if(saved.depth && SUCCEEDED(d3ddevice->copyDepth(saved.depth, motion.depthTex))){
			motion.motionTex->GetSurfaceLevel(0, &surf);
			d3ddevice->SetRenderTarget(0, surf);
			d3ddevice->SetDepthStencilSurface(nil);
			surf->Release();
			d3ddevice->SetTexture(0, motion.depthTex);

			uploadMotionConstants(cur, motion.hasPrev ? prev : cur);
			drawScreen(motion.cameraPS);
			drawMovingAtomics(cur, prev);
			ok = 1;
		}
		restoreState();
	}

	cancelMotionVectors(cam);
	motion.hasPrev = 1;
	motion.finished = ok;
	return ok;
}

IDirect3DTexture9 *getMotionTexture(void) { return motion.finished ? motion.motionTex : nil; }
IDirect3DTexture9 *getMotionDepthTexture(void) { return motion.finished ? motion.depthTex : nil; }

void
showMotionVectors(MotionView view)
{
	int32 i;
	if(!motion.finished || motion.viewPS[view] == nil)
		return;
	flushCache();
	if(!saveState())
		return;

	IDirect3DTexture9 *color = nil, *prevColor = nil;
	if(view == MOTIONVIEW_ERROR){
		IDirect3DSurface9 *surf;
		bool32 ok = 1;
		for(i = 0; i < 2; i++)
			if(motion.colorTex[i] == nil)
				ok = SUCCEEDED(d3ddevice->CreateTexture(motion.width, motion.height, 1, D3DUSAGE_RENDERTARGET,
					D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &motion.colorTex[i], nil)) && ok;
		if(ok){
			color = motion.colorTex[motion.frame & 1];
			prevColor = motion.colorTex[~motion.frame & 1];
			color->GetSurfaceLevel(0, &surf);
			d3ddevice->StretchRect(saved.target, nil, surf, nil, D3DTEXF_NONE);
			surf->Release();
			// The first time there's nothing to compare it with
			if(motion.colorFrame != motion.frame-1)
				prevColor = color;
			motion.colorFrame = motion.frame;
		}
	}
	if(view != MOTIONVIEW_ERROR || color){
		MotionFrame *cur = curFrame();
		d3ddevice->SetTexture(0, motion.depthTex);
		d3ddevice->SetTexture(1, motion.motionTex);
		d3ddevice->SetTexture(2, color);
		d3ddevice->SetTexture(3, prevColor);
		uploadMotionConstants(cur, cur);
		drawScreen(motion.viewPS[view]);
	}
	restoreState();
}

#endif

}
}
