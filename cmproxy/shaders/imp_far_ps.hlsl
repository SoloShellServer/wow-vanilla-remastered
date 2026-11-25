// Impostors, phase 3: a picture on the far land, lit and fogged EXACTLY as the far land under it (far_ps.hlsl):
// the owner, 2026-10-15, "the same fog blending as terrain". Same constants (c50..c55, ImpFarLightFog in
// cmproxy.cpp copies what FarBegin gives the far land), same formula: the world's ramp carried on beyond the render
// distance, the ground mist by height. Its own depth goes into the depth buffer by the quad, so the haze pass
// takes it as far land too. The colour page holds the model's colour without light and its coverage; the normal
// page its surface's direction in the view's axes (A = x right, G = y up, the rest toward the camera).
sampler2D colourTex : register(s12);
sampler2D normalTex : register(s13);
float4 Test : register(c49);       // x 1 = the fog self-test: the fog share as grey, blue 1 (the far land shows its own with blue 0)
float4 FogColor : register(c50);
float4 FogRange : register(c51);   // x start, y end of the world's fog (view depth), z the camera's height, w the render distance
float4 SunDir : register(c52);     // xyz toward the sun (world axes, z up)
float4 SunCol : register(c53);     // rgb the sun's light, w ground mist: it thins out over this many yards of height
float4 AmbCol : register(c54);     // rgb the ambient light, w ground mist at sea level
float4 Ground : register(c55);     // w beyond the render distance the rest of the fog closes in over about this many yards

struct PIn {
	float2 uv : TEXCOORD0;
	float4 rel : TEXCOORD1;
	float3 right : TEXCOORD2;
	float3 up : TEXCOORD3;
	float4 fwd : TEXCOORD4;
};

float4 main(PIn i) : COLOR0 {
	float4 c = tex2D(colourTex, i.uv);
	clip(c.a * i.fwd.w - 0.5);
	float4 nn = tex2D(normalTex, i.uv);
	float nx = nn.a * 2.0 - 1.0, ny = nn.g * 2.0 - 1.0;
	float nz = -sqrt(saturate(1.0 - nx * nx - ny * ny));
	float3 n = normalize(nx * normalize(i.right) + ny * normalize(i.up) + nz * normalize(i.fwd.xyz));
	float3 lit = AmbCol.rgb + SunCol.rgb * saturate(dot(n, SunDir.xyz));
	// far_ps.hlsl's fog, word for word: the ramp to the render distance, from there the rest over Ground.w yards
	float span = max(FogRange.y - FogRange.x, 1.0);
	float atClip = saturate((FogRange.w - FogRange.x) / span);
	float w = i.rel.w;
	float fog = w < FogRange.w ? saturate((w - FogRange.x) / span) : atClip + (1.0 - atClip) * (1.0 - exp(-(w - FogRange.w) / Ground.w));
	float height = i.rel.z + FogRange.z;
	float mist = AmbCol.w * exp(-max(height, 0.0) / max(SunCol.w, 1.0));
	fog = 1.0 - (1.0 - fog) * (1.0 - saturate(mist));
	if (Test.x > 0.5) return float4(fog, fog, 1.0, 1.0);
	return float4(lerp(c.rgb * lit, FogColor.rgb, fog), 1.0);
}
