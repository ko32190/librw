// Only for D3D11: the finished picture to the signal of an HDR10 screen
// can be above 1.0

struct PS_INPUT
{
	float4 position		: POSITION;
};

float4 params : register(c0);	// x: brightness of 1.0 in nits, or 0.0 if the screen doesn't have HDR

Texture2D tex : register(t0);

float4 main(PS_INPUT In) : COLOR
{
	float3 color = max(tex.Load(int3(In.position.xy, 0)).rgb, 0.0);
	if(params.x <= 0.0)
		return float4(min(color, 1.0), 1.0);

	color = pow(color, 2.2)*params.x/10000.0;
	// BT.709 -> BT.2020
	color = float3(
		dot(color, float3(0.627404, 0.329283, 0.043313)),
		dot(color, float3(0.069097, 0.919540, 0.011362)),
		dot(color, float3(0.016391, 0.088013, 0.895595)));
	// SMPTE ST 2084
	color = pow(saturate(color), 0.1593017578125);
	color = pow((0.8359375 + 18.8515625*color)/(1.0 + 18.6875*color), 78.84375);

	// Half a step of noise hides that there are only 1024 of them
	float noise = frac(52.9829189*frac(dot(In.position.xy, float2(0.06711056, 0.00583715))));
	return float4(color + (noise - 0.5)/1023.0, 1.0);
}
