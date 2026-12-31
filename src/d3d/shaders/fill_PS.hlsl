// Only for D3D11: fills with a colour

struct PS_INPUT
{
	float4 position		: POSITION;
};

float4 color : register(c0);

float4 main(PS_INPUT In) : COLOR
{
	return color;
}
