// Only for D3D11: motion vectors of everything that only moves because the camera does
// can be anything

#include "motion.h"

struct PS_INPUT
{
	float4 position		: POSITION;
};

float4 main(PS_INPUT In) : COLOR
{
	float depth = depthTex.Load(int3(In.position.xy, 0));
	// Nothing was drawn here, so it's the sky
	if(depth >= 1.0)
		depth = clipToPixel.z;
	float4 prev = mul(clipToPrevClip, float4(getClip(In.position.xy), depth, 1.0));
	return float4(getMotion(In.position.xy, prev), 0.0, 1.0);
}
