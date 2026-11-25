// Vertex shader the proxy binds for the client's sky dome ([sky] dome): 122 corners around the camera,
// world axes (z up), each with one of the light data's six sky colours. The pixel shader works the
// colour out anew for every pixel and needs to know only where in the sky it looks.
row_major float4x4 WVP : register(c200);    // world * view * projection of the dome's draw

struct VSOut {
	float4 hpos : POSITION;
	float3 dir : TEXCOORD0;   // the corner itself: across a flat triangle that is the exact place on the dome
};

VSOut main(float4 pos : POSITION) {
	VSOut o;
	o.hpos = mul(float4(pos.xyz, 1.0), WVP);
	o.dir = pos.xyz;
	return o;
}
