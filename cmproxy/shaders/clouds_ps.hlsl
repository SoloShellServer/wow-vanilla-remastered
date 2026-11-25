// The proxy's own clouds ([sky] clouds): a layer of cloud between two heights above the world, seen
// by sending a line of sight through it for every pixel (March), into a picture a fraction of the
// screen's size, which is then laid over the sky (Lay) - right after the client's sky dome and before
// its world, so that land, far terrain and the edges' smoothing cover the clouds by themselves.
// The client's own clouds (one flat sheet with a noise picture on it) are left out meanwhile.
//
// How thick the cloud is at a place comes from one small block of noise (cmproxy.cpp, CloudNoise:
// red = the big billowing shapes, green = small lumps that eat into their edges, alpha = slow wide
// noise that says where the sky is fuller and where emptier), cut off by the zone's own cloud
// density; the light comes from the sun's side through the cloud itself (a few steps toward it), so
// that the sunny sides are bright and the bellies and the far sides dark. Colours: the zone's.
sampler3D noise : register(s12);
sampler low : register(s14);      // Lay: the marched clouds
float4 Right : register(c60);     // the camera's axes in the world (z up) ...
float4 Up : register(c61);
float4 Fwd : register(c62);
float4 Cam : register(c63);       // xyz the camera in the world, w unused
float4 Light : register(c64);     // xyz toward the light, w how full the sky is (0..1)
float4 SunCol : register(c65);    // rgb the light's colour, w how thick cloud is (1 per yard at full density)
float4 AmbTop : register(c66);    // rgb the light from the sky above, w the layer's base (world z, yards)
float4 AmbLow : register(c67);    // rgb the light from below, w the layer's thickness
float4 Wind : register(c68);      // xy how far the clouds have drifted (yards), z 1 / size of the big shapes, w 1 / size of the small ones
float4 Globe : register(c69);     // x the world's radius (the layer bends down toward the horizon), y far clouds fade over so many yards, z the grain's seed, w unused
float4 Texel : register(c70);     // Lay: xy one texel of the marched picture, z how much more a cloud covers by night (0 by day)

static const int STEPS = 26;
static const int LSTEPS = 4;

// p: a place in the world (yards; z = height above sea level), h: 0 at the layer's base, 1 at its top
float Density(float3 p, float h, bool fine) {
	float cov = tex3Dlod(noise, float4((p.xy + Wind.xy * 0.6) * Wind.z * 0.17, 0.35, 0.0)).a;
	float shape = tex3Dlod(noise, float4(float3(p.xy + Wind.xy, p.z) * Wind.z, 0.0)).r;
	float tall = h / (0.5 + 0.5 * cov);                                    // where the sky is emptier the clouds stay flat
	float prof = saturate(tall / 0.12) * saturate((1.0 - tall) / 0.6);     // a flat belly, a rounded top
	float lc = saturate(Light.w * (0.35 + 1.3 * cov));
	float3 q = float3(p.xy + Wind.xy * 1.4, p.z) * Wind.w;
	// middling lumps push the outline in and out: billows instead of smooth lenses
	shape += (tex3Dlod(noise, float4(q * 0.45, 0.0)).g - 0.45) * 0.32;
	float d = saturate((shape * prof - (1.0 - lc * 1.2)) / 0.18);
	if (fine && d > 0.0) {
		float det = tex3Dlod(noise, float4(q, 0.0)).g, wisp = tex3Dlod(noise, float4(q * 2.7, 0.0)).b;
		d = saturate(d - ((1.0 - det) * 0.25 + (1.0 - wisp) * 0.12) * (1.0 - d));   // the small lumps eat the thin edges, not the core
	}
	return d;
}

float Phase(float c, float g) {
	float k = 1.0 + g * g - 2.0 * g * c;
	return (1.0 - g * g) / (k * sqrt(k));
}

// place: where the cloud is along this line of sight, for the clouds in front of far mountains
// (cloudfront_ps.hlsl): the mean distance of what the steps add to the picture and how far that is
// spread, in thousands of yards, both times the cover like the colour, so that a blur of the
// picture weighs them rightly; blue = the cover itself.
struct Marched { float4 cloud : COLOR0; float4 place : COLOR1; };

