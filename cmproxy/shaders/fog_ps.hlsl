// The low fog of the fog blend ([fog] blend with [fog] low > 0; 2026-10-11, the owner: "the fog
// should begin somewhat earlier, be very strong low down and thin out upward, and that thinning
// should get smaller with the distance").
//
// The game's own fog knows the distance only: it is Direct3D's fixed fog, the same at every height.
// So this one is laid over the finished world in the proxy's pass over it, like the haze: for every
// pixel the depth picture gives the place in the world, and the fog between the camera and that place
// is summed up along the line of sight. How thick the fog is at a place:
//   - full at and under the base height (the low, wide ground around the camera, from the map's own
//     heights), thinning out above it: to a third per Low.y yards near the camera;
//   - that height grows with the distance from the camera (it doubles every 1 / Low.w yards): near
//     by only the hollows are fogged and every rise stands clear, far off the fog stands high and
//     takes the hills too;
//   - none nearer than Low2.x yards, coming in over the stretch behind it;
//   - the sky gets a share of it only (Low2.w): laid on in full it hid the far ridges, which stand
//     in the fog's colour themselves, against a sky of the same colour (run cm-225).
// In the zone's own fog colour, so that it runs into the game's fog further out.
// The vertex shader is the air's (air_vs.hlsl): place on the screen and line of sight.
sampler2D depthTex : register(s12);    // the depth of the finished world
sampler2D waterTex : register(s13);    // the depth right after the water was drawn: its surface

float4 ProjW : register(c60);    // the world's projection: _33, _43; z = the top of its depth range
float4 ProjF : register(c61);    // the far terrain's projection: _33, _43; z = the bottom of its depth range, w = 1 / its width
float4 ViewR0 : register(c62);   // rows of the view rotation (world -> view)
float4 ViewR1 : register(c63);
float4 ViewR2 : register(c64);
float4 Cam : register(c65);
float4 FadeIn : register(c71);   // zw: the render distance and 1 / [far] mapFade (the air pass's constants)      // xyz the camera in the world

#include "fog_low.hlsli"      // Low, Low2, LowCol (c88..c90) and the sum along the line of sight

float4 main(float2 uv : TEXCOORD0, float3 ray : TEXCOORD1) : COLOR {
	float d = min(tex2D(depthTex, uv).r, tex2D(waterTex, uv).r);
	float len = length(ray);
	float3 dirV = ray / len;
	float3 dir = float3(dot(dirV, ViewR0.xyz), dot(dirV, ViewR1.xyz), dot(dirV, ViewR2.xyz));   // the line of sight, world axes
	float zWorld = ProjW.y / min(d / ProjW.z - ProjW.x, -1e-6);
	float zFar = ProjF.y / min((d - ProjF.z) * ProjF.w - ProjF.x, -1e-6);
	float sky = step(0.97, d);
	float dist = sky > 0.5 ? 4000.0 : min((d < 0.95 ? zWorld : zFar) * len, 4000.0);
	float fog = LowFog(dir, dist, sky);
	// the far terrain's own colour (its continent's map, cm-347) comes through at least [far] mapKeep (c65.w = 1 - it)
	if (d >= 0.95 && d < 0.97) fog = min(fog, lerp(1.0, Cam.w, smoothstep(0.0, 1.0, saturate((dist - FadeIn.z) * FadeIn.w))));
	if (LowCol.w > 0.5) return float4(fog, fog, fog, 1.0);
	return float4(LowCol.rgb, fog);
}
