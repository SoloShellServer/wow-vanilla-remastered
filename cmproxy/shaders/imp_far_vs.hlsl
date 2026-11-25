// Impostors, phase 3: one picture per placement of the list behind the end of the client's world (zone B), on the
// far land (see ImpPictures in cmproxy.cpp). The picture is the one of the 17 baked views (tools\impostor\bake\
// impbake.py) nearest to the direction the camera sees the model from, in the model's own axes: ring 0 around at
// 0 degrees, ring 1 around at 45 degrees up, ring 2 from straight above; it stands turned to the camera with the
// same "up" the baker used (world up; from above the model's -x), centred on the middle of the model's box, lifted
// onto the far land's surface (the .wdl's, not the .adt's ground). What is not behind the client's world, beyond
// reach, smaller than 1.5 pixels or without pictures collapses to one point outside the picture.
float4 ToClip0 : register(c200);   // camera-relative world -> clip, by columns (the far land's projection)
float4 ToClip1 : register(c201);
float4 ToClip2 : register(c202);
float4 ToClip3 : register(c203);
float4 CamO : register(c204);      // xyz the camera less the list's origin, w 1 / the colour page's side in texels
float4 Fwd : register(c205);       // xyz the line of sight, w how deep along it the client's world ends
float4 Opt : register(c206);       // x how far on the ground, y pixels across per yard at 1 yard of depth, z the least radius in pixels, w only nearer than this depth (0 = no end; [far] cover's strip, ImpPictures)
float4 Hz : register(c207);        // xy the line of sight across the ground (unit), z where the client's slices end along it (the strip's test)
float4 Fade : register(c208);      // the client's three fade lengths (radius classes 0.5 / 2.5 / 7 yards), w the render distance (as imp_near_vs)
float4 Dist : register(c209);      // its three distances

struct VIn {
	float2 corner : POSITION;      // -1 or 1 twice
	float4 cr : TEXCOORD1;         // middle less the origin, the client's radius (negative: a building)
	float4 hd : TEXCOORD2;         // half the box (scaled), the lift onto the far land
	float4 as : TEXCOORD3;         // ry + 180, rx, rz (radians), scale
	float4 ring0 : TEXCOORD4;      // cells of ring 0: x, y, w, h (texels on the colour page)
	float4 ring1 : TEXCOORD5;
	float4 ring2 : TEXCOORD6;
	float4 half01 : TEXCOORD7;     // half width, half height of ring 0, of ring 1 (yards at scale 1)
	float4 half2 : TEXCOORD8;      // ... of ring 2; the coverage factor; the page
};
struct VOut {
	float4 pos : POSITION;
	float2 uv : TEXCOORD0;
	float4 rel : TEXCOORD1;        // xyz the point relative to the camera (world axes), w its view depth
	float3 right : TEXCOORD2;      // the picture's axes in the world, for its normals
	float3 up : TEXCOORD3;
	float4 fwd : TEXCOORD4;        // xyz into the picture (from the camera), w the coverage factor
};

