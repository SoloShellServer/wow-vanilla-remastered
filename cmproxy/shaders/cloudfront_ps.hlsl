// The proxy's clouds in front of what stands in the sky ([sky] cloudsFront; the owner, 2026-10-12:
// "can there be a depth test - some clouds are in front of the huge Mount Hyjal, but they are
// always painted behind it").
//
// The clouds are laid over the sky before the world is drawn (clouds_ps.hlsl), so every mountain
// and the far terrain cover them, also where a cloud hangs between the camera and the peak. Here,
// in the pass over the finished world, the same picture of the clouds is laid on once more, over
// whatever has a depth: by the share of the cloud that lies in front of that place. The march
// writes down for every line of sight where its cloud is - the mean distance of what it adds to
// the picture and how far that is spread (weighed by what each step adds) - and a place farther
// than that has the cloud in front of it, a nearer one has not, with an even change over the
// cloud's own depth. So a peak that reaches into the layer fades into the cloud, and a cloud that
// drifts in front of a far ridge is whole, drawn from the very picture the sky next to it has.
//
// The clouds over the sky get the sky's share of the low fog and the haze laid on after them; a
// cloud laid on here comes after both, so it is given that share itself (the same sums, from
// fog_low.hlsli and air_haze.hlsli) - else it would change its colour at a mountain's edge.
sampler2D depthTex : register(s12);    // the depth of the finished world
sampler2D waterTex : register(s13);    // the depth right after the water was drawn
sampler2D cloudTex : register(s14);    // the marched clouds: colour times cover, cover
sampler2D placeTex : register(s11);    // where they are along each line of sight: mean distance and spread (thousands of yards) times cover, cover

float4 ProjW : register(c60);    // the world's projection: _33, _43; z = the top of its depth range
float4 ProjF : register(c61);    // the far terrain's projection: _33, _43; z = the bottom of its depth range, w = 1 / its width
float4 ViewR0 : register(c62);   // rows of the view rotation (world -> view)
float4 ViewR1 : register(c63);
float4 ViewR2 : register(c64);
float4 Cam : register(c65);      // xyz the camera in the world

#include "air_haze.hlsli"
#include "fog_low.hlsli"

float4 Front : register(c100);   // xy one texel of the clouds' picture, z how far the layer's base lies above the camera (yards), w 1 = test picture (red: the share in front, green: the cloud's cover)
float4 Front2 : register(c101);  // x 1 = the low fog is in the picture, y 1 = the haze is
sampler2D hazeShadow : register(s9);   // Comfy's volumetric light: the haze in shadow (U, air_haze.hlsli), the same as air_ps.hlsl takes here
float4 HazeShadow : register(c106);    // x = 1: hazeShadow holds this frame's

float4 main(float2 uv : TEXCOORD0, float3 ray : TEXCOORD1, float2 vpos : VPOS) : COLOR {
	float d = min(tex2D(depthTex, uv).r, tex2D(waterTex, uv).r);
	float len = length(ray);
	float3 dirV = ray / len;
	float3 dir = float3(dot(dirV, ViewR0.xyz), dot(dirV, ViewR1.xyz), dot(dirV, ViewR2.xyz));   // the line of sight, world axes
	float zWorld = ProjW.y / min(d / ProjW.z - ProjW.x, -1e-6);
	float zFar = ProjF.y / min((d - ProjF.z) * ProjF.w - ProjF.x, -1e-6);
	float dist = (d < 0.95 ? zWorld : zFar) * len;
	// the sky has its clouds already; and nothing this near can have cloud in front of it (the
	// layer's base is never less than 150 yards above the camera)
	if (d >= 0.97 || dist < 120.0 || (dir.z > 0.02 && dist * dir.z < 0.5 * Front.z)) return 0.0;

	// softened as over the sky (Lay), both pictures alike
	float2 o = Front.xy * 0.75;
	float4 u0 = float4(uv, 0.0, 0.0), u1 = float4(uv + o, 0.0, 0.0), u2 = float4(uv - o, 0.0, 0.0), u3 = float4(uv + float2(o.x, -o.y), 0.0, 0.0), u4 = float4(uv + float2(-o.x, o.y), 0.0, 0.0);
	float4 c = tex2Dlod(cloudTex, u0) * 0.4 + (tex2Dlod(cloudTex, u1) + tex2Dlod(cloudTex, u2) + tex2Dlod(cloudTex, u3) + tex2Dlod(cloudTex, u4)) * 0.15;
	float4 p = tex2Dlod(placeTex, u0) * 0.4 + (tex2Dlod(placeTex, u1) + tex2Dlod(placeTex, u2) + tex2Dlod(placeTex, u3) + tex2Dlod(placeTex, u4)) * 0.15;
	if (c.a < 0.004 || p.b < 0.004) return 0.0;
	float mean = p.r / p.b * 1000.0, spread = max(p.g / p.b * 1000.0, 30.0);
	float share = smoothstep(mean - 1.7 * spread, mean + 1.7 * spread, dist);
	if (Front.w > 0.5) return float4(share, c.a, 0.0, 1.0);
	c *= share;
	if (Front2.x > 0.5) {
		float fog = LowFog(dir, 4000.0, 1.0);
		c.rgb = c.rgb * (1.0 - fog) + LowCol.rgb * (fog * c.a);
	}
	if (Front2.y > 0.5) {
		float U = HazeShadow.x > 0.5 ? tex2Dlod(hazeShadow, float4(uv, 0.0, 0.0)).r : 0.0;
		float4 air = AirHazeCore(dir, 6.0e4, 1.0, U);
		c.rgb = c.rgb * (1.0 - air.a) + air.rgb * (air.a * c.a);
	}
	float grain = frac(52.9829189 * frac(dot(vpos, float2(0.06711056, 0.00583715)))) - 0.5;
	c.rgb += grain * c.a / 255.0;
	return c;
}
