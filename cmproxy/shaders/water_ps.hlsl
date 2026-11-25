// Pixel shader the proxy binds for the client's terrain water. Research cut 5 (cut 4 is kept next
// to this file as water_ps_cut4.hlsl): the look of the owner's reference pictures of 2026-10-10 -
// a dark, strong body colour that is clear only right at the shore, long soft waves, a sun path of
// single sparks, light shining through the crests against the sun, and a calm mirror image.
//
// The waves are a sum of travelling sine waves in world yards (waves.hlsli; anchored to the world,
// see Anchor) plus two layers of a normal map for the ripples. Since cut 6 the longer ones are also
// geometry: the proxy draws the water on a finer grid of its own and water_grid_vs.hlsl lifts it.
// Where that is not possible this shader runs on the client's flat vertices (water_vs.hlsl).
#include "waves.hlsli"

sampler2D rampTex : register(s0);     // the client's colour ramp shallow -> deep: the zone's water colour
sampler2D frameTex : register(s1);    // the client's animated frame (not used any more)
sampler2D sceneTex : register(s8);    // the picture as it was before the first water draw of the frame
sampler2D depthTex : register(s9);    // the depth buffer at that moment
sampler2D normalTex : register(s10);  // ripple slopes (red, green), height (alpha), tileable
sampler2D chopTex : register(s11);    // wind chop: slopes (red, green: -1..1 = four times their mean size), tileable

float4 SunDir : register(c20);     // xyz toward the sun (world axes, z up), w = the material's power
float4 SunSpec : register(c21);    // rgb, w = seconds since the proxy started
float4 SunDiff : register(c22);
float4 Ambient : register(c23);
float4 FogColor : register(c24);   // rgb, w = fog on
float4 FogParams : register(c25);  // start, end, 1 / (end - start), debug mode
float4 Screen : register(c26);     // 1 / width, 1 / height, width, height
float4 Proj : register(c27);       // _11, _22, _33, _43 of the projection
float4 ViewR0 : register(c28);     // rows of the view rotation
float4 ViewR1 : register(c29);
float4 ViewR2 : register(c30);
float4 TuneA : register(c31);      // x wave strength, y wave size, z wave speed, w refraction
float4 TuneB : register(c32);      // x mirror image, y sun glint, z shore softness (yards), w murkiness per yard
float4 DepthRange : register(c33); // x = the viewport's MinZ, y = 1 / (MaxZ - MinZ): the client draws the world into 0..0.94
float4 Tint : register(c34);       // rgb = the colour the zone's water colour is pulled toward, w = how far (0 = the zone's colour as it is, 1 = the tint's hue)
float4 TuneC : register(c35);      // x colour strength (1 = unchanged, 0 = grey), y light through the crests, z brightness of the body, w how much of the waves the mirror image feels
float4 Anchor : register(c36);     // xy: added to a position relative to the camera it gives a position that stays put in the world
float4 CellsA : register(c37);     // rows 0..3 of the chunk's cells, one byte each: bit c set = cell c has water
float4 CellsB : register(c38);     // rows 4..7
float4 TuneD : register(c39);      // x, y: the geometry (vertex shader), z shore foam: how much, w shore foam: out to this many yards of water depth
float4 TuneE : register(c40);      // the wash at the shore (the vertex shader moves the surface): x yards up and down, y seconds for one wash; z the ripples (the two layers of the normal map): how strong, 0 = none; w the short waves (SHORT_FROM on): how strong, 0 = none

float4 TuneF : register(c41);      // the chop (many short irregular waves out of chopTex): x how strong, 0 = none; y how much it goes with the long waves (0 = the same everywhere, 1 = rough on their crests, calm in their troughs, carried along by them); z the folds on the long waves: how strong, 0 = none

