// The picture's finish ([post], the owner's order of 2026-10-12: "Build 1, 2 and 3 as PPE"): three
// things done to the finished world as a whole, after shade, haze and rays and before the names
// over heads and the interface, which stay as they are.
//   bloom   - what is very bright shines out over what is around it: the sun, fire, glitter on
//             water. Bright: the picture at half size, only what lies above a brightness. Down: half
//             the size again, four times. Up: each smaller picture laid over the next bigger one, so
//             the smallest gives the wide soft part and the biggest the tight one.
//   sharpen - a light sharpening that goes by the contrast around each pixel: most where the
//             picture is soft, little at hard edges (they would get bright and dark rims).
//   grade   - contrast along a curve that leaves black and white where they are: the middle tones
//             are lifted and run out softly toward white, the darkest tones are left almost
//             alone; a little more colour where there is little; and a fine grain half a colour
//             step strong that hides the steps of slow gradients (sky, haze).
// Final does sharpening, bloom and grade in one go and writes the picture back.
sampler2D src : register(s12);     // the finished world (Final, Bright) or the bloom's picture one size bigger / smaller
sampler2D glow : register(s13);    // Final: the bloom

float4 Px : register(c110);      // xy one texel of the picture read from; z bloom: from what brightness on, w over what range it comes in
float4 Grade : register(c111);   // x contrast, y colour, z 1 / gamma, w brightness
float4 Mix : register(c112);     // x sharpness (below 0: none), y grain, z test picture (1 the bloom alone, 2 the left half untouched), w 1 = grade
float4 Glow : register(c113);    // x the bloom's strength (0 = none); y grade: how far the dark tones are taken down
// [post] bloomSun (2026-10-26, the owner: looking into the low sun the sky round it was one white): on the open sky round
// the sun the bloom is taken down - by bloomSun at the sun, by nothing from [post] sunRadius screen heights on. There it
// only laid more white on a sky already near white; on the water's glitter and the land under the sun it stays.
sampler2D depthTex : register(s11);  // Final: the world's depth (0.99 and up = sky)
float4 SunAt : register(c114);   // xy the sun on the screen (0..1, y down), z 1 / sunRadius (screen heights), w the share taken off at the sun (0 = none)
float4 SunAt2 : register(c115);  // x the screen's width / height
float4 Edge : register(c116);    // [post] sharpenEdges: x _33, y _43 of the world's projection, z the top of its depth range, w 1 = on

// one over the view depth of a pixel of the world; 0 beyond it (the far terrain, the sky)
float InvZ(float2 uv) {
	float d = tex2Dlod(depthTex, float4(uv, 0.0, 0.0)).r;
	return d < 0.95 ? (d / Edge.z - Edge.x) / Edge.y : 0.0;
}

// what of a place counts as very bright: all of it at full brightness, nothing below the threshold
float3 Lit(float2 uv) {
	float3 c = tex2Dlod(src, float4(uv, 0.0, 0.0)).rgb;
	float w = saturate((max(c.r, max(c.g, c.b)) - Px.z) / Px.w);
	return c * (w * w);
}

// Each tap lies between four texels of the bigger picture (the filter takes their mean), the four
// taps together cover four by four: a single bright pixel is spread thin before the threshold is
// asked, so one glittering pixel does not make the whole bloom flicker.
float4 Bright(float2 uv : TEXCOORD0) : COLOR {
	float2 o = Px.xy;
	float3 s = Lit(uv + float2(-o.x, -o.y)) + Lit(uv + float2(o.x, -o.y)) + Lit(uv + float2(-o.x, o.y)) + Lit(uv + float2(o.x, o.y));
	return float4(s * 0.25, 1.0);
}

float4 Down(float2 uv : TEXCOORD0) : COLOR {
	float2 o = Px.xy;
	float3 s = tex2Dlod(src, float4(uv + float2(-o.x, -o.y), 0.0, 0.0)).rgb + tex2Dlod(src, float4(uv + float2(o.x, -o.y), 0.0, 0.0)).rgb
		+ tex2Dlod(src, float4(uv + float2(-o.x, o.y), 0.0, 0.0)).rgb + tex2Dlod(src, float4(uv + float2(o.x, o.y), 0.0, 0.0)).rgb;
	return float4(s * 0.25, 1.0);
}

// the smaller picture, spread once more, added to the bigger one (the device adds)
float4 Up(float2 uv : TEXCOORD0) : COLOR {
	float2 o = Px.xy * 0.75;
	float3 s = tex2Dlod(src, float4(uv + float2(-o.x, -o.y), 0.0, 0.0)).rgb + tex2Dlod(src, float4(uv + float2(o.x, -o.y), 0.0, 0.0)).rgb
		+ tex2Dlod(src, float4(uv + float2(-o.x, o.y), 0.0, 0.0)).rgb + tex2Dlod(src, float4(uv + float2(o.x, o.y), 0.0, 0.0)).rgb;
	return float4(s * 0.25, 1.0);
}

