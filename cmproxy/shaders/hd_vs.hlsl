// Vertex shader of the HD tiles (cmproxy.cpp HdDraw, tools\hdtiles.py, 2026-10-16): chosen terrain tiles - Blackrock
// Mountain - at the .adt's own detail (a corner every 4.17 yards), drawn in the client's far pass with the far land's
// projection, in place of its coarse .wdl mesh there (a height every 33 yards). The corners are in world coordinates,
// as the far mesh's are, so the far pass's own matrices place them.
row_major float4x4 WVP : register(c200);    // world * view * projection of the far pass (FarBegin)
row_major float4x4 World : register(c204);  // its world matrix: minus the camera
float4 Tile : register(c209);               // x tx, y ty of the tile drawn: where its picture lies

struct VSOut {
	float4 hpos : POSITION;
	float4 rel : TEXCOORD0;   // xyz: position relative to the camera, world axes (z up); w: view depth
	float4 nk : TEXCOORD1;    // xyz: the normal (world axes); w: the kind - 0 ground, 1 skirt, 2 river or lake, 3 ocean, 4 magma, 5 slime
	float2 uv : TEXCOORD2;    // in the tile's picture: column from world y, row from world x
};

VSOut main(float3 pos : POSITION, float4 nk : COLOR0) {
	VSOut o;
	float4 p = float4(pos, 1.0);
	o.hpos = mul(p, WVP);
	o.rel.xyz = mul(p, World).xyz;
	o.rel.w = o.hpos.w;
	o.nk = float4(nk.xyz * 2.0 - 1.0, round(nk.w * 255.0));
	o.uv = (17066.6667 - pos.yx) / 533.333333 - Tile.xy;
	return o;
}
