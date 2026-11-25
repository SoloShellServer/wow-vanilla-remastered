// Pixel shader for the names over heads (cmproxy.cpp, LabelLay): the picture the names were drawn
// into, as it is - colour already times its cover, alpha the cover - laid over the frame after the
// pass over the world with ONE, 1 - alpha. The vertex shader is the air's (air_vs.hlsl).
sampler2D names : register(s14);

float4 main(float2 uv : TEXCOORD0) : COLOR0 {
	return tex2D(names, uv);
}