VOut main(VIn i) {
	VOut o;
	float3 mid = i.cr.xyz + float3(0.0, 0.0, i.hd.w) - CamO.xyz;
	float dist = max(length(mid), 1e-3);
	float depth = dot(mid, Fwd.xyz);
	// the camera's direction in the model's axes: the turn Rz(ry + 180) . Ry(rx) . Rx(rz) undone
	float sz, cz, sy, cy, sx, cx;
	sincos(i.as.x, sz, cz); sincos(i.as.y, sy, cy); sincos(i.as.z, sx, cx);
	float3 v = -mid / dist;
	v = float3(cz * v.x + sz * v.y, -sz * v.x + cz * v.y, v.z);
	v = float3(cy * v.x - sy * v.z, v.y, sy * v.x + cy * v.z);
	v = float3(v.x, cx * v.y + sx * v.z, -sx * v.y + cx * v.z);
	float el = degrees(asin(clamp(v.z, -1.0, 1.0)));
	float az = degrees(atan2(v.y, v.x));
	float k = fmod(round(az / 45.0) + 8.0, 8.0);
	float4 cell = i.ring0; float2 hh = i.half01.xy;
	float3 upRef = float3(0.0, 0.0, 1.0);
	if (el >= 67.5) { cell = i.ring2; hh = i.half2.xy; k = 0.0; upRef = -float3(cz * cy, sz * cy, -sy); }   // from above: up is the model's -x
	else if (el >= 22.5) { cell = i.ring1; hh = i.half01.zw; }
	// turned to the camera, the baker's way (view_basis in raster.py): right = forward x up, up = right x forward
	float3 f = mid / dist;
	float3 right = cross(f, upRef);
	right = length(right) > 1e-4 ? normalize(right) : float3(1.0, 0.0, 0.0);
	float3 up = cross(right, f);
	float s = i.as.w;
	float3 p = mid + right * (i.corner.x * hh.x * s) + up * (i.corner.y * hh.y * s);
	// [far] cover's strip (Opt.w > 0, the world's projection): a picture only where the client does not draw the model
	// itself. It draws a model, a doodad and a building alike, while its near side lies within its 32 slices - its middle's
	// distance along the line of sight ACROSS THE GROUND less its radius (FUN_006816f0, FUN_006817c0: slice = round((d - r)
	// * 0.03 - 0.5), none past 31; the plane from FUN_00680bc0 has no height - the mod session's reading of the exe). The
	// ones whose near side is short of that end stand there for real, and a picture through their middle in the world's
	// depth would cut through them; looking down from the air the view depth is the larger, so the view depth would take
	// some of them (review of ring-1, cm-379's ring). Models up to 7 yards of radius it also fades out by their distance on
	// the ground (imp_near_vs.hlsl's share a, 1000 yards with [world] objectsReach 5): one of those it lacks once it has
	// faded more than half - or past the slices - but only behind the world's end in the view (in front of it ImpNear's
	// pictures stand in for it). From the air, looking down, a small tree 900 yards off lies past the world's end in the
	// view and the client still draws it whole (the mod session's review of ring-2).
	bool strip = Opt.w > 0.0;
	bool faded = i.cr.w > 0.0 && i.cr.w <= 7.0;
	float rr = abs(i.cr.w);
	float fl = rr <= 0.5 ? Fade.x : rr <= 2.5 ? Fade.y : Fade.z;
	float fd = rr <= 0.5 ? Dist.x : rr <= 2.5 ? Dist.y : Dist.z;
	float edge = (rr > 2.5 && Fade.w < fd) ? Fade.w : fd;
	float share = min(1.0, 1.0 - ((length(mid.xy) - rr) - (edge - fl)) / max(fl, 1e-3));
	bool beyond = dot(mid.xy, Hz.xy) - rr >= Hz.z;
	bool lacks = faded ? depth > Fwd.w && (beyond || share < 0.5) : beyond;
	bool want = (strip ? depth <= Opt.w && lacks : depth > Fwd.w) && length(mid.xy) <= Opt.x && i.ring0.z > 0.0;
	want = want && max(hh.x, hh.y) * s * Opt.y >= Opt.z * max(depth, 1.0);
	float4 q = float4(p, 1.0);
	o.pos = want ? float4(dot(q, ToClip0), dot(q, ToClip1), dot(q, ToClip2), dot(q, ToClip3)) : float4(0.0, 0.0, -2.0, 1.0);
	// in the strip a picture whose middle is short of the far plane may reach past it at the screen's sides: held at the
	// far plane (the world range's end, still in front of the far land's range) rather than cut
	if (strip) o.pos.z = min(o.pos.z, o.pos.w);
	o.uv = (cell.xy + float2(k * cell.z + (i.corner.x * 0.5 + 0.5) * cell.z, (0.5 - i.corner.y * 0.5) * cell.w)) * CamO.w;
	o.rel = float4(p, o.pos.w);
	o.right = right; o.up = up; o.fwd = float4(f, i.half2.z);
	return o;
}
