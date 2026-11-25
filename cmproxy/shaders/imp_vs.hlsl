// Impostors, phase 1 ([impostor] test): a box where an impostor would stand, one instance per placement of the
// list round the camera (see ImpPass in cmproxy.cpp). The shader decides box by box, with the client's own rule
// (0x683F80), what belongs to the range at hand - the world's (pass 0) or the far land's (pass 1) - and moves
// every corner of a box it leaves out to one point outside the picture (no area, nothing drawn).
float4 ToClip0 : register(c200);   // camera-relative world -> clip, by columns (the world's or the far terrain's projection)
float4 ToClip1 : register(c201);
float4 ToClip2 : register(c202);
float4 ToClip3 : register(c203);
float4 CamO : register(c204);      // xyz the camera less the list's origin, w the pass: 0 world (zone A), 1 far (zone B), 2 world as a wire frame (zone 0)
float4 Fwd : register(c205);       // xyz the line of sight in the world, w how deep along it the client's world ends
float4 Fade : register(c206);      // the client's three fade lengths (radius classes 0.5 / 2.5 / 7 yards), w the render distance
float4 Dist : register(c207);      // its three distances, w how far the impostors reach on the ground
float4 Opt : register(c208);       // x test (1 zones A and B, 2 also what the client draws), y pixels across per yard of radius at 1 yard of depth, z the least

struct VIn {
	float3 corner : POSITION;      // -1 or 1 three times
	float4 cr : TEXCOORD1;         // the box's middle less the list's origin, the client's radius (negative: a building)
	float4 hk : TEXCOORD2;         // half the box (scaled), the lift onto the far land (not used by the boxes)
	float4 ang : TEXCOORD3;        // its turn: ry + 180, rx, rz (radians); its scale
};
struct VOut {
	float4 pos : POSITION;
	float4 colour : COLOR0;
	float3 world : TEXCOORD0;      // camera-relative, for the faces' shading
};

VOut main(VIn i) {
	VOut o;
	float3 rel = i.cr.xyz - CamO.xyz;                 // the middle seen from the camera
	float r = abs(i.cr.w);
	float building = i.cr.w < 0.0 ? 1.0 : 0.0;
	float ground = length(rel.xy);
	float depth = dot(rel, Fwd.xyz);
	// the client's share a of a model: 1 drawn whole, 0 gone; buildings and models over 7 yards it never fades
	float a = 1.0;
	if (building < 0.5 && r <= 7.0) {
		float L = r <= 0.5 ? Fade.x : r <= 2.5 ? Fade.y : Fade.z;
		float D = r <= 0.5 ? Dist.x : r <= 2.5 ? Dist.y : Dist.z;
		float edge = (r > 2.5 && Fade.w < D) ? Fade.w : D;
		a = min(1.0, 1.0 - ((ground - r) - (edge - L)) / L);
	}
	// zone 0: the client draws it whole; zone 1 (A): it fades it or has dropped it; zone 2 (B): behind the end of its world
	float zone = depth > Fwd.w ? 2.0 : a < 1.0 ? 1.0 : 0.0;
	bool want = CamO.w < 0.5 ? zone == 1.0 : CamO.w < 1.5 ? zone == 2.0 : zone == 0.0;
	want = want && ground <= Dist.w && depth > -r;                  // within reach, not wholly behind the camera
	want = want && r * Opt.y >= Opt.z * max(depth, 1.0);           // at least 1.5 pixels across
	// the corner, turned: Rz(ry + 180) . Ry(rx) . Rx(rz) as the client stands its models
	float sz, cz, sy, cy, sx, cx;
	sincos(i.ang.x, sz, cz); sincos(i.ang.y, sy, cy); sincos(i.ang.z, sx, cx);
	float3 p = i.corner * i.hk.xyz;
	p = float3(p.x, cx * p.y - sx * p.z, sx * p.y + cx * p.z);      // Rx(rz)
	p = float3(cy * p.x + sy * p.z, p.y, -sy * p.x + cy * p.z);     // Ry(rx)
	p = float3(cz * p.x - sz * p.y, sz * p.x + cz * p.y, p.z);      // Rz(ry + 180)
	p += rel;
	float4 q = float4(p, 1.0);
	o.pos = want ? float4(dot(q, ToClip0), dot(q, ToClip1), dot(q, ToClip2), dot(q, ToClip3)) : float4(0.0, 0.0, -2.0, 1.0);
	o.world = p;
	float3 c = float3(0.80, 0.80, 0.80);                            // zone 0: light grey wires (buildings white)
	if (zone == 2.0) c = building > 0.5 ? float3(0.62, 0.30, 0.95) : float3(0.15, 0.45, 1.0);   // zone B: violet buildings, blue models
	else if (zone == 1.0) c = a > 0.0 ? float3(1.0, 0.86, 0.10) : float3(1.0, 0.45, 0.05);     // zone A: yellow while fading, orange gone
	else if (building > 0.5) c = float3(1.0, 1.0, 1.0);
	o.colour = float4(c, 1.0);
	return o;
}
