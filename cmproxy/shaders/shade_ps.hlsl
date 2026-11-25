// Kinds of shade the game does not have ([shade], tests, 2026-10-11), worked out from the
// depth picture of the finished world in the proxy's pass over it, before the clouds' shadows and
// the haze:
//   ao    - darkness in corners and where things stand on the ground (ambient occlusion): around
//           every pixel a few places within about a yard are looked at; the more of them lie in
//           front of the pixel's own surface, the darker. Has nothing to do with the sun.
//   sun   - the sun's shadows ([shadow]): the proxy draws the world once more from the sun's side
//           into a depth picture of its own (ShadowRender in cmproxy.cpp); here every pixel's place
//           is put into that picture and asked whether something stands nearer to the sun.
//   (     - shadows toward the sun out of the depth picture were here until 2026-10-11, first long,
//           then as short contact shadows. The picture knows only the front of what it shows: the
//           long ones hung at things like blocks and flickered, the short ones hardly showed. The
//           owner had them taken out; their sources are the states cm-214 and cm-222.)
//   hills - shadows of mountains and hills: the line toward the sun is held against the heights of
//           the land (the far terrain's heights for the whole map, one every 33 yards, which the
//           proxy copies out of the client's memory into a picture).
// Gather works them out for every pixel into a picture of its own (red: how open the pixel is,
// 1 = no corner; green: the sun's shadow; blue: hill shadow). Apply smooths their grain across pixels of
// like depth and darkens the frame by them.
sampler2D depthTex : register(s12);    // the depth of the finished world
sampler2D waterTex : register(s13);    // the depth right after the water was drawn
sampler2D aux : register(s14);         // Gather: the land's heights; Apply: what Gather found
sampler2D sunDepth : register(s11);    // Gather: the depth as the sun sees it, the far picture
sampler2D sunNear : register(s10);     // ... and the near one

float4 ProjW : register(c60);    // as the air's: the world's projection _33, _43; z = the top of its depth range
float4 ProjF : register(c61);    // the far terrain's projection _33, _43; z = the bottom of its depth range, w = 1 / its width
float4 ViewR0 : register(c62);   // rows of the view rotation (world -> view)
float4 ViewR1 : register(c63);
float4 ViewR2 : register(c64);
float4 Cam : register(c65);      // the camera in the world
float4 SunV : register(c80);     // xyz toward the sun in view space; w > 0: the sun's depth picture is there
float4 SunW : register(c81);     // xyz toward the sun in the world; w > 0: hill shadows
float4 Ao : register(c82);       // x the radius looked at (yards), y > 0: ao, z > 0: test picture of the heights (blue = how far the land's height is from the pixel's), w > 0: the wide kind that runs out over the radius
float4 Scr : register(c83);      // xy one pixel, zw _11 and _22 of the world's projection
float4 Fog : register(c84);      // x start, y end of the game's fog (yards); z how far along the light a thing may stand from a place and still shade it (in the depth of the sun's pictures), w one over the stretch it fades out on
float4 Dark : register(c85);     // x ao, y the sun's shadows, z hills: how dark each makes the picture; w test picture (1 all as grey, 2 ao, 3 the sun's shadows, 4 hills)
float4 LightX : register(c91);   // a place relative to the camera (world axes) into the sun's picture: its x from -1 to 1 ...
float4 LightY : register(c92);   // ... its y ...
float4 LightZ : register(c93);   // ... and its depth, 0 toward the sun to 1
float4 Map : register(c94);      // x 1 / the pictures' edge in texels, y how far the taps spread (texels), z what a place is moved toward the sun before the asking (depth, far picture), w the far picture's range in yards
float4 NearX : register(c95);    // the same three rows for the near picture
float4 NearY : register(c96);
float4 NearZ : register(c97);
float4 Pick : register(c99);     // Apply, per kind of light the game drew the pixels in (ClassMark in cmproxy.cpp): x the sun's shadow by the surface's facing, y the sun's shadow as the picture alone says (grass, the land), z hills, w corners
float4 Near : register(c98);     // x the near picture's range in yards (0 = there is none), y its move toward the sun (depth), z 1 = everything casts (0 = units only), w how much of the full shadow a surface turned from the light gets on top of the game's own shading ([shadow] turned; 1 = as until cm-319)
// [shade] aoHalf (2026-10-19, the owner's 60 fps): Gather works at half the picture's size, a quarter of the pixels - at
// 2560 x 1440 the corners took 5 of 18 ms of the GPU's frame. x, y one texel of Gather's picture, z 1 = half size (0: the
// picture's own size, as until then).
float4 Half : register(c116);

