// Only for D3D11: motion vectors of something that moves
// can be anything

#include "motion.h"

struct PS_INPUT
{
	float4 position		: POSITION;
	float4 prev		: TEXCOORD0;
};

float4 main(PS_INPUT In) : COLOR
{
	// Only where it can be seen. This also knows about the holes in textures
	float depth = depthTex.Load(int3(In.position.xy, 0));
	if(abs(depth - In.position.z) > 0.000002)
		discard;
	return float4(getMotion(In.position.xy, In.prev), 0.0, 1.0);
}
