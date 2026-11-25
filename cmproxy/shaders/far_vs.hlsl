// Vertex shader the proxy binds for the client's horizon pass: the coarse far-terrain mesh out of the
// continent's .wdl file (one tile = 545 vertices, a height every 33 yards), which the client draws
// beyond the render distance with fixed-function vertex processing and in the plain fog colour.
row_major float4x4 WVP : register(c200);    // world * view * projection of the pass
row_major float4x4 World : register(c204);  // its world matrix: the mesh is in world coordinates, this moves it to the camera
float4 Sea : register(c208);                // x the sea's level (world z), y 1 = the far land has water, z 1 = the water map is bound (waterTex)
// Where the far land is water and how high (tools\farwater.py, cmproxy.cpp FarWater): a lattice of half a chunk,
// 2048 x 2048, column from world y, row from world x; 0 = no water, 1 = no far land there at all (a hole of the
// .wdl, the water session's flag since 2026-10-16: the dome paints the sea there), else height = value * 6000 - 2000
// (value as 0..1). Read per corner (vertex texture fetch); the mesh's corners lie on the lattice's points.
sampler2D waterTex : register(s1);

struct VSOut {
	float4 hpos : POSITION;
	float4 rel : TEXCOORD0;   // xyz: position relative to the camera, world axes (z up); w: view depth
	float under : TEXCOORD1;  // how far the ground lies under the water's level (yards, positive = under water)
};

VSOut main(float4 pos : POSITION) {
	VSOut o;
	// The mesh knows only the ground. Where that lies under its water, the water's surface is drawn in its place:
	// the corner is lifted to the level, and the pixel shader is told how deep the ground was, so that the shore
	// runs where the ground crosses the level and not along the mesh. With the water map: only where the terrain
	// tiles have water, at its own height (lakes above the sea too; dry basins below the sea stay land - the
	// owner, 2026-10-15). Without it: everything below the sea's level, as until then.
	float4 p = float4(pos.xyz, 1.0);
	float level = Sea.x, has = 1.0;
	if (Sea.z > 0.5) {
		float2 lat = round((17066.6667 - pos.yx) / 16.6666667);
		float w = tex2Dlod(waterTex, float4((lat + 0.5) / 2048.0, 0.0, 0.0)).r;
		has = w > 1.5 / 65535.0 ? 1.0 : 0.0;          // 0 and 1 (a hole) are no water
		level = w * 6000.0 - 2000.0;
	}
	float wet = Sea.y * has;
	o.under = has > 0.5 ? (level - pos.z) * Sea.y : -1000.0;
	p.z = lerp(p.z, max(p.z, level), wet);
	o.hpos = mul(p, WVP);
	o.rel.xyz = mul(p, World).xyz;
	o.rel.w = o.hpos.w;
	return o;
}
