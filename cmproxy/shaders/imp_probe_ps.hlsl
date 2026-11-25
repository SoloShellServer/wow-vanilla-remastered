// Impostor phase 0 ([test] impProbe): a round spot with its own depth (oDepth). Alpha 1 (magenta): the depth
// in the viewport's range, MinZ + z * (MaxZ - MinZ); alpha 0 (cyan): z as the projection gives it.
float4 Depth : register(c120);     // x = the viewport's MinZ, y = MaxZ - MinZ

struct PIn {
	float2 uv : TEXCOORD0;
	float2 zw : TEXCOORD1;
	float4 colour : COLOR0;
};
struct POut {
	float4 colour : COLOR0;
	float depth : DEPTH;
};

POut main(PIn i) {
	clip(1.0 - dot(i.uv, i.uv));
	POut o;
	o.colour = float4(i.colour.rgb, 1.0);
	float z = i.zw.x / i.zw.y;
	o.depth = i.colour.a > 0.5 ? Depth.x + z * Depth.y : z;
	return o;
}
