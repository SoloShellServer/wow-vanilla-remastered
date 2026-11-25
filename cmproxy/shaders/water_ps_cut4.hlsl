// Pixel shader the proxy binds for the client's terrain water. Research cut 4:
// soft shore from the depth buffer, refraction of what lies behind, waves from a normal map,
// per-pixel sun glint, a mirror image taken from the picture so far, and (cut 4) the water's own
// colour: the zone's colour stays the base tone and is pulled part of the way to one tint.
sampler2D rampTex : register(s0);     // the client's colour ramp shallow -> deep, alpha = opacity
sampler2D frameTex : register(s1);    // the client's animated frame
sampler2D sceneTex : register(s8);    // the picture as it was before the first water draw of the frame
sampler2D depthTex : register(s9);    // the depth buffer at that moment
sampler2D normalTex : register(s10);  // wave slopes (red, green), wave height (alpha), tileable

float4 SunDir : register(c20);     // xyz toward the sun (world axes, z up), w = the material's power
float4 SunSpec : register(c21);    // rgb, w = seconds since the proxy started
float4 SunDiff : register(c22);
float4 Ambient : register(c23);
float4 FogColor : register(c24);   // rgb, w = fog on
float4 FogParams : register(c25);  // start, end, 1 / (end - start), debug mode
float4 Screen : register(c26);     // 1 / width, 1 / height, width, height
float4 Proj : register(c27);       // _11, _22, _33, _43 of the projection
float4 ViewR0 : register(c28);     // rows of the view rotation
float4 ViewR1 : register(c29);
float4 ViewR2 : register(c30);
float4 TuneA : register(c31);      // x wave strength, y wave scale, z wave speed, w refraction
float4 TuneB : register(c32);      // x reflection, y sun glint, z shore softness (yards), w absorption
float4 DepthRange : register(c33); // x = the viewport's MinZ, y = 1 / (MaxZ - MinZ): the client draws the world into 0..0.94
float4 Tint : register(c34);       // rgb = the colour the zone's water colour is pulled toward, w = how far (0 = the zone's colour as it is, 1 = the tint's hue)
float4 TuneC : register(c35);      // x colour strength (1 = unchanged, 0 = grey), y opacity of deep water at least (0..1), z brightness, w how much of the waves the mirror image feels (1 = all, 0 = a flat mirror)

static const float FOAM = 0.22;    // how white the rim at the shore gets (0 = none)

struct PSIn {
	float2 uv0 : TEXCOORD0;
	float2 uv1 : TEXCOORD1;
	float4 wpos : TEXCOORD2;
	float4 clip : TEXCOORD3;
};

// The zone's water colour (from the client's ramp), shifted: the tint's hue at the zone's own
// brightness, so that a dark swamp stays dark and the night stays night.
float3 WaterColour(float3 zone) {
	const float3 LUMA = float3(0.299, 0.587, 0.114);
	float3 tinted = Tint.rgb * (dot(zone, LUMA) / max(dot(Tint.rgb, LUMA), 0.001));
	float3 c = lerp(zone, tinted, Tint.w);
	c = lerp(dot(c, LUMA), c, TuneC.x);
	return saturate(c * TuneC.z);
}

float ViewDepth(float2 uv) {
	float d = (tex2D(depthTex, uv).r - DepthRange.x) * DepthRange.y;
	return Proj.w / min(d - Proj.z, -1e-6);
}

