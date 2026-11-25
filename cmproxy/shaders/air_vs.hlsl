// Vertex shader of the proxy's pass over the finished world ("the air"): one triangle that covers the
// screen. Its corners come in as clip coordinates; the shader hands the pixel shader the place on the
// screen and the line of sight through it.
float4 Screen : register(c200);   // 1 / width, 1 / height of the picture
float4 Proj : register(c201);     // _11, _22 of the world's projection

struct VSOut {
	float4 hpos : POSITION;
	float2 uv : TEXCOORD0;    // into the depth picture
	float3 ray : TEXCOORD1;   // the line of sight in view space, scaled to view depth 1
};

VSOut main(float4 pos : POSITION) {
	VSOut o;
	// Direct3D 9 puts pixel centres half a pixel off: shift the triangle so that they meet the texels
	o.hpos = float4(pos.x - Screen.x, pos.y + Screen.y, 0.5, 1.0);
	o.uv = pos.xy * float2(0.5, -0.5) + 0.5;
	o.ray = float3(pos.x / Proj.x, pos.y / Proj.y, 1.0);
	return o;
}
