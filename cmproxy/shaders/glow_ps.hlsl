// The last draw of the game's full-screen glow (ffxGlow), 2026-10-16. The client's own shader (FFXGlow.bls, ps_2_0,
// hash 106e61ee) takes the picture's copy S and its small blurred copy B and writes  z*S + (1-z)*B + w*S*S  over the
// picture without mixing (z and w come with the draw's vertex colour). The S*S part lifts bright channels past white:
// the sky's green and blue stood at 255 from the top down to the horizon (haze run sky1: 54 % of the upper quarter of
// the picture with the glow, 0 % without it; grade, bloom and the dome changed almost nothing).
// Here the same sum runs softly into white: up to 1 - w it stays as it was, and the stretch from 1 - w to 1 + w (the
// most the sum can give) is laid onto 1 - w .. 1 along an even curve that starts with the slope 1 - so nothing that
// was not cut off before changes much, and the sky keeps its run from deep to pale instead of one flat colour.
// Swapped in by the proxy for the client's shader while [post] grade and [post] glowSoft are on (GlowSwap).
// [post] glowSun (2026-10-26, the owner: the sun still too bright to look into): round the sun the S*S lift is smaller -
// by glowSun at the sun, by nothing from [post] sunRadius screen heights on (cmproxy.cpp GlowSunConst; 0 = as before).
sampler2D blurTex : register(s0);
sampler2D screenTex : register(s1);
float4 SunAt : register(c30);    // xy the sun on the screen (0..1, y down), z 1 / sunRadius (screen heights), w the share of the lift taken off at the sun (0 = none)
float4 SunAt2 : register(c31);   // x the screen's width / height

struct PSIn {
	float2 t0 : TEXCOORD0;
	float2 t1 : TEXCOORD1;
	float4 v0 : COLOR0;
};

float4 main(PSIn i) : COLOR0 {
	float3 b = tex2D(blurTex, i.t0).rgb;
	float3 s = tex2D(screenTex, i.t1).rgb;
	float2 off = (i.t1 - SunAt.xy) * float2(SunAt2.x, 1.0) * SunAt.z;
	float lift = i.v0.w * (1.0 - SunAt.w * saturate(1.0 - dot(off, off)));
	float3 x = lerp(b, s, i.v0.z) + s * s * lift;
	float w = max(lift, 0.02);
	float k = 1.0 - w;
	float3 t = saturate((x - k) / (2.0 * w));
	float3 shoulder = k + w * (2.0 * t - t * t);
	return float4(lerp(x, shoulder, step(k, x)), 1.0);
}
