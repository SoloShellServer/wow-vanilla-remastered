// Second pass over the water grid, after all water of the frame is drawn: puts the depth buffer
// back to what it was before the water.
//
// Why: the client draws water without writing depth, which is fine for a flat surface. A surface
// with real waves has to hide its own far side behind its crests, so the grid writes depth (without
// it, whichever triangle comes later in the buffer wins and the crests show teeth, run cm-064). But
// the client draws characters AFTER the water and tests them against the depth buffer: with the
// water's depth left in it, everything below the surface - a swimmer's body, feet in the shallows -
// would vanish. So the depth under every water pixel is restored from the copy taken before the
// water. Colour is not written in this pass.
sampler2D depthTex : register(s9);

float4 Screen : register(c26);     // 1 / width, 1 / height, width, height
float4 Proj : register(c27);       // _11, _22, _33, _43 of the projection
float4 DepthRange : register(c33); // x = the viewport's MinZ, y = 1 / (MaxZ - MinZ)
float4 CellsA : register(c37);     // rows 0..3 of the chunk's cells, one byte each: bit c set = cell c has water
float4 CellsB : register(c38);     // rows 4..7

struct PSIn {
	float2 uv0 : TEXCOORD0;
	float2 uv1 : TEXCOORD1;   // row and column in the chunk, 0..8
	float4 wpos : TEXCOORD2;
	float4 clip : TEXCOORD3;
};

float4 main(PSIn i, out float depth : DEPTH) : COLOR0 {
	// the same cells the colour pass drew
	float2 cell = clamp(floor(i.uv1), 0.0, 7.0);
	float4 rows = cell.x < 3.5 ? CellsA : CellsB;
	float bits = dot(rows, saturate(1.0 - abs(float4(0.0, 1.0, 2.0, 3.0) - (cell.x < 3.5 ? cell.x : cell.x - 4.0))));
	clip(frac(floor(bits / exp2(cell.y)) * 0.5) - 0.25);

	float2 uv = i.clip.xy / i.clip.w * float2(0.5, -0.5) + 0.5 + 0.5 * Screen.xy;
	float stored = tex2D(depthTex, uv).r;
	// where the scene was in front of the water, the water wrote nothing: leave those pixels alone
	float zScene = Proj.w / min((stored - DepthRange.x) * DepthRange.y - Proj.z, -1e-6);
	clip(zScene - i.wpos.w);
	depth = stored;
	return 0.0;
}
