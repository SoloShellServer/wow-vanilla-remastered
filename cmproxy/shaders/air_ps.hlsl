// Pixel shader of the proxy's pass over the finished world ("the air"), research 2026-10-10:
// haze that lies low - thick near the ground and the water, thin above - and that glows toward the sun.
//
// For every pixel the depth picture gives the place in the world: the client draws the world into the
// depth range 0..0.94, the far terrain into 0.955..0.96 with a projection of its own, and the sky
// writes no depth at all. The camera's own place comes from the far terrain's world matrix. The haze
// between the camera and that place is summed up along the line of sight in closed form (the air's
// density falls off evenly with height), and laid over the picture by alpha blending.
// The sum itself and the haze's colour are in air_haze.hlsli.
sampler2D depthTex : register(s12);    // the depth of the finished world
sampler2D waterTex : register(s13);    // the depth right after the water was drawn: its surface, where the finished one has the sea bed again

float4 ProjW : register(c60);    // the world's projection: _33, _43; z = the top of its depth range (0.94), w = from how many yards on ground counts as far ground (holes, below)
float4 ProjF : register(c61);    // the far terrain's projection: _33, _43; z = the bottom of its depth range, w = 1 / its width
float4 ViewR0 : register(c62);   // rows of the view rotation (world -> view)
float4 ViewR1 : register(c63);
float4 ViewR2 : register(c64);
float4 FadeIn : register(c71);   // zw: the render distance and 1 / [far] mapFade (only these two are this shader's; xy belong to the rays)
float4 Cam : register(c65);      // xyz the camera in the world, w the most haze the far terrain gets ([far] mapKeep: 1 - it; 1 = no limit)
float4 AtmoFar : register(c104);       // [fog] atmo: x atmoMostFar - from about there on (yards) the cap on land and sea lets go
float4 ZoneFog : register(c105);       // [fog] atmoFog: x where the zone's own fog begins, y 1 / its stretch (yards), z the most of it, w how much of the haze's colour it takes instead of the fog's (cmproxy.cpp AirPass)
float4 SeaUnder : register(c102);// x = 1: the sky's dome paints the sea below the horizon (dome_ps.hlsl) - such a pixel is sea at its distance, not sky
sampler2D hazeShadow : register(s9);   // Comfy's volumetric light (comfy_bridge.cpp): r = the haze in the shadow of what stands in the sun's way (U, air_haze.hlsli)
float4 HazeShadow : register(c106);    // x = 1: hazeShadow holds this frame's (else none, as before)

#include "air_haze.hlsli"

struct PSIn {
	float2 uv : TEXCOORD0;
	float3 ray : TEXCOORD1;
};