Marched March(float2 uv : TEXCOORD0, float3 ray : TEXCOORD1, float2 vpos : VPOS) {
	float3 d = normalize(Right.xyz * ray.x + Up.xyz * ray.y + Fwd.xyz);
	float R = Globe.x, rc = R + Cam.z, Rb = R + AmbTop.w, Rt = Rb + AmbLow.w;
	float b = rc * d.z;
	float ground = b * b - (rc * rc - R * R);
	// The ground in the way: no cloud. The game's world is flat - below the level of the eye lies the sea or
	// the land, never sky - so under the layer a line of sight that goes down meets no cloud, however far
	// it runs. (The bent layer alone let one from 800 yards up see clouds down to 9 degrees under the
	// horizon, where the sea belongs: the owner, 2026-10-15, flying over Arathi - "clouds rendered in"
	// under the line of the horizon.) Above the layer's base the ball still decides.
	float open = (d.z < 0.0 && (ground > 0.0 || Cam.z < AmbTop.w)) ? 0.0 : 1.0;
	float t0 = -b + sqrt(max(b * b + Rb * Rb - rc * rc, 0.0));
	float t1 = -b + sqrt(max(b * b + Rt * Rt - rc * rc, 0.0));
	t1 = min(t1, t0 + 7000.0);
	float ds = (t1 - t0) / STEPS;
	float grain = frac(52.9829189 * frac(dot(vpos + Globe.z, float2(0.06711056, 0.00583715))));
	float t = t0 + ds * grain;
	float c = dot(d, Light.xyz);
	float ph = min(lerp(Phase(c, -0.18), Phase(c, 0.72), 0.45), 2.5);       // bright toward the light, a little light all round
	float sigma = SunCol.w;
	float T = 1.0;
	float3 col = 0.0;
	float along = 0.0, along2 = 0.0;
	[loop] for (int i = 0; i < STEPS; i++) {
		if (T < 0.03 || open < 0.5) break;
		float3 rel = d * t;
		float alt = length(float3(rel.xy, rc + rel.z)) - R;
		float h = (alt - AmbTop.w) / AmbLow.w;
		float dens = Density(float3(Cam.xy + rel.xy, alt), h, true);
		if (dens > 0.002) {
			// toward the light: four steps, each twice as long as the one before
			float tau = 0.0, len = 28.0, at = 0.0;
			for (int j = 0; j < LSTEPS; j++) {
				at += len;
				float3 lr = rel + Light.xyz * at;
				float la = length(float3(lr.xy, rc + lr.z)) - R;
				tau += Density(float3(Cam.xy + lr.xy, la), (la - AmbTop.w) / AmbLow.w, false) * len;
				len *= 2.0;
			}
			float lit = exp(-tau * sigma);
			lit = max(lit, 0.22 * exp(-tau * sigma * 0.2));                  // light that found its way through many drops
			float3 s = SunCol.rgb * lit * ph + lerp(AmbLow.rgb, AmbTop.rgb, saturate(h)) * (0.45 + 0.55 * saturate(h));
			float a = 1.0 - exp(-dens * sigma * ds);
			col += T * a * s;
			along += T * a * (t * 0.001);
			along2 += T * a * (t * 0.001) * (t * 0.001);
			T *= 1.0 - a;
		}
		t += ds;
	}
	// a soft shoulder for what is brighter than the picture can show (the cloud's own colour, not its cover)
	float a = 1.0 - T;
	float3 own = col / max(a, 1e-3);
	own = own * 1.5 / (1.0 + 0.5 * own);
	float fade = exp(-t0 / Globe.y) * open;
	float mean = along / max(a, 1e-4);
	float spread = sqrt(max(along2 / max(a, 1e-4) - mean * mean, 0.0));
	Marched m;
	m.cloud = float4(own * a, a) * fade;
	m.place = float4(mean, spread, 1.0, 0.0) * (a * fade);
	return m;
}

// Over the sky: the marched picture, a little softened (its grain and its coarse pixels).
float4 Lay(float2 uv : TEXCOORD0, float2 vpos : VPOS) : COLOR {
	float2 o = Texel.xy * 0.75;
	float4 c = tex2D(low, uv) * 0.4 + (tex2D(low, uv + o) + tex2D(low, uv - o) + tex2D(low, uv + float2(o.x, -o.y)) + tex2D(low, uv + float2(-o.x, o.y))) * 0.15;
	// by night the stars behind a veil of cloud are gone: the cover goes up, the cloud keeps its own colour
	float a2 = 1.0 - pow(saturate(1.0 - c.a), 1.0 + Texel.z);
	c.rgb *= a2 / max(c.a, 1e-4);
	c.a = a2;
	float grain = frac(52.9829189 * frac(dot(vpos, float2(0.06711056, 0.00583715)))) - 0.5;
	c.rgb += grain * c.a / 255.0;
	return c;
}
