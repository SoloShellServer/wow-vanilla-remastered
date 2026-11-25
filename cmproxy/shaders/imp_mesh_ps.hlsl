// Impostors, decision 8: a far mesh (imp_mesh_vs.hlsl), lit and fogged as the far land and the pictures on it
// (far_ps.hlsl, imp_far_ps.hlsl: same constants c50..c55, same formula), only behind the end of the client's world:
// in front of it the client draws the building itself.
float4 Test : register(c49);       // x 1 = the fog self-test: the fog share as grey, blue 1
float4 FogColor : register(c50);
float4 FogRange : register(c51);   // x start, y end of the world's fog (view depth), z the camera's height, w the render distance
float4 SunDir : register(c52);     // xyz toward the sun (world axes, z up)
float4 SunCol : register(c53);     // rgb the sun's light, w ground mist: it thins out over this many yards of height
float4 AmbCol : register(c54);     // rgb the ambient light, w ground mist at sea level
float4 Ground : register(c55);     // w beyond the render distance the rest of the fog closes in over about this many yards
float4 Opt : register(c56);        // x where the client's world ends (view depth); y 1 = not cut there (placement check, [impostor] meshTest 1); z 1 = coloured by normals (meshTest 1 and 2)

struct PIn {
	float3 nrm : TEXCOORD0;
	float4 rel : TEXCOORD1;
	float4 col : TEXCOORD2;
};

float4 main(PIn i) : COLOR0 {
	float3 n = normalize(i.nrm);
	if (dot(n, i.rel.xyz) > 0.0) n = -n;          // the side the camera sees (the groups have walls seen from both)
	if (Opt.y < 0.5) clip(i.rel.w - Opt.x);
	if (Opt.z > 0.5) return float4(n * 0.5 + 0.5, 1.0);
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
	return float4(lerp(i.col.rgb * lit, FogColor.rgb, fog), 1.0);
}