static const float2 DISC[12] = { float2(-0.326, -0.406), float2(-0.840, -0.074), float2(-0.696, 0.457), float2(-0.203, 0.621), float2(0.962, -0.195), float2(0.473, -0.480),
	float2(0.519, 0.767), float2(0.185, -0.893), float2(0.507, 0.064), float2(0.896, 0.412), float2(-0.322, -0.933), float2(-0.792, -0.598) };

// view depth in yards; the far terrain and the sky: far away
float Lin(float2 uv) {
	float d = min(tex2Dlod(depthTex, float4(uv, 0.0, 0.0)).r, tex2Dlod(waterTex, float4(uv, 0.0, 0.0)).r);
	return d < 0.95 ? ProjW.y / min(d / ProjW.z - ProjW.x, -1e-6) : 1.0e5;
}
// the place in view space of a pixel at that depth
float3 At(float2 uv, float z) {
	return float3((uv.x * 2.0 - 1.0) / Scr.z, (1.0 - uv.y * 2.0) / Scr.w, 1.0) * z;
}
float Height(float2 xy) {
	float2 u = float2((17066.666 - xy.y) / 33.33333 + 0.5, (17066.666 - xy.x) / 33.33333 + 0.5) / 1024.0;
	return tex2Dlod(aux, float4(u, 0.0, 0.0)).r * 5000.0 - 1000.0;
}

