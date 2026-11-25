// Pixel shader of the HD tiles (see hd_vs.hlsl). The ground's colour comes from the tile's own picture (its texture
// layers, alpha maps and baked shadows, no light in it), lit with the corners' normals the way the real terrain is lit
// (the far pass's ambient + sun * n.l, the light of the world's first terrain draw); fog, ground mist and the map's
// fog cap exactly as far_ps.hlsl gives the far land around it, so that the HD tiles fog like their neighbours.
float4 FogColor : register(c50);   // rgb
float4 FogRange : register(c51);   // x start, y end of the world's fog (yards of view depth), z the camera's height (world z), w the render distance
float4 SunDir : register(c52);     // xyz toward the sun (world axes, z up)
float4 SunCol : register(c53);     // rgb the sun's light, w ground mist: it thins out over this many yards of height
float4 AmbCol : register(c54);     // rgb the ambient light, w ground mist: how thick at sea level (0 = none)
float4 Ground : register(c55);     // w: beyond the render distance the rest of the fog closes in over about this many yards
float4 SeaCol : register(c56);     // rgb the colour of the far sea before light and fog
float4 MapAt : register(c57);      // w 1 = the far land takes its colour from the map (then its fog is capped as below)
float4 MapFade : register(c49);    // x 1 / [far] mapFade; y 1 = the impostors' fog self-test (the fog share as grey)
float4 MapCap : register(c59);     // x the most fog where the map gives the colour ([far] mapKeep)
float4 SeaBody : register(c120);   // xyz toward the sun or the moon, w the radius of its disc (radians)
float4 SeaGlint : register(c121);  // rgb its light on the water, w the open sea's roughness
float4 Magma : register(c123);     // rgb magma's colour (the mean of its texture, tools\hdtiles.py), w [far] hdTest: 1 = the HD tiles in a signal colour, 2 = the picture alone
float4 Slime : register(c124);     // rgb slime's colour
sampler2D pic : register(s12);     // the tile's picture, DXT1 with its mip levels

#include "sea_open.hlsli"
#include "far_depth.hlsli"

float4 HdColour(float4 rel, float4 nk, float2 uv) {
	float3 n = normalize(nk.xyz);
	float kind = nk.w;
	float3 even = AmbCol.rgb + SunCol.rgb * saturate(SunDir.z);
	float3 lit = AmbCol.rgb + SunCol.rgb * saturate(dot(n, SunDir.xyz));
	float3 albedo = tex2D(pic, uv).rgb;
	float3 ground = albedo * lit;
	// liquids: magma glows by itself (by night too), slime is lit, water has the open sea's look and glint
	if (kind > 3.5 && kind < 4.5) ground = Magma.rgb;
	else if (kind > 4.5) ground = Slime.rgb * lit;
	float wet = kind > 1.5 && kind < 3.5 ? 1.0 : 0.0;
	float3 sea = GlintOn(OpenSeaBody(SeaCol.rgb, even, FogColor.rgb), OpenSeaGlint(-normalize(rel.xyz), SeaBody, SeaGlint.rgb, SeaGlint.w));
	ground = lerp(ground, sea, wet);
	if (Magma.w > 1.5) return float4(kind < 1.5 ? albedo : ground, 1.0);
	if (Magma.w > 0.5) return float4(lerp(float3(0.0, 1.0, 1.0), ground, 0.4), 1.0);
	// fog as far_ps.hlsl: the world's ramp to the render distance, from there the rest closes in gently; ground mist
	float fog = OpenSeaFog(rel.w, FogRange.x, FogRange.y, FogRange.w, Ground.w);
	float height = rel.z + FogRange.z;
	float mist = AmbCol.w * exp(-max(height, 0.0) / max(SunCol.w, 1.0));
	fog = 1.0 - (1.0 - fog) * (1.0 - saturate(mist));
	// behind the render distance the land's colour comes up to [far] mapKeep, as on the map-coloured far land (the
	// picture covers every texel); the water fogs as the sea does
	float emerge = smoothstep(0.0, 1.0, saturate((rel.w - FogRange.w) * MapFade.x));
	fog = min(fog, lerp(1.0, MapCap.x, MapAt.w * emerge * (1.0 - wet)));
	if (MapFade.y > 0.5) return float4(fog, fog, 0.0, 1.0);
	return float4(lerp(ground, FogColor.rgb, fog), 1.0);
}

// main as until cm-374; mainCover writes the depth ([far] cover, see far_ps.hlsl), for a tile where the client lacks ground
float4 main(float4 rel : TEXCOORD0, float4 nk : TEXCOORD1, float2 uv : TEXCOORD2) : COLOR0 {
	return HdColour(rel, nk, uv);
}

struct HdOut { float4 c : COLOR0; float z : DEPTH0; };
HdOut mainCover(float4 rel : TEXCOORD0, float4 nk : TEXCOORD1, float2 uv : TEXCOORD2) {
	HdOut o;
	float open;
	o.z = FarDepth(rel, open);
	o.c = HdColour(rel, nk, uv);
	o.c.rgb = FarCoverTest(o.c.rgb, rel, open);
	return o;
}
