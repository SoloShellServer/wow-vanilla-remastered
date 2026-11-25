// The open sea far off: ONE look for every kind of water a far view shows (2026-10-15, the owner's videos
// water_issue1..3, flying high over Arathi, the Wetlands and Hillsbrad). Far off the game has three kinds:
//   - its real water chunks (water_ps.hlsl), which it draws out to its depth slices and its loaded tiles,
//     tile by tile and chunk by chunk - so where they end changes with every turn of the camera,
//   - the far terrain's sea (far_ps.hlsl: where the .wdl's ground lies below sea level),
//   - nothing at all: beyond the .wdl's tiles over the open ocean the sky's dome showed below the horizon,
//     clouds and all ("an odd reflection").
// Each in a look of its own gave plates with hard straight edges that jump as one flies ("popping"), and
// the sun's path of light stopped where the real water ended. Now all three take their colour, their fog
// and the sun's glint from here, so where one ends and the next begins does not show.
//
// Whoever includes this declares nothing for it: everything comes in as arguments.

// Shadowing of a rough surface seen at the angle whose cosine is c (Smith, for slopes spread by s2 per axis).
float Hidden(float c, float s2) {
	float a = c / sqrt(max(1.0 - c * c, 1e-6)) / sqrt(2.0 * s2);
	return a < 1.6 ? (1.0 - 1.259 * a + 0.396 * a * a) / (3.535 * a + 2.181 * a * a) : 0.0;
}

// The light of a disc (direction L, radius `radius`, irradiance 1) mirrored toward the eye (v) by a surface
// whose facets' slopes scatter around `slope` with the variance `slopeVar` (both axes together).
// The disc counts by the point of it nearest to where the mean facet mirrors to, and the light never gets
// brighter than the disc itself seen in a still mirror. So the path of light on the water is as wide as the
// disc, it is weak looking down (2 % of the light comes back) and strong over the water toward the horizon.
float DiscGlint(float2 slope, float slopeVar, float3 v, float3 L, float radius, float F0) {
	float3 n = normalize(float3(-slope, 1.0));
	float3 R = 2.0 * dot(v, n) * n - v;
	float cosA = dot(R, L);
	float3 side = R - L * cosA;
	float sr, cr;
	sincos(radius, sr, cr);
	float3 Lp = cosA > cr ? R : L * cr + side / max(length(side), 1e-6) * sr;
	float3 h = normalize(Lp + v);
	float2 d = -h.xy / max(h.z, 1e-3) - slope;            // the slope a facet would need, against the mean
	float s2 = max(slopeVar, 1e-6) * 0.5;
	float hz2 = h.z * h.z;
	float D = exp(-dot(d, d) / (2.0 * s2)) / (6.2831853 * s2 * hz2 * hz2);
	float F = F0 + (1.0 - F0) * pow(1.0 - saturate(dot(v, h)), 5.0);
	float nv = max(dot(v, n), 1e-3);
	float lobe = D / (4.0 * nv * (1.0 + Hidden(nv, s2) + Hidden(max(Lp.z, 1e-3), s2)));
	float mirror = 1.0 / (3.14159265 * radius * radius);
	return F * lobe * mirror / (lobe + mirror);
}

// The disc's light laid on with a soft shoulder that keeps the light's hue: a path of the evening sun stays
// golden instead of burning out white (run wa-002); only the very hottest cores pale a little.
float3 GlintOn(float3 col, float3 sparks) {
	float peak = max(max(sparks.r, sparks.g), max(sparks.b, 1e-5));
	float3 hue = lerp(sparks / peak, 1.0, saturate((peak - 4.0) / 40.0));
	return max(col, lerp(col, hue, 1.0 - exp(-peak)));
}

// The sea's own colour far off: seen that flat, water shows mostly the low sky, and the low sky has the
// fog's colour (far_ps.hlsl had it so first: 45 % the sea's colour in an even light, 55 % the fog's).
float3 OpenSeaBody(float3 seaRGB, float3 evenLight, float3 fogRGB) {
	return lerp(seaRGB * evenLight, fogRGB, 0.55);
}

// The world's fog at a view depth, as the far terrain carries it on: the device's own ramp (start, end)
// up to the render distance `clip`, from there the rest closes in over about `hazeLen` yards. The real
// water used the plain ramp also beyond the render distance - a step against the far sea's fog.
float OpenSeaFog(float depth, float start, float end, float clip, float hazeLen) {
	float span = max(end - start, 1.0);
	float atClip = saturate((clip - start) / span);
	return depth < clip ? saturate((depth - start) / span)
		: atClip + (1.0 - atClip) * (1.0 - exp(-(depth - clip) / max(hazeLen, 1.0)));
}

// The sun's (or the moon's) glint on the open sea: the surface far off as the spectrum's textures have it
// once their mips have averaged every wave away - no mean slope, all of it roughness. `glintRGB` is the
// light (strength and setting in it), `body` = toward the disc (xyz) and its radius (w), `rough` the slope
// variance far off. 0 where no disc is up (glintRGB black).
float3 OpenSeaGlint(float3 toEye, float4 body, float3 glintRGB, float rough) {
	return glintRGB * DiscGlint(float2(0.0, 0.0), rough, toEye, body.xyz, body.w, 0.02);
}
