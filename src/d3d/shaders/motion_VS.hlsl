// Only for D3D11: draws something where it is now, and also knows where it was in the frame before

float4x4 combinedMat	: register(c0);
float4x4 prevCombinedMat	: register(c4);
#ifdef SKIN
float4x3 boneMatrices[64]	: register(c8);
float4x3 prevBoneMatrices[64]	: register(c200);
#endif

struct VS_in
{
	float4 Position		: POSITION;
#ifdef SKIN
	float4 Weights		: BLENDWEIGHT;
	int4 Indices		: BLENDINDICES;
#endif
};

struct VS_out
{
	float4 Position		: POSITION;
	float4 Prev		: TEXCOORD0;
};

VS_out main(in VS_in input)
{
	VS_out output;
#ifdef SKIN
	float3 vertex = float3(0.0, 0.0, 0.0);
	float3 prev = float3(0.0, 0.0, 0.0);
	for(int j = 0; j < 4; j++){
		vertex += mul(input.Position, boneMatrices[input.Indices[j]]).xyz * input.Weights[j];
		prev += mul(input.Position, prevBoneMatrices[input.Indices[j]]).xyz * input.Weights[j];
	}
	output.Position = mul(combinedMat, float4(vertex, 1.0));
	output.Prev = mul(prevCombinedMat, float4(prev, 1.0));
#else
	output.Position = mul(combinedMat, input.Position);
	output.Prev = mul(prevCombinedMat, input.Position);
#endif
	return output;
}
