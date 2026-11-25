// Vertex shader the proxy binds for the client's terrain water (the client itself draws it with
// fixed-function vertex processing). Matrices are handed over as Direct3D stores them (row vectors).
row_major float4x4 WVP : register(c200);    // world * view * projection of this water chunk
row_major float4x4 World : register(c204);  // the chunk's world matrix: position relative to the camera

struct VSIn {
	float4 pos : POSITION;
	float3 normal : NORMAL;
	float2 uv0 : TEXCOORD0;   // into the colour ramp (depth of the water)
	float2 uv1 : TEXCOORD1;   // into the animated frame
};
struct VSOut {
	float4 hpos : POSITION;
	float2 uv0 : TEXCOORD0;
	float2 uv1 : TEXCOORD1;
	float4 wpos : TEXCOORD2;  // xyz: position relative to the camera, world axes (z up); w: view depth
	float4 clip : TEXCOORD3;
};

VSOut main(VSIn i) {
	VSOut o;
	float4 p = float4(i.pos.xyz, 1.0);
	o.hpos = mul(p, WVP);
	o.clip = o.hpos;
	o.wpos.xyz = mul(p, World).xyz;
	o.wpos.w = o.hpos.w;
	o.uv0 = i.uv0;
	o.uv1 = i.uv1;
	return o;
}
