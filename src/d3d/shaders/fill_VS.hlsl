// Only for D3D11: covers the viewport with a triangle

float4 depth : register(c0);

float4 main(uint id : SV_VertexID) : POSITION
{
	return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, depth.x, 1.0);
}
