// Only for D3D11: shows the motion vectors, the depth or how good they are

#include "motion.h"

Texture2D<float2> motionTex	: register(t1);
Texture2D colorTex	: register(t2);
Texture2D prevColorTex	: register(t3);

struct PS_INPUT
{
	float4 position		: POSITION;
};

float3 sampleColor(float2 pixel, float2 size)
{
	float2 p = pixel - 0.5;
	float2 f = frac(p);
	int2 a = clamp(int2(floor(p)), 0, int2(size) - 1);
	int2 b = min(a + 1, int2(size) - 1);
	return lerp(lerp(prevColorTex.Load(int3(a, 0)).rgb, prevColorTex.Load(int3(b.x, a.y, 0)).rgb, f.x),
		lerp(prevColorTex.Load(int3(a.x, b.y, 0)).rgb, prevColorTex.Load(int3(b, 0)).rgb, f.x), f.y);
}

float4 main(PS_INPUT In) : COLOR
{
	int3 pixel = int3(In.position.xy, 0);
	float3 color;
#if defined(VIEW_DEPTH)
	// Close is bright, the sky is blue
	float depth = depthTex.Load(pixel);
	float z = cameraPlanes.x*cameraPlanes.y/(cameraPlanes.y - depth*(cameraPlanes.y - cameraPlanes.x));
	color = depth >= 1.0 ? float3(0.0, 0.0, 0.3) : exp2(-z/25.0);
#elif defined(VIEW_ERROR)
	// Get the picture of the frame before along the vectors, and compare it with this one
	float2 size = abs(clipToPixel.xy)*2.0;
	float2 from = In.position.xy + motionTex.Load(pixel);
	color = abs(colorTex.Load(pixel).rgb - sampleColor(from, size));
	if(any(from < 0.0) || any(from > size))
		color = float3(0.0, 0.0, 0.3);	// wasn't in the picture
#else
	// The colour is the direction and gets brighter with speed, 32 pixels are the brightest
	float2 motion = motionTex.Load(pixel);
	float speed = length(motion);
	float angle = speed > 0.0 ? atan2(motion.y, motion.x) : 0.0;
	color = saturate(0.5 + cos(angle - float3(0.0, 2.0944, 4.18879)))*saturate(sqrt(speed/32.0));
#endif
	return float4(color, 1.0);
}
