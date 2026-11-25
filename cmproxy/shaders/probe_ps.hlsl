// The far terrain's ground colour, taken from the picture (research 2026-10-10). The far mesh has no
// texture and no colour of its own; one fixed earth tone is wrong in most zones (Durotar is red,
// Tanaris yellow, Teldrassil green). But the picture holds the answer: the real terrain near the
// render distance is the same land the far mesh carries on. Two small pixel shaders, picked by the
// entry point (tools\proxy.py builds each):
//   Sample  into a 32 x 18 picture: for each texel a few places of the picture so far (sky, terrain
//           and buildings; no water, no models yet). Where far terrain shows, its colour with the fog
//           and the light taken out again, times a weight; the weight goes into alpha.
//   Reduce  into one pixel: colour over weight of all that, blended into the pixel over time, so the
//           colour follows the land slowly as the player travels. Seen from the ground, far terrain
//           is a thin strip of the picture (under one percent at the beach of the Echo Isles): the
//           less of it a picture shows, the less that picture moves the kept colour.
// The kept pixel is a running mean of (colour, 1) that started at nothing; the far terrain's shader
// divides colour by the fourth number, which also tells it how much has been seen so far.
// The vertex shader is the air's (air_vs.hlsl).
sampler2D depthTex : register(s12);   // the depth so far
sampler2D sceneTex : register(s14);   // Sample: the picture so far; Reduce: the 32 x 18 picture

float4 ProjW : register(c60);    // the world's projection: _33, _43; z = the top of its depth range (0.94)
float4 ViewR0 : register(c62);   // rows of the view rotation (world -> view)
float4 ViewR1 : register(c63);
float4 ViewR2 : register(c64);
float4 Cam : register(c65);      // xyz the camera in the world
float4 FogCol : register(c68);   // rgb the fog's colour
float4 Fog : register(c74);      // x start, y end of the fog as the device has it, z the render distance, w test pictures (2, 3)
float4 Even : register(c75);     // rgb the light on level ground (ambient plus sun)

struct PSIn {
	float2 uv : TEXCOORD0;
	float3 ray : TEXCOORD1;
};

float4 One(float2 uv, float3 ray) {
	float d = tex2Dlod(depthTex, float4(uv, 0.0, 0.0)).r;
	float3 c = tex2Dlod(sceneTex, float4(uv, 0.0, 0.0)).rgb;
	float z = ProjW.y / min(d / ProjW.z - ProjW.x, -1e-6);
	float len = length(ray);
	float3 dirV = ray / len;
	float rise = dot(dirV, ViewR2.xyz);          // how much the line of sight climbs per yard (as the air has it; this stood with the matrix turned over until 2026-10-10 and took the place across the screen for the height)
	float height = Cam.z + rise * z * len;
	float fog = saturate((z - Fog.x) / max(Fog.y - Fog.x, 1.0));
	// far terrain: in the world's depth range, in the far half of the render distance, not yet lost
	// in the fog, and above the sea (the sea bed is in the picture, the water is not yet)
	float w = step(d, ProjW.z + 0.005) * smoothstep(0.15 * Fog.z, 0.30 * Fog.z, z) * step(fog, 0.8) * step(1.0, height);
	float3 bare = (c - FogCol.rgb * fog) / max(1.0 - fog, 0.2);
	float3 colour = saturate(bare / max(Even.rgb, 0.05));
	if (Fog.w > 2.5) {                                                                                     // test: each condition's share among the world's pixels, the weight in alpha
		float world = step(d, ProjW.z + 0.005);
		return float4(world * smoothstep(0.15 * Fog.z, 0.30 * Fog.z, z), world * step(fog, 0.8), world * step(1.0, height), w);
	}
	if (Fog.w > 1.5) return float4(c, 1.0);                                                                // test: the picture as it is
	return float4(colour * w, w);
}

float4 Sample(PSIn i) : COLOR0 {
	const float2 O = float2(0.25 / 32.0, 0.25 / 18.0);
	// the line of sight changes with the place on the screen; over a quarter of a small texel the change is nothing
	return 0.25 * (One(i.uv + O * float2(-1.0, -1.0), i.ray) + One(i.uv + O * float2(1.0, -1.0), i.ray)
	             + One(i.uv + O * float2(-1.0, 1.0), i.ray) + One(i.uv + O * float2(1.0, 1.0), i.ray));
}

float4 Reduce(PSIn i) : COLOR0 {
	// 16 x 9 lookups between the texels: with linear filtering each is the mean of four
	float4 sum = 0.0;
	for (int y = 0; y < 9; y++)
		for (int x = 0; x < 16; x++)
			sum += tex2Dlod(sceneTex, float4((2.0 * x + 1.0) / 32.0, (2.0 * y + 1.0) / 18.0, 0.0, 0.0));
	if (Fog.w > 1.5) return float4(sum.rgb / 144.0, 1.0);          // the test pictures: as they are
	// colour over weight; how far this moves the kept colour: a twelfth at most (two feedings a second:
	// the colour takes some six seconds to follow, so that turning the camera does not tint the far
	// land), less when little was seen
	return float4(sum.rgb / max(sum.a, 1e-4), 0.08 * saturate(sum.a / 144.0 * 300.0));
}
