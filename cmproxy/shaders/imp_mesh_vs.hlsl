// Impostors, decision 8 (the owner, 2026-10-19: "real 3D shape"): a large building's outside as geometry behind the
// end of the client's world (ImpMeshes in cmproxy.cpp; the meshes from tools\impostor\bake\farmesh.py). A corner in
// the WMO's own axes, scaled, turned and moved to where the building stands, relative to the camera.
float4 ToClip0 : register(c200);   // camera-relative world -> clip, by columns (the far land's projection)
float4 ToClip1 : register(c201);
float4 ToClip2 : register(c202);
float4 ToClip3 : register(c203);
float4 Place0 : register(c204);    // the placement by rows: scale times the turn | the placement point less the camera
float4 Place1 : register(c205);
float4 Place2 : register(c206);

struct VIn {
	float3 pos : POSITION;
	float3 nrm : NORMAL;
	float4 col : COLOR0;           // the colour of the corner's texture round it, times its vertex colour
};
struct VOut {
	float4 pos : POSITION;
	float3 nrm : TEXCOORD0;        // the normal in the world's axes (not of unit length)
	float4 rel : TEXCOORD1;        // xyz the point relative to the camera (world axes), w its view depth
	float4 col : TEXCOORD2;
};

VOut main(VIn i) {
	VOut o;
	float4 v = float4(i.pos, 1.0);
	float4 p = float4(dot(Place0, v), dot(Place1, v), dot(Place2, v), 1.0);
	o.pos = float4(dot(p, ToClip0), dot(p, ToClip1), dot(p, ToClip2), dot(p, ToClip3));
	o.nrm = float3(dot(Place0.xyz, i.nrm), dot(Place1.xyz, i.nrm), dot(Place2.xyz, i.nrm));
	o.rel = float4(p.xyz, o.pos.w);
	o.col = i.col;
	return o;
}
