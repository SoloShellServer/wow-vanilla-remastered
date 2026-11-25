// Pixel shader for the far-terrain mesh (see far_vs.hlsl). Research, 2026-10-10: instead of one flat
// fog colour the far land gets
//   - the world's own fog, carried on. The client lets its fog be complete exactly at the render
//     distance, so by itself the far land lies in full fog. The proxy stretches the world's ramp
//     ([far] fogAtClip: the share of the fog reached at the render distance) and this shader carries
//     on from that share to full, so the far land joins the terrain in front of it without a step.
//   - light and shade: the mesh has no normals, so the facets' own slope is taken (from the
//     position's change across the screen) and lit by the sun like the terrain is.
//   - ground mist: more fog the nearer to sea level, so that ridges stand out of the haze at their feet.
float4 FogColor : register(c50);   // rgb
float4 FogRange : register(c51);   // x start, y end of the world's fog as the device has it (yards of view depth), z the camera's height (world z), w the render distance
float4 SunDir : register(c52);     // xyz toward the sun (world axes, z up), w relief: 0 = one colour, 1 = full light and shade
float4 SunCol : register(c53);     // rgb the sun's light, w ground mist: it thins out over this many yards of height
float4 AmbCol : register(c54);     // rgb the ambient light, w ground mist: how thick at sea level (0 = none)
float4 Ground : register(c55);     // rgb the colour of far ground before light and fog, w beyond the render distance the rest of the fog closes in over about this many yards
float4 SeaCol : register(c56);     // rgb the colour of the far sea before light and fog, w 1 = the ground's colour comes out of the picture
sampler2D probeTex : register(s15);   // one pixel: a running mean of (the far ground's colour, 1) that started at nothing (probe_ps.hlsl)
float4 MapAt : register(c57);      // the continent's map picture: xy where the camera stands in it (u from world y, v from world x), z its step per yard (-1 / 34133.33), w 1 = a picture is bound
float4 MapLook : register(c58);    // x how bright its colours are taken ([far] mapBright), y how much of the relief stays where it gives the colour ([far] mapRelief), z how far steep faces turn to rock ([far] mapRock)
float4 MapFade : register(c49);    // x 1 / the stretch behind the render distance over which the map's colour comes up out of the fog ([far] mapFade)
float4 MapCap : register(c59);     // x the most fog where the map gives the colour ([far] mapKeep shared by this fog, the haze and the low fog), y 1 = the fine ring is in, zw the camera's tile (tx, ty) it is centred on
sampler2D ringTex : register(s14); // the fine ring (cm-348): 16 x 16 slots of 128 pixels (the minimap) or 256 (a ground map, 2026-10-16), tile (tx, ty) in slot (tx & 15, ty & 15), the sampler wraps
sampler2D mapTex : register(s13);  // the continent's map picture (cmproxy_far_map<id>.bin of tools\farcolour.py, the minimap; or cmproxy_far_gmap<id>[r].bin of tools\groundmap.py, the ground textures without light): rgb the ground's colour; DXT1, black with alpha 0 where there is no picture
// The sea's glint (2026-10-15, the owner from the air over the Wetlands: the sun's path of light ended where
// the real water did). The same disc and light as on the water (cmproxy.cpp: OpenSeaLight).
float4 SeaBody : register(c120);   // xyz toward the sun or the moon (world axes, z up), w the radius of its disc (radians)
float4 SeaGlint : register(c121);  // rgb its light on the water (black: no glint), w the open sea's roughness (slope variance)
// The HD tiles (2026-10-16, cmproxy.cpp HdDraw): x0, y0, x1, y1 of their rectangle in tiles (x = tx from world y, y = ty
// from world x, the end exclusive); x1 = x0: none. The far mesh is left out there, the HD tiles stand in its place.
float4 HdRect : register(c122);
// The HD far land (2026-10-16, cmproxy.cpp HfDraw, hdfar_vs.hlsl): x0, y0, x1, y1 of the square of tiles round the camera
// whose .adt heights are in (the same tile units, end exclusive); x1 = x0: none. The far mesh is left out there; while
// the HD far land itself draws with this shader it is 0.
float4 HfRing : register(c125);

#include "sea_open.hlsli"
#include "far_depth.hlsli"