float4 main(PSIn i) : COLOR0 {
	float d = min(tex2D(depthTex, i.uv).r, tex2D(waterTex, i.uv).r);
	float len = length(i.ray);
	float3 dirV = i.ray / len;
	float3 dir = float3(dot(dirV, ViewR0.xyz), dot(dirV, ViewR1.xyz), dot(dirV, ViewR2.xyz));   // the line of sight, world axes

	// how far away the pixel's place is (yards along the line of sight); the sky: no end
	float sky = step(0.97, d);
	float zWorld = ProjW.y / min(d / ProjW.z - ProjW.x, -1e-6);
	float zFar = ProjF.y / min((d - ProjF.z) * ProjF.w - ProjF.x, -1e-6);
	float dist = (d < 0.95 ? zWorld : zFar) * len;
	// The far terrain's depth ends at its projection's far plane (30000 yards); the open sea under the
	// horizon (dome_ps.hlsl) lies farther toward the horizon and is clamped there. Where a pixel below
	// the horizon stands at that end, its real distance is where the line of sight meets the sea: else it
	// got less haze than the sky right above it, a dark line along the horizon (run wf-013).
	float farEnd = ProjF.y / min(1.0 - ProjF.x, -1e-6);
	if (d >= 0.95 && d < 0.97 && dir.z < 0.0 && Cam.z > 1.0 && zFar > 0.98 * abs(farEnd)) dist = max(dist, Cam.z / max(-dir.z, 1e-5));
	float open = sky, distAsDrawn = dist;      // for the test pictures: as the frame has it
	float land = 1.0 - sky;                    // something drawn there (the land, what stands on it, the far terrain), or a hole in it

	// A hole in the ground. The client draws its real terrain only as far as its loaded tiles reach
	// (about 1300 yards in run cm-155, probably the edge of its loaded tiles) and the far terrain from the render distance on (1970): the
	// stretch between has nothing at all. In the game nobody sees that, because fogged terrain, the
	// far terrain and the bottom of the sky all have the fog's colour. But such a pixel has no depth,
	// like the sky, and with the sky's small share of haze it stood out as a dark band across the
	// land (seen by the owner from the air). What tells it from the sky: it has far ground ABOVE it
	// in the picture. It gets the haze of that ground. (Sky under a near branch stays sky.)
	if (sky > 0.5) {
		float hole = 0.0;
		for (int k = 14; k >= 1; k--) {                    // from far above down to right above: the nearest find stays
			float du = tex2Dlod(depthTex, float4(i.uv.x, i.uv.y - k * 0.014, 0.0, 0.0)).r;
			float zu = du < 0.95 ? ProjW.y / min(du / ProjW.z - ProjW.x, -1e-6) : ProjF.y / min((du - ProjF.z) * ProjF.w - ProjF.x, -1e-6);
			if (du < 0.97 && zu > ProjW.w) hole = zu;
		}
		if (hole > 0.0) { sky = 0.0; dist = hole * len; land = 1.0; }
		// Below the horizon with nothing drawn: the open sea the dome paints there (dome_ps.hlsl), at the
		// distance where the line of sight meets it. As sky it got the sky's own small share of haze, and the
		// far terrain's sea right above it the full one: a step along the far sea's edge (2026-10-15).
		else if (SeaUnder.x > 0.5 && dir.z < 0.0 && Cam.z > 1.0) { sky = 0.0; dist = Cam.z / max(-dir.z, 1e-5); }
	}

	float U = HazeShadow.x > 0.5 ? tex2Dlod(hazeShadow, float4(i.uv, 0.0, 0.0)).r : 0.0;
	float4 air = AirHazeCore(dir, dist, sky, U);
	// the far terrain's own colour (its continent's map, cm-347) comes through at least [far] mapKeep
	if (d >= 0.95 && d < 0.97) air.a = min(air.a, lerp(1.0, Cam.w, smoothstep(0.0, 1.0, saturate((dist - FadeIn.z) * FadeIn.w))));

	if (Air2.z > 0.5) {
		float haze = air.a;
		float3 place = Cam.xyz + dir * dist;
		// 6 (2026-10-16, the owner: "from which range it switches to the far terrain"): distance as drawn in steps of
		// 20 yards up to 5100 in red, green 1 = the world's own (real terrain, models), blue 1 = the far terrain's depth range
		if (Air2.z > 5.5) return float4(saturate(distAsDrawn / 5100.0), d < 0.95 ? 1.0 : 0.0, (d >= 0.95 && d < 0.97) ? 1.0 : 0.0, 1.0);
		if (Air2.z > 4.5) return float4(saturate(dist / 2550.0), sky, d < 0.95 ? 0.0 : 1.0, 1.0);   // 5: like 4, but after the holes in the ground were closed
		if (Air2.z > 3.5) return float4(saturate(distAsDrawn / 2550.0), open, d < 0.95 ? 0.0 : 1.0, 1.0);   // 4: distance in steps of 10 yards up to 2550, nothing drawn, far terrain
		if (Air2.z < 1.5) return float4(haze, haze, haze, 1.0);                                 // 1: how much haze
		if (Air2.z < 2.5) return float4(frac(place.z / 20.0), frac(place.xy / 100.0), 1.0);     // 2: height in 20 yard bands, place in 100 yard squares
		return float4(frac(dist / 100.0), sky, d < 0.95 ? 0.0 : 1.0, 1.0);                      // 3: distance, sky, far terrain
	}
	// [fog] atmo, 2026-10-16 (the owner's reference picture): land keeps at least 1 - atmoMost of its own colour, and
	// the haze over it brings atmoLift times the light it takes away - far ridges get brighter and keep their relief
	// instead of going flat into one colour. Drawn premultiplied (ONE / INVSRCALPHA); without atmo both are 1.
	// Both step back behind the far terrain's end: there lies only sea (the dome paints it under the horizon and, since
	// cm-356, gives it a far depth), and seen from high up the sea at the horizon must take the full haze as the sky right
	// above it does - else a line runs along the horizon (the owner's flight over the sea, 2026-10-15; the water session's
	// note before cm-361). Ridges lie inside the far terrain and keep both.
	float farAt = abs(farEnd);
	float beyond = saturate((dist - farAt) / max(farAt, 1.0));
	// Nearer than that too, one rule for land and sea alike ([fog] atmoMostFar, AtmoFar.x): from about that distance on
	// the cap lets go, 1 - atmoMostFar / distance - nothing at it, half at twice, all of it toward the horizon. Seen from
	// high up the horizon lies at "infinite" distance and its strip of release spans height / atmoMostFar radians
	// (850 yards up: 6 degrees), so sea and sky meet without a line (the water session's flights dn-1b, dn-5); and land
	// and sea at one distance get the same haze, so coasts do not stand out cut (dn-5: a sea of its own, uncapped, was
	// hazier than the land beside it, with steps along the coast from the water map's 16-yard cells). Ridges within a
	// few miles keep the cap (Thunder Bluff's mesa at 1800, its wall at 2000-4000 yards).
	float release = AtmoFar.x > 1.0 ? saturate(1.0 - AtmoFar.x / max(dist, 1.0)) : 0.0;
	beyond = max(beyond, release);
	if (land > 0.5) air.a = min(air.a, lerp(AtmoLook.x, 1.0, beyond));
	float bring = min(air.a * lerp(1.0, lerp(AtmoLook.z, 1.0, beyond), land), 1.0);
	// [fog] atmoFog (2026-10-16, the owner's picture of the look F12 gave before cm-361, "rebuild it in the haze"): the zone's
	// own fog over land and sea - nothing up to its start, rising to ZoneFog.z at its end, in the zone's fog colour (as the
	// game's fog drew it: Thunder Bluff's far mountains almost wholly in its cyan). Under the haze, as the game's fog was:
	// the haze, its cap and its light lie over the fogged land (laid over it, the far land was a darker blue than in the
	// F12 picture, run fog-z1). Not the sky (sky here is after the holes and the sea under the horizon were taken as ground).
	// By view depth, as the game's fog (dist / len): by the distance along the line of sight the stretch from its start to
	// its end came too early toward the picture's sides (run fog-z2: 900-1500 yards 23 off the F12 picture).
	float zf = (1.0 - sky) * saturate((dist / len - ZoneFog.x) * ZoneFog.y) * ZoneFog.z;
	float3 zfCol = lerp(FogCol.rgb, air.rgb, ZoneFog.w);
	return float4(air.rgb * bring + zfCol * zf * (1.0 - air.a), 1.0 - (1.0 - air.a) * (1.0 - zf));
}
