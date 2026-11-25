// The far land's depth (2026-10-26, cmproxy.cpp MadePrepare / FarCoverConst, [far] cover), for far_ps.hlsl and hd_ps.hlsl.
// The client draws its buildings before its far pass, into the world's depth range (0..0.94); the far land comes after,
// into its own range behind it (0.955..0.96), and so lay behind every building, also behind one far beyond its ridges
// (the owner's video: Stormwind's cathedral over the mountains of Elwynn). Where the client draws its own ground, its
// real terrain hides what lies behind, and the far land keeps its own range. Where it does not - it has not made the
// chunk yet (its tiles come in behind a fast flight), or the pixel lies past its terrain's end (its drawing slices,
// 1067 yards with [world] reach off, while its buildings go on to the render distance) - the far land writes its depth
// in the world's range, out of the pixel's view depth with the world's projection: it hides the buildings drawn before
// it and the doodads drawn after it. A tile with an unmade chunk is drawn from 2 yards on (the projection's near
// plane), the others from the far pass's own start, cut here.
// The shader including this declares MapAt (c57: the camera in the continent's map, its step per yard) first.
float4 WorldZ : register(c126);     // the world's projection _33, _43; its depth range's start and width (0, 0.94)
float4 FarZ : register(c127);       // the far pass's projection _33, _43; its depth range's start and width
float4 Cover : register(c128);      // x the far pass's own start (yards of view depth), y how far the client draws buildings (its render distance), z 1 = cover, w [far] coverTest (minus [test] dropLand while that is on)
float4 Terrain : register(c129);    // x where the client's ground ends (its 32 drawing slices; with [world] reach on, y above), yz its line of sight across the ground (unit)
sampler2D madeTex : register(s10);  // one byte a chunk of the continent, laid out as its map (row from world x, column from world y): 1 = the client has made it

// How far the pixel's chunk reaches along the line of sight, across the ground (2026-10-27, cm-379's ring: "depth ...
// at the terrain in the ring"). The client cuts its ground by that distance, not by the view depth: it builds its slices'
// plane from the line of sight with no height (FUN_00680bc0), and draws a chunk only while the FARTHEST corner of its box
// along it lies within the slices (FUN_006afad0 -> FUN_006818b0, the corner picked by the view's quadrant; the mod
// session's reading of the exe). So its real ground ends at the slices' end itself; the view depth the cover took until
// cm-379 (and its 25 yards of slack) is larger than that distance whenever the camera looks down from the air, and there
// the far land in the world's range lay on real ground and fought with it.
float ChunkFarDistance(float2 uv) {
	float2 lo = floor(uv * 1024.0) / 1024.0, hi = lo + 1.0 / 1024.0;
	float2 a = ((lo - MapAt.xy) / MapAt.z).yx, b = ((hi - MapAt.xy) / MapAt.z).yx;     // the cell's corners less the camera (world x, y)
	float2 mn = min(a, b), mx = max(a, b);
	float2 corner = float2(Terrain.y > 0.0 ? mx.x : mn.x, Terrain.z > 0.0 ? mx.y : mn.y);
	return dot(corner, Terrain.yz);
}

// The pixel's depth. open: 1 where the far land takes the world's range (nearer than the buildings' end, and no ground
// of the client's: no chunk made, or one the client does not draw - its far corner past the slices' end).
float FarDepth(float4 rel, out float open) {
	float w = max(rel.w, 1e-3);
	float2 uv = MapAt.xy + rel.yx * MapAt.z;
	float made = tex2Dlod(madeTex, float4(uv, 0.0, 0.0)).r;
	if (Cover.w < -0.5) made = length(rel.xyz) > -Cover.w ? 0.0 : made;     // [test] dropLand: the client's chunks that far are left out
	open = Cover.z > 0.5 && w < Cover.y && (made < 0.5 || ChunkFarDistance(uv) >= Terrain.x) ? 1.0 : 0.0;
	// nearer than the far pass's own start, where the client has its ground: left out, as the far projection cut it
	clip(open > 0.5 || w >= Cover.x ? 1.0 : -1.0);
	float zWorld = WorldZ.z + WorldZ.w * saturate(WorldZ.x + WorldZ.y / w);
	float zFar = FarZ.z + FarZ.w * saturate(FarZ.x + FarZ.y / w);
	return open > 0.5 ? zWorld : zFar;
}

// [far] coverTest: red where the far land covers, green where the client has its own ground in front, blue past the
// buildings' end.
float3 FarCoverTest(float3 c, float4 rel, float open) {
	if (Cover.w < 0.5) return c;
	float3 tint = open > 0.5 ? float3(1.0, 0.0, 0.0) : rel.w < Cover.y ? float3(0.0, 1.0, 0.0) : float3(0.0, 0.0, 1.0);
	return lerp(c, tint, 0.6);
}
