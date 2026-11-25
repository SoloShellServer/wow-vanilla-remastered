// The haze along one line of sight (air_ps.hlsl says what it is). In a file of its own since
// 2026-10-12: the clouds that stand in front of far mountains (cloudfront_ps.hlsl) need the very
// haze the sky behind them gets, or a cloud would change its colour where a peak stands behind it.
// Whoever includes this declares Cam (c65) and ViewR0..ViewR2 (c62..c64) first.
sampler2D skyTex : register(s15);      // Air3.w = 2: the table of the sky's colours by height (x = sqrt of the sine of the height above the horizon); 1: the sky alone, as it stood in the picture before the world was drawn (small)

float4 SunDir : register(c66);   // xyz toward the sun (world axes, z up), w how much the haze glows toward it
float4 SunCol : register(c67);   // rgb the sun's light
float4 FogCol : register(c68);   // rgb the zone's fog colour at this hour, w the most haze a pixel can get
float4 Air : register(c69);      // x density per yard at the base height, y 1 / the height over which it falls to a third, z the base height (world z), w the share the sky gets
float4 Air3 : register(c74);     // x the thin air's density per yard, y how much of the sky's colour the haze takes, z how far above the horizon that colour is taken, w 1 = the sky's picture is there, 2 = the table of its colours
float4 SkySun : register(c86);   // with the table: xyz toward the sun as the sky's dome has it, w the strength of its glow there
float4 SkyHalo : register(c87);  // ... rgb the zone's sun halo colour, w the strength of the twilight arch
float4 SkySoft : register(c107); // ... x [sky] domeSoft (0 = off), y [sky] domeTop: how the dome lays the sun's light on (dome_ps.hlsl SoftOnto)
float4 Proj2 : register(c75);    // _11, _22 of the world's projection (a direction's place on the screen)
float4 Air2 : register(c70);     // x, y: no haze nearer than x yards, all of it from y on; z debug picture; w 1 = a layer of even haze under the base height
float4 AtmoLook : register(c103);// [fog] atmo: x the most haze on land (air_ps.hlsl), y how much of the sky's colour the haze keeps, z the light it brings against the light it takes (air_ps.hlsl)

