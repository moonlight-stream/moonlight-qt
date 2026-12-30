min16float4 main(ShaderInput input) : SV_TARGET
{
    // Clamp texcoords to the last valid texel center to avoid sampling alignment padding
    min16float3 yuv = swizzle(videoTex.Sample(theSampler, min(input.tex, lumaTexMax)));

    // Subtract the YUV offset for limited vs full range
    yuv -= offsets;

    // Multiply by the conversion matrix for this colorspace
    yuv = mul(yuv, cscMatrix);

    return min16float4(yuv, 1.0);
}