// Cut 7 (2026-10-14, [water] spectrum = 1): the chop map and the ripple map give way to two tiles of a wave
// spectrum the proxy computes every frame (cmproxy.cpp: the wave spectrum), and the glint is the light of a
// disc - the sun's or the moon's, where the clock puts it - on a surface whose roughness is what the texture
// filtering averages away. See CLIENT_MODDING.md 3.2.1.
sampler2D specA : register(s12);   // coarse tile (waves 6.5 .. 0.6 yards): slopes x, y (red, green), the mean of their squares (blue)
sampler2D specB : register(s13);   // fine tile (0.6 .. 0.075 yards), the same
float4 Body : register(c42);       // xyz toward the sun or the moon (world axes, z up), w = the radius of its disc (radians)
float4 BodyRGB : register(c43);    // rgb its light on the water, strength and the setting included; w = 1: the spectrum is on (else the water as before)
float4 SpecA : register(c44);      // x, y = 1 / wave yards of the coarse and the fine tile; z = how much of the long waves' slope the glint feels; w = roughness below the fine tile (slope variance)
float4 SpecB : register(c45);      // x = how much of the slopes the filtering averages away becomes roughness (1 = all: a soft sheen far away; 0 = none: hard sparks to the horizon); y = reflectance looking straight down; z = the depth (yards) down to which the ground shows through (0 = the murkiness of tune7 as before); w = how clear the water is at the shore

float4 FarSea : register(c47);     // the far terrain's sea (far_ps.hlsl): rgb its colour before light and fog ([far] seaR/G/B), w its ground mist at sea level ([far] mist)
float4 FarOn : register(c48);      // x = 1: the far terrain draws that sea behind the real water; y = the open sea's roughness far off (slope variance, sea_open.hlsli); z = the render distance and w = the yards over which the rest of the fog closes in behind it (as far_ps.hlsl reckons its fog)
float4 Reach : register(c46);      // x = from this depth along the line of sight the water counts as deep (no real terrain behind it any more), y = it begins to fade here; z, w = the ground shows through fully up to z yards from the camera, not at all from w on

static const float MIRROR_SMEAR = 0.03; // distance between the mirror samples, in screen heights
static const float CHOP_TILE = 40.0;    // wave yards one tile of the chop covers (cmproxy.cpp: MakeChopMap)
static const float2 CHOP_WIND = float2(0.643, 0.766);   // the direction its waves run in the tile

struct PSIn {
	float2 uv0 : TEXCOORD0;   // into the colour ramp
	float2 uv1 : TEXCOORD1;   // on the grid: row and column in the chunk, 0..8
	float4 wpos : TEXCOORD2;
	float4 clip : TEXCOORD3;
};

// The zone's water colour (from the client's ramp), shifted: the tint's hue at the zone's own
// brightness, so that a dark swamp stays dark and the night stays night.
float3 WaterColour(float3 zone) {
	const float3 LUMA = float3(0.299, 0.587, 0.114);
	float3 tinted = Tint.rgb * (dot(zone, LUMA) / max(dot(Tint.rgb, LUMA), 0.001));
	float3 c = lerp(zone, tinted, Tint.w);
	c = lerp(dot(c, LUMA), c, TuneC.x);
	return saturate(c);
}

float ViewDepth(float2 uv) {
	float d = (tex2D(depthTex, uv).r - DepthRange.x) * DepthRange.y;
	return Proj.w / min(d - Proj.z, -1e-6);
}

// The disc's glint (DiscGlint, Hidden), its soft shoulder (GlintOn), the open sea's colour and fog far off:
// shared with the far terrain's sea and the sea under the horizon (see the file).
#include "sea_open.hlsli"