float4 Gather(float2 uv : TEXCOORD0, float3 ray : TEXCOORD1, float2 vpos : VPOS) : COLOR {
	// at half size a texel's centre lies between two of the depth picture's: take the first one's centre (Apply asks there
	// too), and the line of sight through it - the triangle's own ray is half a pixel off, and on ground seen at a flat
	// angle that half pixel is a step in depth: every place looked at stood "above" the surface (run perf-4: the ground
	// 11 levels darker)
	if (Half.z > 0.5) { uv -= 0.5 * Scr.xy; ray = At(uv, 1.0); }
	float d = min(tex2D(depthTex, uv).r, tex2D(waterTex, uv).r);
	float z = ProjW.y / min(d / ProjW.z - ProjW.x, -1e-6);
	float zFar = ProjF.y / min((d - ProjF.z) * ProjF.w - ProjF.x, -1e-6);
	float len = length(ray);
	float3 dirV = ray / len;
	float3 dirW = float3(dot(dirV, ViewR0.xyz), dot(dirV, ViewR1.xyz), dot(dirV, ViewR2.xyz));
	float near = step(d, 0.95);
	float dist = (near > 0.5 ? z : zFar) * len;
	float3 Pw = Cam.xyz + dirW * dist;
	float fog = saturate((dist - Fog.x) / max(Fog.y - Fog.x, 1.0));
	float grain = frac(52.9829189 * frac(dot(vpos, float2(0.06711056, 0.00583715))));
	float ao = 1.0, sun = 0.0, hill = 0.0, raw = 0.0;

	if (near > 0.5 && (Ao.y > 0.0 || SunV.w > 0.0)) {
		float3 P = ray * z;
		// the surface's facing, from the neighbours that lie on the same surface (the nearer in depth)
		float2 ox = float2(Scr.x, 0.0), oy = float2(0.0, Scr.y);
		float zl = Lin(uv - ox), zr = Lin(uv + ox), zu = Lin(uv - oy), zd = Lin(uv + oy);
		float3 dx = abs(zl - z) < abs(zr - z) ? P - At(uv - ox, zl) : At(uv + ox, zr) - P;
		float3 dy = abs(zu - z) < abs(zd - z) ? P - At(uv - oy, zu) : At(uv + oy, zd) - P;
		float3 n = normalize(cross(dy, dx));
		if (dot(n, P) > 0.0) n = -n;                                     // toward the camera

		if (Ao.y > 0.0) {
			float occ = 0.0, open;
			if (Ao.w > 0.0) {
				// The wide kind ([shade] aoWide; the owner, 2026-10-12: "it looks too sharp, only a thin
				// line in the corners - make it wider, with a fade-out"). Every place looked at counts by
				// how steeply it stands above the pixel's own surface, however far off it is, and less
				// and less toward the rim of the radius: darkest in the corner itself, running out
				// evenly over the radius. (The narrow kind below weighs a place by one over its distance
				// squared: all of the darkness sits within a hand's breadth of the corner.)
				// What counts is the mean over the places within the radius, not over all that were looked
				// at: on ground seen at a flat angle most of the screen's circle lies yards beyond the
				// radius, and with those counted as "open" the ground under a wall stayed nearly white
				// (run cm-313).
				float r = clamp(Ao.x * Scr.z * 0.5 / z, 3.0 * Scr.x, 0.09);   // the radius on the screen
				float reach = min(Ao.x, r * z / (Scr.z * 0.5));               // ... and what that is in yards, close to the camera less
				float weight = 0.0;
				for (int k = 0; k < 14; k++) {
					float a = (k + grain) * 2.39996, s = r * sqrt((k + 0.5) / 14.0);
					float2 u2 = uv + float2(cos(a), sin(a) * Scr.w / Scr.z) * s;
					float3 v = At(u2, Lin(u2)) - P;
					float vv = dot(v, v);
					float rise = (dot(v, n) - 0.03 - 0.0015 * z) * rsqrt(vv + 1e-4);
					float rim = saturate(1.0 - vv / (reach * reach));
					rim *= rim;
					occ += saturate((rise - 0.10) / 0.90) * rim;
					weight += rim;
				}
				open = saturate(1.0 - 2.4 * occ / (weight + 1.0));
			} else {
				float r = clamp(Ao.x * Scr.z * 0.5 / z, 2.0 * Scr.x, 0.06);  // the radius on the screen
				for (int k = 0; k < 10; k++) {
					float a = (k + grain) * 2.39996, s = r * sqrt((k + 0.5) / 10.0);
					float2 u2 = uv + float2(cos(a), sin(a) * Scr.w / Scr.z) * s;
					float3 v = At(u2, Lin(u2)) - P;
					float vv = dot(v, v);
					occ += max(dot(v, n) - 0.02 - 0.0015 * z, 0.0) / (vv + 0.02) * step(vv, 4.0 * Ao.x * Ao.x);
				}
				open = saturate(1.0 - occ * Ao.x * 0.2);
			}
			float far = saturate(1.0 - (z - 120.0) / 120.0);                // none beyond 240 yards: a yard is less than a pixel there
			ao = lerp(1.0, open, far * (1.0 - fog));
		}
		if (SunV.w > 0.0 && dist < Map.w) {
			// The sun's shadows. The place is moved off its surface first - by a texel and a half of
			// the sun's picture, by more where the light only grazes the surface - or every surface
			// would shade itself in stripes. Twelve taps around the place, turned by the pixel's grain,
			// make the edge soft (what stands farther along the light than Fog.z counts for nothing: whether
			// it is in the sun's pictures hangs on where the camera looks). Close to the camera the near picture answers (fine texels: sharp
			// shadows of characters), beyond its rim the far one, with a seam where both count.
			float facing = dot(n, SunV.xyz);
			float3 nW = float3(dot(n, ViewR0.xyz), dot(n, ViewR1.xyz), dot(n, ViewR2.xyz));
			float3 rel = dirW * dist;
			float off = 1.5 + 4.0 * saturate(1.0 - facing);
			float turn = grain * 6.2831853;
			float2 sc = float2(sin(turn), cos(turn)) * (Map.x * Map.y);
			float2 cn = float2(dot(rel, NearX.xyz) + NearX.w, dot(rel, NearY.xyz) + NearY.w);
			float wn = Near.x > 0.0 ? saturate((0.95 - max(abs(cn.x), abs(cn.y))) * 10.0) : 0.0;
			float dark = 0.0;
			if (wn > 0.0) {
				float3 q = rel + nW * (2.0 * Near.x * Map.x * off);
				float2 c = float2(dot(q, NearX.xyz) + NearX.w, dot(q, NearY.xyz) + NearY.w);
				float depth = dot(q, NearZ.xyz) + NearZ.w - Near.y;
				float2 at = float2(c.x * 0.5 + 0.5, 0.5 - c.y * 0.5) + 0.5 * Map.x;
				float sum = 0.0;
				for (int t = 0; t < 12; t++) {
					float2 o = float2(DISC[t].x * sc.y - DISC[t].y * sc.x, DISC[t].x * sc.x + DISC[t].y * sc.y);
					float t1 = tex2Dlod(sunNear, float4(at + o, 0.0, 0.0)).r;
					sum += step(t1, depth) * saturate((Fog.z - (depth - t1)) * Fog.w);
				}
				dark += wn * sum / 12.0;
			}
			if (wn < 1.0) {
				float3 q = rel + nW * (2.0 * Map.w * Map.x * off);
				float2 c = float2(dot(q, LightX.xyz) + LightX.w, dot(q, LightY.xyz) + LightY.w);
				float depth = dot(q, LightZ.xyz) + LightZ.w - Map.z;
				float2 at = float2(c.x * 0.5 + 0.5, 0.5 - c.y * 0.5) + 0.5 * Map.x;
				float sum = 0.0;
				for (int t = 0; t < 12; t++) {
					float2 o = float2(DISC[t].x * sc.y - DISC[t].y * sc.x, DISC[t].x * sc.x + DISC[t].y * sc.y);
					float t2 = tex2Dlod(sunDepth, float4(at + o, 0.0, 0.0)).r;
					sum += step(t2, depth) * saturate((Fog.z - (depth - t2)) * Fog.w);
				}
				dark += (1.0 - wn) * sum / 12.0 * saturate((1.0 - max(abs(c.x), abs(c.y))) * 12.0);
			}
			// A shadow takes the sun's light away, and only that. A surface turned from the light has none
			// to lose: the game has drawn it in its ambient light alone already. Until cm-319 such a
			// surface counted as fully shaded here on top of that (to hide the stripes of a grazing
			// light), so the far side of every figure, tree and house was darkened twice - the owner,
			// 2026-10-12: "with the mod on the models, NPCs above all, get very dark" (his pictures: open
			// ground the same as without the mod, gryphons and his own figure at half).
			// Now the shadow counts by how far the surface faces the light: nothing when turned away,
			// all of it from about 15 degrees on. The grazing band, where the asking is least sure,
			// fades out with it. [shadow] turned brings the old rule back, in part or whole.
			float lit = saturate(facing / 0.25);
			float self = Near.z * (1.0 - saturate((facing + 0.05) / 0.25));
			float fade = saturate((Map.w - dist) / (0.12 * Map.w)) * (1.0 - fog);
			sun = lerp(dark * lit, max(dark, self), Near.w) * fade;
			// ... and for what is thin and lit evenly, grass: the picture's answer alone. A blade has no
			// side turned from the sun; by its facing half the grass in a tree's shade stayed bright.
			// The land takes this one too (cm-337): n is the facing of one triangle of the terrain, and by
			// it a shadow on a slope stopped at the triangles' edges.
			raw = lerp(dark, max(dark, self), Near.w) * fade;
		}
	}
	if (SunW.w > 0.0 && d < 0.97) {
		float t = 40.0, sh = 0.0;
		for (int j = 0; j < 20; j++) {
			float3 Q = Pw + SunW.xyz * t;
			sh = max(sh, saturate((Height(Q.xy) - Q.z - (6.0 + 0.02 * t)) / (4.0 + 0.05 * t)));
			t *= 1.22;
		}
		hill = sh * (near > 0.5 ? 1.0 - fog : 0.7);
	}
	if (Ao.z > 0.0) hill = d < 0.97 ? saturate(abs(Height(Pw.xy) - Pw.z) / 60.0) : 0.0;
	// at half size the fourth number is the depth this texel stands at (Lin's, capped below a half float's top; its picture is
	// then 16-bit float): Apply needs it for every texel it reads and no longer reads the depth pictures twice for each.
	// ([shade] aoHalf is only on while the proxy's own sun shadows - the only user of `raw` - are off.)
	if (Half.z > 0.5) return float4(ao, sun, hill, near > 0.5 ? min(z, 60000.0) : 60000.0);
	return float4(ao, sun, hill, raw);
}

