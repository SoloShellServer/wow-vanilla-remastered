// Vertex shader of the HD far land (2026-10-16, cmproxy.cpp HfDraw; the owner: "can we bake the high-res adt into one
// draw call with the new maps and draw that instead of the low-res things?"). The tiles around the
// camera at the .adt's own detail - a corner every 4.17 yards (8.33 farther off) - in place of the client's .wdl mesh (a
// height every 33 yards). One grid for every tile (the vertex buffer: corner or middle, column and row), the heights out
// of two L16 textures of 16 x 16 slots that the proxy fills per tile from cmproxy_far_height<map>_<k>.bin
// (tools\farheights.py). Its output is far_vs.hlsl's, so far_ps.hlsl colours (the ground map's ring), lights and fogs it
// exactly as the far land - with the same water: where the map's water lies, the corner is lifted to it.
row_major float4x4 WVP : register(c200);    // world * view * projection of the far pass (FarBegin)
row_major float4x4 World : register(c204);  // its world matrix: minus the camera
float4 Sea : register(c208);                // x the sea's level, y 1 = the far land has water, z 1 = the water map is bound (as far_vs)
float4 HfTile : register(c210);             // xy: world x, y of the tile's corner (0, 0); z its lowest height; w its span (height = z + value * w)
float4 HfSlot : register(c211);             // xy: the corner texture's texel of corner (0, 0) (slot * 129); zw: the middle texture's of middle (0, 0) (slot * 128)
float4 HfStep : register(c212);             // x 1 / the corner texture's side, y 1 / the middle texture's side, z how deep the skirts hang (yards)
sampler2D waterTex : register(s1);          // the map's water (tools\farwater.py), as far_vs
sampler2D cornerTex : register(s2);         // the corners' heights: 16 x 16 slots of 129 x 129
sampler2D middleTex : register(s3);         // the cells' middles: 16 x 16 slots of 128 x 128

struct VSOut {
	float4 hpos : POSITION;
	float4 rel : TEXCOORD0;   // xyz: position relative to the camera, world axes (z up); w: view depth
	float under : TEXCOORD1;  // how far the ground lies under the water's level (yards, positive = under water)
};

// g: x the column, y the row on the corner grid (0..128; a middle at +0.5), z 1 = a middle, w 1 = a skirt corner
VSOut main(float4 g : POSITION) {
	VSOut o;
	float v;
	if (g.z > 0.5) v = tex2Dlod(middleTex, float4((HfSlot.zw + g.xy) * HfStep.y, 0.0, 0.0)).r;          // middle (c, r) at g = (c + 0.5, r + 0.5): its texel's centre
	else v = tex2Dlod(cornerTex, float4((HfSlot.xy + g.xy + 0.5) * HfStep.x, 0.0, 0.0)).r;
	float4 p = float4(HfTile.x - g.y * 4.16666667, HfTile.y - g.x * 4.16666667, HfTile.z + v * HfTile.w - g.w * HfStep.z, 1.0);
	// the water as far_vs.hlsl has it
	float level = Sea.x, has = 1.0;
	if (Sea.z > 0.5) {
		float2 lat = round((17066.6667 - p.yx) / 16.6666667);
		float w = tex2Dlod(waterTex, float4((lat + 0.5) / 2048.0, 0.0, 0.0)).r;
		has = w > 1.5 / 65535.0 ? 1.0 : 0.0;
		level = w * 6000.0 - 2000.0;
	}
	float wet = Sea.y * has;
	// Ground flush with the water (within 0.05 yards) is sea: the client's water covers it. Empty ocean tiles have their
	// last chunk row at exactly 0 - the sea's level - along the edge to a missing tile (Azeroth 26,36: the rest of the
	// tile at -501.5); as ground it was a straight sand bar on the sea (the water session's flight dn-8, 2026-10-16,
	// Baradin Bay). The .wdl mesh met that row only at a few corners: a dotted line. Beaches (ground above it) stay.
	float depth = level - p.z;
	if (has > 0.5 && abs(depth) < 0.05) depth = 1.0;
	o.under = has > 0.5 ? depth * Sea.y : -1000.0;
	p.z = lerp(p.z, max(p.z, level), wet);
	o.hpos = mul(p, WVP);
	o.rel.xyz = mul(p, World).xyz;
	o.rel.w = o.hpos.w;
	return o;
}