float4 main(PSIn i) : COLOR0 {
	// The grid covers the whole chunk; the client draws only the cells that have water.
	// (Clamped at 0 as well: with the picture's edges smoothed, a pixel whose middle lies just outside
	// the chunk is still shaded for the samples inside it, and row and column are then reckoned beyond
	// the chunk's edge: below 0 at its first row and column. That gave cell -1, which has no water,
	// and those samples were thrown away - the ground under the water showed through as a row of
	// pale dashes along every chunk's edge. The owner, 2026-10-12: "one can see the tiles' seams".)
	float2 cell = clamp(floor(i.uv1), 0.0, 7.0);
	float4 rows = cell.x < 3.5 ? CellsA : CellsB;
	float bits = dot(rows, saturate(1.0 - abs(float4(0.0, 1.0, 2.0, 3.0) - (cell.x < 3.5 ? cell.x : cell.x - 4.0))));
	clip(frac(floor(bits / exp2(cell.y)) * 0.5) - 0.25);

	float waveStrength = TuneA.x, waveSize = max(TuneA.y, 0.05), waveSpeed = TuneA.z, refraction = TuneA.w;
	float reflStrength = TuneB.x, glint = TuneB.y, shore = max(TuneB.z, 0.01), absorb = TuneB.w;
	float debug = FogParams.w;
	float seconds = SunSpec.w * waveSpeed;
	float spectrum = BodyRGB.w;          // 1: the spectrum and the disc's glint (cut 7) ...
	float older = 1.0 - spectrum;        // ... in place of the chop, the ripples, the folds and the short waves

	float2 uv = i.clip.xy / i.clip.w * float2(0.5, -0.5) + 0.5 + 0.5 * Screen.xy;
	float zWater = i.wpos.w;
	float dist = length(i.wpos.xyz);
	float3 toEye = -i.wpos.xyz / dist;
	float2 p = (i.wpos.xy + Anchor.xy) / waveSize;      // world yards, shrunk for bigger waves
	float foot = Footprint(dist, i.wpos.z, waveSize);

	// how much water lies between the surface and what is behind it: along the line of sight, and straight down
	float zScene = ViewDepth(uv);
	float along = max((zScene - zWater) * dist / zWater, 0.0);
	float depthDown = along * abs(toEye.z);
	// Beyond the client's real terrain only its far mesh stands behind the water, at the height of the
	// sea: the depth picture says "no water" there, and the water showed the far mesh through itself (the
	// owner, 2026-10-15, flying over Gilneas: "one sees practically all the terrain under water"). From
	// that depth along the line of sight (cmproxy.cpp: RealTerrainEnd) the water counts as deep.
	float trust = saturate((Reach.x - zWater) / max(Reach.x - Reach.y, 1.0));
	along = lerp(1000.0, along, trust);
	depthDown = lerp(1000.0, depthDown, trust);
	float edge = saturate(depthDown / shore);

	// the waves' slopes and height at this place (the same waves the grid lifts)
	float4 turn;
	float2 q = Bend(p, turn);
	float2 big = 0.0, mid = 0.0;
	float height = 0.0;
	float t = seconds / sqrt(waveSize);
	// One line per wave of waves.hlsli (WAVES = 8, the first LONG_WAVES = 3 into "big"). Written out:
	// as a loop over the table the compiler runs one round too far and stops at a division by zero.
	float2 s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
	AddWave(WAVE[0], GROUP[0], q, t, WaveOn(WAVE[0].z, foot), s0, height);
	AddWave(WAVE[1], GROUP[1], q, t, WaveOn(WAVE[1].z, foot), s1, height);
	AddWave(WAVE[2], GROUP[2], q, t, WaveOn(WAVE[2].z, foot), s2, height);
	AddWave(WAVE[3], GROUP[3], q, t, WaveOn(WAVE[3].z, foot), s3, height);
	big = s0 + s1 + s2;
	mid = s3;
	// The chop on the long waves (the ones above, which are also the geometry): many short irregular
	// waves out of a texture, two layers of different size that run with the wind at their own speeds.
	// It belongs to the long waves: they carry it along (forward on a crest, back in a trough, so it
	// bunches on the crests), and it is rough on the crests and calm in the troughs.
	float up = saturate(0.5 + height / 0.75);
	float rough = lerp(1.0, 0.15 + 1.45 * up * up * (3.0 - 2.0 * up), TuneF.y);
	float2 carry = (s0 * WAVE[0].z + s1 * WAVE[1].z + s2 * WAVE[2].z + s3 * WAVE[3].z) / 6.2831853;
	float2 cq = q - carry * (1.5 * TuneF.y);
	float2 cr = float2(cq.x * 0.970 - cq.y * 0.242, cq.x * 0.242 + cq.y * 0.970);   // the second layer: turned by 14 degrees
	float4 k1 = tex2D(chopTex, (cq - CHOP_WIND * (2.0 * t)) / CHOP_TILE);
	float2 c1 = k1.xy * 2.0 - 1.0;
	float2 c2 = tex2D(chopTex, (cr - CHOP_WIND * (1.6 * t)) * (1.73 / CHOP_TILE) + float2(0.283, 0.117)).xy * 2.0 - 1.0;
	c2 = float2(c2.x * 0.970 + c2.y * 0.242, -c2.x * 0.242 + c2.y * 0.970);
	mid += (c1 * (0.65 * WaveOn(2.0, foot)) + c2 * (0.5 * WaveOn(1.2, foot))) * (0.36 * rough * TuneF.x * older);
	// Folds on the long waves: soft lines along their lines of equal height, a few on every flank, like
	// the folds of a cloth. They are made of the long waves' own height and slope, so they move with
	// them and no two ever cross (the owner, 2026-10-10, pointing at the offline picture of exactly
	// this: the patterns should go this way rather than toward many small waves). The chop's height
	// shifts them a little from place to place, or they would be as even as the lines of a map.
	float fold = cos(22.0 * height + (k1.a * 2.0 - 1.0) * 1.7) * 1.76 * WaveOn(2.0, foot) * (0.2 + 0.8 * up) * TuneF.z * older;
	mid += (s0 + s1 + s2 + s3) * fold;
	AddWave(WAVE[4], GROUP[4], q, t, WaveOn(WAVE[4].z, foot) * TuneE.w * older, mid, height);
	AddWave(WAVE[5], GROUP[5], q, t, WaveOn(WAVE[5].z, foot) * TuneE.w * older, mid, height);
	AddWave(WAVE[6], GROUP[6], q, t, WaveOn(WAVE[6].z, foot) * TuneE.w * older, mid, height);
	AddWave(WAVE[7], GROUP[7], q, t, WaveOn(WAVE[7].z, foot) * TuneE.w * older, mid, height);
	big = Unbend(big, turn);
	mid = Unbend(mid, turn);
	// The ripples on them: two layers of the normal map, turned against each other, looked up at the
	// bent place like the waves (a straight lookup shows the map's tile as a weave in still water).
	// They come in patches, like the gusts that make them.
	float2 uA = q / 9.1 + seconds * float2(0.012, 0.008);
	float2 uB = float2(q.x * 0.819 - q.y * 0.574, q.x * 0.574 + q.y * 0.819) / 3.7 + seconds * float2(-0.011, 0.015);
	float4 t1 = tex2D(normalTex, uA);
	float4 t2 = tex2D(normalTex, uB);
	float2 w1 = t1.xy * 2.0 - 1.0;
	float2 w2 = t2.xy * 2.0 - 1.0;
	w2 = float2(w2.x * 0.819 + w2.y * 0.574, -w2.x * 0.574 + w2.y * 0.819);
	float gust = 0.55 + 0.45 * sin(dot(float2(0.083, 0.051), q) + 0.04 * seconds) * sin(dot(float2(-0.047, 0.094), q) - 0.03 * seconds + 1.9);
	float2 ripple = Unbend(w1 * 0.6 + w2 * 0.4, turn) * gust * saturate(1.0 - dist / 260.0) * TuneE.z * older;

	// The waves calm down where the water gets shallow.
	float calm = 0.35 + 0.65 * saturate(depthDown / 2.5);
	float2 slope = (big + mid) * waveStrength * calm;

	// The spectrum: the mean slopes over what this pixel covers, and the mean of their squares (the
	// difference is what the pixel cannot resolve). At the place in the world, not the bent one: every
	// wave of it runs at its own speed, bending would stretch them and make them run wrong.
	float4 sa = tex2D(specA, p * SpecA.x);
	float4 sb = tex2D(specB, p * SpecA.y);
	float2 sMean = (sa.xy + sb.xy) * calm * spectrum;
	float sVar = (max(sa.z - dot(sa.xy, sa.xy), 0.0) + max(sb.z - dot(sb.xy, sb.xy), 0.0)) * calm * calm * spectrum;

	float3 n = normalize(float3(-(slope + ripple * 0.22 * waveStrength + sMean * 0.5), 1.0));        // for the body's light
	float3 nG = normalize(float3(-(slope + ripple * 0.60 * waveStrength), 1.0));       // for the sparks
	float3 nM = normalize(float3(-(big * waveStrength * calm) * TuneC.w, 1.0));        // for the mirror image
	float crest = saturate(0.5 + height * 0.22);

	// what lies behind, pushed aside by the waves (not at the very shore, and never from in front of the water)
	float2 uvR = uv + n.xy * refraction * edge / max(zWater, 1.0);
	float zR = ViewDepth(uvR);
	if (zR < zWater) uvR = uv;
	float3 behind = tex2D(sceneTex, uvR).rgb;

	float4 ramp = tex2D(rampTex, i.uv0);
	float3 own = WaterColour(ramp.rgb);
	// the water's own light: what comes back out of the depth, brighter on the flanks that face the sun
	float3 deep = own * (Ambient.rgb + SunDiff.rgb * saturate(0.35 + 0.65 * dot(n, SunDir.xyz))) * TuneC.z;
	// and the light that goes through a crest when one looks toward the sun
	float through = pow(saturate(dot(toEye, -normalize(SunDir.xyz + n * 0.45))), 3.0) * crest;
	deep += (own * 1.6 + float3(0.0, 0.09, 0.05)) * SunDiff.rgb * through * TuneC.y;
	float3 col;
	float toFar = 0.0;   // how far this water has turned into the far terrain's sea (see below)

	if (i.wpos.z > 0.0) {
		// the camera is under the surface: a tinted, wavy window, nothing more
		col = lerp(behind, deep, 0.35);
	} else {
		// Water swallows red first: the ground turns blue-green before it disappears.
		float3 keep = exp(-along * absorb * float3(1.0, 0.62, 0.50));
		// [water] clearDepth (the owner, 2026-10-15: "semi-transparent down to a depth of 4 metres"): the
		// ground shows through down to that depth - half clear at the shore, fading with the depth, red
		// first - and below it the water is opaque. Counted by the depth straight down, plus a little of
		// the longer way a slanting look takes through the water.
		float dClear = depthDown + 0.15 * max(along - depthDown, 0.0);
		float rClear = saturate(dClear / max(SpecB.z, 0.01));
		float3 keepClear = SpecB.w * (1.0 - rClear * rClear) * exp(-rClear * 0.8 * float3(1.0, 0.62, 0.50));
		// ... and only near by: from far away (the owner, 2026-10-15, flying 1000 yards over Gilneas: "one sees
		// practically all the terrain under water") the ground stays hidden - full clearness up to Reach.z
		// yards from the camera, none from Reach.w on.
		keepClear *= saturate((Reach.w - dist) / max(Reach.w - Reach.z, 1.0));
		keep = SpecB.z > 0.01 ? keepClear : keep;
		float3 body = behind * keep + deep * (1.0 - keep);

		// mirror image: where the reflected ray leaves the picture at infinity, off a calmer surface
		// than the sparks use (with the full slopes the ray jumps between sky and mountains from one
		// ripple to the next and the image falls apart into blotches, run cm-045)
		float3 r = reflect(-toEye, nM);
		r.z = max(r.z, 0.03);
		float3 rv = r.x * ViewR0.xyz + r.y * ViewR1.xyz + r.z * ViewR2.xyz;
		float2 uvM = float2(rv.x * Proj.x, rv.y * Proj.y) / max(rv.z, 1e-4) * float2(0.5, -0.5) + 0.5;
		// Five samples one above the other: moving water smears a mirror image along the line of
		// sight. One sample alone draws the edge between a mountain and the sky as a hard line on
		// every long wave (run cm-051).
		float3 mirror = 0.0;
		float seen = 0.0;
		for (int k = -2; k <= 2; k++) {
			float2 uvK = uvM + float2(0.0, k * MIRROR_SMEAR);
			float2 border = min(uvK, 1.0 - uvK);
			float w = rv.z > 0.0 ? saturate(min(border.x, border.y) * 12.0) : 0.0;
			w *= saturate((ViewDepth(uvK) - zWater) * 0.5);   // nothing nearer than the water itself
			mirror += tex2Dlod(sceneTex, float4(uvK, 0.0, 0.0)).rgb * w;
			seen += w;
		}
		mirror = (mirror + FogColor.rgb * (5.0 - seen)) / 5.0;
		// how much of the mirror image shows: little looking down, most of it toward the horizon -
		// but never all, the water keeps its own colour
		float3 nF = normalize(float3(nM.xy * 0.5, nM.z));
		float fresnel = 0.02 + 0.98 * pow(1.0 - saturate(dot(nF, toEye)), 5.0);
		fresnel = min(fresnel, 0.8) * reflStrength * edge;

		// the sun on the waves: single sparks, and a faint sheen around them
		float3 h = normalize(SunDir.xyz + toEye);
		float ndh = saturate(dot(nG, h));
		float spec = (pow(ndh, 600.0) * 5.0 + pow(ndh, 70.0) * 0.20) * glint;

		col = lerp(body, mirror, fresnel) + SunSpec.rgb * spec * edge * older;

		// Toward the end of the real terrain the water becomes the far terrain's sea, in its colour and
		// light (the same lines as far_ps.hlsl): the real water ends there and the far sea goes on. Each in
		// its own look gave a dark band against a lighter sea with hard edges - the owner, 2026-10-15,
		// Gilneas: "these odd holes in the water". The sun's glint is laid on after, it keeps its path.
		toFar = saturate((zWater - Reach.y) / max(Reach.x - Reach.y, 1.0)) * FarOn.x;
		float3 evenLight = Ambient.rgb + SunDiff.rgb * saturate(SunDir.z);
		col = lerp(col, OpenSeaBody(FarSea.rgb, evenLight, FogColor.rgb), toFar);

		// Cut 7: the disc's light on the spectrum. The long waves tilt the surface only by a share of their
		// slope (the geometry stands lower than the lighting has them; at full slope the path of light
		// snakes and spreads over half the sea). Laid on with a soft shoulder that keeps the light's hue (GlintOn).
		// Where the water turns into the far sea, the glint turns into the open sea's (the same surface with all
		// its waves averaged into roughness), so that the path of light runs on unbroken over the far sea and
		// the sea under the horizon (the owner, 2026-10-15, Wetlands: "the sun's glint is not drawn on the
		// low-detail water tiles").
		float2 gSlope = slope * SpecA.z + sMean;
		float gVar = SpecA.w + sVar * SpecB.x;
		// The sparks keep their own look as far as the texture's mips leave them any; only over the last
		// stretch before the client's water ends (70 to 100 % of the render distance) do they become the open
		// sea's even sheen, which goes on beyond. (Blended in where the colour turns, at 600 yards, the path
		// lost its sparks far too early and stood there like a flame: run wf-005.)
		float3 sparks = BodyRGB.rgb * DiscGlint(gSlope, gVar, toEye, Body.xyz, Body.w, SpecB.y) * edge * spectrum;
		float toSheen = FarOn.z > 1.0 ? saturate((zWater - 0.7 * FarOn.z) / (0.3 * FarOn.z)) * FarOn.x : 0.0;
		sparks = lerp(sparks, OpenSeaGlint(toEye, Body, BodyRGB.rgb * spectrum, FarOn.y), toSheen);
		col = GlintOn(col, sparks);

		// Foam at the shore: a lace (the ripple map's blue channel, two layers drifting against each
		// other) that is densest at the waterline and thins out toward deeper water, in bands that run
		// up to the shore one after the other. It also gathers around whatever stands in the water.
		// Along the shore it comes and goes: wide here, a thin line there, almost none in between
		// (owner, 2026-10-10: not uniform, and not white - a pale, half clear seam).
		float2 fu = q / 4.6;
		float f1 = tex2D(normalTex, fu + seconds * float2(0.016, 0.010)).b;
		float f2 = tex2D(normalTex, float2(fu.y, -fu.x) * 1.63 + seconds * float2(-0.012, 0.018)).b;
		float lace = saturate(f1 * 0.75 + f2 * 0.55);
		float vary = 0.5 + 0.5 * sin(dot(q, float2(0.31, 0.17)) + 1.1) * sin(dot(q, float2(-0.13, 0.27)) + 2.3 + 0.7 * sin(q.x * 0.09 + 0.02 * seconds));
		float reach = max(TuneD.w, 0.05) * (0.25 + 1.6 * vary * vary);
		float near = saturate(1.0 - depthDown / reach);
		float wash = 0.5 + 0.5 * sin(depthDown / reach * 8.0 + seconds * 1.2 + f2 * 2.5);
		float cover = near * near * (0.30 + 0.60 * wash) + near * 0.12;
		// more of it while the wash runs up the beach, less while it runs back
		float2 swash = Swash(p, t, 6.2831853 / max(TuneE.y, 0.5));
		cover *= 1.0 + (0.6 * swash.y - 0.25) * saturate(TuneE.x * 20.0);
		float foam = smoothstep(1.0 - cover, 1.5 - cover, lace) * saturate(depthDown / 0.07) * (0.35 + 0.65 * vary);
		float3 pale = saturate(lerp(own, 1.0, 0.55) * (Ambient.rgb + SunDiff.rgb));
		col = lerp(col, pale, saturate(foam * 0.5 * TuneD.z));

		if (debug > 4.5 && debug < 5.5) col = mirror;                         // 5: mirror image alone
	}

	if (FogColor.w > 0.5) {
		// the world's fog, and where the water has become the far sea also that sea's ground mist. Behind the
		// render distance it closes in the way the far sea's does (OpenSeaFog); before it, the same ramp as ever.
		float fogNear = saturate((zWater - FogParams.x) * FogParams.z);
		float fogFar = FarOn.z > 1.0 ? OpenSeaFog(zWater, FogParams.x, FogParams.y, FarOn.z, FarOn.w) : fogNear;
		float clearOfFog = (1.0 - lerp(fogNear, fogFar, toFar)) * (1.0 - saturate(FarSea.w) * toFar);
		col = lerp(FogColor.rgb, col, clearOfFog);
	}

	if (debug > 0.5 && (debug < 4.5 || debug > 5.5)) {
		if (debug < 1.5) col = tex2D(sceneTex, uv).rgb;                       // 1: the copied picture
		else if (debug < 2.5) col = frac(zScene * float3(0.1, 0.01, 0.001));    // 2: depth behind
		else if (debug < 3.5) col = float3(edge, saturate(depthDown * 0.1), saturate(depthDown * 0.01)); // 3: water depth
		else if (debug < 4.5) col = n * 0.5 + 0.5;                              // 4: wave normal
		else if (debug < 6.5) col = float3(frac(p / 33.3333), crest);           // 6: world anchor (one square = one chunk), crest height in blue
		else if (debug > 10.5) {                                                // 11: what stands behind the water: red = something at the water's own depth (less than 2 yards behind), green = ground farther behind; blue added where the water counts as deep (Reach); white lines every 250 yards of the water's depth along the line of sight
			float behindNear = (zScene - zWater) * dist / zWater < 2.0 ? 1.0 : 0.0;
			col = float3(behindNear, 1.0 - behindNear, trust < 0.5 ? 1.0 : 0.0) * 0.9;
			if (frac(zWater / 250.0) < 0.02) col = 1.0;
		}
		else if (debug > 9.5) col = float3(0.5 + 2.0 * sa.xy, saturate(sqrt(sVar) * 5.0));   // 10: the spectrum: coarse slopes, roughness
		else if (debug > 8.5) col = float3(crest, gust, 0.5 + 0.5 * big.x);     // 9: wave height, gusts, slope of the long waves
		else col = float3(frac(i.uv0), 0.0);                                    // 7: ramp coordinates
	}
	return float4(col, 1.0);
}
