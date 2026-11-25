// The sky's colour for every pixel ([sky] dome). The client paints its sky as a mesh of 122 corners:
// the zenith, five rings at 16.8, 9.8, 3.7, 1.8 and 0 degrees above the horizon and a point straight
// down, coloured sky top, sky middle, band 1, band 2, smog and fog of the light data (measured, run
// cm-197), blended in straight lines from corner to corner. That shows as kinks at every ring, as
// steps of the 8-bit picture in the long soft stretches, and the sun has no light of its own in it.
//
// Here the same six colours come as a small table by height (the proxy reckons the client's own run
// of colours between the rings and rounds its kinks, see DomeTable in cmproxy.cpp), and on top:
//   - the sun's light in the air: a tight glow around it and a wide soft one over its half of the sky
//   - the twilight arch: while the sun stands low or just under the horizon, the horizon glows
//     toward it
// both in the zone's own "sun halo" colour, so the sky keeps the mood the zone was given;
//   - a grain of half a colour step against the 8-bit steps.
//
// Below the horizon: the sea (2026-10-15). The dome is drawn first and everything else in front of it, so
// what is left of it under the level of the eye is where neither the real terrain, the real water nor the
// far terrain stands - over the open ocean, beyond the .wdl's tiles. Flying high, the owner saw the sky go
// on down there, clouds and all ("a band below the horizon, bluish, with clouds rendered in - or meant as
// a mirror image"), cut off from the sky above by a fine line. Now that is the sea out to the horizon, in
// the very look the far terrain's sea and the far real water have (sea_open.hlsli), the sun's path of
// light on it, and it melts into the sky's own colour where it meets the horizon.
sampler lut : register(s15);     // x = sqrt(sine of the height above the horizon): the sky's colour there
float4 Sun : register(c60);      // xyz toward the sun (world axes, z up), w strength of its glow
float4 Halo : register(c61);     // rgb the zone's sun halo colour, w strength of the twilight arch
float4 Look : register(c62);     // x grain (0 = none, 1 = half a step of 255), y 1 = the far land's water map is bound (waterTex), z [sky] domeSoft (0 = off), w [sky] domeTop
float4 SeaCol : register(c63);   // rgb the far sea's colour before light and fog ([far] seaR/G/B), w 1 = the sea under the horizon is drawn
float4 SeaFogA : register(c64);  // x, y the world's fog start and end as the device has it, z the render distance, w the yards over which the rest of the fog closes in behind it
float4 SeaCam : register(c65);   // x the camera's height over the sea (yards), y the far sea's ground mist ([far] mist), zw the camera's world x, y
// The far land's water map (tools\farwater.py, cmproxy.cpp FarWater): 2048 x 2048 points of half a chunk, column
// from world y, row from world x; the value 1 (of 65535) = no far land there, a hole of the .wdl.
sampler2D waterTex : register(s14);
float4 SeaFogCol : register(c66);// rgb the world's fog colour
float4 SeaEven : register(c67);  // rgb the even light on the far sea (ambient + the sun by its height)
float4 SeaFwd : register(c68);   // xyz the camera's line of sight (world axes): a distance times its share along it is the view depth
float4 SeaDepth : register(c69); // the far terrain's depth: x the bottom of its depth range, y its width (0: write no depth), z, w its projection's _33 and _43
float4 SeaBody : register(c120); // xyz toward the sun or the moon, w the radius of its disc (radians)
float4 SeaGlint : register(c121);// rgb its light on the water (black: no glint), w the open sea's roughness

#include "sea_open.hlsli"

// [sky] domeSoft (2026-10-26, the owner: looking into the low sun the whole sky round it was one white): the sun's light
// goes onto the sky in full up to the knee's brightness (each colour on its own); above it, it fills what is left up to
// top along a curve that starts with the slope 1 and never gets there. Added straight, a low sun's tight glow and the
// twilight arch over a sky already pale at the horizon cut every colour off at 255 from 20 degrees round it (run wvr-s5).
// The sky's own colour is never taken down. The haze takes the same colour of the sky (air_haze.hlsli).
float3 SoftOnto(float3 base, float3 add, float knee, float top) {
	float3 full = min(add, max(knee - base, 0.0));
	float3 from = max(base, knee);
	float3 room = max(top - from, 1e-3);
	return base + full + room * (1.0 - exp(-(add - full) / room)) * step(from, top);
}