float4 main(PSIn i) : COLOR0 {
	float waveStrength = TuneA.x, waveScale = TuneA.y, waveSpeed = TuneA.z, refraction = TuneA.w;
	float reflStrength = TuneB.x, glint = TuneB.y, shore = max(TuneB.z, 0.01), absorb = TuneB.w;
	float debug = FogParams.w;
	float seconds = SunSpec.w;

	float2 uv = i.clip.xy / i.clip.w * float2(0.5, -0.5) + 0.5 + 0.5 * Screen.xy;
	float zWater = i.wpos.w;
	float dist = length(i.wpos.xyz);
	float3 toEye = -i.wpos.xyz / dist;

	// how much water lies between the surface and what is behind it, measured straight down
	float zScene = ViewDepth(uv);
	float along = (zScene - zWater) * dist / zWater;
	float depthDown = max(along, 0.0) * abs(toEye.z);
	float edge = saturate(depthDown / shore);

	// Waves: three layers of the normal map drifting against each other, weaker far away. The layers
	// are turned against each other and their sizes share no common measure - two layers along the
	// same axes showed the tile as a woven grid in the middle distance (run cm-040).
	float2 uA = i.uv1 * waveScale;
	float2 uB = float2(i.uv1.x * 0.819 - i.uv1.y * 0.574, i.uv1.x * 0.574 + i.uv1.y * 0.819) * waveScale * 2.31;
	float2 uC = float2(i.uv1.x * 0.454 + i.uv1.y * 0.891, -i.uv1.x * 0.891 + i.uv1.y * 0.454) * waveScale * 0.37;
	float4 t1 = tex2D(normalTex, uA + seconds * waveSpeed * float2(0.031, 0.017));
	float4 t2 = tex2D(normalTex, uB + seconds * waveSpeed * float2(-0.023, 0.029));
	float4 t3 = tex2D(normalTex, uC + seconds * waveSpeed * float2(0.006, -0.009));
	float2 w1 = t1.xy * 2.0 - 1.0;
	float2 w2 = t2.xy * 2.0 - 1.0;
	float2 w3 = t3.xy * 2.0 - 1.0;
	// the slopes were measured along the turned axes: turn them back
	w2 = float2(w2.x * 0.819 + w2.y * 0.574, -w2.x * 0.574 + w2.y * 0.819);
	w3 = float2(w3.x * 0.454 - w3.y * 0.891, w3.x * 0.891 + w3.y * 0.454);
	float fade = saturate(1.0 - dist / 320.0);
	float3 n = normalize(float3(-(w1 * 0.8 + w2 * 0.55 + w3 * 0.9) * waveStrength * (0.15 + 0.85 * fade * fade), 1.0));

	// what lies behind, pushed aside by the waves (not at the very shore, and never from in front of the water)
	float2 uvR = uv + n.xy * refraction * edge / max(zWater, 1.0);
	float zR = ViewDepth(uvR);
	if (zR < zWater) uvR = uv;
	float3 behind = tex2D(sceneTex, uvR).rgb;

	float4 ramp = tex2D(rampTex, i.uv0);
	float4 frame = tex2D(frameTex, i.uv1);
	float3 own = WaterColour(ramp.rgb);
	float3 light = Ambient.rgb + SunDiff.rgb * saturate(dot(n, SunDir.xyz));
	float3 col;

	if (i.wpos.z > 0.0) {
		// the camera is under the surface: a tinted, wavy window, nothing more
		col = lerp(behind, own * light, 0.35);
	} else {
		// The ramp's alpha is the zone's opacity (ocean 0.75 shallow in most zones, lakes 0.5); the
		// least opacity lifts it, and the depth of the water under the pixel brings it in from the shore.
		float opacity = max(ramp.a, TuneC.y) * (1.0 - exp(-depthDown * absorb));
		float3 body = lerp(behind, own * light, opacity);

		// mirror image: where the reflected ray leaves the picture at infinity. It is taken off a calmer
		// surface than the glint: with the full wave slopes the ray jumps between sky and mountains from
		// one ripple to the next and the mirror image falls apart into blotches (run cm-045).
		float3 nM = normalize(float3(n.xy * TuneC.w, n.z));
		float3 r = reflect(-toEye, nM);
		r.z = max(r.z, 0.03);
		float3 rv = r.x * ViewR0.xyz + r.y * ViewR1.xyz + r.z * ViewR2.xyz;
		float2 uvM = float2(rv.x * Proj.x, rv.y * Proj.y) / max(rv.z, 1e-4) * float2(0.5, -0.5) + 0.5;
		float2 border = min(uvM, 1.0 - uvM);
		float onScreen = rv.z > 0.0 ? saturate(min(border.x, border.y) * 12.0) : 0.0;
		float zM = ViewDepth(uvM);
		onScreen *= saturate((zM - zWater) * 0.5);       // nothing nearer than the water itself
		float3 mirror = lerp(FogColor.rgb, tex2D(sceneTex, uvM).rgb, onScreen);
		float fresnel = 0.02 + 0.98 * pow(1.0 - saturate(dot(nM, toEye)), 5.0);
		fresnel = saturate(fresnel * reflStrength) * edge;

		// the sun on the waves
		float3 h = normalize(SunDir.xyz + toEye);
		float spec = pow(saturate(dot(n, h)), 220.0) * glint;

		col = lerp(body, mirror, fresnel) + SunSpec.rgb * spec * edge + frame.rgb * edge;

		// a broken white rim where the water gets shallow
		float rim = saturate(1.0 - depthDown / (shore * 2.5)) * saturate(depthDown / (shore * 0.3));
		col += light * FOAM * rim * smoothstep(0.42, 0.62, t2.a * 0.5 + t1.a * 0.5);

		if (debug > 4.5 && debug < 5.5) col = mirror * onScreen;              // 5: mirror image alone
	}

	if (FogColor.w > 0.5) col = lerp(FogColor.rgb, col, saturate((FogParams.y - zWater) * FogParams.z));

	if (debug > 0.5 && (debug < 4.5 || debug > 5.5)) {
		if (debug < 1.5) col = tex2D(sceneTex, uv).rgb;                       // 1: the copied picture
		else if (debug < 2.5) col = frac(zScene * float3(0.1, 0.01, 0.001));    // 2: depth behind
		else if (debug < 3.5) col = float3(edge, saturate(depthDown * 0.1), saturate(depthDown * 0.01)); // 3: water depth
		else if (debug < 4.5) col = n * 0.5 + 0.5;                              // 4: wave normal
		else if (debug < 6.5) col = float3(frac(i.uv1), 0.0);                   // 6: frame coordinates
		else col = float3(frac(i.uv0), 0.0);                                    // 7: ramp coordinates
	}
	return float4(col, 1.0);
}
