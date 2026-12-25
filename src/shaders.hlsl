// Compiled at build time by fxc, one header per entry point.
cbuffer Params : register(b0) {
    int2 a;      // tonemap: where the source starts. pointer: where the shape starts, in the picture
    int2 b;      // pointer: where the copied background starts, in the picture
    float scale; // linear value to multiples of SDR white
    float peak;  // brightest value the display can show, in the same unit
    float2 unused;
};
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);

// One triangle that covers the viewport.
float4 vsFull(uint id : SV_VertexID) : SV_Position {
    return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}

// Windows' linear HDR picture to ordinary sRGB. Up to the knee nothing changes;
// above it, everything up to the display's peak is squeezed into what is left.
float4 psTonemap(float4 pos : SV_Position) : SV_Target {
    const float knee = 0.8;
    float3 c = max(t0.Load(int3(int2(pos.xy) + a, 0)).rgb, 0) * scale;
    const float m = max(c.r, max(c.g, c.b));
    if (peak > 1 && m > knee) {
        const float y = (min(m, peak) - knee) / (1 - knee), top = (peak - knee) / (1 - knee);
        c *= (knee + (1 - knee) * y * (1 + y / (top * top)) / (1 + y)) / m;  // all channels alike keeps the hue
    }
    c = saturate(c);
    return float4(c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055, 1);
}

// t0 = colour with alpha, t1 = bits to flip, t2 = the picture underneath
float4 psPointer(float4 pos : SV_Position) : SV_Target {
    const int2 p = int2(pos.xy);
    const float4 color = t0.Load(int3(p - a, 0));
    const float3 c = lerp(t2.Load(int3(p - b, 0)).rgb, color.rgb, color.a);
    const uint3 flip = uint3(t1.Load(int3(p - a, 0)).rgb * 255 + 0.5);
    return float4((uint3(c * 255 + 0.5) ^ flip) / 255.0, 1);
}
