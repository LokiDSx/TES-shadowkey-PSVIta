// Center the original discrete color on its band before interpolating.
// The vertex packer negates and offsets the fog coordinate in this mode.
float HazeLevel(float encodedFog) {
    return clamp((-encodedFog - 1.0) / 4096.0 - 0.5, 0.0, 15.0);
}

float4 HazeSample(sampler2D lut, float x, float baseRow, float stride,
                  float height, float level) {
    float lower = floor(level);
    float upper = min(lower + 1.0, 15.0);
    float4 a = tex2D(lut, float2(x, (lower * stride + baseRow + 0.5) / height));
    float4 b = tex2D(lut, float2(x, (upper * stride + baseRow + 0.5) / height));
    return lerp(a, b, level - lower);
}

float4 ModelHaze(sampler2D fog, float3 rgb, float encodedFog) {
    float x = (rgb.g * 16.0 + rgb.b + 0.5) / 256.0;
    return HazeSample(fog, x, rgb.r, 16.0, 256.0, HazeLevel(encodedFog));
}
