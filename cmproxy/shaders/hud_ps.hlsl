// Pixel shader for the proxy's list of switches on the screen (cmproxy.cpp, HudDraw): the painted
// list as it is, as opaque as told. The vertex shader is the air's (air_vs.hlsl), in a viewport of
// the list's size.
sampler2D listTex : register(s14);
float4 Look : register(c60);   // x how opaque the list is

float4 main(float2 uv : TEXCOORD0) : COLOR0 {
	return float4(tex2D(listTex, uv).rgb, Look.x);
}
