// Impostors, phase 4: a picture under a model the client fades out (zone A). Lit with the client's own light for
// its models and fogged as the terrain round it; it writes the depth of its own surface a yard behind the model's,
// so that the fading model (drawn after it, first into the depth, then blended) lies over it whole.
//   - the light: Model2.bls, the vertex shader of a lit tree, disassembled (2026-10-15): with n the unit normal in
//     view axes, light = c10..c12 . (n, 1) + c13..c15 . (n.yzzx * n.xyzz) + c16 * (n.x^2 - n.y^2), the corner's colour
//     c28 * light + c29 (clamped, as a vertex colour), the texture times that in stage 0 (times 2 or 4 if the stage
//     says so). The constants are those of the last lit model out of doors (ImpLightTake in cmproxy.cpp).
//   - the fog: the device's linear fog for the terrain, by the view depth (or by the distance with range fog), start
//     and end as the device has them - the same numbers the land round the picture gets.
//   - the depth: the depth page's R is the surface's place along the view's depth, -1 near .. 1 far over the
//     view's half depth; one yard more, and into the depth range of the viewport.
sampler2D colourTex : register(s12);
sampler2D normalTex : register(s13);
float4 Test : register(c49);       // x 1 = the fog self-test: the fog share as grey, blue 1
float4 FogColor : register(c50);
float4 FogRange : register(c51);   // x start, y end of the terrain's fog, z 1 = range fog (by distance)
float4 Depth : register(c52);      // x P33, y P43 of the world's projection, z the viewport's MinZ, w MaxZ - MinZ
float4 Opt : register(c53);        // x yards behind the model's surface, y the stage's factor (1, 2 or 4)
float4 Sh[9] : register(c54);      // the client's light for models: c10..c16, c28, c29

struct PIn {
	float2 uv : TEXCOORD0;
	float4 rel : TEXCOORD1;
	float3 right : TEXCOORD2;
	float3 up : TEXCOORD3;
	float4 fwd : TEXCOORD4;
	float2 deep : TEXCOORD5;
};
struct POut {
	float4 colour : COLOR0;
	float depth : DEPTH;
};

POut main(PIn i) {
	POut o;
	float4 c = tex2D(colourTex, i.uv);
	clip(c.a * i.fwd.w - 0.5);
	float4 nn = tex2D(normalTex, i.uv);
	float nx = nn.a * 2.0 - 1.0, ny = nn.g * 2.0 - 1.0;
	float nz = -sqrt(saturate(1.0 - nx * nx - ny * ny));
	float3 n = normalize(nx * normalize(i.right) + ny * normalize(i.up) + nz * normalize(i.fwd.xyz));
	float4 n1 = float4(n, 1.0);
	float3 l1 = float3(dot(Sh[0], n1), dot(Sh[1], n1), dot(Sh[2], n1));
	float4 b = n.yzzx * n.xyzz;
	float3 l2 = float3(dot(Sh[3], b), dot(Sh[4], b), dot(Sh[5], b));
	float3 lit = saturate(Sh[7].rgb * (l1 + l2 + Sh[6].rgb * (n.x * n.x - n.y * n.y)) + Sh[8].rgb);
	float3 col = saturate(c.rgb * lit * Opt.y);
	// the surface's view depth, a yard behind the model's
	float along = (nn.r * 2.0 - 1.0) * i.deep.x + Opt.x;
	float w = max(i.rel.w + along * i.deep.y, 0.2);
	o.depth = Depth.z + Depth.w * saturate(Depth.x + Depth.y / w);
	// the terrain's fog at that depth
	float d = FogRange.z > 0.5 ? length(i.rel.xyz) * (w / max(i.rel.w, 0.2)) : w;
	float fog = saturate((d - FogRange.x) / max(FogRange.y - FogRange.x, 1.0));
	if (Test.x > 0.5) { o.colour = float4(fog, fog, 1.0, 1.0); return o; }
	o.colour = float4(lerp(col, FogColor.rgb, fog), 1.0);
	return o;
}