// dir: the line of sight, world axes; dist: yards to the pixel's place; sky: 1 = the line has no end.
// U (2026-10-19, Comfy's volumetric light, comfy\volume.cpp): how much of the haze along the line of sight lies in the
// shadow of what stands in the sun's way, in the same measure as the haze itself (1 - transmittance); 0 = none.
// Gives rgb the haze's colour, a how much of it lies over the pixel.
float4 AirHazeCore(float3 dir, float dist, float sky, float U) {
	// The haze along the way. Density at height h: Air.x * exp(-(h - base) * Air.y). From the camera
	// (height h0) over the distance to a place whose height changes by `rise` per yard:
	//   sum = density(h0) * (1 - exp(-rise * Air.y * dist)) / (rise * Air.y)
	float atEye = Air.x * exp(clamp(-(Cam.z - Air.z) * Air.y, -30.0, 6.0));
	float slope = dir.z * Air.y;
	float steep = abs(slope) < 1e-5 ? (slope < 0.0 ? -1e-5 : 1e-5) : slope;
	float along = sky > 0.5 ? (steep > 0.0 ? 1.0 / steep : 4.0e4)
	                        : (1.0 - exp(clamp(-steep * dist, -30.0, 30.0))) / steep;
	float haze = 1.0 - exp(-atEye * max(along, 0.0));
	if (Air2.w > 0.5) {
		// A layer that lies in the world ([air] layer = 1). The sum above lets the density grow without
		// end below the base height: seen from above, everything under it was at once as hazy as the
		// most allows, one flat colour without any shape (the owner's picture from the air: shapes only
		// where peaks reached the base height). Here the haze is even below the base height - its top -
		// and thins out above it as before. Then how deep a place lies in the layer shows: every
		// rise and hollow of the ground gets its own share, and what stands out of the layer is clear.
		float reach = sky > 0.5 ? 6.0e4 : dist;
		float h0 = Cam.z - Air.z, h1 = h0 + dir.z * reach;                 // the two ends of the way, as heights over the top
		float lo = min(h0, h1), hi = max(h0, h1), span = max(hi - lo, 1e-3);
		float level = step(hi - lo, 1e-3);                                 // a level line of sight: all of it under the top, or all of it above
		float under = lerp(saturate(-lo / span), 1.0 - step(0.0, lo), level);   // the share of the way that runs under the top
		float a = max(lo, 0.0), b = max(hi, 0.0), t = (b - a) * Air.y;     // the part above: from height a to height b
		float thin = t < 1e-3 ? 1.0 - 0.5 * t : (1.0 - exp(-min(t, 30.0))) / t;
		float over = exp(-min(a * Air.y, 30.0)) * thin * lerp((b - a) / span, step(0.0, lo), level);   // its share of the way, thinned by its height
		haze = 1.0 - exp(-Air.x * (under + over) * reach);
	}
	// A thin air over everything ([air] far), which thins out with height far more slowly than the
	// layer (to a third over 600 yards). The layer alone leaves what stands above it untouched: seen
	// from the air, the far mountains were one flat silhouette again (the owner, 2026-10-10: "I see
	// nothing", meaning the far terrain). With this every ridge fades with its distance, and one ridge
	// stands off from the one behind it.
	{
		const float HFAR = 1.0 / 600.0;
		float atEyeF = Air3.x * exp(clamp(-(Cam.z - Air.z) * HFAR, -3.0, 3.0));
		float sF = dir.z * HFAR;
		float stF = abs(sF) < 1e-6 ? (sF < 0.0 ? -1e-6 : 1e-6) : sF;
		float alongF = sky > 0.5 ? (stF > 0.0 ? 1.0 / stF : 4.0e4) : (1.0 - exp(clamp(-stF * dist, -30.0, 8.0))) / stF;
		haze = 1.0 - (1.0 - haze) * exp(-atEyeF * max(alongF, 0.0));
	}
	// The share of the haze the sun reaches (Comfy's volumetric light): taken from the raw haze, before the near ramp, the
	// cap and the sky's share below - those are rules for the pixel's look, and the ratio scales a glow that has them all
	// (the fog session, 2026-10-19). Shadowed haze has no glow toward the sun; it keeps the sky's light.
	float sunLit = saturate(1.0 - U / max(haze, 1e-4));
	haze *= saturate((dist - Air2.x) / max(Air2.y - Air2.x, 1.0) + sky);
	// The sky gets its share of the haze (Air.w) - except near the horizon, where a line of sight just
	// above it runs through the same air as one just below it: the lowest 2 degrees get the full haze the
	// sea and the far land there get, and the share falls to the sky's own by 6 degrees. With the sky's
	// share alone, the lowest ring of the zone's sky (its fog colour) lay as a strip along the horizon
	// between the hazy sky and the hazy sea, with a hard line where they met (the owner, 2026-10-15,
	// flying over Arathi: "a fine line, above it the sky yellowish, below it bluish"; runs wf-011, wf-013).
	haze = min(haze, FogCol.w) * lerp(1.0, Air.w, sky * smoothstep(0.035, 0.10, dir.z));

	// Its colour. Near the camera the zone's fog colour. Far off the colour of the sky a little above
	// the horizon in the same direction, taken from the sky's own picture: with the game's fog all
	// far land already HAS the fog colour, and haze in that same colour changes nothing - it showed
	// only where the sun's glow tinted it. Far land that fades into the sky behind it is what air does.
	//
	// Air3.w = 2 ([air] skyFrom = 1): the colour comes out of the table of the sky's own colours by
	// height, with the sun's light in the sky as the dome's picture has it (dome_ps.hlsl) - the sky
	// without its clouds, and the same from wherever one looks. Taken from the picture (Air3.w = 1),
	// each of the proxy's clouds near the horizon drew a band of its own colour down over the land
	// under it, and with the horizon out of the picture (looking down) the haze fell back to the
	// fog's colour (the owner saw both, 2026-10-11).
	float3 hazeCol = FogCol.rgb;
	float level = length(dir.xy);
	if (Air3.w > 0.5 && level > 1e-3) {
		float3 up = normalize(float3(dir.xy, level * Air3.z));
		float3 skyCol;
		float seen = 1.0;
		if (Air3.w > 1.5) {
			skyCol = tex2Dlod(skyTex, float4(sqrt(saturate(up.z)), 0.5, 0.0, 0.0)).rgb;
			float c = dot(up, SkySun.xyz);
			float there = saturate((SkySun.z + 0.24) / 0.24);
			float tight = pow(saturate(c), 48.0), wide = pow(saturate(c * 0.5 + 0.5), 6.0);
			float low = saturate(1.0 - SkySun.z / 0.42);
			float toward = saturate(dot(normalize(up.xy), normalize(SkySun.xy + 1e-5)) * 0.5 + 0.5);
			float arch = low * there * pow(toward, 3.0) * exp(-up.z * 9.0);
			float3 add = SkyHalo.rgb * (SkySun.w * there * (0.30 * tight + 0.10 * wide) + SkyHalo.w * arch * 0.40);
			if (SkySoft.x > 0.0) {
				// as the dome lays it on (dome_ps.hlsl SoftOnto): in full up to the knee, above it softly up to the top
				float3 full = min(add, max(SkySoft.x - skyCol, 0.0));
				float3 from = max(skyCol, SkySoft.x);
				float3 room = max(SkySoft.y - from, 1e-3);
				skyCol += full + room * (1.0 - exp(-(add - full) / room)) * step(from, SkySoft.y);
			} else skyCol += add;
		} else {
			float3 upV = float3(dot(up, float3(ViewR0.x, ViewR1.x, ViewR2.x)), dot(up, float3(ViewR0.y, ViewR1.y, ViewR2.y)), dot(up, float3(ViewR0.z, ViewR1.z, ViewR2.z)));
			float2 at = float2(0.5 + 0.5 * upV.x / max(upV.z, 0.05) * Proj2.x, 0.5 - 0.5 * upV.y / max(upV.z, 0.05) * Proj2.y);
			seen = step(0.05, upV.z) * saturate((0.75 - max(abs(at.x - 0.5), abs(at.y - 0.5))) * 4.0);   // that place is in the picture, or nearly
			skyCol = tex2Dlod(skyTex, float4(saturate(at), 0.0, 0.0)).rgb;
		}
		hazeCol = lerp(FogCol.rgb, skyCol, Air3.y * seen * saturate((dist - Air2.y) / 800.0 + sky));
	}
	// [fog] atmoSat (2026-10-16, the owner's way b: the zone's sky colour, less saturated): the haze keeps this much of
	// the colour and goes the rest of the way to a grey of the same brightness (1 = as before)
	// a sandstorm ([fog] atmoSandColour by its strength): the haze takes on the zone's fog colour (the dust), not the sky's
	hazeCol = lerp(hazeCol, FogCol.rgb, AtmoLook.w);
	float grey = dot(hazeCol, float3(0.2126, 0.7152, 0.0722));
	hazeCol = max(lerp(float3(grey, grey, grey), hazeCol, AtmoLook.y), 0.0);
	float toSun = saturate(dot(dir, SunDir.xyz));
	float3 col = hazeCol + SunCol.rgb * (pow(toSun, 8.0) * 0.6 + pow(toSun, 2.0) * 0.15) * SunDir.w * sunLit;
	return float4(saturate(col), haze);
}

float4 AirHaze(float3 dir, float dist, float sky) {
	return AirHazeCore(dir, dist, sky, 0.0);
}
