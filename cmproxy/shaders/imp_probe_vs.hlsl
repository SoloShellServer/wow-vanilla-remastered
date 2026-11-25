// Impostor phase 0 ([test] impProbe): squares turned to the camera, one per instance (see ImpProbe in cmproxy.cpp).
float4 ToClip0 : register(c200);   // world -> clip, by columns
float4 ToClip1 : register(c201);
float4 ToClip2 : register(c202);
float4 ToClip3 : register(c203);
float4 Right : register(c204);     // the camera's right in the world
float4 Up : register(c205);        // and its up
float4 Cam : register(c206);       // the camera in the world: the client draws the world around it (its view matrix has no translation)

struct VIn {
	float2 corner : TEXCOORD0;     // -1 or 1 twice (16-bit floats)
	float4 square : TEXCOORD1;     // place in the world, half the width (once per instance)
	float4 colour : COLOR0;
};
struct VOut {
	float4 pos : POSITION;
	float2 uv : TEXCOORD0;
	float2 zw : TEXCOORD1;
	float4 colour : COLOR0;
};

VOut main(VIn i) {
	VOut o;
	float4 p = float4(i.square.xyz - Cam.xyz + (Right.xyz * i.corner.x + Up.xyz * i.corner.y) * i.square.w, 1.0);
	o.pos = float4(dot(p, ToClip0), dot(p, ToClip1), dot(p, ToClip2), dot(p, ToClip3));
	o.uv = i.corner;
	o.zw = o.pos.zw;
	o.colour = i.colour;
	return o;
}
