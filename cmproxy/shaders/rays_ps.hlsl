// Sun rays ("godrays") over the finished world, research 2026-10-10. Three small pixel shaders in one
// file, picked by the entry point (tools\proxy.py builds each):
//   Mask  quarter size: where the sky shows, how bright the sun's glow is there; black wherever
//         anything stands in front (terrain, trees, the far terrain, characters).
//   Blur  quarter size: every pixel collects the mask along the line toward the sun's place on the
//         screen - light that got past the things in front smears away from the sun, their shadows too.
//   Add   full size: the result on top of the picture, in the sun's colour.
// The vertex shader is the air's (air_vs.hlsl): place on the screen and line of sight.
sampler2D depthTex : register(s12);   // the depth of the finished world
sampler2D waterTex : register(s13);   // the depth right after the water (see air_ps.hlsl)
sampler2D rayTex : register(s14);     // Blur: the mask; Add: the blurred rays

float4 ViewR0 : register(c62);   // rows of the view rotation (world -> view), as the air has them
float4 ViewR1 : register(c63);
float4 ViewR2 : register(c64);
float4 SunDir : register(c66);   // xyz toward the sun
float4 SunCol : register(c67);   // rgb the sun's light
float4 Rays3 : register(c71);    // x gain: how much the faint rays are lifted, y how closely the rays stay around the sun
float4 Rays : register(c72);     // xy the sun's place on the screen (0..1), z how far a pixel collects toward it (share of the way), w what each step keeps of the one before
float4 Rays2 : register(c73);    // x strength, y how tight the glow around the sun is, z the whole effect's share (sun near the edge, behind the camera, below the horizon), w test picture: the rays alone

struct PSIn {
	float2 uv : TEXCOORD0;
	float3 ray : TEXCOORD1;
};

float4 Mask(PSIn i) : COLOR0 {
	float d = min(tex2D(depthTex, i.uv).r, tex2D(waterTex, i.uv).r);
	float3 dirV = normalize(i.ray);
	float3 dir = float3(dot(dirV, ViewR0.xyz), dot(dirV, ViewR1.xyz), dot(dirV, ViewR2.xyz));
	float toSun = saturate(dot(dir, SunDir.xyz));
	// the sun itself and a narrow court around it: a wide glow would only brighten the whole sky
	// (run cm-124), the rays come from light that is cut off sharply
	float glow = pow(toSun, Rays2.y) + 0.04 * pow(toSun, Rays2.y * 0.1);
	float v = step(0.97, d) * glow;
	return float4(v, v, v, 1.0);
}

#define STEPS 40
float4 Blur(PSIn i) : COLOR0 {
	float2 step = (Rays.xy - i.uv) * (Rays.z / STEPS);
	float2 p = i.uv;
	float sum = 0.0, weight = 1.0, total = 0.0;
	for (int k = 0; k < STEPS; k++) {
		sum += tex2Dlod(rayTex, float4(p, 0.0, 0.0)).r * weight;
		total += weight;
		weight *= Rays.w;
		p += step;
	}
	// Light that gets through a narrow gap is a small share of the whole glow. Lifted along a curve
	// that leaves the bright open sky where it is, the thin rays come out (and the eight bits of the
	// picture keep more steps for them).
	float v = 1.0 - exp(-Rays3.x * sum / total);
	return float4(v, v, v, 1.0);
}

float4 Add(PSIn i) : COLOR0 {
	// Rays show where one looks toward the sun, and fade with the angle away from it. Without that
	// an open sun laid a bright veil over the whole picture (run cm-148: the lifted faint light
	// reaches every pixel whose line to the sun ends in its glow).
	float3 dirV = normalize(i.ray);
	float3 dir = float3(dot(dirV, ViewR0.xyz), dot(dirV, ViewR1.xyz), dot(dirV, ViewR2.xyz));
	float away = 1.0 - saturate(dot(dir, SunDir.xyz));        // 0 toward the sun, 1 at a right angle and beyond
	float v = tex2D(rayTex, i.uv).r * Rays2.x * Rays2.z * exp(-away * Rays3.y);
	if (Rays2.w > 0.5) return float4(v * 4.0, v * 4.0, v * 4.0, 1.0);
	return float4(SunCol.rgb * v, 1.0);
}
