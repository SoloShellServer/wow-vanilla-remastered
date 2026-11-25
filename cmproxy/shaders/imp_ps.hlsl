// Impostors, phase 1 ([impostor] test): the boxes in their zone's colour, each face a little lighter or darker by
// which way it faces (its slope from the screen-space change of the place), so that the box's shape reads. A wire
// frame (no area to take a slope from) keeps its colour as it is.
struct PIn {
	float4 colour : COLOR0;
	float3 world : TEXCOORD0;
};

float4 main(PIn i) : COLOR0 {
	float3 n = cross(ddx(i.world), ddy(i.world));
	float len2 = dot(n, n);
	float light = len2 > 1e-20 ? 0.55 + 0.45 * abs(dot(n * rsqrt(len2), normalize(float3(0.35, 0.55, 0.76)))) : 1.0;
	return float4(i.colour.rgb * light, 1.0);
}