float4 Final(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR {
	float3 c = tex2Dlod(src, float4(uv, 0.0, 0.0)).rgb;
	float3 plain = c;
	if (Mix.x >= 0.0) {
		// The four neighbours pull the pixel away from their mean. How hard goes by the room there is
		// between the darkest and the brightest of the five and the ends of the range: where the
		// neighbourhood already fills the range (a hard edge) next to nothing is added.
		float3 n = tex2Dlod(src, float4(uv + float2(0.0, -Px.y), 0.0, 0.0)).rgb, w = tex2Dlod(src, float4(uv + float2(-Px.x, 0.0), 0.0, 0.0)).rgb;
		float3 e = tex2Dlod(src, float4(uv + float2(Px.x, 0.0), 0.0, 0.0)).rgb, s = tex2Dlod(src, float4(uv + float2(0.0, Px.y), 0.0, 0.0)).rgb;
		float3 lo = min(min(min(n, w), min(e, s)), c), hi = max(max(max(n, w), max(e, s)), c);
		float3 room = sqrt(saturate(min(lo, 1.0 - hi) / max(hi, 1.0e-4)));
		float3 pull = room * (-1.0 / lerp(8.0, 5.0, saturate(Mix.x)));
		// [post] sharpenEdges (2026-10-27, the owner's video: the grass at Goldshire flickered as the camera moved): not
		// across an edge in depth - a blade's or a leaf's outline against what lies behind it. There the neighbours are
		// another surface a pixel or less away, and the pull drew bright and dark rims along the outline that came and
		// went with every move (with the sharpening off the grass's flicker fell from about 1.2 to 0.33 per cent of its
		// pixels, grass run 6). Across one surface one over the depth runs straight over the screen, so its second
		// difference is nothing there and only an edge has one; textures on surfaces keep their sharpening.
		if (Edge.w > 0.5) {
			float zc = InvZ(uv);
			float zl = InvZ(uv - float2(Px.x, 0.0)), zr = InvZ(uv + float2(Px.x, 0.0));
			float zu = InvZ(uv - float2(0.0, Px.y)), zd = InvZ(uv + float2(0.0, Px.y));
			float bend = max(abs(zl + zr - 2.0 * zc), abs(zu + zd - 2.0 * zc));
			// beyond the world (far terrain, sky) as before, but not where the world ends in front of it
			float edge = zc > 0.0 ? saturate((bend / zc - 0.004) / 0.012) : step(1.0e-9, max(max(zl, zr), max(zu, zd)));
			pull *= 1.0 - edge;
		}
		c = saturate(((n + w + e + s) * pull + c) / (1.0 + 4.0 * pull));
	}
	float3 shine = tex2Dlod(glow, float4(uv, 0.0, 0.0)).rgb * Glow.x;
	if (SunAt.w > 0.0) {
		float2 off = (uv - SunAt.xy) * float2(SunAt2.x, 1.0) * SunAt.z;
		float sky = step(0.99, tex2Dlod(depthTex, float4(uv, 0.0, 0.0)).r);
		shine *= 1.0 - SunAt.w * saturate(1.0 - dot(off, off)) * sky;
	}
	// laid on as light on a screen: it brightens what is dark around it and never runs past white
	if (Glow.x > 0.0) c = 1.0 - (1.0 - c) * (1.0 - saturate(shine));
	if (Mix.w > 0.5) {
		c = saturate(c * Grade.w);
		// Contrast. The first try was an S through the middle grey (run cm-332): the game's pictures
		// are dark for the most part, so it took the whole picture down by 3 to 6 percent and a dim
		// room by 9. Now the middle tones are lifted - most at two thirds, with no slope lost at
		// black and a soft run-out toward white - and the dark tones go down only by what Glow.y
		// says, deepest at a quarter.
		float3 up = c * c * (1.0 - c), down = c * (1.0 - c) * (1.0 - c) * (1.0 - c);
		c = saturate(c + Grade.x * 6.75 * up - Glow.y * 2.37 * down);
		// colour: more where there is little, none added to what is full already
		float grey = dot(c, float3(0.2126, 0.7152, 0.0722));
		float full = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
		c = saturate(lerp(float3(grey, grey, grey), c, 1.0 + Grade.y * (1.0 - full)));
		c = pow(c, Grade.z);
	}
	// grain against steps: half a colour step either way, another for every pixel
	float grain = frac(52.9829189 * frac(dot(vpos, float2(0.06711056, 0.00583715))));
	c += (grain - 0.5) * Mix.y / 255.0;
	if (Mix.z > 1.5 && uv.x < 0.5) c = plain;
	else if (Mix.z > 0.5 && Mix.z < 1.5) c = shine;
	return float4(c, 1.0);
}
