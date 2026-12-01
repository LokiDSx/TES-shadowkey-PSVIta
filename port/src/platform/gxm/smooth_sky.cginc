float4 SampleSmoothSky(sampler2D art, float2 uv, float2 size) {
    // At integer UV coordinates the result is the original texel.
    // Wrap each tap independently so filtering crosses both seam edges.
    float2 low = floor(uv);
    float2 weight = uv - low;
    float2 invSize = 1.0 / size;
    float2 a = frac(low * invSize) + 0.5 * invSize;
    float2 b = frac((low + 1.0) * invSize) + 0.5 * invSize;
    float3 upperLeft = tex2D(art, a).rgb;
    float3 upperRight = tex2D(art, float2(b.x, a.y)).rgb;
    float3 lowerLeft = tex2D(art, float2(a.x, b.y)).rgb;
    float3 lowerRight = tex2D(art, b).rgb;
    float3 upper = lerp(upperLeft, upperRight, weight.x);
    float3 lower = lerp(lowerLeft, lowerRight, weight.x);
    return float4(lerp(upper, lower, weight.y), 1.0);
}