static const float2 ROUND[8] = { float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1), float2(1, 1), float2(-1, 1), float2(1, -1), float2(-1, -1) };
static const float2 RING[8] = { float2(0.924, 0.383), float2(0.383, 0.924), float2(-0.383, 0.924), float2(-0.924, 0.383),
	float2(-0.924, -0.383), float2(-0.383, -0.924), float2(0.383, -0.924), float2(0.924, -0.383) };

static const float2 QUAD[4] = { float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 1) };

// [shade] aoSmooth (2026-10-27, the owner: the grass flickered while moving since cm-374, gone with aoHalf 0): at half size
// Gather's grain (fixed to the screen, the world moving under it) and the coarse grid laid a noise over the whole of the
// corners' picture that changed with every move - 3.8 times the full size's flicker in the AO test picture (grass run 16).
// Smooth evens it out at half size before Apply: 5 x 5 texels round each, by distance and by depth like Apply's (no
// darkness over an edge onto what stands in front or behind), the texel's own depth kept.
static const float SMOOTH_W[3] = { 1.0, 0.6, 0.2 };
float4 Smooth(float2 uv : TEXCOORD0) : COLOR {
	const float4 c0 = tex2Dlod(aux, float4(uv, 0.0, 0.0));
	const float zc = c0.a, tol = 0.3 + 0.04 * min(zc, 60000.0);
	float3 sum = 0.0; float w = 0.0;
	for (int y = -2; y <= 2; y++)
		for (int x = -2; x <= 2; x++) {
			float4 s = tex2Dlod(aux, float4(uv + float2(x, y) * Half.xy, 0.0, 0.0));
			float dz = (s.a - zc) / tol;
			float ws = SMOOTH_W[abs(x)] * SMOOTH_W[abs(y)] * saturate(1.0 - dz * dz);
			sum += s.rgb * ws;
			w += ws;
		}
	return float4(sum / max(w, 1e-4), zc);
}

