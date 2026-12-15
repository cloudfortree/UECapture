
cbuffer Params : register(b0) {
    uint  srcW;
    uint  srcH;
    uint  dstW;
    uint  dstH;
    uint  srcColorKind;
    uint  outputHdr10Pq;
    float exposureScale;
    uint  padding;
};

Texture2D<float4> SrcTex : register(t0);

float3 SrgbToLinear(float3 c) {
    c = saturate(c);
    float3 lo = c / 12.92;
    float3 hi = pow((c + 0.055) / 1.055, 2.4);
    return (c <= 0.04045) ? lo : hi;
}

float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return (c <= 0.0031308) ? lo : hi;
}

float3 LinearToBt709(float3 value) {
    float3 x = saturate(value);
    return (x < 0.018) ? 4.5 * x : 1.099 * pow(x, 0.45) - 0.099;
}

float3 PqToLinearNits(float3 pq) {
    pq = saturate(pq);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 p   = pow(max(pq, 0.0), 1.0 / m2);
    float3 num = max(p - c1, 0.0);
    float3 den = max(c2 - c3 * p, 1e-6);
    return 10000.0 * pow(num / den, 1.0 / m1);
}

float3 LinearNitsToPq(float3 nits) {
    float3 y = clamp(nits / 10000.0, 0.0, 1.0);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 ym = pow(max(y, 0.0), m1);
    return saturate(pow((c1 + c2 * ym) / (1.0 + c3 * ym), m2));
}

float3 AcesTonemap(float3 x) {
    x = max(x, 0.0);
    return saturate((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14));
}

float3 Bt2020ToBt709(float3 c) {
    return float3(
         1.660491 * c.r - 0.587641 * c.g - 0.072850 * c.b,
        -0.124550 * c.r + 1.132900 * c.g - 0.008349 * c.b,
        -0.018151 * c.r - 0.100579 * c.g + 1.118730 * c.b);
}

float3 LoadLinear(int2 p) {
    p.x = clamp(p.x, 0, int(srcW) - 1);
    p.y = clamp(p.y, 0, int(srcH) - 1);
    float3 c = SrcTex.Load(int3(p, 0)).rgb;
    if (srcColorKind == 1u) {
        float3 lin = max(c, 0.0) * exposureScale;
        return (outputHdr10Pq != 0u) ? lin : AcesTonemap(lin);
    }
    if (srcColorKind == 2u) {
        float3 nits = PqToLinearNits(c);
        if (outputHdr10Pq != 0u) return nits;
        return AcesTonemap(max(Bt2020ToBt709(nits), 0.0) * (exposureScale / 80.0));
    }
    return SrgbToLinear(c);
}

float3 SampleBilinearLinear(float u, float v) {
    float fx = u * float(srcW) - 0.5;
    float fy = v * float(srcH) - 0.5;
    int x0 = int(floor(fx));
    int y0 = int(floor(fy));
    float tx = fx - float(x0);
    float ty = fy - float(y0);
    float3 c00 = LoadLinear(int2(x0, y0));
    float3 c10 = LoadLinear(int2(x0 + 1, y0));
    float3 c01 = LoadLinear(int2(x0, y0 + 1));
    float3 c11 = LoadLinear(int2(x0 + 1, y0 + 1));
    return lerp(lerp(c00, c10, tx), lerp(c01, c11, tx), ty);
}

#ifdef ENTRY_CONVERT
RWTexture2D<float4> OutImg : register(u0);
[numthreads(16, 16, 1)]
void CS_Convert11(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= dstW || dtid.y >= dstH) return;
    float3 lin = (dstW == srcW && dstH == srcH)
        ? LoadLinear(int2(dtid.xy))
        : SampleBilinearLinear((float(dtid.x) + 0.5) / float(dstW), (float(dtid.y) + 0.5) / float(dstH));
    float3 enc;
    if (outputHdr10Pq != 0u) {
        if (srcColorKind != 2u) {
            float3 nits = lin * (80.0 / exposureScale);
            lin = float3(dot(nits,float3(.627404,.329283,.043313)), dot(nits,float3(.069097,.919540,.011362)),
                         dot(nits,float3(.016391,.088013,.895595)));
        }
        enc = LinearNitsToPq(lin);
    } else {
        // ACES is applied per-pixel inside LoadLinear before resampling to match D3D12 & CPU paths.
        enc = srcColorKind == 0u ? LinearToSrgb(lin) : LinearToBt709(lin);
    }
    OutImg[dtid.xy] = float4(enc, 1.0);
}
#endif

#ifdef ENTRY_TELEMETRY
RWBuffer<uint> OutLuma : register(u0);
[numthreads(8, 8, 1)]
void CS_Telemetry11(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= 8u || dtid.y >= 8u) return;
    float acc = 0.0;
    [unroll]
    for (uint sy = 0u; sy < 2u; ++sy) {
        [unroll]
        for (uint sx = 0u; sx < 2u; ++sx) {
            float u = (float(dtid.x) * 2.0 + float(sx) + 0.5) / 16.0;
            float v = (float(dtid.y) * 2.0 + float(sy) + 0.5) / 16.0;
            float3 lin = LoadLinear(int2(uint(u * float(srcW)), uint(v * float(srcH))));
            float3 disp;
            if (srcColorKind == 2u && outputHdr10Pq != 0u) {
                disp = LinearNitsToPq(lin);
                acc += dot(disp, float3(0.2627, 0.6780, 0.0593));
            } else {
                // LoadLinear already tone maps HDR sources for SDR output.
                if (srcColorKind != 0u && outputHdr10Pq != 0u) lin = AcesTonemap(lin);
                disp = LinearToSrgb(lin);
                acc += dot(disp, float3(0.2126, 0.7152, 0.0722));
            }
        }
    }
    OutLuma[dtid.y * 8u + dtid.x] = uint(saturate(acc * 0.25) * 255.0 + 0.5);
}
#endif
