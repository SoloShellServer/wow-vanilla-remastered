// The waves, shared by the grid's vertex shader (their height) and the pixel shader (their slopes),
// so that the lighting shows the very waves the surface has.
//
// A wind sea: travelling sine waves, all within a third of a turn around one direction. A handful of
// straight, even waves crossing each other draw a regular lattice that reads as a tiled texture (the
// owner, 2026-10-10: "very clearly visible tilings"). Two things break it up:
//   - the place a wave is looked up at is bent by a few very long, slow swings (Bend), so the crests
//     meander instead of running straight to the horizon;
//   - every wave swells and fades in groups of its own (GROUP), so no two stretches of sea carry
//     the same mix.
// Positions and lengths are in "wave yards": world yards divided by the wave size setting.
#define WAVES 8
#define LONG_WAVES 3   // the first ones: the mirror image follows only these
#define GEO_WAVES 6    // the first ones are lifted as geometry; shorter ones stay in the lighting
#define SHORT_FROM 4   // from this one on (5.6 yards and shorter) a wave's strength is a setting: these are
                       // the ones whose crossing draws a lattice of diamonds all over the water
// direction (x, y), length in yards, steepness (height over length, times 2 pi)
static const float4 WAVE[WAVES] = {
	float4(0.799, 0.602, 31.0, 0.06),
	float4(0.375, 0.927, 19.0, 0.08),
	float4(0.985, 0.174, 12.7, 0.10),
	float4(-0.139, 0.990, 8.3, 0.10),
	float4(0.891, -0.454, 5.6, 0.10),
	float4(0.616, 0.788, 3.9, 0.09),
	float4(0.966, 0.259, 2.7, 0.08),
	float4(0.208, 0.978, 1.9, 0.07)
};
// the groups of each wave: xy = direction times 2 pi / length of a group, z = how fast the groups drift, w = phase
static const float4 GROUP[WAVES] = {
	float4(-0.031, 0.046, 0.045, 0.7),
	float4(0.071, -0.027, 0.060, 2.9),
	float4(0.041, 0.103, 0.075, 5.1),
	float4(0.157, 0.062, 0.090, 1.6),
	float4(-0.088, 0.214, 0.110, 4.2),
	float4(0.301, 0.122, 0.130, 0.3),
	float4(0.176, -0.397, 0.150, 3.5),
	float4(0.532, 0.241, 0.170, 5.9)
};
static const float GRAVITY = 10.7; // yards per second squared: long waves travel faster than short ones
static const float SETS = 0.45;    // how much a wave swells and fades with its group (0 = even waves)

// How many wave yards of water one pixel covers along the line of sight, seen from `height` yards above.
float Footprint(float dist, float height, float waveSize) {
	return dist * dist / (max(abs(height), 1.0) * 900.0) / waveSize;
}

// A wave shorter than a few pixels on the screen is left out - it would only flicker.
float WaveOn(float len, float foot) {
	return saturate(1.6 - 3.0 * foot / len);
}

// The place the waves are looked up at for a place p. turn = how the bent place moves with p:
// (d qx / d px, d qx / d py, d qy / d px, d qy / d py).
float2 Bend(float2 p, out float4 turn) {
	const float4 K = 6.2831853 / float4(53.0, 71.0, 97.0, 131.0);  // the swings' lengths in yards
	const float4 A = float4(2.6, 3.1, 4.0, 4.6);                   // and how far they push, in yards
	float4 s, c;
	sincos(K.x * p.y + 1.3, s.x, c.x);
	sincos(K.y * p.x + 4.1, s.y, c.y);
	sincos(K.z * (p.x + p.y) + 2.2, s.z, c.z);
	sincos(K.w * (p.x - p.y) + 5.7, s.w, c.w);
	float4 push = A * K * c;
	turn = float4(1.0 + push.z, push.x + push.z, push.y + push.w, 1.0 - push.w);
	return p + float2(A.x * s.x + A.z * s.z, A.y * s.y + A.w * s.w);
}

// A slope measured along the bent place, as a slope along the real place.
float2 Unbend(float2 slope, float4 turn) {
	return float2(slope.x * turn.x + slope.y * turn.z, slope.x * turn.y + slope.y * turn.w);
}

// The wash at the shore: near the coast the water level rises and falls every few seconds - quicker
// up than down, and not everywhere at once, one stretch of coast after the other. rate = 2 pi / the
// seconds one wash takes. x = the level (-1 .. 1), y = 1 while the water runs up, 0 while it runs back.
float2 Swash(float2 p, float t, float rate) {
	float where = 2.4 * sin(dot(p, float2(0.057, 0.031)) + 0.8) + 1.9 * sin(dot(p, float2(-0.023, 0.049)) + 2.6);
	float phase = t * rate - where;
	float s, c;
	sincos(phase + 0.4 * cos(phase), s, c);
	return float2(s, saturate(0.5 + 2.0 * c));
}

// One wave at the bent place q: adds its height (in wave yards) and its slope along q.
void AddWave(float4 wave, float4 group, float2 q, float t, float on, inout float2 slope, inout float height) {
	float k = 6.2831853 / wave.z;
	float s, c, gs, gc;
	sincos(k * dot(wave.xy, q) - sqrt(GRAVITY * k) * t, s, c);
	sincos(dot(group.xy, q) - group.z * t + group.w, gs, gc);
	float a = on * wave.w / k;
	float swell = 1.0 - SETS + SETS * gs;
	height += a * swell * s;
	slope += a * (swell * k * c * wave.xy + SETS * gc * s * group.xy);
}

// The height alone (the vertex shader needs no slope).
float WaveHeight(float4 wave, float4 group, float2 q, float t) {
	float k = 6.2831853 / wave.z;
	return wave.w / k * (1.0 - SETS + SETS * sin(dot(group.xy, q) - group.z * t + group.w)) * sin(k * dot(wave.xy, q) - sqrt(GRAVITY * k) * t);
}
