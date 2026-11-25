// Impostors, phase 4: one picture per placement of the list that the client fades out or has dropped (zone A), in
// the world's range (see ImpNear in cmproxy.cpp). The view and the turn to the camera as on the far land
// (imp_far_vs.hlsl), but on the ground the client stands the model on (no lift onto the far land), and only where
// the client's own rule (0x683F80, as imp_vs.hlsl) gives the model less than its whole share: its distance on the
// ground less its radius against the fade length and distance of its size class. Behind the end of the client's
// world the far pass takes over (the same split by the middle's depth).
// [impostor] test = 3: also a picture beside every model the client draws whole, two radii and a half to its
// right - picture and model side by side, for the eye and for the light.
float4 ToClip0 : register(c200);   // camera-relative world -> clip, by columns (the world's projection)
float4 ToClip1 : register(c201);
float4 ToClip2 : register(c202);
float4 ToClip3 : register(c203);
float4 CamO : register(c204);      // xyz the camera less the list's origin, w 1 / the colour page's side in texels
float4 Fwd : register(c205);       // xyz the line of sight, w how deep along it the client's world ends
float4 Fade : register(c206);      // the client's three fade lengths (radius classes 0.5 / 2.5 / 7 yards), w the render distance
float4 Dist : register(c207);      // its three distances, w how far the impostors reach on the ground
float4 Opt : register(c208);       // x pixels across per yard at 1 yard of depth, y the least radius in pixels, z 1 = test 3 (beside)
float4 ViewX : register(c209);     // world -> view axes: the view's x, y, z of a world direction are its dot with these
float4 ViewY : register(c210);
float4 ViewZ : register(c211);

struct VIn {
	float2 corner : POSITION;      // -1 or 1 twice
	float4 cr : TEXCOORD1;         // middle less the origin, the client's radius (negative: a building)
	float4 hd : TEXCOORD2;         // half the box (scaled), the lift onto the far land (not taken here)
	float4 as : TEXCOORD3;         // ry + 180, rx, rz (radians), scale
	float4 ring0 : TEXCOORD4;      // cells of ring 0: x, y, w, h (texels on the colour page)
	float4 ring1 : TEXCOORD5;
	float4 ring2 : TEXCOORD6;
	float4 half01 : TEXCOORD7;     // half width, half height of ring 0, of ring 1 (yards at scale 1)
	float4 half2 : TEXCOORD8;      // ... of ring 2; the coverage factor; the page
	float4 deep : TEXCOORD9;       // half depth of rings 0, 1, 2 (yards at scale 1)
};
struct VOut {
	float4 pos : POSITION;
	float2 uv : TEXCOORD0;
	float4 rel : TEXCOORD1;        // xyz the point relative to the camera (world axes), w its view depth
	float3 right : TEXCOORD2;      // the picture's axes in VIEW axes (the client's light for models is there)
	float3 up : TEXCOORD3;
	float4 fwd : TEXCOORD4;        // xyz into the picture (view axes), w the coverage factor
	float2 deep : TEXCOORD5;       // x the view's half depth in yards (scaled), y how much a yard along the picture's depth adds to the view depth
};

float3 ToView(float3 w) { return float3(dot(w, ViewX.xyz), dot(w, ViewY.xyz), dot(w, ViewZ.xyz)); }

VOut main(VIn i) {
	VOut o;
	float3 mid = i.cr.xyz - CamO.xyz;
	float r = abs(i.cr.w);
	bool building = i.cr.w < 0.0;
	float ground = length(mid.xy);
	float depth = dot(mid, Fwd.xyz);
	// the client's share a of the model: 1 drawn whole, 0 gone; buildings and models over 7 yards it never fades
	float a = 1.0;
	if (!building && r <= 7.0) {
		float L = r <= 0.5 ? Fade.x : r <= 2.5 ? Fade.y : Fade.z;
		float D = r <= 0.5 ? Dist.x : r <= 2.5 ? Dist.y : Dist.z;
		float edge = (r > 2.5 && Fade.w < D) ? Fade.w : D;
		a = min(1.0, 1.0 - ((ground - r) - (edge - L)) / L);
	}
	bool beside = Opt.z > 0.5 && a >= 1.0;
	// the camera's direction in the model's axes: the turn Rz(ry + 180) . Ry(rx) . Rx(rz) undone
	float dist = max(length(mid), 1e-3);
	float sz, cz, sy, cy, sx, cx;
	sincos(i.as.x, sz, cz); sincos(i.as.y, sy, cy); sincos(i.as.z, sx, cx);
	float3 v = -mid / dist;
	v = float3(cz * v.x + sz * v.y, -sz * v.x + cz * v.y, v.z);
	v = float3(cy * v.x - sy * v.z, v.y, sy * v.x + cy * v.z);
	v = float3(v.x, cx * v.y + sx * v.z, -sx * v.y + cx * v.z);
	float el = degrees(asin(clamp(v.z, -1.0, 1.0)));
	float az = degrees(atan2(v.y, v.x));
	float k = fmod(round(az / 45.0) + 8.0, 8.0);
	float4 cell = i.ring0; float2 hh = i.half01.xy; float hdep = i.deep.x;
	float3 upRef = float3(0.0, 0.0, 1.0);
	if (el >= 67.5) { cell = i.ring2; hh = i.half2.xy; hdep = i.deep.z; k = 0.0; upRef = -float3(cz * cy, sz * cy, -sy); }   // from above: up is the model's -x
	else if (el >= 22.5) { cell = i.ring1; hh = i.half01.zw; hdep = i.deep.y; }
	// turned to the camera, the baker's way (view_basis in raster.py): right = forward x up, up = right x forward
	float3 f = mid / dist;
	float3 right = cross(f, upRef);
	right = length(right) > 1e-4 ? normalize(right) : float3(1.0, 0.0, 0.0);
	float3 up = cross(right, f);
	float s = i.as.w;
	float3 at = beside ? mid + right * (2.5 * r) : mid;
	float3 p = at + right * (i.corner.x * hh.x * s) + up * (i.corner.y * hh.y * s);
	bool want = (a < 1.0 || beside) && depth <= Fwd.w && ground <= Dist.w && depth > -r && i.ring0.z > 0.0;
	want = want && max(hh.x, hh.y) * s * Opt.x >= Opt.y * max(depth, 1.0);
	float4 q = float4(p, 1.0);
	o.pos = want ? float4(dot(q, ToClip0), dot(q, ToClip1), dot(q, ToClip2), dot(q, ToClip3)) : float4(0.0, 0.0, -2.0, 1.0);
	o.uv = (cell.xy + float2(k * cell.z + (i.corner.x * 0.5 + 0.5) * cell.z, (0.5 - i.corner.y * 0.5) * cell.w)) * CamO.w;
	o.rel = float4(p, dot(p, Fwd.xyz));
	o.right = ToView(right); o.up = ToView(up); o.fwd = float4(ToView(f), i.half2.z);
	o.deep = float2(hdep * s, dot(f, Fwd.xyz));
	return o;
}
