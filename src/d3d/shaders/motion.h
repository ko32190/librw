// Only for D3D11: for all shaders that make or show motion vectors.
// See d3d11motion.cpp for the constants.

float4x4 clipToPrevClip	: register(c0);
float4 pixelToClip	: register(c4);	// scale and offset
float4 clipToPixel	: register(c5);	// scale, z: depth of a point that's infinitely far away
float4 cameraPlanes	: register(c6);	// near and far

Texture2D<float> depthTex	: register(t0);

// Everything is in pixels, y goes down

// Position without jitter
float2 getClip(float2 pixel)
{
	return pixel*pixelToClip.xy + pixelToClip.zw;
}

// From where it is now to where it was in the frame before
float2 getMotion(float2 pixel, float4 prev)
{
	// It was behind the camera, just point to something outside of the picture
	if(prev.w <= 0.001)
		return abs(clipToPixel.xy)*4.0;
	return (prev.xy/prev.w - getClip(pixel))*clipToPixel.xy;
}
