Texture2D    shaderTexture : register(t0);
SamplerState shaderSampler : register(s0);

struct PSInput
{
    float4 position : SV_POSITION;
    float2 texcoord : TEXCOORD0;
};

float4 main(PSInput input) : SV_TARGET
{
    return shaderTexture.Sample(shaderSampler, input.texcoord);
}
