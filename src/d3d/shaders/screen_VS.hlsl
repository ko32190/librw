// Only for D3D11: covers the whole render target. A bit more, because pixels are moved by a half like in D3D9

float4 main(uint id : SV_VertexID) : POSITION
{
	return float4(id == 1 ? 5.0 : -1.5, id == 2 ? -5.0 : 1.5, 0.0, 1.0);
}
