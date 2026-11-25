// The pixel shader of the shadow map's pass ([shadow], ShadowRender in cmproxy.cpp): the world's
// draws once more from the sun's side, into a depth picture. Nothing of colour is kept; the fourth
// number is the texture's, so that Direct3D's alpha test cuts the same holes the client's draw cut
// (leaves, fences, hair). Shader model 2: it runs behind the client's own vertex shaders (vs_2_0)
// and behind the fixed function.
sampler2D tex0 : register(s0);

float4 main(float2 uv : TEXCOORD0) : COLOR {
	return float4(0.0, 0.0, 0.0, tex2D(tex0, uv).a);
}
