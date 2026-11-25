// The low fog along one line of sight (fog_ps.hlsl says what it is). In a file of its own since
// 2026-10-12, for the clouds in front of far mountains (cloudfront_ps.hlsl): they get the share of
// it the sky behind them gets. Whoever includes this declares Cam (c65) first.
float4 Low : register(c88);      // x thickness per yard at and under the base height, y 1 / the height over which it falls to a third near the camera, z the base height (world z), w 1 / the distance over which that height doubles
float4 Low2 : register(c89);     // x no fog nearer than this many yards, y 1 / the stretch over which it comes in, z the most a pixel gets, w the share of it the sky gets
float4 LowCol : register(c90);   // rgb the zone's fog colour; w 1 = test picture: the fog's amount as grey

#define LOW_STEPS 12
// dir: the line of sight, world axes; dist: yards to the pixel's place, 4000 at most and for the sky; sky: 1 = the sky
float LowFog(float3 dir, float dist, float sky) {
	float level = length(dir.xy);
	float sum = 0.0;
	for (int i = 0; i < LOW_STEPS; i++) {
		float s = dist * (i + 0.5) / LOW_STEPS;
		float over = max(Cam.z + dir.z * s - Low.z, 0.0);        // how far above the base height the line runs there
		float tall = 1.0 + s * level * Low.w;                    // how much taller the fog stands at that distance
		sum += saturate((s - Low2.x) * Low2.y) * exp(-min(over * Low.y / tall, 30.0));
	}
	return min(1.0 - exp(-Low.x * sum * dist / LOW_STEPS), Low2.z) * lerp(1.0, Low2.w, sky);
}
