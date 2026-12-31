// Only for D3D12: makes a level of a texture from the one before it

struct PS_INPUT
{
	float4 position		: POSITION;
};

float4 size : register(c0);	// of the level before

Texture2D tex : register(t0);

float4 main(PS_INPUT In) : COLOR
{
	int2 p = int2(In.position.xy)*2;
	int2 last = int2(size.xy) - 1;
	return (tex.Load(int3(min(p, last), 0)) +
		tex.Load(int3(min(p + int2(1, 0), last), 0)) +
		tex.Load(int3(min(p + int2(0, 1), last), 0)) +
		tex.Load(int3(min(p + int2(1, 1), last), 0)))*0.25;
}
