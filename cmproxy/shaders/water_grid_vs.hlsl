// Vertex shader of the proxy's own water grid: waves as geometry. The grid stands in for one chunk of
// the client's water (9 x 9 vertices, one every 4.17 yards); its vertices carry only their place in
// the chunk, in units of the client's cells. This shader puts each one on the client's surface (the
// 81 heights, interpolated) and lifts it by the waves of waves.hlsli.
#include "waves.hlsli"

row_major float4x4 WVP : register(c200);    // world * view * projection of this water chunk
row_major float4x4 World : register(c204);  // the chunk's world matrix: position relative to the camera
float4 WaveP : register(c208);     // x the waves' clock, y yards per unit of wave height, z wave size, w water depth at which the waves reach full height
float4 AnchorV : register(c209);   // xy: camera-relative -> world-fixed, z: distance at which the grid gets coarser for the first time, w: the wash at the shore, yards up and down
float4 ProjV : register(c210);     // _11, _22, _33, _43 of the projection
float4 DepthV : register(c211);    // x the viewport's MinZ, y 1 / (MaxZ - MinZ), zw half a pixel
float4 Heights[21] : register(c212);  // the client's 81 vertices: local z
float4 Ramps[21] : register(c233);    // and their coordinate into the colour ramp
float4 Origin : register(c254);    // xy: local position of vertex 0, z: the wash at the shore, 2 pi / seconds, w: strength of the short waves
float4 Steps : register(c255);     // xy: step to the next row, zw: step to the next column
sampler2D depthTex : register(s0); // the depth buffer before the water (vertex sampler 0)

static const float FINEST = 8.0;       // grid vertices per cell of the client at the finest level (cmproxy.cpp: GRID / 8)
static const float SPACING = 33.3333 / 64.0; // yards between two of them

struct VSOut {
	float4 hpos : POSITION;
	float2 uv0 : TEXCOORD0;   // into the colour ramp
	float2 uv1 : TEXCOORD1;   // row and column in the chunk, 0..8: the pixel shader cuts out cells without water
	float4 wpos : TEXCOORD2;  // xyz: position relative to the camera, world axes (z up); w: view depth
	float4 clip : TEXCOORD3;
};

// One of 81 numbers packed four to a register.
float Pick(float4 table[21], float index) {
	float q = floor(index * 0.25 + 0.01);
	return dot(table[(int)q], saturate(1.0 - abs(float4(0.0, 1.0, 2.0, 3.0) - (index - q * 4.0))));
}
float Corner(float4 table[21], float2 g) {
	float2 cell = min(floor(g), 7.0);
	float2 f = g - cell;
	float i = cell.x * 9.0 + cell.y;
	return lerp(lerp(Pick(table, i), Pick(table, i + 1.0), f.y), lerp(Pick(table, i + 9.0), Pick(table, i + 10.0), f.y), f.x);
}
float3 Place(float2 g) {
	return float3(Origin.xy + g.x * Steps.xy + g.y * Steps.zw, Corner(Heights, g));
}

// How coarse the surface is at a distance: 0 = the finest grid ... 3 = the client's own spacing. It
// grows smoothly over the last 30 % before each border (cmproxy.cpp picks a chunk's grid by the
// same distances, GRID_FROM = 1, 2 and 4 times AnchorV.z).
float Level(float dist) {
	float first = AnchorV.z;
	return saturate((dist - 0.7 * first) / (0.3 * first)) + saturate((dist - 1.4 * first) / (0.6 * first)) + saturate((dist - 2.8 * first) / (1.2 * first));
}

// A wave is lifted only where the surface has at least four vertices per wavelength, and it fades
// out before the distance at which the surface gets too coarse for it.
float GridFade(float yards, float dist) {
	float need = yards / 4.0;
	float first = AnchorV.z;
	float reach = need < SPACING ? 0.0 : need < 2.0 * SPACING ? 0.7 * first : need < 4.0 * SPACING ? 1.4 * first : need < 8.0 * SPACING ? 2.8 * first : 1.0e6;
	return saturate((reach - dist) / (reach * 0.25 + 0.001));
}

VSOut main(float2 g : POSITION) {
	VSOut o;
	// Two chunks next to each other may use grids of different fineness. So that no gap opens between
	// them, a vertex the coarser grid does not have slides onto its neighbour as the distance grows:
	// where the surface is "level 1.4", the vertices only the finest grid has are gone, those only the
	// second has are 40 % of the way. Both chunks compute this from the distance alone, so they agree.
	float level = Level(length(mul(float4(Place(g), 1.0), World).xyz));
	float2 u = g * FINEST;
	for (int m = 0; m < 3; m++) {
		float step = exp2(m + 1.0);
		u -= frac(u / step) * step * saturate(level - m);
	}
	g = u / FINEST;

	float3 pos = Place(g);
	float4 flat = mul(float4(pos, 1.0), WVP);
	float3 wp = mul(float4(pos, 1.0), World).xyz;
	float dist = max(length(wp), 0.01);

	// How deep the water is under this vertex, measured like the pixel shader does: along the line of
	// sight to what lies behind, then straight down. Off the screen the nearest pixel at the edge counts.
	float w = max(flat.w, 0.05);
	float2 uv = saturate(flat.xy / w * float2(0.5, -0.5) + 0.5) + DepthV.zw;
	float d = (tex2Dlod(depthTex, float4(uv, 0.0, 0.0)).r - DepthV.x) * DepthV.y;
	float along = (ProjV.w / min(d - ProjV.z, -1e-6) - w) * dist / w;
	// Shallow water is calm. Something in front of the water: land right at the shore calms too, a
	// tree or a rock far in front hides open water, which keeps its waves.
	float calm = along >= 0.0 ? saturate(along * abs(wp.z) / dist / WaveP.w) : saturate((-along - 2.0) / 4.0);
	float coast = 1.0 - calm;     // 1 at the waterline (and under the beach next to it), 0 in deep water
	calm = 0.06 + 0.94 * calm;

	float4 turn;
	float2 p = (wp.xy + AnchorV.xy) / WaveP.z;
	float2 q = Bend(p, turn);
	float foot = Footprint(dist, wp.z, WaveP.z);
	float height = 0.0;
	for (int i = 0; i < GEO_WAVES; i++)
		height += (i < SHORT_FROM ? 1.0 : Origin.w) * WaveOn(WAVE[i].z, foot) * GridFade(WAVE[i].z * WaveP.z, dist) * WaveHeight(WAVE[i], GROUP[i], q, WaveP.x);
	// no height at all from the last border on: there the client's own flat vertices take over
	// plus the wash: where the waves are calmed down, the level itself goes up and down, and the
	// waterline runs up the beach and back
	pos.z += (height * WaveP.y * calm + AnchorV.w * coast * Swash(p, WaveP.x, Origin.z).x) * saturate((4.0 * AnchorV.z - dist) / (1.2 * AnchorV.z));

	o.hpos = mul(float4(pos, 1.0), WVP);
	o.clip = o.hpos;
	o.wpos.xyz = mul(float4(pos, 1.0), World).xyz;
	o.wpos.w = o.hpos.w;
	o.uv0 = float2(0.5, Corner(Ramps, g));
	o.uv1 = g;
	return o;
}
