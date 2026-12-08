// Link
// One pass: fit/stretch the captured desktop into the output frame, scale with
// Keys cubic convolution (a = -0.5), convert to BT.709 limited-range Y'CbCr and
// pack two output pixels per texel as UYVY (R=U, G=Y0, B=V, A=Y1).

Texture2D<float4> source : register(t0);
Texture2D<float4> signature : register(t1); // premultiplied BGRA, 1:1 output pixels

cbuffer Params : register(b0)
{
    float2 sourceSize;  // valid content size in source pixels
    float2 outputSize;  // output size in pixels
    float4 targetRect;  // x0, y0, x1, y1 of the picture inside the output, in pixels
    float hasSource;
    float3 padding;
    float4 signatureRect; // x0, y0, x1, y1 in output pixels
    float signatureOpacity; // 0 = not shown (the common case)
    float3 padding2;
};

float4 vs_main(uint id : SV_VertexID) : SV_Position
{
    // Full-screen triangle.
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float CubicWeight(float x)
{
    x = abs(x);
    if (x < 1.0)
        return (1.5 * x - 2.5) * x * x + 1.0;
    if (x < 2.0)
        return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
    return 0.0;
}

float3 SampleCubic(float2 position)
{
    float2 centered = position - 0.5;
    float2 base = floor(centered);
    float2 f = centered - base;
    int2 maxCoord = int2(sourceSize) - 1;

    float3 sum = 0.0;
    float weightSum = 0.0;
    [unroll] for (int j = -1; j <= 2; ++j) {
        float wy = CubicWeight(float(j) - f.y);
        [unroll] for (int i = -1; i <= 2; ++i) {
            float w = CubicWeight(float(i) - f.x) * wy;
            int2 coord = clamp(int2(base) + int2(i, j), int2(0, 0), maxCoord);
            sum += source.Load(int3(coord, 0)).rgb * w;
            weightSum += w;
        }
    }
    return saturate(sum / weightSum);
}

float3 OutputPixel(float2 p)
{
    if (hasSource < 0.5 || p.x < targetRect.x || p.y < targetRect.y || p.x >= targetRect.z || p.y >= targetRect.w)
        return float3(0.0, 0.0, 0.0);
    float2 uv = (p - targetRect.xy) / (targetRect.zw - targetRect.xy);
    return SampleCubic(uv * sourceSize);
}

float3 ToYCbCr709Limited(float3 rgb)
{
    float y = dot(rgb, float3(0.2126, 0.7152, 0.0722));
    float cb = (rgb.b - y) / 1.8556;
    float cr = (rgb.r - y) / 1.5748;
    return float3(16.0 / 255.0 + y * (219.0 / 255.0), 128.0 / 255.0 + cb * (224.0 / 255.0),
                  128.0 / 255.0 + cr * (224.0 / 255.0));
}

float3 WithSignature(float2 p, float3 rgb)
{
    if (signatureOpacity <= 0.0 || p.x < signatureRect.x || p.y < signatureRect.y || p.x >= signatureRect.z ||
        p.y >= signatureRect.w)
        return rgb;
    float4 s = signature.Load(int3(int2(p - signatureRect.xy), 0)) * signatureOpacity;
    return s.rgb + rgb * (1.0 - s.a);
}

float4 ps_main(float4 position : SV_Position) : SV_Target
{
    float x0 = floor(position.x) * 2.0;
    float2 p0 = float2(x0 + 0.5, position.y), p1 = float2(x0 + 1.5, position.y);
    float3 a = ToYCbCr709Limited(WithSignature(p0, OutputPixel(p0)));
    float3 b = ToYCbCr709Limited(WithSignature(p1, OutputPixel(p1)));
    return float4(0.5 * (a.y + b.y), a.x, 0.5 * (a.z + b.z), b.x);
}

// ---- Preview: decodes the final UYVY output frame (exactly what NDI receives) back to RGB ----

Texture2D<float4> packedOutput : register(t0);

cbuffer PreviewParams : register(b1)
{
    float2 previewOutputSize; // output frame size in pixels
    float2 viewOrigin;        // preview rectangle inside the swap chain, in pixels
    float2 viewSize;
    float2 previewPadding;
};

float3 FromYCbCr709Limited(float y, float cb, float cr)
{
    y = (y - 16.0 / 255.0) * (255.0 / 219.0);
    cb = (cb - 128.0 / 255.0) * (255.0 / 224.0);
    cr = (cr - 128.0 / 255.0) * (255.0 / 224.0);
    return saturate(float3(y + 1.5748 * cr, y - 0.187324 * cb - 0.468124 * cr, y + 1.8556 * cb));
}

float3 SentPixel(int2 p)
{
    p = clamp(p, int2(0, 0), int2(previewOutputSize) - 1);
    float4 texel = packedOutput.Load(int3(p.x >> 1, p.y, 0)); // R=U, G=Y0, B=V, A=Y1
    return FromYCbCr709Limited((p.x & 1) ? texel.a : texel.g, texel.r, texel.b);
}

float4 ps_preview(float4 position : SV_Position) : SV_Target
{
    float2 source = (position.xy - viewOrigin) / viewSize * previewOutputSize;
    float2 footprint = previewOutputSize / viewSize; // output pixels covered by one preview pixel
    float3 sum = 0.0;
    [unroll] for (int j = 0; j < 2; ++j)
        [unroll] for (int i = 0; i < 2; ++i)
            sum += SentPixel(int2(source + (float2(i, j) - 0.5) * 0.5 * footprint));
    return float4(sum * 0.25, 1.0);
}