// The sky in the direction d (normalised, world axes).
float3 SkyColour(float3 d) {
	float up = saturate(d.z);
	float3 sky = tex2D(lut, float2(sqrt(up), 0.5)).rgb;
	float c = dot(d, Sun.xyz);
	// the sun counts while it is above the horizon and fades out until 14 degrees below it
	float there = saturate((Sun.z + 0.24) / 0.24);
	float tight = pow(saturate(c), 48.0), wide = pow(saturate(c * 0.5 + 0.5), 6.0);
	// low: 1 with the sun on the horizon, 0 from 25 degrees up
	float low = saturate(1.0 - Sun.z / 0.42);
	float2 a = normalize(d.xy + 1e-5), s = normalize(Sun.xy + 1e-5);
	float toward = saturate(dot(a, s) * 0.5 + 0.5);
	float arch = low * there * pow(toward, 3.0) * exp(-abs(d.z) * 9.0) * saturate(1.0 + d.z * 8.0);
	float3 add = Halo.rgb * (Sun.w * there * (0.30 * tight + 0.10 * wide) + Halo.w * arch * 0.40);
	return Look.z > 0.0 ? SoftOnto(sky, add, Look.z, Look.w) : sky + add;
}

// The sea also writes its depth, as the far terrain would at that distance (the proxy opens the depth
// range and the writing for this draw): to every pass after it - the haze, the sun's rays, the shadows of
// hills - it is then the far terrain's sea and not sky. As sky it got the sky's treatment, and where the
// .wdl has a hole in the middle of the ocean (a tile without data) it stood out as a pale plate (run wf-006).
// The sky keeps the depth it was cleared to. With the water map (2026-10-16) not where the line of sight meets
// level 0 over DRY land (the map's 0) or over water below 0: a depth at level 0 lay in front of all far land below it - Un'Goro and the
// Shimmering Flats stayed sea (run wf-016). Over water and over the .wdl's holes it stays as it was: written only
// over the holes, the sea showed pale plates and seams along the tiles again wherever the far mesh did not stand
// over the ocean (run wf-020).
struct DomeOut { float4 col : COLOR0; float depth : DEPTH; };

DomeOut main(float3 dir : TEXCOORD0, float2 vpos : VPOS) {
	DomeOut o;
	o.depth = 1.0;
	float3 d = normalize(dir);
	float3 col = SkyColour(d);

	if (SeaCol.w > 0.5 && d.z < 0.0) {
		// where the line of sight meets the sea (level 0), and how deep that lies along the camera's own line
		float t = SeaCam.x / max(-d.z, 1e-6);
		float depth = t * max(dot(d, SeaFwd.xyz), 0.05);
		float3 sea = GlintOn(OpenSeaBody(SeaCol.rgb, SeaEven.rgb, SeaFogCol.rgb), OpenSeaGlint(-d, SeaBody, SeaGlint.rgb, SeaGlint.w));
		float fog = OpenSeaFog(depth, SeaFogA.x, SeaFogA.y, SeaFogA.z, SeaFogA.w);
		fog = 1.0 - (1.0 - fog) * (1.0 - saturate(SeaCam.y));
		// What the fog closes in with: the fog's colour, as over the far terrain's sea next to it - and toward
		// the horizon the sky's own colour there, so that sea and sky meet without a line of their own.
		float3 horizon = SkyColour(normalize(float3(d.xy, 0.0)));
		float3 into = lerp(SeaFogCol.rgb, horizon, smoothstep(0.6, 1.0, fog));
		col = lerp(sea, into, fog);
		bool dry = false;
		if (Look.y > 0.5) {
			float2 at = SeaCam.zw + d.xy * t;                                    // world x, y where it meets level 0
			float2 uv = ((17066.6667 - at.yx) / 16.6666667 + 0.5) / 2048.0;     // the nearest point, as far_vs.hlsl takes it
			float w = tex2Dlod(waterTex, float4(uv, 0.0, 0.0)).r * 65535.0;
			float reach = SeaDepth.w / min(1.0 - SeaDepth.z, -1e-6);             // the far projection's far plane
			// sea: a hole (1), or water at level 0 or above (the ocean lies at 0.0); water below it - the lakes
			// of Un'Goro at -277, pools in Thousand Needles - is no sea at 0 and counts as dry here (run wf-022)
			bool sea = w < 1.5 ? w > 0.5 : w * (6000.0 / 65535.0) - 2000.0 > -2.0;
			dry = all(uv > 0.0) && all(uv < 1.0) && !sea && depth < 0.97 * reach;
		}
		if (SeaDepth.y > 0.0 && !dry) o.depth = SeaDepth.x + SeaDepth.y * saturate(SeaDepth.z + SeaDepth.w / max(depth, 1.0));
	}

	// interleaved gradient noise: no pattern the eye picks up, and the same for a pixel in every frame
	float grain = frac(52.9829189 * frac(dot(vpos, float2(0.06711056, 0.00583715)))) - 0.5;
	col += grain * Look.x / 255.0;
	o.col = float4(col, 1.0);
	return o;
}
