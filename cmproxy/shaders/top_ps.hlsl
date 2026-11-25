// Where the ground lies (research 2026-10-10): the height of the low, wide ground in the picture, for
// the haze's layer ([air] follow = 2 lets the top of the layer lie that high in the world instead of
// hanging on the camera). The plain mean of all heights in the picture is no use: mountains stand
// upright and fill far more of the picture than the flat land at their feet (run cm-162: the mean
// lay above the camera on a tower). What counts instead is a soft minimum: every place weighs
// exp(-height / SOFT), so the low ground decides, and the more of it the picture shows the more.
// Heights are taken against the layer's top as it is now, 400 yards up and down at most; the proxy
// follows the result, so a ground further off than that is reached in a few steps.
// Two small pixel shaders, picked by the entry point (tools\proxy.py builds each), into pictures
// that hold real numbers (16-bit floats):
//   Sample  into 32 x 18: for each texel a few places of the depth picture. Where something is there
//           (terrain, buildings, trees, water, the far terrain): that weight, the height itself, and
//           a one in the fourth number. The sky and holes in the ground count nothing.
//   Reduce  into one pixel: the means of both, and how much of the picture counted.
// The proxy reads that pixel back and smooths it over time. The vertex shader is the air's.
sampler2D depthTex : register(s12);   // the depth of the finished world
sampler2D waterTex : register(s13);   // the depth right after the water was drawn: its surface, where the finished one has the sea bed again
sampler2D smallTex : register(s14);   // Reduce: the 32 x 18 picture

float4 ProjW : register(c60);    // the world's projection: _33, _43; z = the top of its depth range (0.94)
float4 ProjF : register(c61);    // the far terrain's projection: _33, _43; z = the bottom of its depth range, w = 1 / its width
float4 ViewR2 : register(c64);   // third row of the view rotation: with it a line of sight tells how much it climbs
float4 Cam : register(c65);      // xyz the camera in the world
float4 Air : register(c69);      // z the top of the haze's layer as it is now (world z)
float4 Air2 : register(c70);     // x: nothing nearer than this many yards counts (the character, what stands right in front)
#define SOFT 40.0                // yards; the same number is in cmproxy.cpp (TopMeasure)

struct PSIn {
	float2 uv : TEXCOORD0;
	float3 ray : TEXCOORD1;
};

float4 One(float2 uv, float3 ray) {
	// the water's surface, not the sea bed under it: under its grids the proxy puts the old depth back,
	// and at the coast of Darkshore the sea bed pulled the layer down to 225 yards below the sea (the
	// owner's picture, 2026-10-10)
	float d = min(tex2Dlod(depthTex, float4(uv, 0.0, 0.0)).r, tex2Dlod(waterTex, float4(uv, 0.0, 0.0)).r);
	float z = d < 0.95 ? ProjW.y / min(d / ProjW.z - ProjW.x, -1e-6) : ProjF.y / min((d - ProjF.z) * ProjF.w - ProjF.x, -1e-6);
	float len = length(ray);
	float rise = dot(ray / len, ViewR2.xyz);              // how much the line of sight climbs per yard
	float w = step(d, 0.969) * step(Air2.x, z * len);
	float over = clamp(Cam.z + rise * z * len - Air.z, -10.0 * SOFT, 10.0 * SOFT);     // the place's height over the layer's top
	return float4(exp(-over / SOFT) * w, over * w, 0.0, w);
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
			sum += tex2Dlod(smallTex, float4((2.0 * x + 1.0) / 32.0, (2.0 * y + 1.0) / 18.0, 0.0, 0.0));
	return float4(sum.r / max(sum.a, 1e-4), sum.g / max(sum.a, 1e-4), 0.0, sum.a / 144.0);
}