// main: as until cm-374, the depth as the projection gives it (the GPU tests it early); mainCover: the same colour with
// the depth written ([far] cover, far_depth.hlsli), only for a far tile where the client lacks ground (cmproxy.cpp
// FarCoverDraw): a pixel shader that writes the depth gives up the early test, and over the whole far land that cost
// 2.1 ms a frame at 2560 x 1440 (run wvr-p1)
float4 FarColour(float4 rel, float under) {
	float3 n = normalize(cross(ddx(rel.xyz), ddy(rel.xyz)));
	if (n.z < 0.0) n = -n;                                  // ground faces up, whichever way the screen runs
	float3 even = AmbCol.rgb + SunCol.rgb * saturate(SunDir.z);
	float3 lit = AmbCol.rgb + SunCol.rgb * saturate(dot(n, SunDir.xyz));
	// the ground's colour: out of the picture where the picture had far terrain to show, else the fixed one
	float4 probe = tex2D(probeTex, float2(0.5, 0.5));
	float3 earth = lerp(Ground.rgb, probe.rgb / max(probe.a, 0.004), saturate(probe.a * 4.0) * SeaCol.w);
	// Out of the continent's map where it has a picture (cm-347). Its texels without one are black with
	// alpha 0, so the filtered colour is already weighed by how much picture there is: laid over as it is.
	float2 mapUv = MapAt.xy + rel.yx * MapAt.z;
	float4 map = tex2D(mapTex, mapUv);
	// within 7 tiles of the camera's the fine ring, fading into the coarse map over the outermost tile
	float2 tileF = mapUv * 64.0;
	if (HdRect.z > HdRect.x && all(tileF >= HdRect.xy) && all(tileF < HdRect.zw)) clip(-1.0);
	if (HfRing.z > HfRing.x && all(tileF >= HfRing.xy) && all(tileF < HfRing.zw)) clip(-1.0);
	float4 fine = tex2D(ringTex, tileF / 16.0);
	float2 fromCam = abs(tileF - (MapCap.zw + 0.5));
	map = lerp(map, fine, saturate(7.5 - max(fromCam.x, fromCam.y)) * MapCap.y);
	float cover = saturate(map.a) * MapAt.w;
	float3 mapCol = map.rgb * (MapAt.w * MapLook.x);
	// The map is a view from above: a cliff gets the colour of its rim (grass on top of a rock face).
	// Where the facet stands steep, its colour turns to rock - the map's own colour, greyed and darker;
	// the facets are the .wdl's 33-yard ones, flatter than the real faces, so it starts at about 30 degrees.
	float steep = saturate((0.87 - n.z) / 0.3) * MapLook.z;
	float3 rock = lerp(dot(mapCol, float3(0.30, 0.59, 0.11)).xxx, mapCol, 0.35) * 0.8;
	mapCol = lerp(mapCol, rock * cover, steep);
	earth = earth * (1.0 - cover) + mapCol;
	// the minimap has its hills' shading baked in: of the proxy's own relief only MapLook.y stays there ([far] mapRelief);
	// a ground map has none, MapLook.y is [far] groundRelief there (1: lit fully, as the real terrain)
	float3 ground = earth * lerp(even, lit, SunDir.w * lerp(1.0, MapLook.y, cover));
	// research ([test] farMap = 1): the map's colour alone, no light, no fog; magenta where it has none
	if (MapLook.w > 0.5) return float4(cover > 0.01 ? map.rgb / max(map.a, 0.01) : float3(1.0, 0.0, 1.0), 1.0);
	// The far sea in the open sea's look (sea_open.hlsli), the same as the real water's far off and the sea
	// under the horizon's, with the sun's or the moon's glint on it. The first yard of depth is the shore,
	// so that the line is not as hard as the mesh is coarse.
	float3 sea = GlintOn(OpenSeaBody(SeaCol.rgb, even, FogColor.rgb), OpenSeaGlint(-normalize(rel.xyz), SeaBody, SeaGlint.rgb, SeaGlint.w));
	ground = lerp(ground, sea, saturate(under));
	// the world's ramp as far as the world goes (the render distance); from what it has reached there
	// the rest closes in gently. A ramp that is full before the render distance leaves the far land
	// in the plain fog colour, as the game has it.
	float fog = OpenSeaFog(rel.w, FogRange.x, FogRange.y, FogRange.w, Ground.w);
	float height = rel.z + FogRange.z;
	float mist = AmbCol.w * exp(-max(height, 0.0) / max(SunCol.w, 1.0));
	fog = 1.0 - (1.0 - fog) * (1.0 - saturate(mist));
	// At the render distance the far land has the fog the real land in front of it has; only behind it,
	// over [far] mapFade yards, does the map's colour come up to [far] mapKeep (the owner: the step from the
	// fogged land to the coloured far land was a hard line)
	float emerge = smoothstep(0.0, 1.0, saturate((rel.w - FogRange.w) * MapFade.x));
	// (the land's colour only: the sea fogs as the real water and the sea under the horizon do)
	fog = min(fog, lerp(1.0, MapCap.x, cover * emerge * (1.0 - saturate(under))));
	// the impostors' fog self-test ([impostor] fogTest, MapFade.y): the fog share as grey, blue 0 (the pictures: blue 1)
	if (MapFade.y > 0.5) return float4(fog, fog, 0.0, 1.0);
	return float4(lerp(ground, FogColor.rgb, fog), 1.0);
}

float4 main(float4 rel : TEXCOORD0, float under : TEXCOORD1) : COLOR0 {
	return FarColour(rel, under);
}

struct FarOut { float4 c : COLOR0; float z : DEPTH0; };
FarOut mainCover(float4 rel : TEXCOORD0, float under : TEXCOORD1) {
	FarOut o;
	float open;
	o.z = FarDepth(rel, open);
	o.c = FarColour(rel, under);
	o.c.rgb = FarCoverTest(o.c.rgb, rel, open);
	return o;
}