float4 Apply(float2 uv : TEXCOORD0) : COLOR {
	float z0 = Lin(uv);
	float4 sum, c;
	float w;
	if (Half.z > 0.5) {
		// Gather's picture at half size. Its four texels round this pixel by their bilinear share and the eight round
		// the nearest, a texel away (about as far as the full size's 1.6 pixels) - each only where the depth Gather stood
		// at (the texel's fourth number) is like this pixel's: no corner's darkness runs over an edge onto what stands in
		// front or behind.
		const float zc = min(z0, 60000.0);
		const float2 t = uv / Half.xy - 0.5;
		const float2 f = frac(t);
		const float2 b = (floor(t) + 0.5) * Half.xy;
		const float tol = 0.3 + 0.04 * zc;
		sum = 0.0; w = 0.0;
		for (int q = 0; q < 4; q++) {
			float4 s = tex2Dlod(aux, float4(b + QUAD[q] * Half.xy, 0.0, 0.0));
			float bw = (QUAD[q].x > 0.5 ? f.x : 1.0 - f.x) * (QUAD[q].y > 0.5 ? f.y : 1.0 - f.y);
			float same = step(abs(s.a - zc), tol) * bw;
			sum += s * same;
			w += same;
		}
		const float2 home = floor(uv / Half.xy);
		for (int k = 0; k < 8; k++) {
			float4 s = tex2Dlod(aux, float4((home + ROUND[k] + 0.5) * Half.xy, 0.0, 0.0));
			float same = step(abs(s.a - zc), tol);
			sum += s * same;
			w += same;
		}
		if (w < 1e-4) { sum = tex2Dlod(aux, float4((home + 0.5) * Half.xy, 0.0, 0.0)); w = 1.0; }
		c = sum / w;
		// the wide corners' second ring, two texels away (the full size's 3.7 pixels)
		if (Ao.w > 0.0 && Dark.x > 0.0) {
			float s2 = sum.r, w2 = w;
			for (int j = 0; j < 8; j++) {
				float4 s = tex2Dlod(aux, float4((floor(uv / Half.xy + RING[j] * 2.0) + 0.5) * Half.xy, 0.0, 0.0));
				float same = step(abs(s.a - zc), tol);
				s2 += s.r * same;
				w2 += same;
			}
			c.r = s2 / w2;
		}
		c.a = 0.0;                                      // the depth, not the sun's raw shadow (none at half size)
	} else {
		sum = tex2D(aux, uv);
		w = 1.0;
		for (int k = 0; k < 8; k++) {
			float2 u2 = uv + ROUND[k] * Scr.xy * 1.6;
			float same = step(abs(Lin(u2) - z0), 0.3 + 0.04 * z0);
			sum += tex2Dlod(aux, float4(u2, 0.0, 0.0)) * same;
			w += same;
		}
		c = sum / w;
		// The wide corners look at places far apart, so their grain is coarser: a second, wider ring for
		// them alone. The sun's shadows keep the edge they have.
		if (Ao.w > 0.0 && Dark.x > 0.0) {
			float s2 = sum.r, w2 = w;
			for (int j = 0; j < 8; j++) {
				float2 u2 = uv + RING[j] * Scr.xy * 3.7;
				float same = step(abs(Lin(u2) - z0), 0.3 + 0.04 * z0);
				s2 += tex2Dlod(aux, float4(u2, 0.0, 0.0)).r * same;
				w2 += same;
			}
			c.r = s2 / w2;
		}
	}
	// a place in a hill's shadow and in a thing's shadow is as dark as the darker of the two, not both
	float f = (1.0 - Dark.x * Pick.w * (1.0 - c.r)) * (1.0 - max(Dark.y * (Pick.x * c.g + Pick.y * c.a), Dark.z * Pick.z * c.b));
	// test picture 6: the kinds as colours - grey lit by the sun, red no sun in its light, green grass and the land
	if (Dark.w > 5.5) return Pick.x > 0.5 ? float4(0.5, 0.5, 0.5, 1.0) : Pick.y > 0.5 ? float4(0.1, 0.9, 0.1, 1.0) : float4(0.9, 0.1, 0.1, 1.0);
	if (Dark.w > 3.5) f = 1.0 - c.b;
	else if (Dark.w > 2.5) f = 1.0 - c.g;
	else if (Dark.w > 1.5) f = c.r;
	return float4(f, f, f, 1.0);
}
