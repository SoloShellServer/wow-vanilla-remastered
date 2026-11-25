// The clouds' shadows on the land ([sky] shadows): part of the proxy's pass over the finished world,
// drawn before the haze. For every pixel the depth picture gives the place in the world (as in
// air_ps.hlsl); from there a line goes up toward the sun, and where it passes through the cloud
// layer the same reckoning as in clouds_ps.hlsl says how much cloud stands there. The picture is
// darkened by that - less where the game's fog already hides the ground.
sampler2D depthTex : register(s12);    // the depth of the finished world
sampler2D waterTex : register(s13);    // the depth right after the water was drawn
sampler3D noise : register(s14);       // the clouds' block of noise

float4 ProjW : register(c60);    // as the air's: the world's projection _33, _43; z = the top of its depth range
float4 ProjF : register(c61);    // the far terrain's projection _33, _43; z = the bottom of its depth range, w = 1 / its width
float4 ViewR0 : register(c62);
float4 ViewR1 : register(c63);
float4 ViewR2 : register(c64);
float4 Cam : register(c65);
float4 Sun : register(c76);      // xyz toward the sun, w how dark a full shadow is (0..1)
float4 Layer : register(c77);    // x the layer's base (world z), y its thickness, z how full the sky is
float4 Wind : register(c78);     // xy the clouds' drift, z 1 / size of the big shapes, w 1 / size of the small ones
float4 Fog : register(c79);      // x start, y end of the game's fog (yards)

// As Density in clouds_ps.hlsl, without the small lumps at the edges.
float Cover(float3 p, float h) {
	float cov = tex3Dlod(noise, float4((p.xy + Wind.xy * 0.6) * Wind.z * 0.17, 0.35, 0.0)).a;
	float shape = tex3Dlod(noise, float4(float3(p.xy + Wind.xy, p.z) * Wind.z, 0.0)).r;
	float tall = h / (0.5 + 0.5 * cov);
	float prof = saturate(tall / 0.12) * saturate((1.0 - tall) / 0.6);
	float lc = saturate(Layer.z * (0.35 + 1.3 * cov));
	float3 q = float3(p.xy + Wind.xy * 1.4, p.z) * Wind.w;
	shape += (tex3Dlod(noise, float4(q * 0.45, 0.0)).g - 0.45) * 0.32;
	return saturate((shape * prof - (1.0 - lc * 1.2)) / 0.18);
}

float4 main(float2 uv : TEXCOORD0, float3 ray : TEXCOORD1) : COLOR {
	float d = min(tex2D(depthTex, uv).r, tex2D(waterTex, uv).r);
	float len = length(ray);
	float3 dirV = ray / len;
	float3 dir = float3(dot(dirV, ViewR0.xyz), dot(dirV, ViewR1.xyz), dot(dirV, ViewR2.xyz));
	float zWorld = ProjW.y / min(d / ProjW.z - ProjW.x, -1e-6);
	float zFar = ProjF.y / min((d - ProjF.z) * ProjF.w - ProjF.x, -1e-6);
	float dist = (d < 0.95 ? zWorld : zFar) * len;
	float3 P = Cam.xyz + dir * dist;
	float rise = 1.0 / max(Sun.z, 0.05);
	float sum = 0.0;
	for (int k = 0; k < 3; k++) {
		float h = 0.2 + 0.25 * k;
		float3 Q = P + Sun.xyz * ((Layer.x + Layer.y * h - P.z) * rise);
		sum += Cover(float3(Q.xy, Layer.x + Layer.y * h), h);
	}
	float shade = saturate(sum * 0.8);
	float fog = saturate((dist - Fog.x) / max(Fog.y - Fog.x, 1.0));
	// a test picture ([sky] shadowDark = 2): red = how much cloud stands toward the sun, green = the game's fog, blue = the place's height in steps of 100 yards
	if (Sun.w > 1.5) return float4(shade, fog, frac(P.z / 100.0), 1.0);
	float dark = Sun.w * shade * (1.0 - fog) * step(d, 0.97);
	return float4(1.0 - dark, 1.0 - dark, 1.0 - dark, 1.0);
}
